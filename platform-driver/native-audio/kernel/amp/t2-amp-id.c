// SPDX-License-Identifier: GPL-2.0-only
/*
 * Titan 2: looks before the speaker driver touches anything, and holds nothing afterwards.
 *
 *   insmod t2-amp-id.ko            logs GPIO29 and the audio clocks. Reads register 0x03 only if SDZ is already high.
 *   insmod t2-amp-id.ko drive=1    the same, and if SDZ is low it raises it for the read, then puts it back.
 *   insmod t2-amp-id.ko pads=1     also counts how often the speaker's I2S pads read high, for use during a stream.
 *
 * It needs no sound module, so it can run on a phone in any state, next to the keyboard on the same bus. Only drive=1
 * writes anything, and only to GPIO29. The AFE stays unread: reading it with its clocks off could hang the bus.
 */
#undef pr_fmt
#define pr_fmt(fmt) "t2-amp-id: " fmt

#include <linux/delay.h>
#include <linux/gpio/consumer.h>
#include <linux/module.h>
#include <linux/unaligned.h>
#include "t2_fs19_board.h"

static bool drive;
module_param(drive, bool, 0444);
MODULE_PARM_DESC(drive, "Raise SDZ for the read if it is low, then restore it");
static bool pads;
module_param(pads, bool, 0444);
MODULE_PARM_DESC(pads, "Count high reads of the I2S pads");

#define TOP_BASE 0x10000000
#define CLK_CFG_10 0x0b0
#define CLK_CFG_11 0x0c0
#define CLK_CFG_12 0x0d0
#define CLK_AUDDIV_0 0x320
#define APMIXED_BASE 0x1000c000
#define AP_PLL_CON3 0x00c
#define APLL2_TUNER_CON0 0x044
#define PLL_EN 0x070
#define APLL2_CON1 0x34c
#define APLL2_CON2 0x350

#define GPIO_MODE40 0x350
#define GPIO_DIN32 0x210
#define PAD_SAMPLES 2000

/* Whether APLL2 will run at the rate the audio block needs is unknown until read: the vendor kernel never sets it. */
static void log_clocks(void)
{
	void __iomem *top = ioremap(TOP_BASE, SZ_4K);
	void __iomem *apmixed = ioremap(APMIXED_BASE, SZ_4K);

	if (top && apmixed) {
		u32 con1 = readl(apmixed + APLL2_CON1), pcw = readl(apmixed + APLL2_CON2);

		pr_info("PLL_EN %08x, AP_PLL_CON3 %08x, APLL2 CON1 %08x PCW %08x = %llu Hz, tuner %08x\n",
			readl(apmixed + PLL_EN), readl(apmixed + AP_PLL_CON3), con1, pcw,
			(26000000ULL * pcw) >> (24 + ((con1 >> 24) & 7)), readl(apmixed + APLL2_TUNER_CON0));
		pr_info("CLK_CFG 10 %08x 11 %08x 12 %08x, AUDDIV0 %08x\n", readl(top + CLK_CFG_10),
			readl(top + CLK_CFG_11), readl(top + CLK_CFG_12), readl(top + CLK_AUDDIV_0));
	}
	if (apmixed)
		iounmap(apmixed);
	if (top)
		iounmap(top);
}

/* GPIO42 BCK, 43 LRCK, 44 data out, 45 data in. A running clock reads high about half the time. */
static void log_pads(void)
{
	void __iomem *gpio = ioremap(T2_GPIO_BASE, SZ_4K);
	unsigned int high[4] = { 0 }, i, pad;

	if (!gpio)
		return;
	for (i = 0; i < PAD_SAMPLES; i++) {
		u32 in = readl(gpio + GPIO_DIN32);

		for (pad = 0; pad < 4; pad++)
			high[pad] += !!(in & BIT(10 + pad));
	}
	pr_info("modes GPIO40-47 %08x; high in %d reads: BCK %u, LRCK %u, out %u, in %u\n", readl(gpio + GPIO_MODE40),
		PAD_SAMPLES, high[0], high[1], high[2], high[3]);
	iounmap(gpio);
}

static int read_id(u16 *id)
{
	struct i2c_adapter *adap = t2_amp_adapter_get();
	u8 reg = T2_AMP_REG_DEVID, buf[2];
	struct i2c_msg msgs[2] = {
		{ .addr = T2_AMP_ADDR, .len = 1, .buf = &reg },
		{ .addr = T2_AMP_ADDR, .flags = I2C_M_RD, .len = 2, .buf = buf },
	};
	int ret, try;

	if (!adap) {
		pr_err("the I2C6 controller has no adapter\n");
		return -ENODEV;
	}
	/* The same few tries as t2-fs19.c, so a chip still settling is not reported here as absent. */
	for (try = 0; try < 5; try++) {
		ret = i2c_transfer(adap, msgs, 2);
		if (ret != -ENXIO)
			break;
		usleep_range(2000, 2010);
	}
	i2c_put_adapter(adap);
	if (ret != 2)
		return ret < 0 ? ret : -EIO;
	*id = get_unaligned_be16(buf);
	return 0;
}

static int __init t2_amp_id_init(void)
{
	struct t2_sdz_state sdz;
	struct gpio_desc *line = NULL;
	bool up;
	u16 id = 0;
	int ret;

	log_clocks();
	if (pads)
		log_pads();
	ret = t2_sdz_read(&sdz);
	if (ret)
		return ret;
	pr_info("GPIO29: mode %u, %s, drives %s, line %s\n", sdz.mode, sdz.output ? "output" : "input",
		sdz.driven_high ? "high" : "low", sdz.line_high ? "high" : "low");
	if (sdz.mode) {
		pr_err("GPIO29 belongs to function %u, not GPIO. Leaving it alone\n", sdz.mode);
		return -EBUSY;
	}
	/* As in t2-fs19.c: an output driving high counts as up, or the restore below would lower it. */
	up = sdz.line_high || (sdz.output && sdz.driven_high);
	if (!up && !drive) {
		pr_info("SDZ is low, so the amp is shut down. drive=1 raises it for one read\n");
		return 0;
	}
	if (!up) {
		struct device_node *np = of_find_node_by_path(T2_AMP_NODE_PATH);

		line = np ? fwnode_gpiod_get_index(of_fwnode_handle(np), "sdz", 0, GPIOD_ASIS, "t2-amp-id") :
			    ERR_PTR(-ENODEV);
		of_node_put(np);
		if (IS_ERR(line)) {
			pr_err("no SDZ line: %ld\n", PTR_ERR(line));
			return PTR_ERR(line);
		}
		ret = gpiod_direction_output(line, 1);
		if (ret)
			goto restore;
		msleep(15);	/* frsm_ext_reset() waits this long */
	}
	ret = read_id(&id);
	if (ret)
		pr_err("no answer at I2C6 0x34: %d\n", ret);
	else
		pr_info("register 0x03 is %04x\n", id);
restore:
	if (line) {
		if (sdz.output)
			gpiod_set_value_cansleep(line, 0);
		else
			gpiod_direction_input(line);
		gpiod_put(line);
	}
	return ret;
}

static void __exit t2_amp_id_exit(void)
{
}

module_init(t2_amp_id_init);
module_exit(t2_amp_id_exit);

MODULE_DESCRIPTION("Titan 2: speaker amp SDZ state, clocks and device id, read once");
MODULE_LICENSE("GPL");
