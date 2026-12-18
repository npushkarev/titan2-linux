// SPDX-License-Identifier: GPL-2.0-only
/*
 * Titan 2 (MT6878): MT6685 hardware RTC driver (/dev/rtc0) over PMIF SW channel 2.
 *
 * Shares the built-in SPMI controller's cap2->lock (identical to titan2-power-key and
 * t2-mt6369-pmif), restricts writes strictly to MT6685 RTC clock-gate CLR (bits 4..5),
 * BBPU reload, TC/AL calendar registers, AL_MASK, IRQ_EN (AL/ONESHOT only), and WRTGR.
 * Preserves upper NVMEM bits in alarm registers via RMW and stops all further PMIF
 * access if any in-flight transaction faults.
 */
#define pr_fmt(fmt) "titan2-mt6685-rtc: " fmt

#include <linux/delay.h>
#include <linux/io.h>
#include <linux/jiffies.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/of_platform.h>
#include <linux/platform_device.h>
#include <linux/rtc.h>
#include <linux/spinlock.h>
#include <linux/string.h>
#include <linux/workqueue.h>

#include "titan2-rtc-core.h"

#ifndef CONFIG_TITAN2_MT6369_VUSB_PREPOWERED_RAM
#error "This module shares the lock of the Titan 2 CAP2 SPMI controller"
#endif

#define TITAN2_SERIAL_PREFIX	"TITAN2"

static char *expected_serial = "";
module_param(expected_serial, charp, 0444);
MODULE_PARM_DESC(expected_serial, "Optional exact Titan 2 device serial pin");
#define CONTROLLER_PATH "/soc/spmi@1cc04000"
#define CONTROLLER_DRIVER "titan2-cap2-vusb-prepowered-ram"

#define PMIF_IRQ_FLAG(bank) (0x428 + (bank) * 0x10)
#define PMIF_ACC 0x880
#define PMIF_WDATA 0x884
#define PMIF_RDATA 0x894
#define PMIF_VLDCLR 0x8a4
#define PMIF_STA 0x8a8
#define PMIF_FSM(sta) (((sta) >> 1) & 7)
#define FSM_IDLE 0
#define FSM_VALID 6
#define ACC_EXT_LONG (3U << 30)
#define ACC_WRITE BIT(29)
#define MASTER_STA 0x008
#define MASTER_BUSY BIT(0)
#define WAIT_US 10
#define TIMEOUT_US 10000

/* Exact head of struct cap2_ram in spmi-mtk-pmif-cap2-vusb-ram.c */
struct cap2_ram_view {
	void __iomem *pmif;
	void __iomem *master;
	raw_spinlock_t lock;
	struct {
		int fault;
		bool submitted;
		bool own_valid;
	} state;
	void *io_context;
};

static struct platform_device *controller;
static struct platform_device *rtc_pdev;
static struct rtc_device *g_rtc;
static struct cap2_ram_view *cap2;
static DEFINE_MUTEX(rtc_op_lock);
static bool stopped;
static bool alarm_armed;
static time64_t alarm_target;
static unsigned int alarm_retries;
static unsigned int reads, writes, refused, alarms_fired, alarms_hw_fired;
module_param(reads, uint, 0444);
module_param(writes, uint, 0444);
module_param(refused, uint, 0444);
module_param(alarms_fired, uint, 0444);
module_param(alarms_hw_fired, uint, 0444);

static void t2_rtc_alarm_work_fn(struct work_struct *work);
static DECLARE_DELAYED_WORK(alarm_work, t2_rtc_alarm_work_fn);

static bool right_device(void)
{
	struct device_node *root = of_find_node_by_path("/");
	const char *serial = NULL;
	bool same;

	if (!root)
		return false;
	of_property_read_string(root, "unihertz,reviewed-device-serial", &serial);
	same = serial && (expected_serial[0] ? !strcmp(serial, expected_serial) :
		!strncmp(serial, TITAN2_SERIAL_PREFIX, sizeof(TITAN2_SERIAL_PREFIX) - 1));
	of_node_put(root);
	return same;
}

