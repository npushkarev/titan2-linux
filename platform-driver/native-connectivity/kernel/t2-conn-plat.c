// SPDX-License-Identifier: GPL-2.0-only
/*
 * Titan 2: what MediaTek's conninfra takes from the platform and R89 does not have, so that its code can stay theirs.
 *
 * PMIC registers. The kernel's SPMI controller refuses writes and has no driver for these PMICs. So this carries each
 * access on PMIF software channel 2 under the controller's own lock, which titan2-power-key and t2-mt6369-pmif also
 * take, one transaction per hold. A failure after a request has gone out can leave the channel busy, and the kernel's
 * next read would turn that into a fault for the whole boot, so any such failure stops all further access here until
 * reboot. conninfra holds this module and cannot be removed.
 *
 * Rails. mt6878_pmic.c gets four of its five rails with devm_regulator_get(). On a device tree system a name it cannot
 * find gets the dummy regulator, whose enable succeeds and does nothing, and the chip stays dead with no error. The
 * consys node has no *-supply properties, so the lookup falls back to the regulator's own name. These are real
 * regulators under those names.
 *
 * Power domain. The consys node says power-domains = <&scpsys 1>, and R89's provider fills only the USB slot. A driver
 * bound to it could not probe, and conninfra uses platform_driver_probe(), which never retries a deferred probe. So the
 * domain goes on the device before conninfra loads, as in t2_aud_power.c.
 *
 * Config files. R89 has no firmware loader. The drivers read a few small files through the same shim as the GPU's.
 *
 * The checks at load stop if a boot differs from what the first probe measured, because the sequences here assume it.
 */
#define pr_fmt(fmt) "t2-conn-plat: " fmt

#include <linux/delay.h>
#include <linux/firmware.h>
#include <linux/io.h>
#include <linux/iopoll.h>
#include <linux/kernel_read_file.h>
#include <linux/module.h>
#include <linux/of.h>
#include <linux/of_address.h>
#include <linux/of_platform.h>
#include <linux/platform_device.h>
#include <linux/pm_domain.h>
#include <linux/regmap.h>
#include <linux/regulator/driver.h>
#include <linux/regulator/machine.h>
#include <linux/slab.h>
#include <linux/spinlock.h>
#include <linux/string.h>
#include <linux/vmalloc.h>

#ifndef CONFIG_TITAN2_MT6369_VUSB_PREPOWERED_RAM
#error "This module shares the lock of the Titan 2 CAP2 SPMI controller"
#endif

#define CONTROLLER_PATH "/soc/spmi@1cc04000"
#define CONTROLLER_DRIVER "titan2-cap2-vusb-prepowered-ram"
#define CONSYS_COMPATIBLE "mediatek,mt6878-6637-consys"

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

#define SID_MT6363 4
#define SID_MT6369 5
#define SID_MT6685 9
#define REG_SWCID 0x000b
#define SWCID_MT6369 0x69
#define MAX_REGISTER 0x3fff

#define VRFIO18_EN 0x1bcd
#define VCN13_EN 0x1d07
#define VCN33_1_EN 0x1c3f
#define VCN33_2_EN 0x1c4d
#define VANT18_EN 0x1cb2
#define VRFIO18_MON 0x1bd1
#define VCN13_MON 0x1d0b
#define VRFIO18_VOSEL 0x1f2c
#define VCN13_VOSEL 0x1b3f
#define VCN33_1_VOSEL 0x1db1
#define VCN33_2_VOSEL 0x1db5
#define VANT18_VOSEL 0x1e09
#define DCXO_DIGCLK_ELR 0x07f4 /* MT6685, bit 0 set means a 52 MHz clock */
#define LDO_EN BIT(0)
#define LDO_LP BIT(1)
#define MT6363_HW_LP BIT(2)

/*
 * Exact addresses, never a range: the MT6363 also carries the UFS rails, and a wrong write there can drop the root
 * disk. These are the writes the vendor's mt6878_pmic.c makes on the MT6637 path in RC mode, which is the mode this
 * phone was measured in and the only one this module loads in. tests/test_plat.py checks them against mt6878_pmic.h,
 * against the rail registers and against the UFS read list. There is no way around them from a debug file.
 */
