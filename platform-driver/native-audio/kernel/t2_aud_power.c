// SPDX-License-Identifier: GPL-2.0-only
/*
 * Titan 2: the audio block's power, with no clock or domain provider for it in this kernel.
 *
 * The device tree gives the AFE power-domains = <&scpsys 2>, and R89's provider leaves that slot empty, so a driver
 * bound to the device would wait forever. dev_pm_domain_attach() leaves a device alone that already has a domain, so
 * this adds an empty one before the driver registers.
 *
 * LK leaves the block running, as measured: AUDIO_PWR_CON c200000d, the peri bus gates open and both TOP muxes on. The
 * driver gets NULL clocks, which do nothing. So this checks that state and stops if a boot ever differs, because an
 * access to a block with its power or bus clock off can hang the bus. Offsets: mtk-scpsys-mt6878.c, clk-mt6878-peri.c,
 * clk-mt6878.c.
 */
#include <linux/bits.h>
#include <linux/io.h>
#include <linux/of.h>
#include <linux/of_platform.h>
#include <linux/platform_device.h>
#include <linux/pm_domain.h>
#include <linux/printk.h>
#include <linux/sizes.h>

#define SPM_BASE		0x1c001000
#define AUDIO_PWR_CON		0xe18
#define PWR_ACK			BIT(30)
#define PWR_ACK_2ND		BIT(31)
#define PWR_ISO			BIT(1)
#define PWR_RST_B		BIT(0)
#define PWR_ON_MASK		(PWR_ACK | PWR_ACK_2ND | PWR_RST_B)

#define PERAO_BASE		0x11036000
#define PERAO_STA		0x18
#define PERAO_AUDIO_GATES	(BIT(0) | BIT(1) | BIT(2))

#define TOP_BASE		0x10000000
#define CLK_CFG_7		0x80
#define AUD_INTBUS_PDN		BIT(15)
#define CLK_CFG_12		0xd0
#define AUDIO_H_PDN		BIT(23)

#define GPIO_BASE		0x10005000
#define GPIO_MODE_160		0x440
#define GPIO_MODE_168		0x450

#define AFE_BASE		0x11050000
#define AUDIO_TOP_CON0		0x00
#define AUDIO_TOP_CON1		0x04
#define AUDIO_TOP_CON2		0x08
#define AUDIO_TOP_CON3		0x0c
#define AUDIO_TOP_CON4		0x10

static struct generic_pm_domain aud_domain = {
	.name = "titan2-audio",
};

static struct platform_device *afe_device;

static int check_and_open(void)
{
	void __iomem *spm = ioremap(SPM_BASE, SZ_4K);
	void __iomem *perao = ioremap(PERAO_BASE, SZ_4K);
	void __iomem *top = ioremap(TOP_BASE, SZ_4K);
	void __iomem *afe = NULL, *pads;
	u32 power, gates, cfg7, cfg12, con4;
	int ret = -ENODEV;

	if (!spm || !perao || !top) {
		ret = -ENOMEM;
		goto out;
	}
	power = readl(spm + AUDIO_PWR_CON);
	gates = readl(perao + PERAO_STA);
	cfg7 = readl(top + CLK_CFG_7);
	cfg12 = readl(top + CLK_CFG_12);
	if ((power & PWR_ON_MASK) != PWR_ON_MASK || (power & PWR_ISO) || (gates & PERAO_AUDIO_GATES) ||
	    (cfg7 & AUD_INTBUS_PDN) || (cfg12 & AUDIO_H_PDN)) {
		pr_err("titan2-audio: not what LK leaves: power %08x, gates %08x, CFG7 %08x, CFG12 %08x\n",
		       power, gates, cfg7, cfg12);
		goto out;
	}
	afe = ioremap(AFE_BASE, SZ_4K);
	if (!afe) {
		ret = -ENOMEM;
		goto out;
	}
	/*
	 * The driver reads the whole block at probe. A leaf gate left closed, by the driver's own suspend on an earlier load
	 * in this boot, turns that read into a bus fault and a reboot. This opens them all, as its resume does.
	 */
	con4 = readl(afe + AUDIO_TOP_CON4);
	writel(0, afe + AUDIO_TOP_CON4);
	writel(0, afe + AUDIO_TOP_CON0);
	writel(0, afe + AUDIO_TOP_CON1);
	writel(0, afe + AUDIO_TOP_CON2);
	writel(0, afe + AUDIO_TOP_CON3);
	pads = ioremap(GPIO_BASE, SZ_4K);
	if (pads) {
		pr_info("titan2-audio: pad modes %08x %08x (GPIO 160-167, 168-175)\n", readl(pads + GPIO_MODE_160),
			readl(pads + GPIO_MODE_168));
		iounmap(pads);
	}
	pr_info("titan2-audio: power %08x, gates %08x, CON4 was %08x\n", power, gates, con4);
	ret = 0;
out:
	if (afe)
		iounmap(afe);
	if (top)
		iounmap(top);
	if (perao)
		iounmap(perao);
	if (spm)
		iounmap(spm);
	return ret;
}

int t2_aud_power_attach(void);
void t2_aud_power_detach(void);

int t2_aud_power_attach(void)
{
	struct device_node *np = of_find_compatible_node(NULL, NULL, "mediatek,mt6878-sound");
	struct platform_device *pdev = np ? of_find_device_by_node(np) : NULL;
	int ret;

	of_node_put(np);
	if (!pdev)
		return -ENODEV;
	ret = check_and_open();
	if (ret)
		goto put;
	ret = pm_genpd_init(&aud_domain, NULL, false);
	if (ret)
		goto put;
	ret = pm_genpd_add_device(&aud_domain, &pdev->dev);
	if (ret) {
		pr_err("titan2-audio: could not add the device to its domain: %d\n", ret);
		pm_genpd_remove(&aud_domain);
		goto put;
	}
	afe_device = pdev;
	return 0;
put:
	put_device(&pdev->dev);
	return ret;
}

void t2_aud_power_detach(void)
{
	if (!afe_device)
		return;
	pm_genpd_remove_device(&afe_device->dev);
	pm_genpd_remove(&aud_domain);
	put_device(&afe_device->dev);
	afe_device = NULL;
}
