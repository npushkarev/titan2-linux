// SPDX-License-Identifier: GPL-2.0+
/*
 * Copyright (C) Shanghai FourSemi Semiconductor Co.,Ltd 2016-2023. All rights reserved.
 *
 * Titan 2: the speaker amp, FourSemi's FS199x at 0x34 on I2C6. This is fs19v2-ops.h and the ASoC part of FourSemi's
 * public frsm_i2cd driver, cut down to this one chip. Its sequences keep upstream's names, and the stock
 * snd-soc-fs19xx.ko has the same ones: dev_init, set_scene, start_up, set_mute, update_tc_params.
 *
 * What stays is the part's own protection: the speaker model and limiter in its coefficient memory, the thermal control
 * from the speaker's resistance Re, and a look at its status every second, which stops the amp on a hard fault. Stock's
 * driver only logs those. Stock's battery limit does nothing on this phone: the device tree has no tables for it (0x814
 * in the stock module), so what is left at low battery is the chip's own brownout protection, set up by its tables.
 *
 * What goes is everything that can burn OTP, which is permanent: fs19v2_save_otp_spkre(), the CALIB scene, calibration
 * and the calre file. There is no OTP command in this file, and fs19_may_write() refuses those registers even if asked.
 * Also gone: the frsm-amp misc and class devices, whose whole job is calibration, and regmap, whose I2C part R89 lacks
 * and whose bulk writes would not fit the FIFO.
 *
 * The bus is shared with the keyboard's AW9523B. Each message is at most 16 bytes, because a longer one takes a DMA
 * path nobody has qualified, and the adapter's lock is released between messages, so a key press waits for one message
 * at most. A transfer that keeps failing stops all I/O here until the module is reloaded, so that a dead amp does not
 * hold the bus for the adapter's timeout again and again.
 *
 * GPIO29 is the amp's SDZ, and the display's node also names it as an LCD bias, though no panel property uses it. So it
 * is read and logged first, driven only if it is low (a line that is low cannot be what keeps the screen alive), and
 * never pulsed low as stock does when something else already holds it high.
 *
 * amp_enable=0 leaves the chip alone once its id has been read, which lets I2S be tested by itself.
 */
#include <linux/delay.h>
#include <linux/firmware.h>
#include <linux/gpio/consumer.h>
#include <linux/module.h>
#include <linux/unaligned.h>
#include <linux/workqueue.h>
#include <sound/pcm_params.h>
#include <sound/soc.h>
#include "t2_fs19_board.h"
#include "mtk-sp-spk-amp.h"
#include "t2_fs19_fw.h"
#include "t2_fw_shim.h"

static bool amp_enable;
module_param(amp_enable, bool, 0644);
MODULE_PARM_DESC(amp_enable, "0: answer ALSA and leave the chip alone. 1: run the chip");
static unsigned int start_volume = 640;
module_param(start_volume, uint, 0444);
MODULE_PARM_DESC(start_volume, "SPK1 FSAMP Volume after loading, 0..1023. Stock uses 1023");
static unsigned int max_volume = 896;
module_param(max_volume, uint, 0644);
MODULE_PARM_DESC(max_volume, "What reaches the chip at most, whatever the mixer says");
static unsigned int status, anastat, digstat, refused;
module_param(status, uint, 0444);
MODULE_PARM_DESC(status, "Register 0x00 at the last look. 0x0042 is good");
module_param(anastat, uint, 0444);
MODULE_PARM_DESC(anastat, "Register 0x05 at the last look. Low four bits set is good");
module_param(digstat, uint, 0444);
MODULE_PARM_DESC(digstat, "Register 0x06 at the last look. Bit 1 is the DAC running");
module_param(refused, uint, 0444);
MODULE_PARM_DESC(refused, "Writes refused by the register list. Must stay 0");

#define FS19_NAME "t2-fs19"

#define FS19V2_00H_STATUS 0x00
#define FS19V2_05H_ANASTAT 0x05
#define FS19V2_06H_DIGSTAT 0x06
#define FS19V2_0BH_ACCKEY 0x0b
#define FS19V2_0EH_CHIPINI 0x0e
#define FS19V2_10H_PWRCTRL 0x10
#define FS19V2_11H_SYSCTRL 0x11
#define FS19V2_14H_SPKCOEF 0x14
#define FS19V2_16H_AUDIOCTRL 0x16
#define FS19V2_17H_I2SCTRL 0x17
#define FS19V2_4CH_TSCTRL 0x4c
#define FS19V2_62H_DACEQWL 0x62
#define FS19V2_66H_DACEQA 0x66
#define FS19V2_82H_SDGEQWL 0x82
#define FS19V2_86H_SDGEQA 0x86
#define FS19V2_95H_TCCTRL2 0x95
#define FS19V2_96H_TCTCOEF1 0x96
#define FS19V2_97H_TCTCOEF2 0x97
#define FS19V2_A1H_PLLCTRL1 0xa1
#define FS19V2_A2H_PLLCTRL2 0xa2
#define FS19V2_A3H_PLLCTRL3 0xa3
#define FS19V2_ABH_INTSTAT 0xab
#define FS19V2_C3H_CLDCFG 0xc3
#define FS19V2_F0H_OTPPG2W0 0xf0
#define FS19V2_F1H_OTPPG2W1 0xf1

#define FS19V2_00H_VDDPS BIT(14)
#define FS19V2_00H_BOLDS BIT(10)
#define FS19V2_00H_BOPS BIT(9)
#define FS19V2_00H_OTWDS BIT(8)
#define FS19V2_00H_CLKS BIT(6)
#define FS19V2_00H_OCDS BIT(5)
#define FS19V2_00H_UVDS BIT(4)
#define FS19V2_00H_OVDS BIT(3)
#define FS19V2_00H_OTPDS BIT(2)
#define FS19V2_00H_PLLS BIT(1)
#define FS19V2_00H_BOVDS BIT(0)
#define FS19V2_00H_HARD_FAULTS (FS19V2_00H_VDDPS | FS19V2_00H_OCDS | FS19V2_00H_UVDS | FS19V2_00H_OVDS | \
				FS19V2_00H_OTPDS | FS19V2_00H_BOVDS)
