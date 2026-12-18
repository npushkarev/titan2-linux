// SPDX-License-Identifier: GPL-2.0-only
/*
 * Titan 2 power key on the MT6363 PMIC, polled through PMIF. Reports KEY_POWER.
 *
 * The key's interrupt needs PMIC writes, and the running kernel's SPMI controller refuses writes
 * and leaves this register off its read list. So this module reads the register itself, on the
 * software channel the controller uses and under the controller's own lock, which keeps the two
 * from overlapping. The only command it can send is an extended read: it never writes to the PMIC.
 *
 * Load it after titan2-touch-rail has gone: that module uses the same channel without the lock.
 * Do not take the controller's device lock here: titan2-mt6363-ufs-inherited treats a failed
 * trylock on it as a permanent fault.
 *
 * Holding the key is not a function of this module. The event stream only says pressed, then
 * released, with no repeats. Separately, the PMIC acts by itself on a long hold when STRUP_CON11
 * bit 2 is set, with no notice to Linux, so filesystems are not synced. Polling can neither cause
 * nor stop that. Nothing on this kernel programs those bits. Load with describe=1 to print them.
 * The hold time and whether it restarts or powers off have not been measured on this phone.
 */
#define pr_fmt(fmt) "titan2-power-key: " fmt

#include <linux/delay.h>
#include <linux/input.h>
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

#define CONTROLLER_PATH "/soc/spmi@1cc04000"
#define CONTROLLER_DRIVER "titan2-cap2-vusb-prepowered-ram"

#define PMIF_INF_EN 0x024
#define PMIF_ARB_EN 0x150
#define PMIF_IRQ_FLAG(bank) (0x428 + (bank) * 0x10)
#define PMIF_SWINF_STA(channel) (0x828 + (channel) * 0x40)
#define PMIF_ACC 0x880
#define PMIF_RDATA 0x894
#define PMIF_VLDCLR 0x8a4
#define PMIF_STA PMIF_SWINF_STA(2)
#define PMIF_FSM(sta) (((sta) >> 1) & 7)
#define FSM_IDLE 0
#define FSM_VALID 6
#define ACC_EXT_LONG_READ (3U << 30)
#define MASTER_STA 0x008
#define MASTER_BUSY BIT(0)
#define WAIT_US 10
#define TIMEOUT_US 10000

#define SID_MT6363 4
#define REG_SWCID 0x000b
#define SWCID_MT6363 0x63
#define REG_TOPSTATUS 0x001e
#define TOPSTATUS_PWRKEY BIT(1) /* Clear while pressed, as the bootloader reads it. */
#define REG_PSC_INT_EN 0x090f
#define REG_PSC_INT_STATUS 0x091b
#define REG_STRUP_CON11 0x0a0e
#define STRUP_CON11_PWRKEY_RST BIT(2)
#define REG_STRUP_CON12 0x0a0f

#define POLL_MS 50

/*
 * The start of struct cap2_ram in drivers/spmi/spmi-mtk-pmif-cap2-vusb-ram.c, which is private to
 * that file and the same in R87 and R89. Its lock covers each whole transaction of the controller.
 */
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

static unsigned int polls, presses, errors;
static unsigned char status;
static bool describe;
module_param(describe, bool, 0444);
MODULE_PARM_DESC(describe, "Print the hold settings and key interrupt registers at load");
module_param(polls, uint, 0444);
MODULE_PARM_DESC(polls, "Successful reads of the key status");
module_param(presses, uint, 0444);
MODULE_PARM_DESC(presses, "Key presses reported");
module_param(errors, uint, 0444);
MODULE_PARM_DESC(errors, "Failed reads of the key status");
module_param(status, byte, 0444);
MODULE_PARM_DESC(status, "Last TOPSTATUS value, bit 1 clear while pressed");

static struct platform_device *controller;
static struct cap2_ram_view *cap2;
static struct input_dev *input;
static bool armed, stopped;

static int events_clean(void)
{
	unsigned int bank;

	for (bank = 0; bank < 5; bank++)
		if (readl(cap2->pmif + PMIF_IRQ_FLAG(bank)))
			return -EIO;
	return 0;
}

/*
 * A flag is checked on every step and a result already waiting belongs to
 * another caller, matching the built-in PMIF driver.
 */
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

/*
 * Mirrors cap2_read_swc() in drivers/spmi/pmif-cap2-ram-read.h without latching
 * a failure in the kernel's state. Once a request is out, a failure can leave
 * the channel busy, so *abandon tells the poll to stop.
 */
static int pmic_read(u16 addr, u8 *out, bool *abandon)
{
	unsigned long flags;
	int ret;

	raw_spin_lock_irqsave(&cap2->lock, flags);
	ret = cap2->state.fault ?: wait_fsm(FSM_IDLE, true);
	if (!ret && (readl(cap2->master + MASTER_STA) & MASTER_BUSY))
		ret = -EBUSY;
	if (!ret) {
		*abandon = true;
		writel(ACC_EXT_LONG_READ | (SID_MT6363 << 24) | addr, cap2->pmif + PMIF_ACC);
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
		if (!ret)
			*abandon = false;
	}
	raw_spin_unlock_irqrestore(&cap2->lock, flags);
	return ret;
}

