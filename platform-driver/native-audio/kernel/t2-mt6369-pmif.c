// SPDX-License-Identifier: GPL-2.0-only
/*
 * Titan 2: the path from the MT6369 codec driver to the PMIC, and the audio clock on the MT6685.
 *
 * The kernel's SPMI controller refuses writes and has no driver for these PMICs. The vendor codec driver wants a regmap
 * on its parent device. So this makes that parent and a codec child, and carries each access on PMIF software channel 2
 * under the controller's own lock, which also serves titan2-power-key and the kernel's own reads. A failure after a
 * request has gone out can leave the channel busy, and the kernel's next read would turn that into a fault for the whole
 * boot, so any such failure stops all further access here until the module is reloaded.
 *
 * These PMICs also carry system rails and the RF clocks. Writes are limited to the codec's own registers and the pads it
 * uses on the MT6369, and to the one audio clock register on the MT6685. The list came from a scan of the codec driver's
 * writes. There is no way around it from a debug file.
 *
 * The vibration motor hangs on the MT6369's VIBR rail, so its switch is here too, as the LED class device that Lomiri's
 * haptics service looks for. A pulse has a hard limit, and the motor stops when the module goes.
 */
#define pr_fmt(fmt) "titan2-mt6369-pmif: " fmt

#include <linux/delay.h>
#include <linux/io.h>
#include <linux/leds.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/of_platform.h>
#include <linux/platform_device.h>
#include <linux/regmap.h>
#include <linux/spinlock.h>
#include <linux/string.h>
#include <linux/workqueue.h>

#ifndef CONFIG_TITAN2_MT6369_VUSB_PREPOWERED_RAM
#error "This module shares the lock of the Titan 2 CAP2 SPMI controller"
#endif

#define CONTROLLER_PATH "/soc/spmi@1cc04000"
#define CONTROLLER_DRIVER "titan2-cap2-vusb-prepowered-ram"
#define PMIC_PATH "/soc/spmi@1cc04000/second_pmic@5"
#define CODEC_NAME "mt6369-sound"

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

#define SID_MT6369 5
#define SID_MT6685 9
#define REG_SWCID 0x000b
#define SWCID_MT6369 0x69
#define MAX_REGISTER 0x3fff

/* MT6685_DCXO_EXTBUF5_CW0: XO_BBCK5, the codec's 26 MHz. */
#define REG_BBCK5 0x079e
#define BBCK5_MODE_MASK 0x3
#define BBCK5_EN_M BIT(2)

/* The MT6369's VIBR rail, at the lowest voltage the device tree allows the motor. */
#define REG_VIBR_EN 0x1bc1
#define VIBR_EN_BIT BIT(0)
#define REG_VIBR_VOSEL 0x1d99
#define VIBR_VOSEL_MASK 0xf
#define VIBR_VOSEL_2V8 9 /* ldo_volt_table2 in the vendor mt6369-regulator.c */
#define VIBR_MAX_MS 10000

/* The start of struct cap2_ram in spmi-mtk-pmif-cap2-vusb-ram.c, as in titan2-power-key. */
struct cap2_ram_view {
	void __iomem *pmif;
	void __iomem *master;
	raw_spinlock_t lock;
	struct {
		int fault;
		bool submitted;
		bool own_valid;
	} state;
	void *io_context; /* Points back at the struct, which checks this layout at load. */
};

static struct platform_device *controller, *parent, *codec;
static struct cap2_ram_view *cap2;
static bool stopped;
static unsigned int writes, reads, refused;
module_param(writes, uint, 0444);
module_param(reads, uint, 0444);
module_param(refused, uint, 0444);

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

