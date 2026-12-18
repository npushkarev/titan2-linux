// SPDX-License-Identifier: GPL-2.0-only
/*
 * Titan 2: the modem's power domain, owned by this stack.
 *
 * The device tree gives mddriver power-domains = <&scpsys 0>, and R89's provider fills only the USB
 * slot, so a driver bound to it would wait forever. dev_pm_domain_attach() leaves a device alone
 * that already has a domain, so this adds one before the driver registers.
 *
 * The sequence is scpsys_md_power_on() and scpsys_md_power_off() in the vendor's mtk-scpsys.c, with
 * its MT6878 data: PWR_CON 0xe00, external buck isolation 0xf24 bits 1:0, no reset bit, three bus
 * protection steps. LK leaves the modem on, which the survey measured: PWR_ACK set, isolation clear,
 * MD bus protection clear. The vendor's first start powers it off and on again.
 */
#include <linux/bits.h>
#include <linux/io.h>
#include <linux/iopoll.h>
#include <linux/of.h>
#include <linux/of_platform.h>
#include <linux/platform_device.h>
#include <linux/pm_domain.h>
#include <linux/printk.h>

#define SPM_BASE	0x1c001000
#define PWR_CON		0xe00
#define PWR_ON		BIT(2)
#define PWR_ACK		BIT(30)
#define EXTB_ISO	0xf24
#define EXTB_ISO_BITS	0x3

#define POLL_US		10
#define TIMEOUT_US	USEC_PER_SEC

struct bus_step {
	phys_addr_t base;
	u32 set, clr, en, sta, mask;
};

/* In the order the vendor table lists them: on enables in this order, off disables in reverse. */
static const struct bus_step steps[] = {
	{ 0x10001000, 0xc54, 0xc58, 0xc50, 0xc5c, BIT(9) },
	{ 0x10001000, 0xc44, 0xc48, 0xc40, 0xc4c, BIT(11) },
	{ 0x10270000, 0x084, 0x088, 0x080, 0x08c, BIT(6) | BIT(7) },
};

static void __iomem *spm;

static int bus_protect_on(const struct bus_step *s)
{
	void __iomem *base = ioremap(s->base, 0x1000);
	u32 val;
	int ret;

	if (!base)
		return -ENOMEM;
	writel(s->mask, base + s->set);
	ret = readl_poll_timeout_atomic(base + s->sta, val, (val & s->mask) == s->mask, POLL_US,
					TIMEOUT_US);
	iounmap(base);
	return ret;
}

static int bus_protect_off(const struct bus_step *s)
{
	void __iomem *base = ioremap(s->base, 0x1000);
	u32 val;
	int ret;

	if (!base)
		return -ENOMEM;
	writel(s->mask, base + s->clr);
	ret = readl_poll_timeout_atomic(base + s->sta, val, !(val & s->mask), POLL_US, TIMEOUT_US);
	iounmap(base);
	return ret;
}

int t2_md_power_off(void);
int t2_md_power_on(void);

int t2_md_power_off(void)
{
	u32 val;
	int i, ret;

	pr_info("titan2-md: power off, PWR_CON %08x\n", readl(spm + PWR_CON));
	for (i = 0; i < ARRAY_SIZE(steps); i++) {
		ret = bus_protect_on(&steps[i]);
		if (ret) {
			pr_err("titan2-md: bus protection step %d did not take: %d\n", i, ret);
			return ret;
		}
	}
	writel(readl(spm + PWR_CON) & ~PWR_ON, spm + PWR_CON);
	ret = readl_poll_timeout_atomic(spm + PWR_CON, val, !(val & PWR_ACK), POLL_US, TIMEOUT_US);
	if (ret) {
		pr_err("titan2-md: PWR_ACK stays set: %08x\n", val);
		return ret;
	}
	writel(readl(spm + EXTB_ISO) | EXTB_ISO_BITS, spm + EXTB_ISO);
	return 0;
}

int t2_md_power_on(void)
{
	u32 val;
	int i, ret;

	pr_info("titan2-md: power on, PWR_CON %08x\n", readl(spm + PWR_CON));
	writel(readl(spm + EXTB_ISO) & ~EXTB_ISO_BITS, spm + EXTB_ISO);
	writel(readl(spm + PWR_CON) | PWR_ON, spm + PWR_CON);
	ret = readl_poll_timeout_atomic(spm + PWR_CON, val, val & PWR_ACK, POLL_US, TIMEOUT_US);
	if (ret) {
		pr_err("titan2-md: PWR_ACK stays clear: %08x\n", val);
		return ret;
	}
	for (i = ARRAY_SIZE(steps) - 1; i >= 0; i--) {
		ret = bus_protect_off(&steps[i]);
		if (ret) {
			pr_err("titan2-md: bus protection step %d did not clear: %d\n", i, ret);
			return ret;
		}
	}
	return 0;
}

/*
 * Only there to keep dev_pm_domain_attach() away from the device tree's slot. Runtime PM does not
 * decide when the modem restarts: its first start must power cycle it, whatever runtime PM counts,
 * or the boot request goes to a modem that is not waiting for one. The driver calls the two functions
 * above directly.
 */
static struct generic_pm_domain md_domain = {
	.name = "titan2-md",
};

int t2_md_power_attach(void);

int t2_md_power_attach(void)
{
	struct device_node *np = of_find_compatible_node(NULL, NULL, "mediatek,mddriver");
	struct platform_device *pdev = np ? of_find_device_by_node(np) : NULL;
	u32 con;
	int ret;

	of_node_put(np);
	if (!pdev)
		return -ENODEV;
	spm = ioremap(SPM_BASE, 0x1000);
	if (!spm) {
		ret = -ENOMEM;
		goto put;
	}
	con = readl(spm + PWR_CON);
	if (!(con & PWR_ACK)) {
		/* The vendor's first start expects what LK leaves. A boot without it has not been seen. */
		pr_err("titan2-md: the modem is off (PWR_CON %08x), not what LK leaves\n", con);
		ret = -ENODEV;
		goto put;
	}
	ret = pm_genpd_init(&md_domain, NULL, false);
	if (ret)
		goto put;
	ret = pm_genpd_add_device(&md_domain, &pdev->dev);
	if (ret)
		pr_err("titan2-md: could not add the device to its domain: %d\n", ret);
put:
	put_device(&pdev->dev);
	return ret;
}