#define FS19V2_05H_OCDS BIT(13)
#define FS19V2_06H_DACRUN BIT(1)
#define FS19V2_06H_RUNOFF GENMASK(2, 0)
#define FS19V2_0BH_ACCKEY_ON 0xca91
#define FS19V2_0BH_ACCKEY_OFF 0x0000
#define FS19V2_0EH_INIST GENMASK(1, 0)
#define FS19V2_10H_POWER_UP 0x0000
#define FS19V2_10H_POWER_DOWN 0x0001
#define FS19V2_10H_I2C_RESET 0x0002
#define FS19V2_11H_SYSTEM_UP 0x00ef
#define FS19V2_11H_SYSTEM_DOWN 0x0022
#define FS19V2_11H_SYSTEM_PLL_ON 0x0022
#define FS19V2_14H_SPKCOEF_INITED 0x5a5a
#define FS19V2_16H_VOL_SHIFT 6
#define FS19V2_17H_I2SSR_SHIFT 12
#define FS19V2_17H_I2SSR GENMASK(15, 12)
#define FS19V2_17H_I2SF GENMASK(2, 0)
#define FS19V2_17H_I2SF_I2S 3
#define FS19V2_4CH_OFFSTAT BIT(14)
#define FS19V2_66H_CAM_DEFAULT 0x0000
#define FS19V2_66H_CAM_BURST 0x8000
#define FS19V2_66H_SDG1_BURST 0x803c
#define FS19V2_66H_DAC2_BURST 0x8091
#define FS19V2_86H_CAM_DEFAULT 0x0000
#define FS19V2_86H_CAM_BURST 0x8000
#define FS19V2_C3H_SUBREV_SHIFT 5
#define FS19V2_C3H_SUBREV_ID 4

#define FS19_DEVID_FS19MS 0x37
#define FS19_DEVID_FS18DH 0x05

#define FS19_VOLUME_MAX 0x3ffU
#define FS19_I2C_TRIES 5
#define FS19_WAIT_TRIES 20
#define FS19_MONITOR_FIRST_MS 100

/* The stock parameter file's limits for this speaker, in audio_frsm_params.xml, in Q12 ohms: 3.1 and 9.6. */
#define FS19_RE_MIN 12697
#define FS19_RE_MAX 39322

/* Only multiples of 8 kHz: the other family needs APLL1, which t2_aud_apll2.c leaves off. */
static const struct {
	unsigned int rate;
	u16 i2ssr;
} fs19v2_rates[] = {
	{ 16000, 0x3 }, { 32000, 0x7 }, { 48000, 0x9 }, { 96000, 0xb },
};

static const struct fs19_pll {
	unsigned int bclk;
	u16 pll1, pll2, pll3;
} fs19v2_plls[] = {
	{  1024000, 0x0264, 0x0b40, 0x000c },
	{  1536000, 0x0260, 0x0540, 0x0006 },
	{  2048000, 0x0264, 0x05a0, 0x000c },
	{  3072000, 0x0264, 0x03c0, 0x000c },
	{  6144000, 0x0264, 0x01e0, 0x000c },
	{ 12288000, 0x0260, 0x0540, 0x0030 },
};

struct fs19 {
	struct device *dev;
	struct i2c_client *client;
	struct gpio_desc *sdz;
	bool sdz_ours, sdz_was_output;
	const char *fw_name;
	u32 ref_rdc, spkre;
	const struct firmware *firmware;
	struct fs19_fw fw;
	struct delayed_work monitor;

	struct mutex lock;		/* One sequence on the chip at a time. Everything below is under it. */
	/* What ALSA wants. */
	bool stream_open, params, dac_on, unmuted;
	u16 i2ssr;
	const struct fs19_pll *pll;
	unsigned int volume;
	int scene;
	/* What the chip has. */
	bool inited, up, on;
	int chip_scene;
	const struct fs19_scene *cur;
	/* Why it may have nothing. */
	bool fault, stopped;
};

static int fs19_xfer(struct fs19 *amp, struct i2c_msg *msgs, int num)
{
	int ret = -EIO, try;

	if (amp->stopped)
		return -EIO;
	for (try = 0; try < FS19_I2C_TRIES; try++) {
		ret = i2c_transfer(amp->client->adapter, msgs, num);
		if (ret == num)
			return 0;
		/* The chip may NACK while it settles, as upstream allows for. A timeout is the bus, and took 2 s. */
		if (ret != -ENXIO)
			break;
		usleep_range(2000, 2010);
	}
	amp->stopped = true;
	dev_err(amp->dev, "I2C failed on %02x: %d. No more access from here\n", msgs[0].buf[0], ret);
	return ret < 0 ? ret : -EIO;
}

static int fs19_read(struct fs19 *amp, u8 reg, u16 *val)
{
	u8 buf[2];
	struct i2c_msg msgs[2] = {
		{ .addr = amp->client->addr, .len = 1, .buf = &reg },
		{ .addr = amp->client->addr, .flags = I2C_M_RD, .len = 2, .buf = buf },
	};
	int ret = fs19_xfer(amp, msgs, 2);

	if (!ret)
		*val = get_unaligned_be16(buf);
	return ret;
}

static int fs19_write(struct fs19 *amp, u8 reg, u16 val)
{
	u8 buf[3] = { reg, val >> 8, val & 0xff };
	struct i2c_msg msg = { .addr = amp->client->addr, .len = 3, .buf = buf };

	if (!fs19_may_write(reg)) {
		refused++;
		dev_err(amp->dev, "refused a write to %02x\n", reg);
		return -EPERM;
	}
	return fs19_xfer(amp, &msg, 1);
}