static int events_clean(void)
{
	unsigned int bank;

	for (bank = 0; bank < 5; bank++)
		if (readl(cap2->pmif + PMIF_IRQ_FLAG(bank)))
			return -EIO;
	return 0;
}

static int wait_fsm(unsigned int state, bool before)
{
	unsigned int waited;
	u32 fsm;
	int ret;

	for (waited = 0; waited <= TIMEOUT_US; waited += WAIT_US) {
		ret = events_clean();
		if (ret)
			return ret;
		fsm = PMIF_FSM(readl(cap2->pmif + PMIF_STA));
		if (fsm == state)
			return 0;
		if (before && fsm == FSM_VALID)
			return -EBUSY;
		udelay(WAIT_US);
	}
	return -ETIMEDOUT;
}

static int pmif_transact(u16 addr, bool write, u8 value, u8 *out)
{
	unsigned long flags;
	bool abandon = false;
	int ret;

	if (READ_ONCE(stopped))
		return -EIO;
	if (write && !titan2_rtc_write_allowed(addr, value)) {
		refused++;
		pr_warn_ratelimited("refused write to MT6685 %04x=%02x\n", addr, value);
		return -EPERM;
	}
	raw_spin_lock_irqsave(&cap2->lock, flags);
	ret = cap2->state.fault ?: wait_fsm(FSM_IDLE, true);
	if (!ret && (readl(cap2->master + MASTER_STA) & MASTER_BUSY))
		ret = -EBUSY;
	if (!ret) {
		abandon = true;
		if (write) {
			writel(value, cap2->pmif + PMIF_WDATA);
			writel(ACC_EXT_LONG | ACC_WRITE | (MT6685_SID << 24) | addr,
			       cap2->pmif + PMIF_ACC);
			ret = wait_fsm(FSM_IDLE, false);
		} else {
			writel(ACC_EXT_LONG | (MT6685_SID << 24) | addr,
			       cap2->pmif + PMIF_ACC);
			ret = wait_fsm(FSM_VALID, false);
			if (!ret) {
				*out = readl(cap2->pmif + PMIF_RDATA) & 0xff;
				ret = events_clean();
			}
			if (!ret) {
				writel(1, cap2->pmif + PMIF_VLDCLR);
				ret = wait_fsm(FSM_IDLE, false);
			}
		}
		if (!ret)
			abandon = false;
	}
	raw_spin_unlock_irqrestore(&cap2->lock, flags);
	if (abandon) {
		WRITE_ONCE(stopped, true);
		pr_err("PMIF access MT6685:%04x failed (%d); stopping further I/O\n", addr, ret);
	} else if (!ret) {
		if (write)
			writes++;
		else
			reads++;
	}
	return ret;
}

static int io_read_u8(void *ctx, u16 addr, u8 *val)
{
	return pmif_transact(addr, false, 0, val);
}

static int io_write_u8(void *ctx, u16 addr, u8 val)
{
	return pmif_transact(addr, true, val, NULL);
}

static void io_delay_us(void *ctx, unsigned int min_us, unsigned int max_us)
{
	usleep_range(min_us, max_us);
}

static const struct titan2_rtc_io mt6685_io = {
	.read_u8 = io_read_u8,
	.write_u8 = io_write_u8,
	.delay_us = io_delay_us,
};

static int raw_to_rtc_tm(const struct titan2_rtc_tm *raw, struct rtc_time *tm)
{
	struct rtc_time norm;
	int ret;

	memset(tm, 0, sizeof(*tm));
	tm->tm_sec = raw->tm_sec;
	tm->tm_min = raw->tm_min;
	tm->tm_hour = raw->tm_hour;
	tm->tm_mday = raw->tm_mday;
	tm->tm_mon = raw->tm_mon;
	tm->tm_year = raw->tm_year;
	ret = rtc_valid_tm(tm);
	if (ret)
		return ret;
	rtc_time64_to_tm(rtc_tm_to_time64(tm), &norm);
	tm->tm_wday = norm.tm_wday;
	tm->tm_yday = norm.tm_yday;
	return 0;
}

