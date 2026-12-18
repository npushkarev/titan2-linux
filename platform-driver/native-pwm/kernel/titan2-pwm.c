// SPDX-License-Identifier: GPL-2.0
/*
 * The two users of the Titan 2's PWM block (pwm@11008000, version 3) on a kernel
 * without CONFIG_PWM and CONFIG_RC_CORE:
 *
 * - The IR transmitter, node irtx-pwm, channel 1 on GPIO20. Its PWM channel runs
 *   in memory mode exactly as vendor mtk_irtx_pwm drives it: pulses become a bit
 *   stream in a DMA buffer, three bits per carrier period at 26 MHz, which the
 *   channel reads by itself. /dev/lirc0 speaks the LIRC subset used by the ir
 *   tool: pulse/space writes, send carrier, and duty cycle.
 * - The keyboard backlight, node keypad_led, channel 2 on GPIO21: LED class
 *   device titan2::kbd_backlight. Its channel repeats a 64-bit pattern of 1 us
 *   bits (~15.6 kHz); brightness is the share of 1 bits.
 *
 * The module writes only its channels' registers, their bits of the shared enable
 * word, and the PWM source clock fields of pericfg_ao 0x20 (26 MHz) under one
 * lock. The boot chain leaves PWM clocks ungated and GPIO19-22 in their PWM
 * function; each probe reads the gates and refuses if one is closed, as touching
 * a gated block hangs the CPU. It writes no clock gate, pin, or regulator.
 */
#include <linux/delay.h>
#include <linux/dma-mapping.h>
#include <linux/fs.h>
#include <linux/io.h>
#include <linux/leds.h>
#include <linux/miscdevice.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/of_address.h>
#include <linux/platform_device.h>
#include <linux/slab.h>
#include <linux/uaccess.h>
#include <uapi/linux/lirc.h>

#define PWM_CLOCK_HZ		26000000u
#define PWM_VERSION_V3		3

#define PWM_ENABLE		0x000
#define PWM_CH(no)		(0x100 * ((no) + 1))	/* v3 layout, pwm_no counted from 0 */
#define CH_CON			0x00
#define CH_HDURATION		0x04
#define CH_LDURATION		0x08
#define CH_GDURATION		0x0c
#define CH_BUF0_BASE		0x10
#define CH_BUF0_SIZE		0x14
#define CH_SEND_DATA0		0x20
#define CH_SEND_DATA1		0x24
#define CH_WAVE_NUM		0x28
#define CH_SEND_WAVENUM		0x34	/* waves the channel has sent */
#define CH_BUF_BASE_ADDR2	0x3c
#define CON_SRCSEL_MEMORY	BIT(5)
#define CON_STOP_BITS_SHIFT	9
#define CON_MEMORY		(CON_SRCSEL_MEMORY | 31 << CON_STOP_BITS_SHIFT)
/* period mode, all 64 bits of SEND_DATA0/1 */
#define CON_FIFO		(63 << CON_STOP_BITS_SHIFT)

#define PERI_CG_STA		0x10	/* 1 = gated */
#define PERI_PWM_H		BIT(4)
#define PERI_PWM_B		BIT(5)
#define PERI_PWM_FB(no)		BIT(6 + (no))
#define PERI_PWM_SRC		0x20	/* two bits a field: 0 32 kHz, 1 26 MHz */
#define SRC_26M			1
#define TOP_CLK_CFG_12		0xd0
#define TOP_PWM_SEL_PDN		BIT(15)

#define IR_MAX_PULSES		1024
#define IR_MAX_TOTAL_US		2000000u
#define KBD_BIT_TICKS		26	/* 1 us a bit at 26 MHz */

/* The enable word and the source clock fields are shared by both channels. */
static DEFINE_MUTEX(t2_pwm_regs);

struct t2_pwm_ch {
	void __iomem *pwm;
	void __iomem *peri;
	u32 no;
	u32 src_shift[2];	/* the shared source field and the channel's */
};

static void __iomem *t2_map_compatible(const char *compatible)
{
	struct device_node *np = of_find_compatible_node(NULL, NULL, compatible);
	void __iomem *base;

	if (!np)
		return NULL;
	base = of_iomap(np, 0);
	of_node_put(np);
	return base;
}

