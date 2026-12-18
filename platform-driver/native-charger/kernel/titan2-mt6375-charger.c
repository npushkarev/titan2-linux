// SPDX-License-Identifier: GPL-2.0-only
/*
 * Titan 2 (MT6878): MT6375 switching charger, ADC telemetry, and EINT15 IRQ driver.
 *
 * Binds /soc/i2c@11280000/mt6375@34 (I2C5 @ 0x34, EINT 15 active-low) on verified
 * Unihertz Titan 2. Enforces the same bounded write allowlist as titan2-chargerd
 * (AICR/ICHG/VCHG/EOC, ADC oneshot, IRQ ack/mask only; never touches charge enable,
 * OTG, power path, or watchdog/timers), exposes standard Linux power_supply
 * /sys/class/power_supply/titan2-charger, and uses EINT 15 interrupts to eliminate
 * continuous I2C5 polling in dark idle.
 */
#define pr_fmt(fmt) "titan2-mt6375-chg: " fmt

#include <linux/atomic.h>
#include <linux/delay.h>
#include <linux/i2c.h>
#include <linux/interrupt.h>
#include <linux/jiffies.h>
#include <linux/kstrtox.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/of_irq.h>
#include <linux/power_supply.h>
#include <linux/slab.h>
#include <linux/string.h>
#include <linux/sysfs.h>
#include <linux/workqueue.h>

#include "mt6375-chg-core.h"

#define TITAN2_SERIAL_PREFIX	"TITAN2"

static char *expected_serial = "";
module_param(expected_serial, charp, 0444);
MODULE_PARM_DESC(expected_serial, "Optional exact Titan 2 device serial pin");
#define CHG_I2C_CONTROLLER	"/soc/i2c@11280000"
#define CHG_DT_NODE		"/soc/i2c@11280000/mt6375@34"

#define CHG_ADC_CACHE_MS	2000U
#define CHG_POLL_STEADY_MS	60000U
#define CHG_POLL_WARM_MS	15000U

struct titan2_mt6375_chg {
	struct i2c_client *client;
	struct power_supply *psy;
	struct mutex lock; /* serializes I2C register access, ADC cache, and policy state */
	struct delayed_work safety_work;
	int irq;
	bool irq_enabled;
	bool stopping;

	struct mt6375_chg_regs regs;
	struct mt6375_chg_policy_in policy;
	struct mt6375_adc_sample adc;
	unsigned long adc_stamp;
	bool adc_valid;

	u8 irq_mask[MT6375_IRQ_BANKS];
	u32 last_irq_flags;
	atomic_t irq_count;
};

static int chg_read_bytes(struct i2c_client *client, u8 reg, u8 *out, u16 len)
{
	u16 offset = 0;

	if (len == 0 || len > 32)
		return -EINVAL;
	/* Stay well within titan2-i2c-dev's 16-byte PIO FIFO limit (chunk <= 8 bytes). */
	while (offset < len) {
		u16 chunk = min_t(u16, 8, len - offset);
		u8 cur = (u8)(reg + offset);
		struct i2c_msg msgs[2] = {
			{
				.addr = client->addr,
				.flags = 0,
				.len = 1,
				.buf = &cur,
			},
			{
				.addr = client->addr,
				.flags = I2C_M_RD,
				.len = chunk,
				.buf = out + offset,
			},
		};
		int ret = i2c_transfer(client->adapter, msgs, ARRAY_SIZE(msgs));

		if (ret != ARRAY_SIZE(msgs))
			return ret < 0 ? ret : -EIO;
		offset += chunk;
	}
	return 0;
}

static int chg_read_u8(struct i2c_client *client, u8 reg, u8 *out)
{
	return chg_read_bytes(client, reg, out, 1);
}

static int chg_write_u8(struct i2c_client *client, u8 reg, u8 val)
{
	u8 buf[2] = { reg, val };
	int ret;

	if (!mt6375_chg_write_allowed(reg))
		return -EPERM;
	ret = i2c_master_send(client, (const char *)buf, sizeof(buf));
	if (ret == sizeof(buf))
		return 0;
	return ret < 0 ? ret : -EIO;
}