static const u16 mt6363_writes[] = {
	VRFIO18_EN, VRFIO18_VOSEL,
	0x1bd2, 0x1bd3, /* VRFIO18 RC6/7 and RC8/9 OP_EN */
	0x1bd4,		/* VRFIO18 SW_OP_EN */
	0x1bd5, 0x1bd6, /* VRFIO18 RC6/7 and RC8/9 OP_CFG */
	0x1bd8, 0x1bd9, /* VRFIO18 RC6/7 and RC8/9 OP_MODE */
	VCN13_EN,
	0x1d0d,		/* VCN13 VOSEL_SLEEP, 1.05 V for the A-die's sleep mode 3 */
	0x1d14, 0x1d15, /* VCN13 RC6/7 and RC8/9 OP_EN */
	0x1d16,		/* VCN13 SW_OP_EN */
	0x1d17, 0x1d18, /* VCN13 RC6/7 and RC8/9 OP_CFG */
	0x1d1a, 0x1d1b, /* VCN13 RC6/7 and RC8/9 OP_MODE */
};

/* VCN13_VOSEL is read-only here: the vendor asks for 1.35 V, which is not in its table, so stock never changes it. */
static const u16 mt6363_reads[] = { REG_SWCID, VRFIO18_MON, VCN13_MON, VCN13_VOSEL };

static const u16 mt6369_writes[] = {
	VCN33_1_EN, VCN33_1_VOSEL,
	0x1c44, 0x1c45, /* VCN33_1 RC6/7 and RC8/9/10 OP_EN */
	0x1c46,		/* VCN33_1 SW_OP_EN */
	0x1c47, 0x1c48, /* VCN33_1 RC6/7 and RC8/9/10 OP_CFG */
	0x1c4a, 0x1c4b, /* VCN33_1 RC6/7 and RC8/9/10 OP_MODE */
	VCN33_2_EN,
	0x1c53,		/* VCN33_2 RC8/9/10 OP_EN */
	0x1c54,		/* VCN33_2 SW_OP_EN */
	0x1c56,		/* VCN33_2 RC8/9/10 OP_CFG */
	0x1c59,		/* VCN33_2 RC8/9/10 OP_MODE */
	0x1cb7, 0x1cb8, /* VANT18 RC6 and RC10 OP_EN */
	0x1cba, 0x1cbb, /* VANT18 RC6 and RC10 OP_CFG */
	0x1cbd, 0x1cbe, /* VANT18 RC6 and RC10 OP_MODE */
};

/* VANT18's enable is the legacy path's. In RC mode the PMRC lines drive it. */
static const u16 mt6369_reads[] = { REG_SWCID, 0x1c43, 0x1c51, 0x1cb6, VCN33_2_VOSEL, VANT18_EN, VANT18_VOSEL };

static const u16 mt6685_reads[] = { DCXO_DIGCLK_ELR };

static const struct pmic {
	u8 sid;
	const char *name;
	const u16 *writes, *reads;
	unsigned int nwrites, nreads;
} pmics[] = {
	{ SID_MT6363, "mt6363", mt6363_writes, mt6363_reads, ARRAY_SIZE(mt6363_writes), ARRAY_SIZE(mt6363_reads) },
	{ SID_MT6369, "mt6369", mt6369_writes, mt6369_reads, ARRAY_SIZE(mt6369_writes), ARRAY_SIZE(mt6369_reads) },
	{ SID_MT6685, "mt6685", NULL, mt6685_reads, 0, ARRAY_SIZE(mt6685_reads) },
};

static struct regmap *maps[ARRAY_SIZE(pmics)];