static int transact(u8 sid, u16 addr, bool write, u8 value, u8 *out)
{
	unsigned long flags;
	bool abandon = false;
	int ret;

	if (READ_ONCE(stopped))
		return -EIO;
	raw_spin_lock_irqsave(&cap2->lock, flags);
	ret = cap2->state.fault ?: wait_fsm(FSM_IDLE, true);
	if (!ret && (readl(cap2->master + MASTER_STA) & MASTER_BUSY))
		ret = -EBUSY;
	if (!ret) {
		abandon = true;
		if (write) {
			writel(value, cap2->pmif + PMIF_WDATA);
			writel(ACC_EXT_LONG | ACC_WRITE | (sid << 24) | addr, cap2->pmif + PMIF_ACC);
			ret = wait_fsm(FSM_IDLE, false);
		} else {
			writel(ACC_EXT_LONG | (sid << 24) | addr, cap2->pmif + PMIF_ACC);
			ret = wait_fsm(FSM_VALID, false);
			if (!ret) {
				*out = readl(cap2->pmif + PMIF_RDATA) & 0xff;
				ret = events_clean();
			}
			/* A new flag forbids clearing the result. */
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
		pr_err("access to %d:%04x failed with a request out: %d. Stopping here\n", sid, addr, ret);
	}
	return ret;
}

static bool codec_may_write(unsigned int reg)
{
	return (reg >= 0x0023 && reg <= 0x002d) || (reg >= 0x00c7 && reg <= 0x00d3) ||
	       (reg >= 0x2300 && reg <= 0x27ff);
}

static int regmap_read_one(void *context, unsigned int reg, unsigned int *value)
{
	u8 out = 0;
	int ret = transact(SID_MT6369, reg, false, 0, &out);

	if (!ret) {
		*value = out;
		reads++;
	}
	return ret;
}

static int regmap_write_one(void *context, unsigned int reg, unsigned int value)
{
	int ret;

	if (!codec_may_write(reg)) {
		refused++;
		pr_warn_ratelimited("refused a write to %04x\n", reg);
		return -EPERM;
	}
	ret = transact(SID_MT6369, reg, true, value, NULL);
	if (!ret)
		writes++;
	return ret;
}

static const struct regmap_config codec_regmap = {
	.name = "t2-mt6369-audio",
	.reg_bits = 16,
	.val_bits = 8,
	.max_register = MAX_REGISTER,
	.reg_read = regmap_read_one,
	.reg_write = regmap_write_one,
	.cache_type = REGCACHE_NONE,
};

static DEFINE_MUTEX(clock_lock);

static void update_bbck5(u8 mask, u8 bits)
{
	u8 value = 0;

	mutex_lock(&clock_lock);
	if (!transact(SID_MT6685, REG_BBCK5, false, 0, &value) &&
	    (value & mask) != bits)
		transact(SID_MT6685, REG_BBCK5, true, (value & ~mask) | bits, NULL);
	mutex_unlock(&clock_lock);
}

/* The two functions of the vendor's mt6685-audclk, whose parent does not exist on this kernel. */
void mt6685_set_dcxo_mode(unsigned int mode)
{
	update_bbck5(BBCK5_MODE_MASK, mode & BBCK5_MODE_MASK);
}
EXPORT_SYMBOL(mt6685_set_dcxo_mode);

void mt6685_set_dcxo(bool enable)
{
	update_bbck5(BBCK5_EN_M, enable ? BBCK5_EN_M : 0);
	if (enable)
		usleep_range(400, 420);
}
EXPORT_SYMBOL(mt6685_set_dcxo);

static DEFINE_MUTEX(motor_lock);
static unsigned int motor_ms = 200;
static bool motor_on;

static void motor_set(bool on)
{
	u8 value = 0;

	mutex_lock(&motor_lock);
	if (motor_on != on && !transact(SID_MT6369, REG_VIBR_EN, false, 0, &value) &&
	    !transact(SID_MT6369, REG_VIBR_EN, true, on ? value | VIBR_EN_BIT : value & ~VIBR_EN_BIT, NULL))
		motor_on = on;
	mutex_unlock(&motor_lock);
}

static void motor_stop_work(struct work_struct *work)
{
	motor_set(false);
}
static DECLARE_DELAYED_WORK(motor_stop, motor_stop_work);

/* The three files of Android's LED vibrator, which hfd-service writes: duration, then state, then activate. */
static ssize_t duration_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	return sysfs_emit(buf, "%u\n", READ_ONCE(motor_ms));
}

static ssize_t duration_store(struct device *dev, struct device_attribute *attr, const char *buf, size_t count)
{
	unsigned int value;
	int ret = kstrtouint(buf, 10, &value);

	if (ret)
		return ret;
	WRITE_ONCE(motor_ms, min_t(unsigned int, value, VIBR_MAX_MS));
	return count;
}
static DEVICE_ATTR_RW(duration);

static ssize_t state_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	return sysfs_emit(buf, "%d\n", READ_ONCE(motor_on));
}

static ssize_t state_store(struct device *dev, struct device_attribute *attr, const char *buf, size_t count)
{
	return count;
}
static DEVICE_ATTR_RW(state);

static ssize_t activate_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	return sysfs_emit(buf, "%d\n", READ_ONCE(motor_on));
}

static ssize_t activate_store(struct device *dev, struct device_attribute *attr, const char *buf, size_t count)
{
	unsigned int value;
	int ret = kstrtouint(buf, 10, &value);

	if (ret)
		return ret;
	if (value && READ_ONCE(motor_ms)) {
		motor_set(true);
		mod_delayed_work(system_wq, &motor_stop, msecs_to_jiffies(READ_ONCE(motor_ms)));
	} else {
		cancel_delayed_work(&motor_stop);
		motor_set(false);
	}
	return count;
}
static DEVICE_ATTR_RW(activate);