static int fs19_update(struct fs19 *amp, u8 reg, u16 mask, u16 val)
{
	u16 now;
	int ret = fs19_read(amp, reg, &now);

	if (ret || ((now & ~mask) | (val & mask)) == now)
		return ret;
	return fs19_write(amp, reg, (now & ~mask) | (val & mask));
}

/* frsm_reg_read_status(): some of these latch, so a value counts once two reads in a row agree. */
static int fs19_read_stable(struct fs19 *amp, u8 reg, u16 *val)
{
	u16 last = 0;
	int count, ret;

	for (count = 0; count < FS19_I2C_TRIES; count++) {
		ret = fs19_read(amp, reg, val);
		if (ret)
			return ret;
		if (count && last == *val)
			break;
		last = *val;
	}
	return 0;
}

/* frsm_reg_wait_stable() */
static int fs19_wait_bits(struct fs19 *amp, u8 reg, u16 mask, u16 val)
{
	u16 now = 0;
	int i, ret;

	usleep_range(5000, 5010);
	for (i = 0; i < FS19_WAIT_TRIES; i++) {
		ret = fs19_read_stable(amp, reg, &now);
		if (ret)
			return ret;
		if ((now & mask) == val)
			return 0;
		usleep_range(2000, 2010);
	}
	dev_err(amp->dev, "register %02x stays %04x, waiting for %04x under %04x\n", reg, now, val, mask);
	return -ETIMEDOUT;
}

static int fs19_write_ram(struct fs19 *amp, u8 reg, const u8 *data, u32 size)
{
	u8 buf[FS19_MSG_BYTES];
	struct i2c_msg msg = { .addr = amp->client->addr, .buf = buf };
	u32 done = 0, take;
	int ret;

	BUILD_BUG_ON(FS19_MSG_BYTES > 16);
	if (!fs19_may_write(reg))
		return -EPERM;
	while (done < size) {
		take = fs19_ram_chunk(buf, reg, data + done, size - done);
		if (!take)
			return -EINVAL;
		msg.len = 1 + take;
		ret = fs19_xfer(amp, &msg, 1);
		if (ret)
			return ret;
		done += take;
	}
	return 0;
}

static int fs19_apply_table(struct fs19 *amp, const struct fs19_blob *table)
{
	struct fs19_op op;
	u32 pos = 0;
	int ret;

	while ((ret = fs19_table_next(table, &pos, &op)) > 0) {
		if (op.kind == FS19_OP_WRITE)
			ret = fs19_write(amp, op.reg, op.val);
		else if (op.kind == FS19_OP_UPDATE)
			ret = fs19_update(amp, op.reg, op.mask, op.val);
		else
			msleep(op.val);
		if (ret < 0)
			return ret;
	}
	return ret;
}

static int fs19v2_access_cram(struct fs19 *amp, bool enable)
{
	int ret;

	if (enable)
		ret = fs19_write(amp, FS19V2_11H_SYSCTRL, FS19V2_11H_SYSTEM_PLL_ON) ?:
		      fs19_write(amp, FS19V2_10H_PWRCTRL, FS19V2_10H_POWER_UP) ?:
		      fs19_write(amp, FS19V2_0BH_ACCKEY, FS19V2_0BH_ACCKEY_ON);
	else
		ret = fs19_write(amp, FS19V2_0BH_ACCKEY, FS19V2_0BH_ACCKEY_OFF) ?:
		      fs19_write(amp, FS19V2_10H_PWRCTRL, FS19V2_10H_POWER_DOWN) ?:
		      fs19_write(amp, FS19V2_11H_SYSCTRL, FS19V2_11H_SYSTEM_DOWN);
	return ret ?: fs19_wait_bits(amp, FS19V2_06H_DIGSTAT, FS19V2_06H_RUNOFF, 0);
}

static int fs19v2_write_model(struct fs19 *amp, const struct fs19_blob *model)
{
	int ret;

	if (!model->data)
		return 0;
	ret = fs19_write(amp, FS19V2_66H_DACEQA, FS19V2_66H_SDG1_BURST) ?:
	      fs19_write(amp, FS19V2_86H_SDGEQA, FS19V2_86H_CAM_BURST) ?:
	      fs19_write_ram(amp, FS19V2_62H_DACEQWL, model->data, FS19_SDG1_RAM_SIZE) ?:
	      fs19_write_ram(amp, FS19V2_82H_SDGEQWL, model->data + FS19_SDG1_RAM_SIZE, FS19_SDG2_RAM_SIZE) ?:
	      fs19_write(amp, FS19V2_66H_DACEQA, FS19V2_66H_CAM_DEFAULT) ?:
	      fs19_write(amp, FS19V2_86H_SDGEQA, FS19V2_86H_CAM_DEFAULT);
	return ret;
}

static int fs19v2_write_effect(struct fs19 *amp, const struct fs19_blob *effect)
{
	int ret;

	if (!effect->data)
		return 0;
	ret = fs19_write(amp, FS19V2_66H_DACEQA, FS19V2_66H_CAM_BURST) ?:
	      fs19_write_ram(amp, FS19V2_62H_DACEQWL, effect->data, FS19_DAC1_RAM_SIZE) ?:
	      fs19_write(amp, FS19V2_66H_DACEQA, FS19V2_66H_DAC2_BURST) ?:
	      fs19_write_ram(amp, FS19V2_62H_DACEQWL, effect->data + FS19_DAC1_RAM_SIZE, FS19_DAC2_RAM_SIZE) ?:
	      fs19_write(amp, FS19V2_66H_DACEQA, FS19V2_66H_CAM_DEFAULT);
	return ret;
}