static void power_key_poll(struct input_dev *dev)
{
	bool abandon = false, pressed;
	u8 value;
	int ret;

	if (stopped)
		return;
	ret = pmic_read(REG_TOPSTATUS, &value, &abandon);
	if (ret) {
		/* The key keeps its state: a failed read during a hold is not a release. */
		errors++;
		pr_err_once("key status read failed: %d\n", ret);
		stopped = abandon;
		return;
	}
	polls++;
	status = value;
	pressed = !(value & TOPSTATUS_PWRKEY);
	/* A key that reads as held from the start counts only after one release. */
	armed |= !pressed;
	pressed &= armed;
	if (pressed && !test_bit(KEY_POWER, dev->key))
		presses++;
	input_report_key(dev, KEY_POWER, pressed);
	input_sync(dev);
}

static int find_controller(void)
{
	struct device_node *node = of_find_node_by_path(CONTROLLER_PATH);

	controller = node ? of_find_device_by_node(node) : NULL;
	of_node_put(node);
	if (!controller)
		return -ENODEV;
	cap2 = platform_get_drvdata(controller);
	if (controller->dev.driver && !strcmp(controller->dev.driver->name, CONTROLLER_DRIVER) &&
	    cap2 && cap2->io_context == cap2)
		return 0;
	pr_err("the SPMI controller is not the expected built-in driver\n");
	put_device(&controller->dev);
	return -ENODEV;
}

static int read_and_report(void)
{
	u8 id = 0, top = 0, con11 = 0, con12 = 0, int_en = 0, int_status = 0;
	bool abandon = false;
	int ret;

	ret = pmic_read(REG_SWCID, &id, &abandon);
	if (!ret && id != SWCID_MT6363) {
		pr_err("unexpected PMIC id %02x\n", id);
		ret = -ENODEV;
	}
	ret = ret ?: pmic_read(REG_TOPSTATUS, &top, &abandon);
	if (ret) {
		pr_err("cannot read the PMIC: %d\n", ret);
		return ret;
	}
	status = top;
	pr_info("MT6363 id %02x, status %02x, key %s\n", id, top,
		top & TOPSTATUS_PWRKEY ? "released" : "pressed");
	if (!describe)
		return 0;
	ret = pmic_read(REG_STRUP_CON11, &con11, &abandon) ?:
	      pmic_read(REG_STRUP_CON12, &con12, &abandon) ?:
	      pmic_read(REG_PSC_INT_EN, &int_en, &abandon) ?:
	      pmic_read(REG_PSC_INT_STATUS, &int_status, &abandon);
	if (ret) {
		pr_err("cannot read the hold settings: %d\n", ret);
		return ret;
	}
	pr_info("long press action %s, time code %d, mode %d (0a0e=%02x 0a0f=%02x)\n",
		con11 & STRUP_CON11_PWRKEY_RST ? "on" : "off", con12 >> 6, (con12 >> 4) & 3, con11,
		con12);
	pr_info("key irq en=%02x st=%02x; PMIF inf=%08x arb=%08x sta=%08x %08x %08x %08x\n",
		int_en, int_status, readl(cap2->pmif + PMIF_INF_EN),
		readl(cap2->pmif + PMIF_ARB_EN),
		readl(cap2->pmif + PMIF_SWINF_STA(0)), readl(cap2->pmif + PMIF_SWINF_STA(1)),
		readl(cap2->pmif + PMIF_SWINF_STA(2)), readl(cap2->pmif + PMIF_SWINF_STA(3)));
	return 0;
}

static int __init power_key_init(void)
{
	int ret = find_controller();

	if (ret)
		return ret;
	ret = read_and_report();
	if (ret)
		goto put;
	input = input_allocate_device();
	if (!input) {
		ret = -ENOMEM;
		goto put;
	}
	input->name = "titan2-power-key";
	input->phys = "mt6363/input0";
	input->id.bustype = BUS_HOST;
	input_set_capability(input, EV_KEY, KEY_POWER);
	/*
	 * The input core polls while the device is open, and the VT keyboard
	 * handler opens it immediately.
	 */
	ret = input_setup_polling(input, power_key_poll);
	if (ret)
		goto free;
	input_set_poll_interval(input, POLL_MS);
	ret = input_register_device(input);
	if (ret)
		goto free;
	return 0;
free:
	input_free_device(input);
put:
	put_device(&controller->dev);
	return ret;
}

static void __exit power_key_exit(void)
{
	input_unregister_device(input);
	put_device(&controller->dev);
}

module_init(power_key_init);
module_exit(power_key_exit);

MODULE_DESCRIPTION("Titan 2 power key, read from the MT6363 by polling");
MODULE_LICENSE("GPL");