static int chg_write_block(struct i2c_client *client, u8 start_reg,
			   const u8 *vals, u16 len)
{
	u16 i, offset = 0;

	if (len == 0 || len > 32)
		return -EINVAL;
	for (i = 0; i < len; i++) {
		if (!mt6375_chg_write_allowed((u8)(start_reg + i)))
			return -EPERM;
	}
	/* Stay well within titan2-i2c-dev's 16-byte PIO FIFO limit (1 addr + <= 8 data bytes). */
	while (offset < len) {
		u16 chunk = min_t(u16, 8, len - offset);
		u8 buf[9];
		int ret;

		buf[0] = (u8)(start_reg + offset);
		memcpy(&buf[1], vals + offset, chunk);
		ret = i2c_master_send(client, (const char *)buf, chunk + 1);
		if (ret != chunk + 1)
			return ret < 0 ? ret : -EIO;
		offset += chunk;
	}
	return 0;
}

static int chg_read_snapshot_locked(struct titan2_mt6375_chg *chg)
{
	struct i2c_client *c = chg->client;
	int ret;

	ret = chg_read_u8(c, MT6375_REG_TOP1, &chg->regs.top1) ?:
	      chg_read_u8(c, MT6375_REG_AICR, &chg->regs.aicr) ?:
	      chg_read_u8(c, MT6375_REG_MIVR, &chg->regs.mivr) ?:
	      chg_read_u8(c, MT6375_REG_VCHG, &chg->regs.vchg) ?:
	      chg_read_u8(c, MT6375_REG_ICHG, &chg->regs.ichg) ?:
	      chg_read_u8(c, MT6375_REG_EOC, &chg->regs.eoc) ?:
	      chg_read_u8(c, MT6375_REG_STAT, &chg->regs.stat) ?:
	      chg_read_u8(c, MT6375_REG_BC12_STAT, &chg->regs.bc12) ?:
	      chg_read_u8(c, MT6375_REG_STAT0, &chg->regs.stat0);
	return ret;
}

static bool read_battery_temp_dc(s32 *out_dc)
{
	struct power_supply *bat;
	union power_supply_propval val;
	int ret;

	bat = power_supply_get_by_name("battery");
	if (!bat)
		return false;
	ret = power_supply_get_property(bat, POWER_SUPPLY_PROP_TEMP, &val);
	power_supply_put(bat);
	if (ret)
		return false;
	*out_dc = val.intval;
	return true;
}

static int chg_apply_policy_locked(struct titan2_mt6375_chg *chg, bool *changed_out)
{
	struct mt6375_chg_plan plan;
	struct i2c_client *c = chg->client;
	bool changed = false;
	s32 temp_dc = 0;
	int ret;

	ret = chg_read_snapshot_locked(chg);
	if (ret)
		return ret;

	chg->policy.has_temp = read_battery_temp_dc(&temp_dc);
	if (chg->policy.has_temp)
		chg->policy.temp_dc = temp_dc;

	if (!(chg->regs.stat0 & MT6375_STAT0_PWR_RDY)) {
		chg->policy.pd_mv = 0;
		chg->policy.pd_ma = 0;
		chg->policy.typec_rp_ma = 0;
	}

	mt6375_chg_compute_plan(&chg->regs, &chg->policy, &plan);

	if (chg->regs.aicr != plan.aicr) {
		ret = chg_write_u8(c, MT6375_REG_AICR, plan.aicr);
		if (ret)
			return ret;
		changed = true;
	}
	if (chg->regs.ichg != plan.ichg) {
		ret = chg_write_u8(c, MT6375_REG_ICHG, plan.ichg);
		if (ret)
			return ret;
		changed = true;
	}
	if (chg->regs.vchg != plan.vchg) {
		ret = chg_write_u8(c, MT6375_REG_VCHG, plan.vchg);
		if (ret)
			return ret;
		changed = true;
	}
	if (chg->regs.eoc != plan.eoc) {
		ret = chg_write_u8(c, MT6375_REG_EOC, plan.eoc);
		if (ret)
			return ret;
		changed = true;
	}
	if (changed)
		ret = chg_read_snapshot_locked(chg);
	if (changed_out)
		*changed_out = changed;
	return ret;
}

