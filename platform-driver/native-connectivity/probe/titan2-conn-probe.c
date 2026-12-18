// SPDX-License-Identifier: GPL-2.0-only
/*
 * First bring-up probe for the Titan 2 connectivity subsystem: MT6878 consys with the MT6637 A-die.
 *
 * stage=0 only reads: resource-control mode, the CONN power state, the bus protection state, the FEM
 *         hardware-id pins and the connectivity rails. This is the default.
 * stage=1 turns on VRFIO18 and VCN13, powers conn_infra_on, reads the D-die version at 0x18011000
 *         (0x02050401 means alive), then restores everything it changed.
 * stage=2 does stage 1, then releases the A-die reset and reads its id over RFSPI
 *         (0x6637xxxx means the rails, the 26 MHz clock and the RF SPI all work).
 *
 * No firmware runs, the EMI is not mapped, VCN33 and VANT18 stay off, and nothing radiates.
 * Every step follows the vendor power-on sequence, mt6878_pos_gen.c and mt6878_pmic.c in
 * connectivity/conninfra. The two exceptions: the bus protection is released with plain writes to its
 * CLR registers as mtk-scpsys-mt6878.c does, and VCN13 keeps its voltage, because 1.35 V is not in the
 * vendor regulator table and the vendor regulator_set_voltage() call fails and changes nothing.
 *
 * PMIC access goes through PMIF channel 2 under the kernel controller's own lock, as titan2-power-key does: a transfer
 * that overlaps its polling can latch a fault for the whole boot. The MT6685 read comes last, because SID 9 has never been
 * read on this channel. Stage 0 also reads one word in each of the images LK should have loaded into memory.
 *
 * A hang at the 0x18xxxxxx reads means the AP-to-CONN bus is not answering. Sync the disks first, and have someone in
 * reach of the power button: a reset may or may not come by itself.
 */
#include <linux/delay.h>
#include <linux/io.h>
#include <linux/iopoll.h>
#include <linux/irqflags.h>
#include <linux/mm.h>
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
#define MASTER_STA 0x008
#define MASTER_BUSY BIT(0)
#define WAIT_US 10
#define TIMEOUT_US 10000

/* Words that say whether LK put the radio firmware in memory, from the drivers' own first reads. */
#define EMI_BT_WORD 0x88948024
#define EMI_WIFI_WORD 0x88900024

static int stage;
module_param(stage, int, 0444);
MODULE_PARM_DESC(stage, "0 read only, 1 D-die id, 2 D-die and A-die id");

/* PMIF software channel, the same protocol as native-power-key/titan2-power-key.c */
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

#define SID_MT6363 4
#define SID_MT6369 5
#define SID_MT6685 9
#define REG_SWCID 0x000b
#define DCXO_DIGCLK_ELR 0x07f4 /* MT6685, bit 0 set means a 52 MHz clock */

/* MT6363 rails. LDO enable and low-power bits live in one register. */
#define VRFIO18_EN 0x1bcd
#define VRFIO18_SW_OP_EN 0x1bd4
#define VRFIO18_VOSEL 0x1f2c
#define VRFIO18_VOSEL_1V7 11 /* ldo_volt_table3 in mt6363-regulator.c */
#define VCN13_EN 0x1d07
#define VCN13_SW_OP_EN 0x1d16
#define LDO_EN BIT(0)
#define LDO_LP BIT(1)
#define SW_OP_EN BIT(7)
#define LDO_RAMP_US 180 /* regulator-enable-ramp-delay in the device tree */