/* SoC registers: mt6878_pos_gen.h, mt6878_consys_reg_offset.h and the CONN entry of mtk-scpsys-mt6878.c. */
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
#define CONN_ANY_ON (CONN_ON | CONN_ON_S | CONN_ACK | CONN_ACK_S)
#define INFRA_BASE 0x10001000
#define RC_CENTRAL_CFG1 0x1c00d004
#define RC_ENABLE BIT(0)
#define IFRAO3_STA 0xc8 /* clk-mt6878-bus.c. A set bit is a closed gate. */
#define GATE_CCIF5_MD 10
#define GATE_CCIF4_MD 29
#define POLL_US 100
#define POLL_TIMEOUT_US 50000

/* Off applies these in this order and on in the reverse, as the vendor's scpsys does at runtime on stock. */
static const struct bus_step {
	u16 set, clr, sta;
	u32 mask;
	bool ap2conn; /* The bus reads as 0 while these two stay protected, so the vendor's own sequence checks them. */
} bus_steps[] = {
	{ 0xc94, 0xc98, 0xc9c, BIT(1), false },
	{ 0xc54, 0xc58, 0xc5c, BIT(12), true },
	{ 0xc94, 0xc98, 0xc9c, BIT(0), true },
	{ 0xc44, 0xc48, 0xc4c, BIT(8), false },
};

/* Each radio's log block in the EMI, from mt6878_connsyslog.h, and two words in its header. */
#define EMI_LOG_WIFI 0xb00000
#define EMI_LOG_BT 0xb48000
#define EMI_LOG_AP_STATE 0x20
#define EMI_LOG_FW_VERSION 0x24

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

static struct platform_device *controller, *parent, *consys;
static struct cap2_ram_view *cap2;
static void __iomem *spm, *infra;
static u64 emi_base;
static bool stopped, conn_broken;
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

static bool listed(const u16 *list, unsigned int count, unsigned int reg)
{
	unsigned int i;

	for (i = 0; i < count; i++)
		if (list[i] == reg)
			return true;
	return false;
}

static int map_read(void *context, unsigned int reg, unsigned int *value)
{
	const struct pmic *p = context;
	u8 out = 0;
	int ret;

	/* A read of a register that does not answer sets an event flag, which stops the power key too. */
	if (!listed(p->reads, p->nreads, reg) && !listed(p->writes, p->nwrites, reg))
		return -EPERM;
	ret = transact(p->sid, reg, false, 0, &out);
	if (!ret) {
		*value = out;
		reads++;
	}
	return ret;
}

static int map_write(void *context, unsigned int reg, unsigned int value)
{
	const struct pmic *p = context;
	int ret;

	if (!listed(p->writes, p->nwrites, reg)) {
		refused++;
		pr_warn_ratelimited("refused a write to %d:%04x\n", p->sid, reg);
		return -EPERM;
	}
	ret = transact(p->sid, reg, true, value, NULL);
	if (!ret)
		writes++;
	return ret;
}

struct regmap *t2_conn_regmap(unsigned int sid);
int t2_request_firmware(const struct firmware **out, const char *name, struct device *dev);
void t2_release_firmware(const struct firmware *fw);
bool t2_ccif_gate_open(unsigned int bit);

struct regmap *t2_conn_regmap(unsigned int sid)
{
	unsigned int i;

	for (i = 0; i < ARRAY_SIZE(pmics); i++)
		if (pmics[i].sid == sid)
			return maps[i];
	return NULL;
}
EXPORT_SYMBOL(t2_conn_regmap);

struct rail {
	struct regulator_desc desc;
	struct regulator_init_data init;
	struct regulator_dev *rdev;
	unsigned int sid, lp_status, lp_status_mask;
};

static unsigned int rail_get_mode(struct regulator_dev *rdev)
{
	const struct rail *r = rdev_get_drvdata(rdev);
	unsigned int value = 0;

	if (regmap_read(rdev->regmap, r->lp_status, &value))
		return REGULATOR_MODE_INVALID;
	return value & r->lp_status_mask ? REGULATOR_MODE_IDLE : REGULATOR_MODE_NORMAL;
}