static int chg_read_adc_channel_locked(struct titan2_mt6375_chg *chg, u8 cid, s32 *out)
{
	struct i2c_client *c = chg->client;
	u8 cfg3 = 0;
	u8 raw_bytes[2];
	u16 raw;
	int i, ret;

	ret = chg_write_u8(c, MT6375_REG_ADC_CFG3, (u8)(cid << 4));
	if (ret)
		return ret;
	usleep_range(5000, 6000);
	for (i = 0; i < 10; i++) {
		ret = chg_read_u8(c, MT6375_REG_ADC_CFG3, &cfg3);
		if (ret)
			return ret;
		if ((cfg3 & 0xf0U) == 0U)
			break;
		usleep_range(1000, 1500);
	}
	ret = chg_read_bytes(c, (u8)(MT6375_REG_ADC_CH1RPTH + (cid - 1U) * 2U),
			     raw_bytes, 2);
	if (ret)
		return ret;
	raw = ((u16)raw_bytes[0] << 8) | raw_bytes[1];
	*out = mt6375_adc_scale(cid, raw);
	return 0;
}

static int chg_sample_adc_locked(struct titan2_mt6375_chg *chg, bool force)
{
	struct mt6375_adc_sample s;
	int ret;

	if (!force && chg->adc_valid &&
	    time_before(jiffies, chg->adc_stamp + msecs_to_jiffies(CHG_ADC_CACHE_MS)))
		return 0;

	ret = chg_read_adc_channel_locked(chg, MT6375_ADC_CH_VBUS, &s.vbus_mv) ?:
	      chg_read_adc_channel_locked(chg, MT6375_ADC_CH_VSYS, &s.vsys_mv) ?:
	      chg_read_adc_channel_locked(chg, MT6375_ADC_CH_VBAT, &s.vbat_mv) ?:
	      chg_read_adc_channel_locked(chg, MT6375_ADC_CH_IBUS, &s.ibus_ma) ?:
	      chg_read_adc_channel_locked(chg, MT6375_ADC_CH_IBAT, &s.ibat_ma) ?:
	      chg_read_adc_channel_locked(chg, MT6375_ADC_CH_TEMP_JC, &s.temp_jc_c);
	if (ret)
		return ret;
	chg->adc = s;
	chg->adc_stamp = jiffies;
	chg->adc_valid = true;
	return 0;
}

static unsigned long chg_safety_period_ms(const struct titan2_mt6375_chg *chg)
{
	if (!chg->policy.has_temp ||
	    chg->policy.temp_dc < 50 || chg->policy.temp_dc > 380)
		return CHG_POLL_WARM_MS;
	return CHG_POLL_STEADY_MS;
}

static void chg_safety_work_fn(struct work_struct *work)
{
	struct titan2_mt6375_chg *chg = container_of(to_delayed_work(work),
						     struct titan2_mt6375_chg,
						     safety_work);
	bool changed = false;
	unsigned long next_ms;

	mutex_lock(&chg->lock);
	if (chg->stopping) {
		mutex_unlock(&chg->lock);
		return;
	}
	chg_apply_policy_locked(chg, &changed);
	next_ms = chg_safety_period_ms(chg);
	mutex_unlock(&chg->lock);

	if (changed && chg->psy)
		power_supply_changed(chg->psy);
	schedule_delayed_work(&chg->safety_work, msecs_to_jiffies(next_ms));
}

static irqreturn_t chg_irq_thread(int irq, void *data)
{
	struct titan2_mt6375_chg *chg = data;
	u8 sta[MT6375_IRQ_BANKS];
	u32 low_flags;
	int ret;

	mutex_lock(&chg->lock);
	if (chg->stopping) {
		mutex_unlock(&chg->lock);
		return IRQ_HANDLED;
	}
	/* Read all 16 status bytes and W1C acknowledge observed bits so INTB deasserts. */
	ret = chg_read_bytes(chg->client, MT6375_REG_IRQ_STA0, sta, MT6375_IRQ_BANKS);
	if (ret) {
		dev_warn_ratelimited(&chg->client->dev, "IRQ status read failed: %d\n", ret);
		mutex_unlock(&chg->lock);
		return IRQ_HANDLED;
	}
	/* Re-assert strict IRQ mask in case any non-charger bit was unmasked externally. */
	chg_write_block(chg->client, MT6375_REG_IRQ_STA0, sta, MT6375_IRQ_BANKS);

	low_flags = (u32)sta[0] | ((u32)sta[1] << 8) | ((u32)sta[2] << 16) | ((u32)sta[3] << 24);
	chg->last_irq_flags = low_flags;
	atomic_inc(&chg->irq_count);

	chg_apply_policy_locked(chg, NULL);
	chg->adc_valid = false;
	mutex_unlock(&chg->lock);

	if (chg->psy)
		power_supply_changed(chg->psy);
	return IRQ_HANDLED;
}