/* SoC registers, offsets from mt6878_pos_gen.h and mt6878_consys_reg_offset.h */
#define RC_CENTRAL_CFG1 0x1c00d004
#define SPM_BASE 0x1c001000
#define SPM_POWERON_CONFIG 0x0
#define SPM_CONN_PWR_CON 0xe04
#define CONN_RST_B BIT(0)
#define CONN_ISO BIT(1)
#define CONN_ON BIT(2)
#define CONN_ON_S BIT(3)
#define CONN_CLK_DIS BIT(4)
#define CONN_ACK BIT(30)
#define CONN_ACK_S BIT(31)
#define INFRA_BASE 0x10001000
#define INFRA0_SET 0xc44
#define INFRA0_CLR 0xc48
#define INFRA0_RDY 0xc4c
#define INFRA1_SET 0xc54
#define INFRA1_CLR 0xc58
#define INFRA1_RDY 0xc5c
#define MCU0_SET 0xc94
#define MCU0_CLR 0xc98
#define MCU0_RDY 0xc9c
#define GPIO_BASE 0x10005000
#define GPIO_DIN2 0x220 /* GPIO92 is bit 28 */
#define GPIO_DIN4 0x240 /* GPIO131 is bit 3, GPIO132 is bit 4 */
#define GPIO_DIR5 0x050
#define GPIO_DOUT5 0x150
#define GPIO180_BIT BIT(20)
#define GPIO_MODE21 0x450
#define GPIO_MODE22 0x460
#define IOCFG_RT_BASE 0x11ec0000
#define IOCFG_DRV_CFG0 0x0
#define CKSYS_BASE 0x10000000
#define CKSYS_CONN 0x504

/* Connectivity registers. These are only valid once conn_infra_on is powered. */
#define CONN_RGU_ON 0x18000000
#define CONN_CFG_ON 0x18001000
#define CONN_ADIE_CTL 0x10
#define CONN_WT_SLP 0x18003000
#define WB_TOP_CK_0 0x120
#define CONN_BUS_CR_ON 0x1800e000
#define CONN_CFG 0x18011000
#define CONN_RF_SPI 0x18042000
#define SPI_STA 0x00
#define SPI_TOP_BUSY_BIT 5
#define SPI_TOP_ADDR 0x50
#define SPI_TOP_WDAT 0x54
#define SPI_TOP_RDAT 0x58
#define SPI_TOP_READ 0xb000
#define ADIE6637_CHIP_ID 0x2c
#define CONN_SEMA 0x18070000
#define SEMA_M2_OWN_STA 0x2000
#define SEMA_M2_OWN_REL 0x2200
#define SEMA_RFSPI 12
#define CONN_HW_VER 0x02050401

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
	void *io_context;
};

static struct platform_device *controller;
static struct cap2_ram_view *cap2;
static bool stopped;
static void __iomem *spm, *infra, *gpio, *iocfg, *cksys;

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
		pr_err("titan2-conn-probe: access to %d:%04x failed with a request out: %d. Stopping\n", sid, addr, ret);
	}
	return ret;
}

static int pmic_read(u8 sid, u16 addr, u8 *out)
{
	return transact(sid, addr, false, 0, out);
}

static int pmic_write(u8 sid, u16 addr, u8 value)
{
	return transact(sid, addr, true, value, NULL);
}

static int find_controller(void)
{
	struct device_node *np = of_find_node_by_path(CONTROLLER_PATH);

	controller = np ? of_find_device_by_node(np) : NULL;
	of_node_put(np);
	if (!controller)
		return -ENODEV;
	cap2 = platform_get_drvdata(controller);
	if (controller->dev.driver && !strcmp(controller->dev.driver->name, CONTROLLER_DRIVER) &&
	    cap2 && cap2->io_context == cap2)
		return 0;
	pr_err("titan2-conn-probe: the SPMI controller is not the expected built-in driver\n");
	put_device(&controller->dev);
	return -ENODEV;
}

static void dump_emi_word(const char *name, phys_addr_t addr)
{
	void *map = memremap(addr & PAGE_MASK, PAGE_SIZE, MEMREMAP_WB);

	if (!map) {
		pr_info("titan2-conn-probe: %s word at %pa is not mappable\n", name, &addr);
		return;
	}
	pr_info("titan2-conn-probe: %s word at %pa = %08x\n", name, &addr, *(u32 *)(map + offset_in_page(addr)));
	memunmap(map);
}