static int t2_rtc_read_time_locked(struct rtc_time *tm)
{
	struct titan2_rtc_tm raw;
	int ret;

	ret = titan2_rtc_read_time(&mt6685_io, &raw);
	if (ret)
		return ret;
	return raw_to_rtc_tm(&raw, tm);
}

static void schedule_alarm_check_locked(time64_t target)
{
	struct rtc_time now_tm;
	time64_t now_s;
	unsigned long delay_jiffies;

	alarm_armed = true;
	alarm_target = target;
	alarm_retries = 0;

	if (!t2_rtc_read_time_locked(&now_tm)) {
		now_s = rtc_tm_to_time64(&now_tm);
		if (target > now_s) {
			u64 delta_ms = (u64)(target - now_s) * 1000ULL + 50ULL;

			if (delta_ms > (u64)jiffies_to_msecs(MAX_JIFFY_OFFSET / 2))
				delta_ms = jiffies_to_msecs(MAX_JIFFY_OFFSET / 2);
			delay_jiffies = msecs_to_jiffies((unsigned int)delta_ms);
		} else {
			delay_jiffies = msecs_to_jiffies(100);
		}
	} else {
		delay_jiffies = msecs_to_jiffies(1000);
	}
	mod_delayed_work(system_wq, &alarm_work, delay_jiffies);
}

static void t2_rtc_alarm_work_fn(struct work_struct *work)
{
	struct rtc_time now_tm;
	bool fired = false;
	bool notify = false;
	int ret;

	mutex_lock(&rtc_op_lock);
	if (!alarm_armed || READ_ONCE(stopped)) {
		mutex_unlock(&rtc_op_lock);
		return;
	}
	ret = titan2_rtc_check_and_ack_alarm(&mt6685_io, &fired);
	if (!ret && fired) {
		alarm_armed = false;
		alarms_fired++;
		alarms_hw_fired++;
		notify = true;
		pr_info("hardware RTC alarm fired (ALSTA latched)\n");
	} else if (!ret) {
		if (!t2_rtc_read_time_locked(&now_tm)) {
			time64_t now_s = rtc_tm_to_time64(&now_tm);

			if (now_s < alarm_target) {
				schedule_alarm_check_locked(alarm_target);
			} else if (alarm_retries < 8) {
				alarm_retries++;
				mod_delayed_work(system_wq, &alarm_work, msecs_to_jiffies(250));
			} else {
				/* Alarm time passed without hardware ALSTA (missed by >1 s). */
				titan2_rtc_alarm_irq_enable(&mt6685_io, false);
				alarm_armed = false;
				alarms_fired++;
				notify = true;
				pr_info("RTC alarm expired via software fallback\n");
			}
		} else {
			alarm_armed = false;
		}
	} else {
		alarm_armed = false;
	}
	mutex_unlock(&rtc_op_lock);

	if (notify && g_rtc)
		rtc_update_irq(g_rtc, 1, RTC_IRQF | RTC_AF);
}

static int t2_rtc_read_time(struct device *dev, struct rtc_time *tm)
{
	int ret;

	mutex_lock(&rtc_op_lock);
	ret = t2_rtc_read_time_locked(tm);
	mutex_unlock(&rtc_op_lock);
	return ret;
}

static int t2_rtc_set_time(struct device *dev, struct rtc_time *tm)
{
	struct rtc_time norm;
	struct titan2_rtc_tm raw;
	int ret = rtc_valid_tm(tm);

	if (ret)
		return ret;
	rtc_time64_to_tm(rtc_tm_to_time64(tm), &norm);
	raw.tm_sec = norm.tm_sec;
	raw.tm_min = norm.tm_min;
	raw.tm_hour = norm.tm_hour;
	raw.tm_mday = norm.tm_mday;
	raw.tm_wday = norm.tm_wday;
	raw.tm_mon = norm.tm_mon;
	raw.tm_year = norm.tm_year;

	mutex_lock(&rtc_op_lock);
	ret = titan2_rtc_set_time(&mt6685_io, &raw);
	if (!ret && alarm_armed)
		schedule_alarm_check_locked(alarm_target);
	mutex_unlock(&rtc_op_lock);
	return ret;
}