/* mt6363_regulator_set_mode() and its MT6369 twin, for the two modes the LDOs have. */
static int rail_set_mode(struct regulator_dev *rdev, unsigned int mode)
{
	int ret;

	switch (mode) {
	case REGULATOR_MODE_NORMAL:
		if (rail_get_mode(rdev) != REGULATOR_MODE_IDLE)
			return 0;
		ret = regmap_update_bits(rdev->regmap, rdev->desc->enable_reg, LDO_LP, 0);
		udelay(100);
		return ret;
	case REGULATOR_MODE_IDLE:
		return regmap_update_bits(rdev->regmap, rdev->desc->enable_reg, LDO_LP, LDO_LP);
	default:
		return -EINVAL;
	}
}

static const struct regulator_ops rail_ops = {
	.list_voltage = regulator_list_voltage_table,
	.map_voltage = regulator_map_voltage_iterate,
	.set_voltage_sel = regulator_set_voltage_sel_regmap,
	.get_voltage_sel = regulator_get_voltage_sel_regmap,
	.enable = regulator_enable_regmap,
	.disable = regulator_disable_regmap,
	.is_enabled = regulator_is_enabled_regmap,
	.set_mode = rail_set_mode,
	.get_mode = rail_get_mode,
};

/* Tables from mt6363-regulator.c and mt6369-regulator.c. 1.35 V is deliberately absent from the first. */
static const unsigned int mt6363_table1[] = { 900000, 1000000, 1100000, 1200000, 1300000, 1700000, 1800000, 1810000 };
static const unsigned int table_ldo18[] = { 600000, 700000, 800000, 900000, 1000000, 1100000, 1200000, 1300000,
					    1400000, 1500000, 1600000, 1700000, 1800000, 1900000, 2000000, 2100000 };
static const unsigned int mt6369_table2[] = { 1200000, 1300000, 1500000, 1700000, 1800000, 2000000, 2500000, 2600000,
					      2700000, 2800000, 2900000, 3000000, 3100000, 3300000, 3400000, 3500000 };

/*
 * Ramp times from each rail's node in the device tree. Registering one writes nothing to the PMIC. The two rails whose
 * voltage is on the write list take only what stock asks for: the list holds addresses, and this holds the values.
 */
#define RAIL(_name, _sid, _table, _en, _vsel, _ramp, _min, _max, _lp, _lp_mask) { \
	.desc = { \
		.name = _name, \
		.ops = &rail_ops, \
		.type = REGULATOR_VOLTAGE, \
		.owner = THIS_MODULE, \
		.n_voltages = ARRAY_SIZE(_table), \
		.volt_table = _table, \
		.enable_reg = _en, \
		.enable_mask = LDO_EN, \
		.vsel_reg = _vsel, \
		.vsel_mask = 0xf, \
		.enable_time = _ramp, \
	}, \
	.init.constraints = { \
		.min_uV = _min, \
		.max_uV = _max, \
		.valid_modes_mask = REGULATOR_MODE_NORMAL | REGULATOR_MODE_IDLE, \
		.valid_ops_mask = REGULATOR_CHANGE_STATUS | REGULATOR_CHANGE_VOLTAGE | REGULATOR_CHANGE_MODE, \
	}, \
	.sid = _sid, \
	.lp_status = _lp, \
	.lp_status_mask = _lp_mask, \
}

static struct rail rails[] = {
	RAIL("mt6363_vrfio18", SID_MT6363, table_ldo18, VRFIO18_EN, VRFIO18_VOSEL, 180, 1700000, 1700000, VRFIO18_MON,
	     MT6363_HW_LP),
	RAIL("mt6363_vcn13", SID_MT6363, mt6363_table1, VCN13_EN, VCN13_VOSEL, 180, 900000, 1810000, VCN13_MON,
	     MT6363_HW_LP),
	RAIL("mt6369_vcn33_1", SID_MT6369, mt6369_table2, VCN33_1_EN, VCN33_1_VOSEL, 680, 3300000, 3300000, VCN33_1_EN,
	     LDO_LP),
	RAIL("mt6369_vcn33_2", SID_MT6369, mt6369_table2, VCN33_2_EN, VCN33_2_VOSEL, 680, 1200000, 3500000, VCN33_2_EN,
	     LDO_LP),
	RAIL("mt6369_vant18", SID_MT6369, table_ldo18, VANT18_EN, VANT18_VOSEL, 680, 600000, 2100000, VANT18_EN, LDO_LP),
};