static int fs19v2_set_mute(struct fs19 *amp, bool mute)
{
	u16 val;
	int ret;

	if (mute)
		ret = fs19_write(amp, FS19V2_10H_PWRCTRL, FS19V2_10H_POWER_DOWN) ?:
		      fs19_wait_bits(amp, FS19V2_4CH_TSCTRL, FS19V2_4CH_OFFSTAT, FS19V2_4CH_OFFSTAT) ?:
		      fs19_wait_bits(amp, FS19V2_06H_DIGSTAT, FS19V2_06H_DACRUN, 0);
	else
		ret = fs19_write(amp, FS19V2_10H_PWRCTRL, FS19V2_10H_POWER_UP);
	return ret ?: fs19_read_stable(amp, FS19V2_ABH_INTSTAT, &val);
}

static int fs19v2_dev_init(struct fs19 *amp)
{
	const struct fs19_scene *scene = &amp->fw.init;
	u16 val;
	int ret;

	ret = fs19_write(amp, FS19V2_10H_PWRCTRL, FS19V2_10H_I2C_RESET);
	if (ret)
		return ret;
	usleep_range(5000, 5010);
	ret = fs19_wait_bits(amp, FS19V2_0EH_CHIPINI, FS19V2_0EH_INIST, FS19V2_0EH_INIST) ?:
	      fs19_apply_table(amp, &scene->reg) ?:
	      fs19v2_access_cram(amp, true) ?:
	      fs19v2_write_model(amp, &scene->model) ?:
	      fs19v2_write_effect(amp, &scene->effect) ?:
	      fs19_read_stable(amp, FS19V2_ABH_INTSTAT, &val) ?:
	      fs19v2_access_cram(amp, false) ?:
	      fs19v2_set_mute(amp, true) ?:
	      fs19_write(amp, FS19V2_11H_SYSCTRL, FS19V2_11H_SYSTEM_DOWN) ?:
	      fs19_write(amp, FS19V2_14H_SPKCOEF, FS19V2_14H_SPKCOEF_INITED);
	if (!ret)
		amp->cur = scene;
	return ret;
}

static int fs19v2_set_scene(struct fs19 *amp, const struct fs19_scene *scene)
{
	const struct fs19_scene *cur = amp->cur;
	int ret = 0;

	if (cur->reg.data != scene->reg.data)
		ret = fs19_apply_table(amp, &scene->reg);
	ret = ret ?: fs19v2_access_cram(amp, true);
	if (!ret && scene->model.data != cur->model.data)
		ret = fs19v2_write_model(amp, &scene->model);
	if (!ret && scene->effect.data != cur->effect.data)
		ret = fs19v2_write_effect(amp, &scene->effect);
	ret = ret ?: fs19v2_access_cram(amp, false);
	if (!ret)
		amp->cur = scene;
	return ret;
}

static int fs19v2_set_volume(struct fs19 *amp)
{
	unsigned int volume = min3(amp->volume, READ_ONCE(max_volume), FS19_VOLUME_MAX);

	return fs19_write(amp, FS19V2_16H_AUDIOCTRL, volume << FS19V2_16H_VOL_SHIFT);
}

/*
 * fs19v2_set_spkr_prot() with fs19v2_save_otp_spkre() gone. Re comes from the chip's OTP shadow if the factory left one
 * there, or else from the device tree, and the thermal control gets the numbers worked out from it. No start without
 * this, which is stricter than stock: a speaker with no thermal limit can burn.
 */
static int fs19v2_set_spkr_prot(struct fs19 *amp)
{
	u16 p2w0 = 0, p2w1 = 0, tcctrl2 = 0;
	u32 tcoef = 0;
	int ret, ret2;

	if (!amp->spkre) {
		ret = fs19_write(amp, FS19V2_0BH_ACCKEY, FS19V2_0BH_ACCKEY_ON) ?:
		      fs19_read(amp, FS19V2_F0H_OTPPG2W0, &p2w0) ?:
		      fs19_read(amp, FS19V2_F1H_OTPPG2W1, &p2w1);
		ret2 = fs19_write(amp, FS19V2_0BH_ACCKEY, FS19V2_0BH_ACCKEY_OFF);
		if (ret ?: ret2)
			return ret ?: ret2;
		amp->spkre = (p2w0 & 0xf) && p2w1 != 0xffff ? (u32)p2w1 << 2 : amp->ref_rdc;
		if (amp->spkre < FS19_RE_MIN || amp->spkre > FS19_RE_MAX) {
			dev_warn(amp->dev, "Re %u is out of range, using the device tree's\n", amp->spkre);
			amp->spkre = amp->ref_rdc;
		}
		dev_info(amp->dev, "Re %u mOhm, %s\n", amp->spkre * 1000 / 4096,
			 amp->spkre == (u32)p2w1 << 2 ? "from OTP" : "from the device tree");
	}
	ret = fs19_tc_params(&amp->fw.init.model, amp->spkre, &tcctrl2, &tcoef);
	if (ret) {
		dev_err(amp->dev, "no thermal control numbers for Re %u\n", amp->spkre);
		return ret;
	}
	ret = fs19_write(amp, FS19V2_0BH_ACCKEY, FS19V2_0BH_ACCKEY_ON) ?:
	      fs19_write(amp, FS19V2_95H_TCCTRL2, tcctrl2) ?:
	      fs19_write(amp, FS19V2_96H_TCTCOEF1, tcoef >> 16) ?:
	      fs19_write(amp, FS19V2_97H_TCTCOEF2, tcoef & 0xffff) ?:
	      fs19_write(amp, FS19V2_F1H_OTPPG2W1, min(amp->spkre >> 2, 0xffffU));
	ret2 = fs19_write(amp, FS19V2_0BH_ACCKEY, FS19V2_0BH_ACCKEY_OFF);
	return ret ?: ret2;
}

static int fs19v2_hw_params(struct fs19 *amp)
{
	return fs19_update(amp, FS19V2_17H_I2SCTRL, FS19V2_17H_I2SSR | FS19V2_17H_I2SF,
			   amp->i2ssr << FS19V2_17H_I2SSR_SHIFT | FS19V2_17H_I2SF_I2S) ?:
	       fs19_write(amp, FS19V2_A1H_PLLCTRL1, amp->pll->pll1) ?:
	       fs19_write(amp, FS19V2_A2H_PLLCTRL2, amp->pll->pll2) ?:
	       fs19_write(amp, FS19V2_A3H_PLLCTRL3, amp->pll->pll3);
}