/* ---------- Linux power_supply callbacks ---------- */

static enum power_supply_property chg_props[] = {
	POWER_SUPPLY_PROP_ONLINE,
	POWER_SUPPLY_PROP_STATUS,
	POWER_SUPPLY_PROP_USB_TYPE,
	POWER_SUPPLY_PROP_VOLTAGE_NOW,
	POWER_SUPPLY_PROP_CURRENT_NOW,
	POWER_SUPPLY_PROP_INPUT_CURRENT_LIMIT,
	POWER_SUPPLY_PROP_CONSTANT_CHARGE_CURRENT,
	POWER_SUPPLY_PROP_CONSTANT_CHARGE_VOLTAGE,
	POWER_SUPPLY_PROP_TEMP,
};

static int chg_get_property(struct power_supply *psy,
			    enum power_supply_property psp,
			    union power_supply_propval *val)
{
	struct titan2_mt6375_chg *chg = power_supply_get_drvdata(psy);
	int ret = 0;

	mutex_lock(&chg->lock);
	switch (psp) {
	case POWER_SUPPLY_PROP_ONLINE:
		val->intval = (chg->regs.stat0 & MT6375_STAT0_PWR_RDY) ? 1 : 0;
		break;
	case POWER_SUPPLY_PROP_STATUS:
		if (!(chg->regs.stat0 & MT6375_STAT0_PWR_RDY)) {
			val->intval = POWER_SUPPLY_STATUS_DISCHARGING;
		} else {
			switch (chg->regs.stat & 0x0fU) {
			case MT6375_CHG_TRICKLE:
			case MT6375_CHG_PRE:
			case MT6375_CHG_FAST:
			case MT6375_CHG_EOC:
			case MT6375_CHG_BG:
				val->intval = POWER_SUPPLY_STATUS_CHARGING;
				break;
			case MT6375_CHG_DONE:
				val->intval = POWER_SUPPLY_STATUS_FULL;
				break;
			default:
				val->intval = POWER_SUPPLY_STATUS_NOT_CHARGING;
				break;
			}
		}
		break;
	case POWER_SUPPLY_PROP_USB_TYPE:
		if (chg->policy.pd_mv > 0U && chg->policy.pd_ma > 0U) {
			val->intval = POWER_SUPPLY_USB_TYPE_PD;
		} else {
			switch (chg->regs.bc12 & 0x0fU) {
			case MT6375_BC12_SDP:
				val->intval = POWER_SUPPLY_USB_TYPE_SDP;
				break;
			case MT6375_BC12_CDP:
				val->intval = POWER_SUPPLY_USB_TYPE_CDP;
				break;
			case MT6375_BC12_DCP:
				val->intval = POWER_SUPPLY_USB_TYPE_DCP;
				break;
			default:
				val->intval = POWER_SUPPLY_USB_TYPE_UNKNOWN;
				break;
			}
		}
		break;
	case POWER_SUPPLY_PROP_VOLTAGE_NOW:
		ret = chg_sample_adc_locked(chg, false);
		if (!ret)
			val->intval = chg->adc.vbus_mv * 1000;
		break;
	case POWER_SUPPLY_PROP_CURRENT_NOW:
		ret = chg_sample_adc_locked(chg, false);
		if (!ret)
			val->intval = chg->adc.ibus_ma * 1000;
		break;
	case POWER_SUPPLY_PROP_INPUT_CURRENT_LIMIT:
		val->intval = (int)(mt6375_decode_aicr_ma(chg->regs.aicr) * 1000U);
		break;
	case POWER_SUPPLY_PROP_CONSTANT_CHARGE_CURRENT:
		val->intval = (int)(mt6375_decode_ichg_ma(chg->regs.ichg) * 1000U);
		break;
	case POWER_SUPPLY_PROP_CONSTANT_CHARGE_VOLTAGE:
		val->intval = (int)(mt6375_decode_cv_mv(chg->regs.vchg) * 1000U);
		break;
	case POWER_SUPPLY_PROP_TEMP:
		ret = chg_sample_adc_locked(chg, false);
		if (!ret)
			val->intval = chg->adc.temp_jc_c * 10;
		break;
	default:
		ret = -EINVAL;
		break;
	}
	mutex_unlock(&chg->lock);
	return ret;
}