static const struct pmic_reg {
	u8 sid;
	u16 addr;
	const char *name;
} pmic_regs[] = {
	{ SID_MT6363, REG_SWCID, "MT6363 id" },
	{ SID_MT6363, VRFIO18_EN, "VRFIO18 en/lp" },
	{ SID_MT6363, 0x1bd1, "VRFIO18 mon" },
	{ SID_MT6363, VRFIO18_SW_OP_EN, "VRFIO18 sw_op_en" },
	{ SID_MT6363, 0x1f2b, "VRFIO18 vocal" },
	{ SID_MT6363, VRFIO18_VOSEL, "VRFIO18 vosel" },
	{ SID_MT6363, VCN13_EN, "VCN13 en/lp" },
	{ SID_MT6363, 0x1d0b, "VCN13 mon" },
	{ SID_MT6363, VCN13_SW_OP_EN, "VCN13 sw_op_en" },
	{ SID_MT6363, 0x1f88, "VCN13 vocal" },
	{ SID_MT6363, 0x1b3f, "VCN13 vosel" },
	{ SID_MT6369, REG_SWCID, "MT6369 id" },
	{ SID_MT6369, 0x1c3f, "VCN33_1 en/lp" },
	{ SID_MT6369, 0x1c43, "VCN33_1 mon" },
	{ SID_MT6369, 0x1db0, "VCN33_1 vocal" },
	{ SID_MT6369, 0x1db1, "VCN33_1 vosel" },
	{ SID_MT6369, 0x1c4d, "VCN33_2 en/lp" },
	{ SID_MT6369, 0x1c51, "VCN33_2 mon" },
	{ SID_MT6369, 0x1db4, "VCN33_2 vocal" },
	{ SID_MT6369, 0x1db5, "VCN33_2 vosel" },
	{ SID_MT6369, 0x1cb2, "VANT18 en/lp" },
	{ SID_MT6369, 0x1e08, "VANT18 vocal" },
	{ SID_MT6369, 0x1e09, "VANT18 vosel" },
	{ SID_MT6685, DCXO_DIGCLK_ELR, "MT6685 DCXO_DIGCLK_ELR" }, /* last: unproven on this PMIF */
};

static int dump_pmic(const char *when)
{
	unsigned int i;
	u8 value;
	int ret;

	for (i = 0; i < ARRAY_SIZE(pmic_regs); i++) {
		ret = pmic_read(pmic_regs[i].sid, pmic_regs[i].addr, &value);
		if (ret) {
			pr_err("titan2-conn-probe: %s: %s read failed: %d\n", when, pmic_regs[i].name, ret);
			return ret;
		}
		pr_info("titan2-conn-probe: %s: %s[%u:%04x] = %02x\n", when, pmic_regs[i].name,
			pmic_regs[i].sid, pmic_regs[i].addr, value);
	}
	return 0;
}

static void dump_soc(const char *when)
{
	u32 din2 = readl(gpio + GPIO_DIN2), din4 = readl(gpio + GPIO_DIN4);
	void __iomem *rc = ioremap(RC_CENTRAL_CFG1, 4);

	if (rc) {
		pr_info("titan2-conn-probe: %s: RC_CENTRAL_CFG1 = %08x (bit 0: RC mode)\n", when, readl(rc));
		iounmap(rc);
	}
	pr_info("titan2-conn-probe: %s: CONN_PWR_CON = %08x, POWERON_CONFIG = %08x\n", when,
		readl(spm + SPM_CONN_PWR_CON), readl(spm + SPM_POWERON_CONFIG));
	pr_info("titan2-conn-probe: %s: protect rdy infra0 = %08x, infra1 = %08x, mcu0 = %08x\n", when,
		readl(infra + INFRA0_RDY), readl(infra + INFRA1_RDY), readl(infra + MCU0_RDY));
	pr_info("titan2-conn-probe: %s: gpio mode21 = %08x, mode22 = %08x, drv0 = %08x, cksys504 = %08x\n",
		when, readl(gpio + GPIO_MODE21), readl(gpio + GPIO_MODE22),
		readl(iocfg + IOCFG_DRV_CFG0), readl(cksys + CKSYS_CONN));
	pr_info("titan2-conn-probe: %s: FEM hwid GPIO92 %u, GPIO132 %u, GPIO131 %u\n", when,
		(din2 >> 28) & 1, (din4 >> 4) & 1, (din4 >> 3) & 1);
}