static struct attribute *motor_attrs[] = {
	&dev_attr_duration.attr,
	&dev_attr_state.attr,
	&dev_attr_activate.attr,
	NULL,
};
ATTRIBUTE_GROUPS(motor);

static enum led_brightness motor_get(struct led_classdev *led)
{
	return READ_ONCE(motor_on) ? LED_FULL : LED_OFF;
}

static void motor_brightness(struct led_classdev *led, enum led_brightness value)
{
}

static struct led_classdev motor_led = {
	.name = "vibrator",
	.max_brightness = 1,
	.brightness_get = motor_get,
	.brightness_set = motor_brightness,
	.groups = motor_groups,
};

/* A failure here costs the motor only: sound does not need it. */
static void motor_init(void)
{
	u8 value = 0;
	int ret;

	ret = transact(SID_MT6369, REG_VIBR_VOSEL, false, 0, &value);
	if (!ret && (value & VIBR_VOSEL_MASK) != VIBR_VOSEL_2V8)
		ret = transact(SID_MT6369, REG_VIBR_VOSEL, true, (value & ~VIBR_VOSEL_MASK) | VIBR_VOSEL_2V8, NULL);
	ret = ret ?: led_classdev_register(&parent->dev, &motor_led);
	if (ret) {
		pr_warn("no vibration: %d\n", ret);
		motor_led.dev = NULL;
	}
}

static int find_controller(void)
{
	struct device_node *np = of_find_node_by_path(CONTROLLER_PATH);

	controller = np ? of_find_device_by_node(np) : NULL;
	of_node_put(np);
	if (!controller) {
		pr_err("no device for the SPMI controller\n");
		return -ENODEV;
	}
	cap2 = platform_get_drvdata(controller);
	if (controller->dev.driver && !strcmp(controller->dev.driver->name, CONTROLLER_DRIVER) &&
	    cap2 && cap2->io_context == cap2)
		return 0;
	pr_err("the SPMI controller is not the expected built-in driver\n");
	put_device(&controller->dev);
	return -ENODEV;
}

static int __init pmif_init(void)
{
	struct platform_device_info info = { .name = CODEC_NAME, .id = PLATFORM_DEVID_NONE };
	struct device_node *np;
	struct regmap *map;
	u8 id = 0, vaud = 0, clock = 0;
	int ret = find_controller();

	if (ret)
		return ret;
	ret = transact(SID_MT6369, REG_SWCID, false, 0, &id);
	if (!ret && id != SWCID_MT6369) {
		pr_err("unexpected PMIC id %02x\n", id);
		ret = -ENODEV;
	}
	ret = ret ?: transact(SID_MT6369, 0x1c31, false, 0, &vaud) ?:
	      transact(SID_MT6685, REG_BBCK5, false, 0, &clock);
	if (ret)
		goto put;
	pr_info("MT6369 id %02x, VAUD28 enable %02x, MT6685 BBCK5 %02x\n", id, vaud, clock);

	np = of_find_node_by_path(PMIC_PATH);
	if (!np) {
		ret = -ENODEV;
		goto put;
	}
	parent = platform_device_alloc("t2-mt6369-pmif", PLATFORM_DEVID_NONE);
	if (!parent) {
		of_node_put(np);
		ret = -ENOMEM;
		goto put;
	}
	parent->dev.of_node = np;
	ret = platform_device_add(parent);
	if (ret)
		goto free_parent;
	map = devm_regmap_init(&parent->dev, NULL, NULL, &codec_regmap);
	if (IS_ERR(map)) {
		ret = PTR_ERR(map);
		goto del_parent;
	}
	info.parent = &parent->dev;
	codec = platform_device_register_full(&info);
	if (IS_ERR(codec)) {
		ret = PTR_ERR(codec);
		goto del_parent;
	}
	motor_init();
	return 0;
del_parent:
	platform_device_del(parent);
free_parent:
	of_node_put(parent->dev.of_node);
	platform_device_put(parent);
put:
	put_device(&controller->dev);
	return ret;
}

static void __exit pmif_exit(void)
{
	struct device_node *np = parent->dev.of_node;

	if (motor_led.dev)
		led_classdev_unregister(&motor_led);
	cancel_delayed_work_sync(&motor_stop);
	motor_set(false);
	platform_device_unregister(codec);
	platform_device_unregister(parent);
	of_node_put(np);
	put_device(&controller->dev);
}

module_init(pmif_init);
module_exit(pmif_exit);

MODULE_DESCRIPTION("Titan 2: MT6369 codec registers and MT6685 audio clock through PMIF");
MODULE_LICENSE("GPL");