static int fs19v2_start_up(struct fs19 *amp)
{
	return fs19_write(amp, FS19V2_11H_SYSCTRL, FS19V2_11H_SYSTEM_UP) ?:
	       fs19v2_set_volume(amp) ?:
	       fs19v2_set_spkr_prot(amp);
}

/* The parameter file is read on first use, not at load, so that a test that keeps amp_enable off never needs it. */
static int fs19_chip_init(struct fs19 *amp)
{
	int ret;

	if (!amp->firmware) {
		ret = request_firmware(&amp->firmware, amp->fw_name, amp->dev);
		if (ret) {
			amp->firmware = NULL;
			return ret;
		}
		ret = fs19_fw_parse(amp->firmware->data, amp->firmware->size, &amp->fw);
		if (ret) {
			dev_err(amp->dev, "%s is not usable: %d. Nothing of it went to the chip\n", amp->fw_name, ret);
			release_firmware(amp->firmware);
			amp->firmware = NULL;
			return ret;
		}
	}
	ret = fs19v2_dev_init(amp);
	if (!ret) {
		amp->inited = true;
		amp->chip_scene = -1;
	}
	return ret;
}

static void fs19_sdz_down(struct fs19 *amp)
{
	if (!amp->sdz_ours)
		return;
	if (amp->sdz_was_output)
		gpiod_set_value_cansleep(amp->sdz, 0);
	else
		gpiod_direction_input(amp->sdz);
	amp->sdz_ours = false;
}

/*
 * A failure in the middle of a sequence leaves the chip anywhere. Power it down as best the bus allows, and with SDZ if
 * the bus does not, because that works regardless. It stays silent until the next stream.
 */
static void fs19_fail(struct fs19 *amp, int ret)
{
	dev_err(amp->dev, "stopping the amp: %d\n", ret);
	amp->fault = true;
	amp->on = false;
	amp->up = false;
	if (!amp->stopped && !fs19_write(amp, FS19V2_10H_PWRCTRL, FS19V2_10H_POWER_DOWN) &&
	    !fs19_write(amp, FS19V2_11H_SYSCTRL, FS19V2_11H_SYSTEM_DOWN))
		return;
	amp->inited = false;
	if (!amp->sdz_ours)
		dev_err(amp->dev, "SDZ is not ours to lower, so the amp may still be on\n");
	fs19_sdz_down(amp);
}

/*
 * ALSA's calls come in several orders: the mixer switch can arrive before or during a stream, and scenes at any time.
 * So each call only records what is wanted, and this takes the chip there in the one order stock uses: down first, then
 * init, scene, I2S and PLL, start, unmute.
 */
static void fs19_sync(struct fs19 *amp)
{
	bool open = READ_ONCE(amp_enable) && amp->stream_open && !amp->fault && !amp->stopped;
	bool up = open && amp->params && amp->dac_on;
	bool on = up && amp->unmuted;
	bool rescene = open && amp->inited && amp->scene != amp->chip_scene;
	int ret = 0;

	if (amp->on && (!on || rescene)) {
		ret = fs19v2_set_mute(amp, true);
		amp->on = false;
	}
	if (!ret && amp->up && (!up || rescene)) {
		ret = fs19_write(amp, FS19V2_11H_SYSCTRL, FS19V2_11H_SYSTEM_DOWN);
		amp->up = false;
	}
	if (!ret && open && !amp->inited)
		ret = fs19_chip_init(amp);
	if (!ret && open && amp->scene != amp->chip_scene) {
		ret = fs19v2_set_scene(amp, &amp->fw.scene[amp->scene]);
		if (!ret)
			amp->chip_scene = amp->scene;
	}
	if (!ret && up && !amp->up) {
		ret = fs19v2_hw_params(amp) ?: fs19v2_start_up(amp);
		if (!ret)
			amp->up = true;
	}
	if (!ret && on && !amp->on) {
		ret = fs19v2_set_mute(amp, false);
		if (!ret) {
			amp->on = true;
			schedule_delayed_work(&amp->monitor, msecs_to_jiffies(FS19_MONITOR_FIRST_MS));
		}
	}
	if (ret)
		fs19_fail(amp, ret);
}

static void fs19_check_status(struct fs19 *amp)
{
	u16 s = 0, a = 0, d = 0;
	bool changed;

	if (fs19_read_stable(amp, FS19V2_00H_STATUS, &s) || fs19_read_stable(amp, FS19V2_05H_ANASTAT, &a) ||
	    fs19_read_stable(amp, FS19V2_06H_DIGSTAT, &d)) {
		fs19_fail(amp, -EIO);
		return;
	}
	changed = s != status || a != anastat || d != digstat;
	status = s;
	anastat = a;
	digstat = d;
	if (changed)
		dev_info(amp->dev, "status %04x%s%s%s%s%s, analog %04x, digital %04x\n", s,
			 s & FS19V2_00H_BOLDS ? " overload" : "", s & FS19V2_00H_BOPS ? " brownout" : "",
			 s & FS19V2_00H_OTWDS ? " hot" : "", s & FS19V2_00H_CLKS ? "" : " no-clock",
			 s & FS19V2_00H_PLLS ? "" : " no-pll", a, d);
	if ((s & FS19V2_00H_HARD_FAULTS) || (a & FS19V2_05H_OCDS)) {
		dev_err(amp->dev, "a fault in status %04x, analog %04x. Off until the next stream\n", s, a);
		amp->fault = true;
	}
}

static void fs19_monitor_work(struct work_struct *work)
{
	struct fs19 *amp = container_of(work, struct fs19, monitor.work);
	bool again;

	mutex_lock(&amp->lock);
	if (amp->on)
		fs19_check_status(amp);
	fs19_sync(amp);	/* also how a fault, or amp_enable going to 0, stops the amp while a stream runs */
	again = amp->on;
	mutex_unlock(&amp->lock);
	if (again)
		schedule_delayed_work(&amp->monitor, HZ);
}