static int rmw_pmic(u8 sid, u16 addr, u8 mask, u8 val)
{
	u8 old;
	int ret = pmic_read(sid, addr, &old);

	return ret ?: pmic_write(sid, addr, (old & ~mask) | val);
}

struct saved_state {
	u8 vrfio18_en, vrfio18_op, vrfio18_vosel, vcn13_en, vcn13_op;
	bool rails_saved;
	u32 mode21, mode22, drv0, cksys, dir5, dout5;
};

static int rails_on(struct saved_state *s)
{
	int ret = pmic_read(SID_MT6363, VRFIO18_EN, &s->vrfio18_en) ?:
		  pmic_read(SID_MT6363, VRFIO18_SW_OP_EN, &s->vrfio18_op) ?:
		  pmic_read(SID_MT6363, VRFIO18_VOSEL, &s->vrfio18_vosel) ?:
		  pmic_read(SID_MT6363, VCN13_EN, &s->vcn13_en) ?:
		  pmic_read(SID_MT6363, VCN13_SW_OP_EN, &s->vcn13_op);

	if (ret)
		return ret;
	s->rails_saved = true;
	ret = rmw_pmic(SID_MT6363, VRFIO18_VOSEL, 0xf, VRFIO18_VOSEL_1V7) ?:
	      rmw_pmic(SID_MT6363, VRFIO18_SW_OP_EN, SW_OP_EN, SW_OP_EN) ?:
	      rmw_pmic(SID_MT6363, VRFIO18_EN, LDO_EN | LDO_LP, LDO_EN);
	if (ret)
		return ret;
	udelay(LDO_RAMP_US);
	ret = rmw_pmic(SID_MT6363, VCN13_SW_OP_EN, SW_OP_EN, SW_OP_EN) ?:
	      rmw_pmic(SID_MT6363, VCN13_EN, LDO_EN | LDO_LP, LDO_EN);
	if (ret)
		return ret;
	udelay(LDO_RAMP_US);
	return 0;
}

static void rails_restore(const struct saved_state *s)
{
	int ret;

	if (!s->rails_saved)
		return;
	ret = pmic_write(SID_MT6363, VCN13_EN, s->vcn13_en) ?:
	      pmic_write(SID_MT6363, VCN13_SW_OP_EN, s->vcn13_op) ?:
	      pmic_write(SID_MT6363, VRFIO18_EN, s->vrfio18_en) ?:
	      pmic_write(SID_MT6363, VRFIO18_SW_OP_EN, s->vrfio18_op) ?:
	      pmic_write(SID_MT6363, VRFIO18_VOSEL, s->vrfio18_vosel);
	if (ret)
		pr_err("titan2-conn-probe: rail restore failed: %d\n", ret);
}

static void pinmux_on(struct saved_state *s)
{
	s->mode21 = readl(gpio + GPIO_MODE21);
	s->mode22 = readl(gpio + GPIO_MODE22);
	s->drv0 = readl(iocfg + IOCFG_DRV_CFG0);
	s->dir5 = readl(gpio + GPIO_DIR5);
	s->dout5 = readl(gpio + GPIO_DOUT5);
	/* The D-die to A-die interface, GPIO172 to 182, MT6637 branch of the vendor sequence. */
	writel((s->mode22 & ~0x7777777U) | 0x1111111U, gpio + GPIO_MODE22);
	writel((s->mode21 & ~0x77770000U) | 0x11110000U, gpio + GPIO_MODE21);
	writel((s->drv0 & ~0x1ffe00U) | 0x49200U, iocfg + IOCFG_DRV_CFG0);
}

static void pinmux_restore(const struct saved_state *s)
{
	writel(s->mode22, gpio + GPIO_MODE22);
	writel(s->mode21, gpio + GPIO_MODE21);
	writel(s->drv0, iocfg + IOCFG_DRV_CFG0);
	writel((readl(gpio + GPIO_DIR5) & ~GPIO180_BIT) | (s->dir5 & GPIO180_BIT), gpio + GPIO_DIR5);
	writel((readl(gpio + GPIO_DOUT5) & ~GPIO180_BIT) | (s->dout5 & GPIO180_BIT), gpio + GPIO_DOUT5);
}