static int t2_pwm_ch_init(struct device *dev, u32 no, struct t2_pwm_ch *c)
{
	struct device_node *np;
	void __iomem *top;
	char name[40];
	u32 version = 0;
	int ret;

	if (no > 3)
		return dev_err_probe(dev, -EINVAL, "PWM channel %u\n", no);
	c->no = no;
	np = of_find_compatible_node(NULL, NULL, "mediatek,pwm");
	if (!np)
		return dev_err_probe(dev, -ENODEV, "no PWM block\n");
	of_property_read_u32(np, "mediatek,pwm-version", &version);
	snprintf(name, sizeof(name), "mediatek,pwm%u-bclk-sw-ctrl-offset", no + 1);
	ret = of_property_read_u32(np, "mediatek,pwm-bclk-sw-ctrl-offset", &c->src_shift[0]) ?:
	      of_property_read_u32(np, name, &c->src_shift[1]);
	c->pwm = of_iomap(np, 0);
	of_node_put(np);
	if (ret || version != PWM_VERSION_V3 || !c->pwm ||
	    c->src_shift[0] > 30 || c->src_shift[1] > 30) {
		ret = dev_err_probe(dev, -ENODEV, "PWM block is not the reviewed v3 one\n");
		goto err;
	}
	c->peri = t2_map_compatible("mediatek,mt6878-pericfg_ao");
	top = t2_map_compatible("mediatek,mt6878-topckgen");
	ret = -ENODEV;
	if (c->peri && top) {
		u32 gates = readl(c->peri + PERI_CG_STA);

		ret = (readl(top + TOP_CLK_CFG_12) & TOP_PWM_SEL_PDN) ||
		      (gates & (PERI_PWM_H | PERI_PWM_B | PERI_PWM_FB(no))) ? -EBUSY : 0;
	}
	if (top)
		iounmap(top);
	if (ret) {
		dev_err(dev, "a PWM clock is gated or its controller is missing: not touching the block\n");
		goto err;
	}
	mutex_lock(&t2_pwm_regs);
	writel(readl(c->pwm + PWM_ENABLE) & ~BIT(no), c->pwm + PWM_ENABLE);
	mutex_unlock(&t2_pwm_regs);
	return 0;
err:
	if (c->peri)
		iounmap(c->peri);
	if (c->pwm)
		iounmap(c->pwm);
	return ret;
}

static void t2_pwm_ch_exit(struct t2_pwm_ch *c)
{
	mutex_lock(&t2_pwm_regs);
	writel(readl(c->pwm + PWM_ENABLE) & ~BIT(c->no), c->pwm + PWM_ENABLE);
	mutex_unlock(&t2_pwm_regs);
	iounmap(c->peri);
	iounmap(c->pwm);
	c->peri = NULL;
	c->pwm = NULL;
}

/*
 * Callers hold t2_pwm_regs. The source fields stay at 26 MHz because the other
 * channel may be using the shared clock source.
 */
static void t2_pwm_set_26m(struct t2_pwm_ch *c)
{
	u32 mask = 3u << c->src_shift[0] | 3u << c->src_shift[1];
	u32 v = readl(c->peri + PERI_PWM_SRC);

	writel((v & ~mask) | SRC_26M << c->src_shift[0] | SRC_26M << c->src_shift[1],
	       c->peri + PERI_PWM_SRC);
}

static void t2_pwm_enable(struct t2_pwm_ch *c, bool on)
{
	u32 v = readl(c->pwm + PWM_ENABLE);

	writel(on ? v | BIT(c->no) : v & ~BIT(c->no), c->pwm + PWM_ENABLE);
}

/* ---- IR transmitter ---- */

struct t2_irtx {
	struct device *dev;
	struct t2_pwm_ch c;
	bool invert;
	bool removed;
	u32 carrier;
	u32 cycle;		/* bits a carrier period */
	u32 duty;		/* of them, those that are on */
	struct mutex lock;	/* serializes LIRC ops against device removal */
	struct miscdevice misc;
};

/*
 * Vendor conversion, bit for bit: each pulse or space becomes whole carrier
 * periods of `cycle` bits.
 */
static size_t t2_irtx_bits(const struct t2_irtx *ir, const u32 *pulses,
			   unsigned int count, u64 *total_us)
{
	size_t bits = 0;
	unsigned int i;

	*total_us = 0;
	for (i = 0; i < count; i++) {
		u64 carrier_periods = DIV_ROUND_CLOSEST_ULL((u64)pulses[i] * ir->carrier,
							    USEC_PER_SEC);

		bits += carrier_periods * ir->cycle;
		*total_us += pulses[i];
	}
	return bits;
}