static const struct power_supply_desc chg_psy_desc = {
	.name = "titan2-charger",
	.type = POWER_SUPPLY_TYPE_USB,
	.usb_types = BIT(POWER_SUPPLY_USB_TYPE_UNKNOWN) |
		     BIT(POWER_SUPPLY_USB_TYPE_SDP) |
		     BIT(POWER_SUPPLY_USB_TYPE_CDP) |
		     BIT(POWER_SUPPLY_USB_TYPE_DCP) |
		     BIT(POWER_SUPPLY_USB_TYPE_PD),
	.properties = chg_props,
	.num_properties = ARRAY_SIZE(chg_props),
	.get_property = chg_get_property,
};

/* ---------- Sysfs interface for titan2-chargerd / titan2-typec ---------- */

static ssize_t status_summary_show(struct device *dev,
				   struct device_attribute *attr, char *buf)
{
	struct titan2_mt6375_chg *chg = dev_get_drvdata(dev);
	ssize_t n;

	mutex_lock(&chg->lock);
	chg_read_snapshot_locked(chg);
	n = sysfs_emit(buf,
		       "usb_present=%d port=%s state=%s charge_enable=%d input_limit_ma=%u charge_current_ma=%u charge_voltage_mv=%u terminates=%d irq=%d irqs=%d last_irq=%08x\n",
		       (chg->regs.stat0 & MT6375_STAT0_PWR_RDY) ? 1 : 0,
		       mt6375_port_name(chg->regs.bc12),
		       mt6375_state_name(chg->regs.stat),
		       chg->regs.top1 & 1U,
		       mt6375_decode_aicr_ma(chg->regs.aicr),
		       mt6375_decode_ichg_ma(chg->regs.ichg),
		       mt6375_decode_cv_mv(chg->regs.vchg),
		       (chg->regs.eoc & MT6375_EOC_TERMINATE) ? 1 : 0,
		       chg->irq, atomic_read(&chg->irq_count), chg->last_irq_flags);
	mutex_unlock(&chg->lock);
	return n;
}
static DEVICE_ATTR_RO(status_summary);

static ssize_t adc_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	struct titan2_mt6375_chg *chg = dev_get_drvdata(dev);
	int ret;
	ssize_t n;

	mutex_lock(&chg->lock);
	ret = chg_sample_adc_locked(chg, false);
	if (ret) {
		mutex_unlock(&chg->lock);
		return ret;
	}
	n = sysfs_emit(buf,
		       "vbus_mv=%d vsys_mv=%d vbat_mv=%d ibus_ma=%d ibat_ma=%d temp_jc_c=%d\n",
		       chg->adc.vbus_mv, chg->adc.vsys_mv, chg->adc.vbat_mv,
		       chg->adc.ibus_ma, chg->adc.ibat_ma, chg->adc.temp_jc_c);
	mutex_unlock(&chg->lock);
	return n;
}
static DEVICE_ATTR_RO(adc);

static ssize_t typec_rp_ma_show(struct device *dev,
				struct device_attribute *attr, char *buf)
{
	struct titan2_mt6375_chg *chg = dev_get_drvdata(dev);
	u32 rp;

	mutex_lock(&chg->lock);
	rp = chg->policy.typec_rp_ma;
	mutex_unlock(&chg->lock);
	return sysfs_emit(buf, "%u\n", rp);
}

static ssize_t typec_rp_ma_store(struct device *dev,
				 struct device_attribute *attr,
				 const char *buf, size_t count)
{
	struct titan2_mt6375_chg *chg = dev_get_drvdata(dev);
	unsigned int val;
	bool changed = false;
	int ret;

	ret = kstrtouint(buf, 0, &val);
	if (ret)
		return ret;
	if (val > 3000U)
		return -EINVAL;

	mutex_lock(&chg->lock);
	chg->policy.typec_rp_ma = val;
	ret = chg_apply_policy_locked(chg, &changed);
	mutex_unlock(&chg->lock);
	if (ret)
		return ret;
	if (changed && chg->psy)
		power_supply_changed(chg->psy);
	return count;
}
static DEVICE_ATTR_RW(typec_rp_ma);