static void pwr_set(u32 set, u32 clr)
{
	writel((readl(spm + SPM_CONN_PWR_CON) & ~clr) | set, spm + SPM_CONN_PWR_CON);
}

static int wait_pwr(u32 mask, u32 want)
{
	u32 value;

	return readl_poll_timeout(spm + SPM_CONN_PWR_CON, value, (value & mask) == want, POLL_US, POLL_TIMEOUT_US);
}

static int bus_protect(const struct bus_step *s)
{
	u32 value;
	int ret;

	writel(s->mask, infra + s->set);
	ret = readl_poll_timeout(infra + s->sta, value, (value & s->mask) == s->mask, POLL_US, POLL_TIMEOUT_US);
	if (ret)
		pr_err("bus protection %03x mask %08x did not engage\n", s->sta, s->mask);
	return ret;
}

static void cut_power(void)
{
	pwr_set(CONN_ISO, 0);
	pwr_set(0, CONN_RST_B);
	pwr_set(CONN_CLK_DIS, 0);
	udelay(1);
	pwr_set(0, CONN_ON);
	pwr_set(0, CONN_ON_S);
	if (wait_pwr(CONN_ACK | CONN_ACK_S, 0)) {
		pr_err("CONN did not power down: %08x\n", readl(spm + SPM_CONN_PWR_CON));
		conn_broken = true;
	}
}

/*
 * A protection that does not engage ends this with the power on, as in scpsys: cutting behind an open bus can hang it.
 * genpd still hears success, and the next power-on is what fails. Told the truth, it would count the domain as on and
 * skip conn_power_on(), and the next open would read a bus with half its protections set and its rails cut.
 */
static int conn_power_off(struct generic_pm_domain *domain)
{
	unsigned int i;

	for (i = 0; i < ARRAY_SIZE(bus_steps); i++) {
		if (bus_protect(&bus_steps[i])) {
			conn_broken = true;
			return 0;
		}
	}
	cut_power();
	return 0;
}

static int conn_power_on(struct generic_pm_domain *domain)
{
	unsigned int i;
	u32 value;
	u8 vrfio18 = 0, vcn13 = 0;
	int ret;

	if (conn_broken) {
		pr_err("CONN did not go off cleanly. Reboot first\n");
		return -EIO;
	}
	/*
	 * The vendor turns these on first, and the next thing it does is read the bus. With a rail off that read hangs the
	 * AP, so a refused or failed PMIC access must end here and not there.
	 */
	ret = transact(SID_MT6363, VRFIO18_EN, false, 0, &vrfio18) ?: transact(SID_MT6363, VCN13_EN, false, 0, &vcn13);
	if (ret)
		return ret;
	if (!(vrfio18 & LDO_EN) || !(vcn13 & LDO_EN)) {
		pr_err("rails are off: VRFIO18 %02x, VCN13 %02x. Not powering CONN\n", vrfio18, vcn13);
		return -EIO;
	}
	writel((readl(spm + SPM_POWERON_CONFIG) & ~0xffff0001U) | 0x0b160001U, spm + SPM_POWERON_CONFIG);
	pwr_set(CONN_ON, 0);
	ret = wait_pwr(CONN_ACK, CONN_ACK);
	if (ret)
		goto fail;
	udelay(50);
	pwr_set(CONN_ON_S, 0);
	ret = wait_pwr(CONN_ACK_S, CONN_ACK_S);
	if (ret)
		goto fail;
	pwr_set(0, CONN_CLK_DIS);
	udelay(1);
	pwr_set(0, CONN_ISO);
	pwr_set(CONN_RST_B, 0);
	udelay(500);
	for (i = ARRAY_SIZE(bus_steps); i--;)
		writel(bus_steps[i].mask, infra + bus_steps[i].clr);
	for (i = 0; i < ARRAY_SIZE(bus_steps); i++) {
		if (!bus_steps[i].ap2conn)
			continue;
		ret = readl_poll_timeout(infra + bus_steps[i].sta, value, !(value & bus_steps[i].mask), POLL_US,
					 POLL_TIMEOUT_US);
		if (ret)
			goto fail;
	}
	return 0;
fail:
	pr_err("CONN power on failed: %d, CONN_PWR_CON %08x\n", ret, readl(spm + SPM_CONN_PWR_CON));
	conn_power_off(domain);
	return ret;
}