static void t2_irtx_fill(const struct t2_irtx *ir, const u32 *pulses, unsigned int count, u32 *wave)
{
	unsigned int i, word = 0, bit = 0;

	for (i = 0; i < count; i++) {
		u64 periods = DIV_ROUND_CLOSEST_ULL((u64)pulses[i] * ir->carrier,
						    USEC_PER_SEC) * ir->cycle;
		u64 j;

		for (j = 0; j < periods; j++) {
			bool on = (i % 2) == 0 && (j % ir->cycle) + 1 <= ir->duty;

			if (on != ir->invert)
				wave[word] |= BIT(bit);
			if (++bit == 32) {
				bit = 0;
				word++;
			}
		}
	}
}

static ssize_t t2_irtx_write(struct file *file, const char __user *buf, size_t n, loff_t *ppos)
{
	struct t2_irtx *ir = container_of(file->private_data, struct t2_irtx, misc);
	void __iomem *ch;
	unsigned int count = n / sizeof(u32);
	dma_addr_t phys;
	size_t bits, words;
	u64 total_us;
	u32 *pulses, *wave, h_l, sent;
	ssize_t ret;

	if (n % sizeof(u32) || !count || count > IR_MAX_PULSES)
		return -EINVAL;
	pulses = memdup_user(buf, n);
	if (IS_ERR(pulses))
		return PTR_ERR(pulses);
	/* LIRC writes pulse, space, ..., pulse; Android's consumer IR may add a trailing 1. */
	if (count > 1 && pulses[count - 1] == 1)
		count--;
	if (!(count % 2))
		count--;

	mutex_lock(&ir->lock);
	if (ir->removed) {
		ret = -ENODEV;
		goto out;
	}
	ret = -EINVAL;
	if (!ir->carrier || !ir->cycle)	/* as the vendor driver: a duty cycle first */
		goto out;
	h_l = DIV_ROUND_CLOSEST(PWM_CLOCK_HZ, ir->carrier * ir->cycle);
	bits = t2_irtx_bits(ir, pulses, count, &total_us);
	words = DIV_ROUND_UP(bits, 32);
	if (!bits || total_us > IR_MAX_TOTAL_US || words > 0xffff || h_l < 2)
		goto out;
	ret = -ENOMEM;
	wave = dma_alloc_coherent(ir->dev, words * sizeof(u32), &phys, GFP_KERNEL);
	if (!wave)
		goto out;
	t2_irtx_fill(ir, pulses, count, wave);

	ch = ir->c.pwm + PWM_CH(ir->c.no);
	mutex_lock(&t2_pwm_regs);
	t2_pwm_set_26m(&ir->c);
	writel(CON_MEMORY, ch + CH_CON);
	writel(h_l - 1, ch + CH_HDURATION);
	writel(h_l - 1, ch + CH_LDURATION);
	writel(0, ch + CH_GDURATION);
	writel(lower_32_bits(phys), ch + CH_BUF0_BASE);
	writel((readl(ch + CH_BUF_BASE_ADDR2) & ~0xfu) | (upper_32_bits(phys) & 0xf),
	       ch + CH_BUF_BASE_ADDR2);
	writel(words, ch + CH_BUF0_SIZE);
	writel(1, ch + CH_WAVE_NUM);
	/* Ensure channel configuration and DMA buffer registers settle before enabling PWM. */
	mb();
	t2_pwm_enable(&ir->c, true);
	mutex_unlock(&t2_pwm_regs);
	/* The whole stream, padding included, as the vendor waits for it. */
	fsleep(DIV_ROUND_UP_ULL((u64)words * 32 * USEC_PER_SEC,
				(u64)ir->carrier * ir->cycle) + 100);
	mutex_lock(&t2_pwm_regs);
	sent = readl(ch + CH_SEND_WAVENUM);
	t2_pwm_enable(&ir->c, false);
	mutex_unlock(&t2_pwm_regs);
	dev_info_ratelimited(ir->dev, "%u pulses, %zu words at %u Hz: %u of 1 wave sent\n",
			     count, words, ir->carrier, sent);

	dma_free_coherent(ir->dev, words * sizeof(u32), wave, phys);
	ret = n;
out:
	mutex_unlock(&ir->lock);
	kfree(pulses);
	return ret;
}