static int wait_pwr(u32 mask, u32 want)
{
	u32 value;

	return readl_poll_timeout_atomic(spm + SPM_CONN_PWR_CON, value, (value & mask) == want, 500, 5000);
}

static int wait_rdy(unsigned int reg, u32 mask, u32 want)
{
	u32 value;

	return readl_poll_timeout_atomic(infra + reg, value, (value & mask) == want, 500, 50000);
}

static void pwr_set(u32 set, u32 clr)
{
	writel((readl(spm + SPM_CONN_PWR_CON) & ~clr) | set, spm + SPM_CONN_PWR_CON);
}

static int conn_power_on(void)
{
	int ret;

	writel((readl(spm + SPM_POWERON_CONFIG) & ~0xffff0001U) | 0x0b160001U, spm + SPM_POWERON_CONFIG);
	pwr_set(CONN_ON, 0);
	ret = wait_pwr(CONN_ACK, CONN_ACK);
	if (ret)
		return ret;
	pwr_set(CONN_ON_S, 0);
	ret = wait_pwr(CONN_ACK_S, CONN_ACK_S);
	if (ret)
		return ret;
	pwr_set(0, CONN_CLK_DIS);
	udelay(1);
	pwr_set(0, CONN_ISO);
	pwr_set(CONN_RST_B, 0);
	udelay(500);

	writel(BIT(0), infra + MCU0_CLR);
	ret = wait_rdy(MCU0_RDY, BIT(0), 0);
	if (ret)
		return ret;
	writel(BIT(12), infra + INFRA1_CLR);
	ret = wait_rdy(INFRA1_RDY, BIT(12), 0);
	if (ret)
		return ret;
	writel(BIT(8), infra + INFRA0_CLR);
	writel(BIT(1), infra + MCU0_CLR);
	mdelay(5);
	return 0;
}

static void conn_power_off(void)
{
	writel(BIT(12), infra + INFRA1_SET);
	if (wait_rdy(INFRA1_RDY, BIT(12), BIT(12)))
		pr_err("titan2-conn-probe: AP2CONN TX protect did not engage\n");
	writel(BIT(0), infra + MCU0_SET);
	if (wait_rdy(MCU0_RDY, BIT(0), BIT(0)))
		pr_err("titan2-conn-probe: AP2CONN RX protect did not engage\n");
	writel(BIT(1), infra + MCU0_SET);
	if (wait_rdy(MCU0_RDY, BIT(1), BIT(1)))
		pr_err("titan2-conn-probe: CONN2AP TX protect did not engage\n");
	writel(BIT(8), infra + INFRA0_SET);
	if (wait_rdy(INFRA0_RDY, BIT(8), BIT(8)))
		pr_err("titan2-conn-probe: CONN2AP RX protect did not engage\n");
	pwr_set(CONN_ISO, 0);
	pwr_set(0, CONN_RST_B);
	pwr_set(CONN_CLK_DIS, 0);
	udelay(1);
	pwr_set(0, CONN_ON);
	pwr_set(0, CONN_ON_S);
}

static int read_ddie(void)
{
	void __iomem *cfg = ioremap(CONN_CFG, 0x138);
	u32 version = 0;
	int i, ret = -ENODEV;

	if (!cfg)
		return -ENOMEM;
	for (i = 0; i < 11; i++) {
		version = readl(cfg);
		if (version == CONN_HW_VER) {
			ret = 0;
			break;
		}
		usleep_range(1000, 2000);
	}
	pr_info("titan2-conn-probe: D-die version %08x, want %08x\n", version, CONN_HW_VER);
	iounmap(cfg);
	return ret;
}

