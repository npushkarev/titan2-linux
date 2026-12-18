// SPDX-License-Identifier: GPL-2.0-only
/*
 * Read, and on request enable, the MT6369 VTP rail of the Titan 2 front touch controller.
 *
 * The running kernel's SPMI controller has no driver for this rail: its read list leaves these
 * registers out and it refuses writes. This module uses the same PMIF software channel under the
 * built-in controller's own cap2->lock (identical to titan2-power-key and titan2-mt6685-rtc), so
 * concurrent PMIC reads and writes cannot collide. Stock Android enables this rail at 2.8 V in its
 * touch driver, and the device tree names no other consumer. It stays on until the next power
 * cycle.
 *
 * Do not take the controller's device lock here: titan2-mt6363-ufs-inherited treats a failed
 * trylock on it as a permanent fault. enable=0 only reads. enable=1 selects 2.8 V and then turns
 * the rail on.
 */
#define pr_fmt(fmt) "titan2-touch-rail: " fmt

#include <linux/delay.h>
#include <linux/io.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/of_platform.h>
#include <linux/platform_device.h>
#include <linux/spinlock.h>
#include <linux/string.h>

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

#define SID_MT6369 5
#define REG_SWCID 0x000b
#define SWCID_MT6369 0x69
#define REG_VTP_EN 0x1c15
#define VTP_EN_BIT BIT(0)
#define REG_VTP_VOCAL 0x1da4
#define REG_VTP_VOSEL 0x1da5
#define VTP_VOSEL_MASK 0xf
#define VTP_VOSEL_2V8 9 /* ldo_volt_table2 in the vendor mt6369-regulator.c */
#define VTP_RAMP_US 1000

/* Exact head of struct cap2_ram in drivers/spmi/spmi-mtk-pmif-cap2-vusb-ram.c (R87/R89). */
struct cap2_ram_view {
	void __iomem *pmif;
	void __iomem *master;
	raw_spinlock_t lock;
	struct {
		int fault;
		bool submitted;
		bool own_valid;
	} state;
	void *io_context; /* Points back at the struct, checking this layout at load. */
};

static bool enable;
module_param(enable, bool, 0444);
MODULE_PARM_DESC(enable, "Turn the VTP rail on at 2.8 V");

static struct cap2_ram_view *cap2;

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

static int pmic_transact(u16 addr, bool write, u8 value, u8 *out)
{
	unsigned long flags;
	int ret;

	raw_spin_lock_irqsave(&cap2->lock, flags);
	ret = cap2->state.fault ?: wait_fsm(FSM_IDLE, true);
	if (!ret && (readl(cap2->master + MASTER_STA) & MASTER_BUSY))
		ret = -EBUSY;
	if (!ret) {
		if (write) {
			writel(value, cap2->pmif + PMIF_WDATA);
			writel(ACC_EXT_LONG | ACC_WRITE | (SID_MT6369 << 24) | addr,
			       cap2->pmif + PMIF_ACC);
			ret = wait_fsm(FSM_IDLE, false);
		} else {
			writel(ACC_EXT_LONG | (SID_MT6369 << 24) | addr, cap2->pmif + PMIF_ACC);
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
	}
	raw_spin_unlock_irqrestore(&cap2->lock, flags);
	return ret;
}

static int pmic_read(u16 addr, u8 *out)
{
	return pmic_transact(addr, false, 0, out);
}

static int pmic_write(u16 addr, u8 value)
{
	return pmic_transact(addr, true, value, NULL);
}

static int read_rail(u8 *en, u8 *vocal, u8 *vosel)
{
	return pmic_read(REG_VTP_EN, en) ?: pmic_read(REG_VTP_VOCAL, vocal) ?:
	       pmic_read(REG_VTP_VOSEL, vosel);
}

static int turn_on(u8 en, u8 vosel)
{
	int ret = 0;

	if ((vosel & VTP_VOSEL_MASK) != VTP_VOSEL_2V8)
		ret = pmic_write(REG_VTP_VOSEL, (vosel & ~VTP_VOSEL_MASK) | VTP_VOSEL_2V8);
	if (!ret && !(en & VTP_EN_BIT)) {
		ret = pmic_write(REG_VTP_EN, en | VTP_EN_BIT);
		if (!ret)
			usleep_range(VTP_RAMP_US, VTP_RAMP_US + 500);
	}
	return ret;
}

static struct platform_device *find_controller(void)
{
	struct device_node *node = of_find_node_by_path(CONTROLLER_PATH);
	struct platform_device *controller = node ? of_find_device_by_node(node) : NULL;

	of_node_put(node);
	if (!controller)
		return NULL;
	cap2 = platform_get_drvdata(controller);
	if (controller->dev.driver && !strcmp(controller->dev.driver->name, CONTROLLER_DRIVER) &&
	    cap2 && cap2->io_context == cap2)
		return controller;
	pr_err("the SPMI controller is not the expected built-in driver\n");
	cap2 = NULL;
	put_device(&controller->dev);
	return NULL;
}

static int __init touch_rail_init(void)
{
	struct platform_device *controller;
	u8 id = 0, en = 0, vocal = 0, vosel = 0;
	int ret;

	if (!right_device()) {
		pr_err("device serial does not match %s\n",
		       expected_serial[0] ? expected_serial : TITAN2_SERIAL_PREFIX);
		return -ENODEV;
	}
	controller = find_controller();
	if (!controller)
		return -ENODEV;
	ret = pmic_read(REG_SWCID, &id);
	if (!ret && id != SWCID_MT6369) {
		pr_err("unexpected PMIC id %02x\n", id);
		ret = -ENODEV;
	}
	if (!ret)
		ret = read_rail(&en, &vocal, &vosel);
	if (!ret) {
		pr_info("before: VTP enable %02x, vocal %02x, vosel %02x\n", en, vocal, vosel);
		if (enable) {
			ret = turn_on(en, vosel) ?: read_rail(&en, &vocal, &vosel);
			if (!ret)
				pr_info("after: VTP enable %02x, vocal %02x, vosel %02x\n",
					en, vocal, vosel);
		}
	}
	cap2 = NULL;
	put_device(&controller->dev);
	if (ret)
		pr_err("failed: %d\n", ret);
	return ret;
}

static void __exit touch_rail_exit(void)
{
}

module_init(touch_rail_init);
module_exit(touch_rail_exit);

MODULE_DESCRIPTION("Read or enable the Titan 2 touch rail, MT6369 VTP");
MODULE_LICENSE("GPL");