static long t2_irtx_ioctl(struct file *file, unsigned int cmd, unsigned long arg)
{
	struct t2_irtx *ir = container_of(file->private_data, struct t2_irtx, misc);
	u32 __user *argp = (u32 __user *)arg;
	u32 val = 0;
	long ret = 0;

	switch (cmd) {
	case LIRC_GET_FEATURES:
		return put_user(LIRC_CAN_SEND_PULSE | LIRC_CAN_SET_SEND_CARRIER |
				LIRC_CAN_SET_SEND_DUTY_CYCLE, argp);
	case LIRC_GET_SEND_MODE:
		return put_user(LIRC_MODE_PULSE, argp);
	case LIRC_SET_SEND_MODE:
	case LIRC_SET_SEND_CARRIER:
	case LIRC_SET_SEND_DUTY_CYCLE:
		if (get_user(val, argp))
			return -EFAULT;
		break;
	default:
		return -ENOTTY;
	}

	mutex_lock(&ir->lock);
	if (ir->removed) {
		mutex_unlock(&ir->lock);
		return -ENODEV;
	}
	switch (cmd) {
	case LIRC_SET_SEND_MODE:
		ret = val == LIRC_MODE_PULSE ? 0 : -EINVAL;
		break;
	case LIRC_SET_SEND_CARRIER:
		if (val < 10000 || val > 500000)
			ret = -EINVAL;
		else
			ir->carrier = val;
		break;
	case LIRC_SET_SEND_DUTY_CYCLE:
		if (!val || val >= 100) {
			ret = -EINVAL;
		} else if (val < 40) {	/* the vendor's only setting: a third */
			ir->cycle = 3;
			ir->duty = 1;
		} else {
			ir->cycle = 2;
			ir->duty = 1;
		}
		break;
	}
	mutex_unlock(&ir->lock);
	return ret;
}

static const struct file_operations t2_irtx_fops = {
	.owner = THIS_MODULE,
	.write = t2_irtx_write,
	.unlocked_ioctl = t2_irtx_ioctl,
	.compat_ioctl = compat_ptr_ioctl,
};

static int t2_irtx_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct t2_irtx *ir;
	u32 no, mask_bits = 32;
	int ret;

	ir = devm_kzalloc(dev, sizeof(*ir), GFP_KERNEL);
	if (!ir)
		return -ENOMEM;
	ir->dev = dev;
	mutex_init(&ir->lock);
	if (of_property_read_u32(dev->of_node, "pwm-ch", &no))
		return dev_err_probe(dev, -EINVAL, "no pwm-ch\n");
	ir->invert = of_property_read_bool(dev->of_node, "pwm-data-invert");
	of_property_read_u32(dev->of_node, "dma-mask-bit", &mask_bits);
	ret = dma_set_mask_and_coherent(dev, DMA_BIT_MASK(min(mask_bits, 35u)));
	if (ret)
		return dev_err_probe(dev, ret, "DMA mask\n");
	ret = t2_pwm_ch_init(dev, no, &ir->c);
	if (ret)
		return ret;

	ir->misc.minor = MISC_DYNAMIC_MINOR;
	ir->misc.name = "lirc0";
	ir->misc.fops = &t2_irtx_fops;
	ir->misc.mode = 0666;
	ir->misc.parent = dev;
	ret = misc_register(&ir->misc);
	if (ret) {
		t2_pwm_ch_exit(&ir->c);
		return ret;
	}
	platform_set_drvdata(pdev, ir);
	dev_info(dev, "IR transmitter on PWM channel %u%s\n", no,
		 ir->invert ? ", data inverted" : "");
	return 0;
}

static void t2_irtx_remove(struct platform_device *pdev)
{
	struct t2_irtx *ir = platform_get_drvdata(pdev);

	misc_deregister(&ir->misc);
	mutex_lock(&ir->lock);
	ir->removed = true;
	t2_pwm_ch_exit(&ir->c);
	mutex_unlock(&ir->lock);
}

static const struct of_device_id t2_irtx_of_match[] = {
	{ .compatible = "mediatek,irtx-pwm" },
	{ }
};