static int fs19_dai_startup(struct snd_pcm_substream *substream, struct snd_soc_dai *dai)
{
	struct fs19 *amp = snd_soc_dai_get_drvdata(dai);

	if (substream->stream != SNDRV_PCM_STREAM_PLAYBACK)
		return 0;
	mutex_lock(&amp->lock);
	amp->stream_open = true;
	amp->fault = false;
	fs19_sync(amp);
	mutex_unlock(&amp->lock);
	return 0;	/* a silent amp must not take the stream down with it */
}

static void fs19_dai_shutdown(struct snd_pcm_substream *substream, struct snd_soc_dai *dai)
{
	struct fs19 *amp = snd_soc_dai_get_drvdata(dai);

	if (substream->stream != SNDRV_PCM_STREAM_PLAYBACK)
		return;
	mutex_lock(&amp->lock);
	amp->stream_open = false;
	amp->params = false;
	fs19_sync(amp);
	mutex_unlock(&amp->lock);
}

static int fs19_dai_set_fmt(struct snd_soc_dai *dai, unsigned int fmt)
{
	if ((fmt & SND_SOC_DAIFMT_CLOCK_PROVIDER_MASK) != SND_SOC_DAIFMT_CBC_CFC ||
	    (fmt & SND_SOC_DAIFMT_FORMAT_MASK) != SND_SOC_DAIFMT_I2S)
		return -EINVAL;
	return 0;
}

static int fs19_dai_hw_params(struct snd_pcm_substream *substream, struct snd_pcm_hw_params *params,
			      struct snd_soc_dai *dai)
{
	struct fs19 *amp = snd_soc_dai_get_drvdata(dai);
	unsigned int rate = params_rate(params);
	unsigned int bclk = rate * max(params_channels(params), 2U) * params_physical_width(params);
	const struct fs19_pll *pll = NULL;
	int found = -1;
	unsigned int i;

	if (substream->stream != SNDRV_PCM_STREAM_PLAYBACK)
		return 0;
	for (i = 0; i < ARRAY_SIZE(fs19v2_rates); i++)
		if (fs19v2_rates[i].rate == rate)
			found = i;
	for (i = 0; i < ARRAY_SIZE(fs19v2_plls); i++)
		if (fs19v2_plls[i].bclk == bclk)
			pll = &fs19v2_plls[i];
	if (found < 0 || !pll) {
		dev_err(amp->dev, "no setup for %u Hz at BCK %u\n", rate, bclk);
		return -EINVAL;
	}
	mutex_lock(&amp->lock);
	amp->params = false;
	fs19_sync(amp);
	amp->i2ssr = fs19v2_rates[found].i2ssr;
	amp->pll = pll;
	amp->params = true;
	fs19_sync(amp);
	mutex_unlock(&amp->lock);
	return 0;
}

static int fs19_dai_mute(struct snd_soc_dai *dai, int mute, int stream)
{
	struct fs19 *amp = snd_soc_dai_get_drvdata(dai);

	if (stream != SNDRV_PCM_STREAM_PLAYBACK)
		return 0;
	mutex_lock(&amp->lock);
	amp->unmuted = !mute;
	fs19_sync(amp);
	mutex_unlock(&amp->lock);
	return 0;
}

static const struct snd_soc_dai_ops fs19_dai_ops = {
	.startup = fs19_dai_startup,
	.shutdown = fs19_dai_shutdown,
	.set_fmt = fs19_dai_set_fmt,
	.hw_params = fs19_dai_hw_params,
	.mute_stream = fs19_dai_mute,
	.no_capture_mute = 1,
};

#define FS19_RATES (SNDRV_PCM_RATE_16000 | SNDRV_PCM_RATE_32000 | SNDRV_PCM_RATE_48000 | SNDRV_PCM_RATE_96000)
#define FS19_FORMATS (SNDRV_PCM_FMTBIT_S16_LE | SNDRV_PCM_FMTBIT_S24_LE | SNDRV_PCM_FMTBIT_S32_LE)

static struct snd_soc_dai_driver fs19_dai = {
	.name = "frsm-codec-aif-1",
	.playback = {
		.stream_name = "SPK1 Playback",
		.channels_min = 1,
		.channels_max = 2,
		.rates = FS19_RATES,
		.formats = FS19_FORMATS,
	},
	/* I2SIN4 needs a capture side to bind: the echo reference for calls comes back on the amp's data out. */
	.capture = {
		.stream_name = "SPK1 Capture",
		.channels_min = 1,
		.channels_max = 2,
		.rates = FS19_RATES,
		.formats = FS19_FORMATS,
	},
	.ops = &fs19_dai_ops,
};

static struct fs19 *fs19_from_kcontrol(struct snd_kcontrol *kcontrol)
{
	return snd_soc_component_get_drvdata(snd_kcontrol_chip(kcontrol));
}

static int fs19_scene_get(struct snd_kcontrol *kcontrol, struct snd_ctl_elem_value *ucontrol)
{
	struct fs19 *amp = fs19_from_kcontrol(kcontrol);

	mutex_lock(&amp->lock);
	ucontrol->value.enumerated.item[0] = amp->scene;
	mutex_unlock(&amp->lock);
	return 0;
}

static int fs19_scene_put(struct snd_kcontrol *kcontrol, struct snd_ctl_elem_value *ucontrol)
{
	struct fs19 *amp = fs19_from_kcontrol(kcontrol);
	unsigned int scene = ucontrol->value.enumerated.item[0];
	int changed;

	if (scene >= FS19_SCENE_COUNT)
		return -EINVAL;
	mutex_lock(&amp->lock);
	changed = amp->scene != scene;
	amp->scene = scene;
	fs19_sync(amp);
	mutex_unlock(&amp->lock);
	return changed;
}