/* The table from connsys_wt_slp_top_ctrl_adie6637_mt6878_gen(). */
static const struct { u16 reg; u32 val; u32 mask; } wt_slp[] = {
	{ 0x70, 0x0af40a04, 0x0fff0fff }, { 0x74, 0x00a00090, 0x0fff0fff }, { 0x78, 0x009c008c, 0x0fff0fff },
	{ 0x7c, 0x00000a08, 0x00000fff }, { 0x80, 0x00000094, 0x00000fff }, { 0x84, 0x00000a00, 0x00000fff },
	{ 0x88, 0x0afc0a0c, 0x0fff0fff }, { 0x8c, 0x000000f0, 0x00000fff }, { 0x90, 0x000000f4, 0x00000fff },
	{ 0x94, 0x000000fc, 0x00000fff }, { 0x98, 0x000000f8, 0x00000fff },
};

static int read_adie(bool clock_52m)
{
	void __iomem *rgu = ioremap(CONN_RGU_ON, 0x470);
	void __iomem *cfg_on = ioremap(CONN_CFG_ON, 0x658);
	void __iomem *slp = ioremap(CONN_WT_SLP, 0x204);
	void __iomem *bus_on = ioremap(CONN_BUS_CR_ON, 0x118 + 0x10);
	void __iomem *rfspi = ioremap(CONN_RF_SPI, 0x324);
	void __iomem *sema = ioremap(CONN_SEMA, 0x8004);
	unsigned long flags;
	unsigned int i;
	u32 value, id = 0;
	int ret = -ENOMEM;

	if (!rgu || !cfg_on || !slp || !bus_on || !rfspi || !sema)
		goto out;

	/* connsys_d_die_cfg_mt6878_gen() and the clock request part of the sysram init. */
	writel((readl(bus_on + 0x120) & ~0x3U) | 0x3U, bus_on + 0x120);
	writel(0x0, rgu + 0x50);
	writel(0x3, rgu + 0x54);
	writel(0x0, rgu + 0x70);
	writel(0x1, rgu + 0x74);
	writel((readl(rgu) & ~0xffff0040U) | 0x494e0000U, rgu);

	for (i = 0; i < ARRAY_SIZE(wt_slp); i++)
		writel((readl(slp + wt_slp[i].reg) & ~wt_slp[i].mask) | wt_slp[i].val, slp + wt_slp[i].reg);

	/* CONN_WF_CTRL2, GPIO180, tells the A-die its clock while it leaves reset. */
	writel(readl(gpio + GPIO_MODE22) & ~0x70000U, gpio + GPIO_MODE22);
	writel((readl(gpio + GPIO_DOUT5) & ~GPIO180_BIT) | (clock_52m ? GPIO180_BIT : 0), gpio + GPIO_DOUT5);
	writel(readl(gpio + GPIO_DIR5) | GPIO180_BIT, gpio + GPIO_DIR5);

	writel(readl(slp + WB_TOP_CK_0) | BIT(0), slp + WB_TOP_CK_0);
	ret = readl_poll_timeout_atomic(slp + WB_TOP_CK_0, value, !(value & BIT(1)), 5, 500);
	if (ret) {
		pr_err("titan2-conn-probe: A-die top_ck_en did not settle: %08x\n", value);
		goto out;
	}

	local_irq_save(flags);
	ret = readl_poll_timeout_atomic(sema + SEMA_M2_OWN_STA + SEMA_RFSPI * 4, value, value & 1, 1, 1000);
	if (ret) {
		local_irq_restore(flags);
		pr_err("titan2-conn-probe: RFSPI semaphore not granted\n");
		goto ck_off;
	}
	writel(readl(cfg_on + CONN_ADIE_CTL) | BIT(0), cfg_on + CONN_ADIE_CTL);
	ret = readl_poll_timeout_atomic(rfspi + SPI_STA, value, !(value & BIT(SPI_TOP_BUSY_BIT)), 50, 5000);
	if (!ret) {
		writel(SPI_TOP_READ | ADIE6637_CHIP_ID, rfspi + SPI_TOP_ADDR);
		writel(0, rfspi + SPI_TOP_WDAT);
		udelay(1);
		ret = readl_poll_timeout_atomic(rfspi + SPI_STA, value,
						!(value & BIT(SPI_TOP_BUSY_BIT)), 50, 5000);
		if (!ret)
			id = readl(rfspi + SPI_TOP_RDAT);
	}
	writel(1, sema + SEMA_M2_OWN_REL + SEMA_RFSPI * 4);
	local_irq_restore(flags);
	pr_info("titan2-conn-probe: A-die id %08x, want 6637xxxx, spi status %d\n", id, ret);
	if (!ret && (id & 0xffff0000) != 0x66370000)
		ret = -ENODEV;
ck_off:
	writel(readl(slp + WB_TOP_CK_0) & ~BIT(0), slp + WB_TOP_CK_0);
out:
	if (sema)
		iounmap(sema);
	if (rfspi)
		iounmap(rfspi);
	if (bus_on)
		iounmap(bus_on);
	if (slp)
		iounmap(slp);
	if (cfg_on)
		iounmap(cfg_on);
	if (rgu)
		iounmap(rgu);
	return ret;
}