static struct platform_driver t2_irtx_driver = {
	.probe = t2_irtx_probe,
	.remove = t2_irtx_remove,
	.driver = {
		.name = "titan2-irtx",
		.of_match_table = t2_irtx_of_match,
	},
};

/* ---- keyboard backlight ---- */

struct t2_kbd {
	struct t2_pwm_ch c;
	u32 min_bits;
	struct led_classdev led;
};

static int t2_kbd_set(struct led_classdev *led, enum led_brightness value)
{
	struct t2_kbd *kbd = container_of(led, struct t2_kbd, led);
	void __iomem *ch = kbd->c.pwm + PWM_CH(kbd->c.no);
	u64 pattern;
	u32 bits;

	mutex_lock(&t2_pwm_regs);
	t2_pwm_enable(&kbd->c, false);
	if (value) {
		bits = clamp_t(u32, DIV_ROUND_CLOSEST(value * 64u, LED_FULL), kbd->min_bits, 64u);
		pattern = bits == 64 ? ~0ULL : GENMASK_ULL(bits - 1, 0);
		t2_pwm_set_26m(&kbd->c);
		writel(CON_FIFO, ch + CH_CON);
		writel(KBD_BIT_TICKS - 1, ch + CH_HDURATION);
		writel(KBD_BIT_TICKS - 1, ch + CH_LDURATION);
		writel(0, ch + CH_GDURATION);
		writel(lower_32_bits(pattern), ch + CH_SEND_DATA0);
		writel(upper_32_bits(pattern), ch + CH_SEND_DATA1);
		writel(0, ch + CH_WAVE_NUM);	/* repeat until disabled */
		mb();
		t2_pwm_enable(&kbd->c, true);
	}
	mutex_unlock(&t2_pwm_regs);
	return 0;
}

static int t2_kbd_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct t2_kbd *kbd;
	u32 no, min_brightness = 8;
	int ret;

	kbd = devm_kzalloc(dev, sizeof(*kbd), GFP_KERNEL);
	if (!kbd)
		return -ENOMEM;
	if (of_property_read_u32(dev->of_node, "pwm_ch", &no))
		return dev_err_probe(dev, -EINVAL, "no pwm_ch\n");
	of_property_read_u32(dev->of_node, "min_brightness", &min_brightness);
	kbd->min_bits = clamp_t(u32, DIV_ROUND_UP(min_brightness * 64u, LED_FULL), 1u, 64u);
	ret = t2_pwm_ch_init(dev, no, &kbd->c);
	if (ret)
		return ret;

	kbd->led.name = "titan2::kbd_backlight";
	kbd->led.max_brightness = LED_FULL;
	kbd->led.brightness_set_blocking = t2_kbd_set;
	ret = led_classdev_register(dev, &kbd->led);
	if (ret) {
		t2_pwm_ch_exit(&kbd->c);
		return ret;
	}
	platform_set_drvdata(pdev, kbd);
	dev_info(dev, "keyboard backlight on PWM channel %u\n", no);
	return 0;
}

static void t2_kbd_remove(struct platform_device *pdev)
{
	struct t2_kbd *kbd = platform_get_drvdata(pdev);

	led_classdev_unregister(&kbd->led);
	t2_pwm_ch_exit(&kbd->c);
}

static const struct of_device_id t2_kbd_of_match[] = {
	{ .compatible = "agold,keypad-led" },
	{ }
};

static struct platform_driver t2_kbd_driver = {
	.probe = t2_kbd_probe,
	.remove = t2_kbd_remove,
	.driver = {
		.name = "titan2-kbd-led",
		.of_match_table = t2_kbd_of_match,
	},
};

static struct platform_driver *const t2_pwm_drivers[] = { &t2_irtx_driver, &t2_kbd_driver };

static int __init t2_pwm_init(void)
{
	return platform_register_drivers(t2_pwm_drivers, ARRAY_SIZE(t2_pwm_drivers));
}
module_init(t2_pwm_init);

static void __exit t2_pwm_exit(void)
{
	platform_unregister_drivers(t2_pwm_drivers, ARRAY_SIZE(t2_pwm_drivers));
}
module_exit(t2_pwm_exit);

MODULE_DEVICE_TABLE(of, t2_irtx_of_match);
MODULE_DESCRIPTION("Titan 2 PWM users: IR transmitter with a LIRC send device, keyboard backlight");
MODULE_LICENSE("GPL");