static ssize_t pd_contract_show(struct device *dev,
				struct device_attribute *attr, char *buf)
{
	struct titan2_mt6375_chg *chg = dev_get_drvdata(dev);
	u32 mv, ma;

	mutex_lock(&chg->lock);
	mv = chg->policy.pd_mv;
	ma = chg->policy.pd_ma;
	mutex_unlock(&chg->lock);
	return sysfs_emit(buf, "%u %u\n", mv, ma);
}

static ssize_t pd_contract_store(struct device *dev,
				 struct device_attribute *attr,
				 const char *buf, size_t count)
{
	struct titan2_mt6375_chg *chg = dev_get_drvdata(dev);
	unsigned int mv = 0, ma = 0;
	bool changed = false;
	int ret;

	if (sscanf(buf, "%u %u", &mv, &ma) != 2)
		return -EINVAL;
	if (mv > 9000U || ma > 3000U)
		return -EINVAL;

	mutex_lock(&chg->lock);
	chg->policy.pd_mv = mv;
	chg->policy.pd_ma = ma;
	ret = chg_apply_policy_locked(chg, &changed);
	mutex_unlock(&chg->lock);
	if (ret)
		return ret;
	if (changed && chg->psy)
		power_supply_changed(chg->psy);
	return count;
}
static DEVICE_ATTR_RW(pd_contract);

static struct attribute *chg_attrs[] = {
	&dev_attr_status_summary.attr,
	&dev_attr_adc.attr,
	&dev_attr_typec_rp_ma.attr,
	&dev_attr_pd_contract.attr,
	NULL,
};
ATTRIBUTE_GROUPS(chg);

static int chg_board_check(struct i2c_client *client, struct device_node **dt_out)
{
	struct device *controller = client->adapter->dev.parent;
	struct device_node *root, *expected, *node;
	const char *serial = NULL;
	bool ok;

	if (client->addr != MT6375_I2C_ADDR || !controller)
		return -ENODEV;
	root = of_find_node_by_path("/");
	if (!root)
		return -ENODEV;
	ok = !of_property_read_string(root, "unihertz,reviewed-device-serial", &serial) &&
	     serial && (expected_serial[0] ? !strcmp(serial, expected_serial) :
		!strncmp(serial, TITAN2_SERIAL_PREFIX, sizeof(TITAN2_SERIAL_PREFIX) - 1));
	of_node_put(root);
	if (!ok)
		return -ENODEV;

	expected = of_find_node_by_path(CHG_I2C_CONTROLLER);
	ok = expected && expected == controller->of_node;
	of_node_put(expected);
	if (!ok)
		return -ENODEV;

	node = of_find_node_by_path(CHG_DT_NODE);
	if (!node)
		return -ENODEV;
	*dt_out = node;
	return 0;
}