static int power_cycle_probe(void)
{
	struct saved_state s = {};
	u32 con = readl(spm + SPM_CONN_PWR_CON);
	u8 elr = 0;
	int ret;

	if (con & (CONN_ON | CONN_ON_S | CONN_ACK | CONN_ACK_S)) {
		/* Something left it on. Read the id if the bus is open, and change nothing. */
		pr_err("titan2-conn-probe: CONN domain not off (%08x), not power cycling\n", con);
		if (!(readl(infra + MCU0_RDY) & BIT(0)) && !(readl(infra + INFRA1_RDY) & BIT(12)) &&
		    (con & CONN_RST_B) && !(con & (CONN_ISO | CONN_CLK_DIS)))
			return read_ddie();
		return -EBUSY;
	}
	ret = pmic_read(SID_MT6685, DCXO_DIGCLK_ELR, &elr);
	if (ret) {
		pr_err("titan2-conn-probe: cannot read the clock type: %d\n", ret);
		return ret;
	}
	ret = rails_on(&s);
	if (ret) {
		pr_err("titan2-conn-probe: rails failed: %d\n", ret);
		rails_restore(&s);
		return ret;
	}
	s.cksys = readl(cksys + CKSYS_CONN);
	writel(s.cksys & ~BIT(3), cksys + CKSYS_CONN);
	pinmux_on(&s);

	ret = conn_power_on();
	if (ret) {
		pr_err("titan2-conn-probe: power on failed: %d, CONN_PWR_CON %08x\n", ret,
		       readl(spm + SPM_CONN_PWR_CON));
	} else {
		ret = read_ddie();
		if (!ret && stage >= 2)
			ret = read_adie(elr & 1);
	}

	conn_power_off();
	pinmux_restore(&s);
	writel(s.cksys, cksys + CKSYS_CONN);
	rails_restore(&s);
	return ret;
}

static int __init conn_probe_init(void)
{
	int ret = find_controller();

	if (ret)
		return ret;
	ret = -ENOMEM;
	spm = ioremap(SPM_BASE, 0x1000);
	infra = ioremap(INFRA_BASE, 0x1000);
	gpio = ioremap(GPIO_BASE, 0x1000);
	iocfg = ioremap(IOCFG_RT_BASE, 0x1000);
	cksys = ioremap(CKSYS_BASE, 0x1000);
	if (!spm || !infra || !gpio || !iocfg || !cksys)
		goto out;

	dump_soc("before");
	dump_emi_word("BT firmware", EMI_BT_WORD);
	dump_emi_word("Wi-Fi firmware", EMI_WIFI_WORD);
	ret = dump_pmic("before");
	if (!ret && stage >= 1) {
		ret = power_cycle_probe();
		pr_info("titan2-conn-probe: stage %d result %d\n", stage, ret);
		dump_soc("after");
		dump_pmic("after");
	}
out:
	if (cksys)
		iounmap(cksys);
	if (iocfg)
		iounmap(iocfg);
	if (gpio)
		iounmap(gpio);
	if (infra)
		iounmap(infra);
	if (spm)
		iounmap(spm);
	put_device(&controller->dev);
	return ret;
}

static void __exit conn_probe_exit(void)
{
}

module_init(conn_probe_init);
module_exit(conn_probe_exit);

MODULE_DESCRIPTION("Titan 2 connectivity bring-up probe, reads and optionally power-cycles CONN");
MODULE_LICENSE("GPL");