static int t2_rtc_read_alarm(struct device *dev, struct rtc_wkalrm *alm)
{
	struct titan2_rtc_tm raw;
	bool enabled = false, pending = false;
	int ret;

	mutex_lock(&rtc_op_lock);
	ret = titan2_rtc_read_alarm(&mt6685_io, &raw, &enabled, &pending);
	mutex_unlock(&rtc_op_lock);
	if (ret)
		return ret;
	ret = raw_to_rtc_tm(&raw, &alm->time);
	if (ret)
		return ret;
	alm->enabled = enabled;
	alm->pending = pending;
	return 0;
}

static int t2_rtc_set_alarm(struct device *dev, struct rtc_wkalrm *alm)
{
	struct rtc_time norm;
	struct titan2_rtc_tm raw;
	time64_t target;
	int ret = rtc_valid_tm(&alm->time);

	if (ret)
		return ret;
	target = rtc_tm_to_time64(&alm->time);
	rtc_time64_to_tm(target, &norm);
	raw.tm_sec = norm.tm_sec;
	raw.tm_min = norm.tm_min;
	raw.tm_hour = norm.tm_hour;
	raw.tm_mday = norm.tm_mday;
	raw.tm_wday = norm.tm_wday;
	raw.tm_mon = norm.tm_mon;
	raw.tm_year = norm.tm_year;

	mutex_lock(&rtc_op_lock);
	ret = titan2_rtc_set_alarm(&mt6685_io, &raw, alm->enabled);
	if (!ret) {
		if (alm->enabled) {
			schedule_alarm_check_locked(target);
		} else {
			alarm_armed = false;
			cancel_delayed_work(&alarm_work);
		}
	}
	mutex_unlock(&rtc_op_lock);
	return ret;
}

static int t2_rtc_alarm_irq_enable(struct device *dev, unsigned int enabled)
{
	struct titan2_rtc_tm raw;
	struct rtc_time tm;
	bool cur_en = false, cur_pend = false;
	int ret;

	mutex_lock(&rtc_op_lock);
	ret = titan2_rtc_alarm_irq_enable(&mt6685_io, !!enabled);
	if (!ret) {
		if (enabled) {
			if (!titan2_rtc_read_alarm(&mt6685_io, &raw, &cur_en, &cur_pend) &&
			    !raw_to_rtc_tm(&raw, &tm))
				schedule_alarm_check_locked(rtc_tm_to_time64(&tm));
		} else {
			alarm_armed = false;
			cancel_delayed_work(&alarm_work);
		}
	}
	mutex_unlock(&rtc_op_lock);
	return ret;
}

static const struct rtc_class_ops t2_rtc_ops = {
	.read_time = t2_rtc_read_time,
	.set_time = t2_rtc_set_time,
	.read_alarm = t2_rtc_read_alarm,
	.set_alarm = t2_rtc_set_alarm,
	.alarm_irq_enable = t2_rtc_alarm_irq_enable,
};

static int find_controller(void)
{
	struct device_node *np = of_find_node_by_path(CONTROLLER_PATH);

	controller = np ? of_find_device_by_node(np) : NULL;
	of_node_put(np);
	if (!controller) {
		pr_err("no device for SPMI controller %s\n", CONTROLLER_PATH);
		return -ENODEV;
	}
	cap2 = platform_get_drvdata(controller);
	if (controller->dev.driver &&
	    !strcmp(controller->dev.driver->name, CONTROLLER_DRIVER) &&
	    cap2 && cap2->io_context == cap2)
		return 0;
	pr_err("SPMI controller is not expected %s\n", CONTROLLER_DRIVER);
	put_device(&controller->dev);
	controller = NULL;
	return -ENODEV;
}