static int chg_probe(struct i2c_client *client)
{
	struct titan2_mt6375_chg *chg;
	struct power_supply_config psy_cfg = {};
	struct device_node *dt_node = NULL;
	u8 all_masked[MT6375_IRQ_BANKS];
	u8 pending[MT6375_IRQ_BANKS];
	u8 dev_info = 0;
	int ret;

	ret = chg_board_check(client, &dt_node);
	if (ret)
		return ret;

	ret = chg_read_u8(client, MT6375_REG_DEV_INFO, &dev_info);
	if (ret || (dev_info & MT6375_DEV_INFO_MASK) != MT6375_DEV_INFO_ID) {
		of_node_put(dt_node);
		dev_err(&client->dev, "unexpected MT6375 DEV_INFO %#02x (%d)\n", dev_info, ret);
		return ret ?: -ENODEV;
	}

	chg = devm_kzalloc(&client->dev, sizeof(*chg), GFP_KERNEL);
	if (!chg) {
		of_node_put(dt_node);
		return -ENOMEM;
	}
	chg->client = client;
	i2c_set_clientdata(client, chg);
	ret = devm_mutex_init(&client->dev, &chg->lock);
	if (ret) {
		of_node_put(dt_node);
		return ret;
	}
	INIT_DELAYED_WORK(&chg->safety_work, chg_safety_work_fn);

	/*
	 * Silence ALL 16 IRQ banks first (including LK's stray unmasked GM30 bit 104)
	 * and acknowledge stale W1C flags BEFORE requesting active-low EINT 15.
	 */
	memset(all_masked, 0xff, sizeof(all_masked));
	ret = chg_write_block(client, MT6375_REG_IRQ_MSK0, all_masked, MT6375_IRQ_BANKS);
	if (ret) {
		of_node_put(dt_node);
		return ret;
	}
	if (!chg_read_bytes(client, MT6375_REG_IRQ_STA0, pending, MT6375_IRQ_BANKS))
		chg_write_block(client, MT6375_REG_IRQ_STA0, pending, MT6375_IRQ_BANKS);

	mt6375_chg_build_irq_mask(chg->irq_mask);

	mutex_lock(&chg->lock);
	ret = chg_apply_policy_locked(chg, NULL);
	if (!ret)
		chg_sample_adc_locked(chg, true);
	mutex_unlock(&chg->lock);
	if (ret) {
		of_node_put(dt_node);
		return ret;
	}

	psy_cfg.drv_data = chg;
	chg->psy = devm_power_supply_register(&client->dev, &chg_psy_desc, &psy_cfg);
	if (IS_ERR(chg->psy)) {
		of_node_put(dt_node);
		return PTR_ERR(chg->psy);
	}

	chg->irq = of_irq_get(dt_node, 0);
	of_node_put(dt_node);
	if (chg->irq > 0) {
		ret = request_threaded_irq(chg->irq, NULL, chg_irq_thread,
					   IRQF_TRIGGER_LOW | IRQF_ONESHOT,
					   "titan2-mt6375-chg", chg);
		if (ret) {
			dev_warn(&client->dev, "IRQ %d unavailable (%d); polling only\n",
				 chg->irq, ret);
			chg->irq = 0;
		} else {
			chg->irq_enabled = true;
			ret = chg_write_block(client, MT6375_REG_IRQ_MSK0,
					      chg->irq_mask, MT6375_IRQ_BANKS);
			if (ret)
				dev_warn(&client->dev, "failed to unmask charger IRQs: %d\n", ret);
		}
	}

	schedule_delayed_work(&chg->safety_work, msecs_to_jiffies(chg_safety_period_ms(chg)));
	dev_info(&client->dev,
		 "MT6375 rev %#02x ready: state=%s port=%s aicr=%umA ichg=%umA cv=%umV irq=%d\n",
		 dev_info, mt6375_state_name(chg->regs.stat),
		 mt6375_port_name(chg->regs.bc12),
		 mt6375_decode_aicr_ma(chg->regs.aicr),
		 mt6375_decode_ichg_ma(chg->regs.ichg),
		 mt6375_decode_cv_mv(chg->regs.vchg), chg->irq);
	return 0;
}

static void chg_remove(struct i2c_client *client)
{
	struct titan2_mt6375_chg *chg = i2c_get_clientdata(client);
	u8 all_masked[MT6375_IRQ_BANKS];

	mutex_lock(&chg->lock);
	chg->stopping = true;
	memset(all_masked, 0xff, sizeof(all_masked));
	chg_write_block(client, MT6375_REG_IRQ_MSK0, all_masked, MT6375_IRQ_BANKS);
	mutex_unlock(&chg->lock);

	cancel_delayed_work_sync(&chg->safety_work);
	if (chg->irq_enabled && chg->irq > 0) {
		free_irq(chg->irq, chg);
		chg->irq_enabled = false;
	}
}

static const struct i2c_device_id chg_id[] = {
	{ "titan2-mt6375-chg" },
	{ }
};
MODULE_DEVICE_TABLE(i2c, chg_id);

static struct i2c_driver chg_driver = {
	.driver = {
		.name = "titan2-mt6375-chg",
		.dev_groups = chg_groups,
	},
	.probe = chg_probe,
	.remove = chg_remove,
	.id_table = chg_id,
};
module_i2c_driver(chg_driver);

MODULE_DESCRIPTION("Titan 2 MT6375 switching charger, ADC, and EINT15 IRQ driver");
MODULE_LICENSE("GPL");