static int fs19_volume_get(struct snd_kcontrol *kcontrol, struct snd_ctl_elem_value *ucontrol)
{
	struct fs19 *amp = fs19_from_kcontrol(kcontrol);

	mutex_lock(&amp->lock);
	ucontrol->value.integer.value[0] = amp->volume;
	mutex_unlock(&amp->lock);
	return 0;
}

static int fs19_volume_put(struct snd_kcontrol *kcontrol, struct snd_ctl_elem_value *ucontrol)
{
	struct fs19 *amp = fs19_from_kcontrol(kcontrol);
	long volume = ucontrol->value.integer.value[0];
	int changed, ret = 0;

	if (volume < 0 || volume > FS19_VOLUME_MAX)
		return -EINVAL;
	mutex_lock(&amp->lock);
	changed = amp->volume != volume;
	amp->volume = volume;
	if (amp->up)
		ret = fs19v2_set_volume(amp);
	if (ret)
		fs19_fail(amp, ret);
	mutex_unlock(&amp->lock);
	return ret ?: changed;
}

static const char *const fs19_scene_names[FS19_SCENE_COUNT] = { "MUSIC", "VOICE" };
static SOC_ENUM_SINGLE_EXT_DECL(fs19_scene_enum, fs19_scene_names);

/* The names stock gives these with the prefix SPK1, from spkr-id in the device tree, which the probe checks is 1. */
static const struct snd_kcontrol_new fs19_controls[] = {
	SOC_ENUM_EXT("SPK1 FSAMP Scene", fs19_scene_enum, fs19_scene_get, fs19_scene_put),
	SOC_SINGLE_EXT("SPK1 FSAMP Volume", SND_SOC_NOPM, 0, FS19_VOLUME_MAX, 0, fs19_volume_get, fs19_volume_put),
};

static int fs19_dac_event(struct snd_soc_dapm_widget *w, struct snd_kcontrol *kcontrol, int event)
{
	struct fs19 *amp = snd_soc_component_get_drvdata(snd_soc_dapm_to_component(w->dapm));

	mutex_lock(&amp->lock);
	amp->dac_on = event == SND_SOC_DAPM_POST_PMU;
	fs19_sync(amp);
	mutex_unlock(&amp->lock);
	return 0;
}

static const struct snd_kcontrol_new fs19_dac_port[] = {
	SOC_DAPM_SINGLE("Switch", SND_SOC_NOPM, 0, 1, 0),
};

static const struct snd_soc_dapm_widget fs19_widgets[] = {
	SND_SOC_DAPM_AIF_IN("SPK1 AIF IN", "SPK1 Playback", 0, SND_SOC_NOPM, 0, 0),
	SND_SOC_DAPM_AIF_OUT("SPK1 AIF OUT", "SPK1 Capture", 0, SND_SOC_NOPM, 0, 0),
	SND_SOC_DAPM_MIXER_E("SPK1 FSAMP DAC_Port", SND_SOC_NOPM, 0, 0, fs19_dac_port, ARRAY_SIZE(fs19_dac_port),
			     fs19_dac_event, SND_SOC_DAPM_POST_PMU | SND_SOC_DAPM_PRE_PMD),
	SND_SOC_DAPM_OUTPUT("SPK1 OUT"),
	SND_SOC_DAPM_INPUT("SPK1 SDO"),
};

static const struct snd_soc_dapm_route fs19_routes[] = {
	{ "SPK1 FSAMP DAC_Port", "Switch", "SPK1 AIF IN" },
	{ "SPK1 OUT", NULL, "SPK1 FSAMP DAC_Port" },
	{ "SPK1 AIF OUT", NULL, "SPK1 SDO" },
};

static const struct snd_soc_component_driver fs19_component = {
	.name = FS19_NAME,
	.controls = fs19_controls,
	.num_controls = ARRAY_SIZE(fs19_controls),
	.dapm_widgets = fs19_widgets,
	.num_dapm_widgets = ARRAY_SIZE(fs19_widgets),
	.dapm_routes = fs19_routes,
	.num_dapm_routes = ARRAY_SIZE(fs19_routes),
};

/*
 * The node comes only now, as for the keyboard. With it at creation the idle driver in mtk-sp-spk-amp would match this
 * client by its compatible, and ASoC finds the codec for the machine driver's links by this same node. The reference
 * stays with the client: i2c_unregister_device() drops it.
 */
static int fs19_board(struct i2c_client *client)
{
	struct device_node *bus = of_find_node_by_path(T2_AMP_BUS_PATH);
	struct device_node *np = of_find_node_by_path(T2_AMP_NODE_PATH);
	struct device *controller = client->adapter->dev.parent;
	bool here = bus && np && controller && controller->of_node == bus && client->addr == T2_AMP_ADDR;

	of_node_put(bus);
	if (!here) {
		of_node_put(np);
		return -ENODEV;
	}
	device_set_node(&client->dev, of_fwnode_handle(np));
	return 0;
}

static int fs19_sdz_up(struct fs19 *amp)
{
	struct t2_sdz_state state;
	int ret = t2_sdz_read(&state);

	if (ret)
		return ret;
	dev_info(amp->dev, "GPIO29: mode %u, %s, drives %s, line %s\n", state.mode, state.output ? "output" : "input",
		 state.driven_high ? "high" : "low", state.line_high ? "high" : "low");
	if (state.mode) {
		dev_err(amp->dev, "GPIO29 is function %u, not GPIO. Leaving it alone\n", state.mode);
		return -EBUSY;
	}
	/* An output driving high counts as up even if its pad reads low: putting it back later would lower it. */
	if (state.line_high || (state.output && state.driven_high))
		return 0;
	amp->sdz = devm_gpiod_get(amp->dev, "sdz", GPIOD_ASIS);
	if (IS_ERR(amp->sdz))
		return dev_err_probe(amp->dev, PTR_ERR(amp->sdz), "SDZ\n");
	amp->sdz_was_output = state.output;
	ret = gpiod_direction_output(amp->sdz, 1);
	if (ret)
		return ret;
	amp->sdz_ours = true;
	msleep(15);	/* frsm_ext_reset() waits this long */
	return 0;
}