static int t2_rtc_probe(struct platform_device *pdev)
{
	struct rtc_device *rtc;
	struct rtc_time min_tm = { .tm_year = 70, .tm_mon = 0, .tm_mday = 1 };
	struct rtc_time max_tm = {
		.tm_year = 195, .tm_mon = 11, .tm_mday = 31,
		.tm_hour = 23, .tm_min = 59, .tm_sec = 59,
	};
	struct rtc_time now;
	int ret;

	device_init_wakeup(&pdev->dev, true);
	rtc = devm_rtc_allocate_device(&pdev->dev);
	if (IS_ERR(rtc))
		return PTR_ERR(rtc);
	rtc->ops = &t2_rtc_ops;
	rtc->range_min = rtc_tm_to_time64(&min_tm);
	rtc->range_max = rtc_tm_to_time64(&max_tm);
	g_rtc = rtc;
	ret = devm_rtc_register_device(rtc);
	if (ret) {
		g_rtc = NULL;
		return ret;
	}
	if (!t2_rtc_read_time(&pdev->dev, &now))
		pr_info("registered RTC with alarm support; hardware time %ptR UTC\n", &now);
	return 0;
}

static void t2_rtc_remove(struct platform_device *pdev)
{
	mutex_lock(&rtc_op_lock);
	alarm_armed = false;
	mutex_unlock(&rtc_op_lock);
	cancel_delayed_work_sync(&alarm_work);
	g_rtc = NULL;
}

static struct platform_driver t2_rtc_driver = {
	.probe = t2_rtc_probe,
	.remove = t2_rtc_remove,
	.driver = {
		.name = "titan2-mt6685-rtc",
	},
};

static int __init titan2_rtc_init(void)
{
	u8 hwcid_l = 0, hwcid_h = 0, ana_id = 0, dig_id = 0, ckpdn = 0;
	int ret;

	if (!right_device())
		return -ENODEV;
	ret = find_controller();
	if (ret)
		return ret;

	ret = pmif_transact(MT6685_HWCID_L, false, 0, &hwcid_l) ?:
	      pmif_transact(MT6685_HWCID_H, false, 0, &hwcid_h) ?:
	      pmif_transact(MT6685_RTC_BASE + MT6685_RTC_ANA_ID, false, 0, &ana_id) ?:
	      pmif_transact(MT6685_RTC_BASE + MT6685_RTC_DIG_ID, false, 0, &dig_id) ?:
	      pmif_transact(MT6685_SCK_TOP_CKPDN_CON0_L, false, 0, &ckpdn);
	if (ret)
		goto err_put;
	pr_info("MT6685 HWCID %02x%02x, RTC ANA/DIG %02x/%02x, SCK_CKPDN %02x\n",
		hwcid_h, hwcid_l, ana_id, dig_id, ckpdn);
	if (hwcid_l == 0x00 && hwcid_h == 0x00) {
		pr_err("MT6685 returned zero HWCID\n");
		ret = -ENODEV;
		goto err_put;
	}

	ret = platform_driver_register(&t2_rtc_driver);
	if (ret)
		goto err_put;

	rtc_pdev = platform_device_register_simple("titan2-mt6685-rtc",
						   PLATFORM_DEVID_NONE, NULL, 0);
	if (IS_ERR(rtc_pdev)) {
		ret = PTR_ERR(rtc_pdev);
		rtc_pdev = NULL;
		platform_driver_unregister(&t2_rtc_driver);
		goto err_put;
	}
	return 0;

err_put:
	put_device(&controller->dev);
	controller = NULL;
	return ret;
}

static void __exit titan2_rtc_exit(void)
{
	platform_device_unregister(rtc_pdev);
	platform_driver_unregister(&t2_rtc_driver);
	put_device(&controller->dev);
}

module_init(titan2_rtc_init);
module_exit(titan2_rtc_exit);

MODULE_DESCRIPTION("Titan 2: MT6685 hardware RTC and alarm over shared PMIF channel");
MODULE_LICENSE("GPL");