static struct generic_pm_domain conn_domain = {
	.name = "titan2-conn",
	.power_on = conn_power_on,
	.power_off = conn_power_off,
};

/* conninfra.cfg, BT_FW.cfg, connfem.cfg, wifi.cfg and the optional ones. A missing file is normal for the last. */
int t2_request_firmware(const struct firmware **out, const char *name, struct device *dev)
{
	struct firmware *fw;
	void *data = NULL;
	char *path;
	ssize_t n;

	*out = NULL;
	fw = kzalloc(sizeof(*fw), GFP_KERNEL);
	path = kasprintf(GFP_KERNEL, "/lib/firmware/%s", name);
	if (!fw || !path) {
		kfree(fw);
		kfree(path);
		return -ENOMEM;
	}
	n = kernel_read_file_from_path_initns(path, 0, &data, INT_MAX, NULL, READING_FIRMWARE);
	kfree(path);
	if (n < 0) {
		kfree(fw);
		return n;
	}
	fw->data = data;
	fw->size = n;
	*out = fw;
	return 0;
}
EXPORT_SYMBOL(t2_request_firmware);

void t2_release_firmware(const struct firmware *fw)
{
	if (fw) {
		vfree(fw->data);
		kfree(fw);
	}
}
EXPORT_SYMBOL(t2_release_firmware);

/*
 * A radio going off acks its PCCIF block, which it shares with the modem. Stock's modem driver holds those clocks and
 * nothing here does, so each gate is where LK left it, and a write behind a closed gate can hang the bus. The ack only
 * matters to a modem that can reach the block, so the vendor code skips it when this says no.
 */
bool t2_ccif_gate_open(unsigned int bit)
{
	return !(readl(infra + IFRAO3_STA) & BIT(bit));
}
EXPORT_SYMBOL(t2_ccif_gate_open);

static void report_log_block(const char *name, unsigned int offset)
{
	void __iomem *words = ioremap(emi_base + offset + EMI_LOG_AP_STATE, 8);

	if (!words)
		return;
	pr_info("%s log block: AP state %08x, firmware version word %08x\n", name, readl(words),
		readl(words + EMI_LOG_FW_VERSION - EMI_LOG_AP_STATE));
	iounmap(words);
}

/*
 * What a failed power-on will ask, answered while it is cheap. Write 1 to the "report" parameter to see it again.
 *
 * Did LK load the images this boot? Its own log says, and that sits in ordinary reserved memory.
 *
 * Can the AP write the EMI, and has the firmware run? Each driver's log init at load fills its block with ff, zeroes
 * the first 64 bytes and sets the AP state to 1. The firmware then puts the offset of its version string in the word
 * after it. So before those drivers load the two words are whatever the DRAM held, as measured: ffffffff and fffffffe.
 */
static void report_boot(void)
{
	struct device_node *np = of_find_compatible_node(NULL, NULL, "mediatek,log_store");
	const char *log, *p, *end;
	struct resource res;
	int found = 0;

	pr_info("CONN_PWR_CON %08x, PCCIF gates CCIF5 %s, CCIF4 %s, %u reads, %u writes, %u refused\n",
		readl(spm + SPM_CONN_PWR_CON), t2_ccif_gate_open(GATE_CCIF5_MD) ? "open" : "closed",
		t2_ccif_gate_open(GATE_CCIF4_MD) ? "open" : "closed", reads, writes, refused);
	report_log_block("Wi-Fi", EMI_LOG_WIFI);
	report_log_block("BT", EMI_LOG_BT);
	if (!np || of_address_to_resource(np, 0, &res))
		goto done;
	log = memremap(res.start, resource_size(&res), MEMREMAP_WB);
	if (!log)
		goto done;
	end = log + resource_size(&res) - 64;
	for (p = log; p < end && found < 8; p++) {
		int len = 0;

		if (memcmp(p, "CONN_RO ", 8))
			continue;
		while (len < 60 && p[len] >= ' ' && p[len] <= '~')
			len++;
		pr_info("LK's log: %.*s\n", len, p);
		p += len;
		found++;
	}
	memunmap((void *)log);
done:
	if (!found)
		pr_info("no CONN_RO line in LK's log, which says nothing either way\n");
	of_node_put(np);
}