static int fs19_check_id(struct fs19 *amp)
{
	u16 id = 0, val = 0;
	int ret = fs19_read(amp, T2_AMP_REG_DEVID, &id), ret2;

	if (ret)
		return ret;
	dev_info(amp->dev, "register 0x03 is %04x\n", id);
	switch (id >> 8) {
	case FS19_DEVID_FS19MS:
		return 0;
	case FS19_DEVID_FS18DH:
		/* fs19v2_detect_subrev(): this id also covers parts that are not this one. */
		ret = fs19_write(amp, FS19V2_0BH_ACCKEY, FS19V2_0BH_ACCKEY_ON) ?:
		      fs19_read(amp, FS19V2_C3H_CLDCFG, &val);
		ret2 = fs19_write(amp, FS19V2_0BH_ACCKEY, FS19V2_0BH_ACCKEY_OFF);
		if (ret ?: ret2)
			return ret ?: ret2;
		if (((val >> FS19V2_C3H_SUBREV_SHIFT) & 7) == FS19V2_C3H_SUBREV_ID)
			return 0;
		fallthrough;
	default:
		dev_err(amp->dev, "not the part this driver is for\n");
		return -ENODEV;
	}
}

static int fs19_i2c_probe(struct i2c_client *client)
{
	struct device *dev = &client->dev;
	struct fs19 *amp;
	u32 speaker = 0;
	int ret;

	ret = fs19_board(client);
	if (ret)
		return dev_err_probe(dev, ret, "not the Titan 2 speaker position\n");
	amp = devm_kzalloc(dev, sizeof(*amp), GFP_KERNEL);
	if (!amp)
		return -ENOMEM;
	amp->dev = dev;
	amp->client = client;
	amp->volume = min(start_volume, FS19_VOLUME_MAX);
	amp->chip_scene = -1;
	mutex_init(&amp->lock);
	INIT_DELAYED_WORK(&amp->monitor, fs19_monitor_work);
	i2c_set_clientdata(client, amp);
	if (of_property_read_string(dev->of_node, "fwm-name", &amp->fw_name) ||
	    of_property_read_u32(dev->of_node, "ref-rdc", &amp->ref_rdc) ||
	    of_property_read_u32(dev->of_node, "spkr-id", &speaker) || speaker != FS19_SPEAKER_ID) {
		dev_err(dev, "the device tree node is not what this driver is for\n");
		return -ENODEV;
	}
	ret = fs19_sdz_up(amp) ?: fs19_check_id(amp);
	if (!ret)
		ret = devm_snd_soc_register_component(dev, &fs19_component, &fs19_dai, 1);
	if (ret) {
		fs19_sdz_down(amp);
		return ret;
	}
	/* Only with the codec registered: this is what turns the machine driver's two I2S links into speaker links. */
	mtk_spk_set_type(MTK_SPK_FSM_FS19XX);
	return 0;
}

static void fs19_power_off(struct fs19 *amp)
{
	mutex_lock(&amp->lock);
	amp->stream_open = false;
	fs19_sync(amp);
	amp->stopped = true;	/* the component lives on until devres runs: ALSA must not wake the chip */
	mutex_unlock(&amp->lock);
	cancel_delayed_work_sync(&amp->monitor);
	fs19_sdz_down(amp);
}

static void fs19_i2c_remove(struct i2c_client *client)
{
	struct fs19 *amp = i2c_get_clientdata(client);

	mtk_spk_set_type(MTK_SPK_NOT_SMARTPA);
	fs19_power_off(amp);
	release_firmware(amp->firmware);
}

static void fs19_i2c_shutdown(struct i2c_client *client)
{
	fs19_power_off(i2c_get_clientdata(client));
}

static const struct i2c_device_id fs19_i2c_id[] = {
	{ FS19_NAME },
	{ }
};
MODULE_DEVICE_TABLE(i2c, fs19_i2c_id);

static struct i2c_driver fs19_driver = {
	.driver = {
		.name = FS19_NAME,
	},
	.probe = fs19_i2c_probe,
	.remove = fs19_i2c_remove,
	.shutdown = fs19_i2c_shutdown,
	.id_table = fs19_i2c_id,
};

static struct i2c_adapter *amp_adapter;
static struct i2c_client *amp_client;

/*
 * titan2-i2c6-dev keeps its adapter off the device tree, so nothing creates this client. A failed load leaves nothing
 * behind, and the machine driver then keeps its dummy links, so the earpiece and microphone do not depend on this.
 */
static int __init fs19_init(void)
{
	struct i2c_board_info info = { I2C_BOARD_INFO(FS19_NAME, T2_AMP_ADDR) };
	int ret;

	amp_adapter = t2_amp_adapter_get();
	if (!amp_adapter) {
		pr_err(FS19_NAME ": the I2C6 controller has no adapter\n");
		return -ENODEV;
	}
	ret = i2c_add_driver(&fs19_driver);
	if (ret)
		goto put;
	amp_client = i2c_new_client_device(amp_adapter, &info);
	if (IS_ERR(amp_client)) {
		ret = PTR_ERR(amp_client);
		goto del;
	}
	if (amp_client->dev.driver)
		return 0;
	i2c_unregister_device(amp_client);
	ret = -ENODEV;
del:
	i2c_del_driver(&fs19_driver);
put:
	i2c_put_adapter(amp_adapter);
	return ret;
}

static void __exit fs19_exit(void)
{
	i2c_unregister_device(amp_client);
	i2c_del_driver(&fs19_driver);
	i2c_put_adapter(amp_adapter);
}

module_init(fs19_init);
module_exit(fs19_exit);

MODULE_DESCRIPTION("Titan 2: FourSemi FS199x speaker amp, with no way to write its OTP");
MODULE_LICENSE("GPL");