static int report_set(const char *value, const struct kernel_param *kp)
{
	/* A value on the insmod line arrives before anything is mapped, and an address of zero is not the EMI. */
	if (!READ_ONCE(emi_base))
		return -ENODEV;
	report_boot();
	return 0;
}

static const struct kernel_param_ops report_ops = {
	.set = report_set,
};
module_param_cb(report, &report_ops, NULL, 0200);

/* Off by default: only a caller that knows the last boot left Wi-Fi on asks for it. */
static bool power_down_left_on;
module_param(power_down_left_on, bool, 0444);
MODULE_PARM_DESC(power_down_left_on, "Power down a CONN the last boot left on, instead of refusing to load");

static int check_boot(void)
{
	struct device_node *np = of_find_compatible_node(NULL, NULL, CONSYS_COMPATIBLE);
	void __iomem *rc = ioremap(RC_CENTRAL_CFG1, 4);
	u32 mode = rc ? readl(rc) : 0, con = readl(spm + SPM_CONN_PWR_CON);
	u8 id63 = 0, id69 = 0, elr = 0;
	int ret = -ENODEV;

	if (rc)
		iounmap(rc);
	if (!np) {
		pr_err("no %s node, so LK did not pick the MT6637\n", CONSYS_COMPATIBLE);
		return ret;
	}
	if (of_property_read_u64(np, "emi-addr", &emi_base) || !emi_base) {
		pr_err("LK left no emi-addr, so it did not set up the radios on this boot\n");
		goto out;
	}
	if (!(mode & RC_ENABLE)) {
		pr_err("the rails are not in RC mode (%08x), and the write list here is for that mode\n", mode);
		goto out;
	}
	if (con & CONN_ANY_ON) {
		if (!power_down_left_on) {
			pr_err("CONN is not off (%08x). A driver left it on: reboot first\n", con);
			ret = -EBUSY;
			goto out;
		}
		/*
		 * A reboot keeps CONN's power domain, so a boot that switched Wi-Fi on and never off leaves it on for the
		 * next one; on 2026-11-07 two reboots in a row found c200000d. Power it down as conn_power_off() does when
		 * conninfra lets go of it: every protection engaged first, or no cut at all.
		 */
		pr_info("CONN was left on (%08x) by the last boot: powering it down\n", con);
		conn_power_off(NULL);
		con = readl(spm + SPM_CONN_PWR_CON);
		if (conn_broken || (con & CONN_ANY_ON)) {
			pr_err("CONN did not power down (%08x): power the phone off and on\n", con);
			ret = -EBUSY;
			goto out;
		}
		pr_info("CONN is off now (%08x)\n", con);
	}
	/* The MT6685 goes last, as in the probe: it is the channel's least used PMIC. */
	ret = transact(SID_MT6363, REG_SWCID, false, 0, &id63) ?: transact(SID_MT6369, REG_SWCID, false, 0, &id69) ?:
	      transact(SID_MT6685, DCXO_DIGCLK_ELR, false, 0, &elr);
	if (!ret && id69 != SWCID_MT6369) {
		pr_err("unexpected MT6369 id %02x\n", id69);
		ret = -ENODEV;
	}
	if (!ret)
		pr_info("MT6363 id %02x, MT6369 id %02x, %s MHz clock, RC mode, CONN off\n", id63, id69,
			elr & 1 ? "52" : "26");
out:
	of_node_put(np);
	return ret;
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

static int add_maps(void)
{
	unsigned int i;

	for (i = 0; i < ARRAY_SIZE(pmics); i++) {
		/* fast_io as in the vendor's mtk-spmi-pmic.c: its bus-hang dump reads the rails where it may not sleep. */
		const struct regmap_config config = {
			.name = pmics[i].name,
			.reg_bits = 16,
			.val_bits = 8,
			.max_register = MAX_REGISTER,
			.fast_io = true,
			.reg_read = map_read,
			.reg_write = map_write,
			.cache_type = REGCACHE_NONE,
		};

		maps[i] = devm_regmap_init(&parent->dev, NULL, (void *)&pmics[i], &config);
		if (IS_ERR(maps[i]))
			return PTR_ERR(maps[i]);
	}
	return 0;
}

static void remove_rails(void)
{
	unsigned int i;

	for (i = 0; i < ARRAY_SIZE(rails); i++)
		if (!IS_ERR_OR_NULL(rails[i].rdev))
			regulator_unregister(rails[i].rdev);
}

static int add_rails(void)
{
	unsigned int i;

	for (i = 0; i < ARRAY_SIZE(rails); i++) {
		struct regulator_config config = {
			.dev = &parent->dev,
			.init_data = &rails[i].init,
			.driver_data = &rails[i],
			.regmap = t2_conn_regmap(rails[i].sid),
		};

		rails[i].rdev = regulator_register(&parent->dev, &rails[i].desc, &config);
		if (IS_ERR(rails[i].rdev)) {
			pr_err("could not register %s: %ld\n", rails[i].desc.name, PTR_ERR(rails[i].rdev));
			return PTR_ERR(rails[i].rdev);
		}
	}
	return 0;
}

static int add_domain(void)
{
	struct device_node *np = of_find_compatible_node(NULL, NULL, CONSYS_COMPATIBLE);
	int ret;

	consys = np ? of_find_device_by_node(np) : NULL;
	of_node_put(np);
	if (!consys)
		return -ENODEV;
	ret = consys->dev.driver ? -EBUSY : pm_genpd_init(&conn_domain, NULL, true);
	if (ret)
		goto put;
	ret = pm_genpd_add_device(&conn_domain, &consys->dev);
	if (!ret)
		return 0;
	pr_err("could not add consys to its domain: %d\n", ret);
	pm_genpd_remove(&conn_domain);
put:
	put_device(&consys->dev);
	consys = NULL;
	return ret;
}

static int __init plat_init(void)
{
	int ret = find_controller();

	if (ret)
		return ret;
	spm = ioremap(SPM_BASE, 0x1000);
	infra = ioremap(INFRA_BASE, 0x1000);
	ret = -ENOMEM;
	if (!spm || !infra)
		goto unmap;
	ret = check_boot();
	if (ret)
		goto unmap;
	report_boot();
	parent = platform_device_register_simple("t2-conn-plat", PLATFORM_DEVID_NONE, NULL, 0);
	ret = PTR_ERR_OR_ZERO(parent);
	if (ret)
		goto unmap;
	ret = add_maps() ?: add_rails() ?: add_domain();
	if (ret)
		goto remove;
	pr_info("ready: five rails, CONN domain on consys\n");
	return 0;
remove:
	remove_rails();
	platform_device_unregister(parent);
unmap:
	if (infra)
		iounmap(infra);
	if (spm)
		iounmap(spm);
	put_device(&controller->dev);
	return ret;
}

static void __exit plat_exit(void)
{
	pm_genpd_remove_device(&consys->dev);
	pm_genpd_remove(&conn_domain);
	put_device(&consys->dev);
	remove_rails();
	platform_device_unregister(parent);
	iounmap(infra);
	iounmap(spm);
	put_device(&controller->dev);
}

module_init(plat_init);
module_exit(plat_exit);

MODULE_DESCRIPTION("Titan 2: rails, CONN power domain and config files for conninfra");
MODULE_LICENSE("GPL");
