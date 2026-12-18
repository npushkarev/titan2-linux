// SPDX-License-Identifier: GPL-2.0-only
/*
 * Titan 2 (MT6878): talk to the GPUEB firmware that the bootloader started, and power the
 * Mali-G615 through it. The AP owns no MFG clock, PLL, MTCMOS or rail on this SoC: the vendor
 * gpufreq_mt6878.c registers platform_eb_fp and says "no support on AP mode", so every power step
 * here is one IPI on the gpufreq channel.
 *
 *   stage=0  reads only, from the outside in, then refuses to stay loaded. The default.
 *   stage=1  also CMD_INIT_SHARED_MEM: zeroes 16 KiB of GPUEB reserved memory
 *            and sends one IPI.
 *   stage=2  also CMD_POWER_CONTROL(on), reads GPU_ID, and powers off again.
 *   keep=1   with stage=2: stays loaded with the GPU on and adds the "panthor" platform device.
 *
 * Message layout and channel numbers: vendor gpufreq_ipi.h, DT send-table and recv-table. The same
 * ABI is in mainline drivers/pmdomain/mediatek/mtk-mfg-pmdomain.c and mtk-gpueb-mailbox.c.
 */
#include <linux/bits.h>
#include <linux/delay.h>
#include <linux/dma-mapping.h>
#include <linux/io.h>
#include <linux/iopoll.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/of_irq.h>
#include <linux/platform_device.h>
#include <linux/sizes.h>

#include "titan2-gpueb.h"

#define TITAN2_SERIAL_PREFIX	"TITAN2"

static char *expected_serial = "";
module_param(expected_serial, charp, 0444);
MODULE_PARM_DESC(expected_serial, "Optional exact Titan 2 device serial pin");

/* Vendor gpufreq_reg_mt6878.h and mtk-scpsys-mt6878.c */
#define SPM_BASE		0x1c001000
#define SPM_MFG0_PWR_CON	0xeb4
#define SPM_ACKS		GENMASK(31, 30)
#define IFRAO_BASE		0x10001000
#define INFRASYS_PROT_STA	0xc40
#define INFRASYS_PROT_MFG0	BIT(9)
#define MD_MFGSYS_PROT_STA	0xca0
#define MD_MFGSYS_PROT_MFG0	BIT(4)
#define RPC_PAGE		0x13f91000
#define RPC_PWR_STATUS		0x200
#define RPC_MFG1		BIT(1)
#define RPC_ALL_MFG		(GENMASK(10, 9) | BIT(5) | GENMASK(3, 1))
#define PLL_BASE		0x13fa0000
#define GPUEBPLL_CON0		0x808

/* DT node gpueb@13c00000 */
#define EB_SRAM_PAGE		0x13c3f000
#define EB_GPR(n)		(0xd1c + (n) * 4)
#define EB_GPR_PMA		6
#define EB_GPR_LP_STATE		10
#define EB_GPR_IPI_MAGIC	13
#define EB_MBOX			0xd80
#define EB_REGS			0x13c60000
#define EB_DBG_PC		0x71c
#define EB_CTL			0x13c62000
#define CTL_TX_STS		0x00
#define CTL_IRQ_SET		0x04
#define CTL_IRQ_CLR		0x74
#define CTL_RX_STS		0x78

/* IPI_ID_GPUFREQ: pin 1. Offsets from gpueb_mbox_setup_pin_table over the DT tables. */
#define CH_GPUFREQ		1
#define GPUFREQ_TX		0x10
#define GPUFREQ_RX		0xe8
#define MSG_WORDS		8

#define CMD_INIT_SHARED_MEM	0
#define CMD_POWER_CONTROL	6
#define CMD_COMMIT		8
#define CMD_FIX_TARGET_OPPIDX	13
#define TARGET_GPU		1

/* Vendor gpufreq_v2.c gpufreq_shared_memory_init, gpueb-mem-table in the DT. */
#define SHARED_PA		0x7fe70000
#define SHARED_SIZE		SZ_16K
#define SHARED_MAGIC		0xbabadada
#define ST_OPPIDX		0x004
#define ST_OPP_NUM		0x00c
#define ST_POWER_COUNT		0x01c
#define ST_TEMPERATURE		0x030
#define ST_FGPU			0x044
#define ST_VGPU			0x05c
#define ST_POWER_CONTROL	0x0c4
#define ST_SHADER_PRESENT	0x0d0
#define ST_DUAL_BUCK		0x0fc
#define ST_TABLE		0x3ec	/* working_table_gpu: six words a row, kHz first */
#define ST_TABLE_ROW		24

#define GPU_BASE		0x13000000
#define GPU_SIZE		0x480000
#define GPU_CORE_FEATURES	0x008
#define GPU_SHADER_PRESENT_LO	0x100

static int stage;
module_param(stage, int, 0444);
MODULE_PARM_DESC(stage, "0 read only, 1 shared memory, 2 power on and read GPU_ID");
static bool keep;
module_param(keep, bool, 0444);
MODULE_PARM_DESC(keep, "With stage=2: stay loaded with the GPU on and add the panthor device");
static bool idle_power_off = true;
module_param(idle_power_off, bool, 0644);
MODULE_PARM_DESC(idle_power_off, "Power off MFG via GPUEB when Panthor runtime-suspends");
static unsigned int power_on_count;
module_param(power_on_count, uint, 0444);
static unsigned int power_off_count;
module_param(power_off_count, uint, 0444);
/*
 * Lower index is faster. -1 leaves the choice to t2_devfreq.c in titan2-panthor, the normal case. A
 * number holds that OPP, for measuring. This SoC reports no stack table: fstack follows fgpu.
 */
static int opp = -1;

struct eb_msg {
	u32 magic;
	u32 cmd;
	u32 target;
	u32 reserved;
	union {
		s32 oppidx;
		s32 return_value;
		u32 power_state;
		struct {
			u64 base;
			u32 size;
		} __packed shared_mem;
		u32 raw[4];
	} u;
};

static_assert(sizeof(struct eb_msg) == MSG_WORDS * 4);

static void __iomem *eb_sram, *eb_ctl, *eb_regs, *rpc, *shared;
static u32 ipi_magic;
static u32 eb_shader_present;
static bool gpu_on;
module_param(gpu_on, bool, 0444);
static DEFINE_MUTEX(power_lock);
static DEFINE_MUTEX(ipi_lock);
static struct platform_device *panthor_pdev;

static u32 read_once(phys_addr_t pa)
{
	void __iomem *p = ioremap(pa, 4);
	u32 v;

	if (!p)
		return 0;
	v = readl(p);
	iounmap(p);
	return v;
}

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

/* A read of a closed MFG block hangs the bus, so nothing here looks inside before these pass. */
static int check_outside(void)
{
	u32 mfg0 = read_once(SPM_BASE + SPM_MFG0_PWR_CON);
	u32 infra = read_once(IFRAO_BASE + INFRASYS_PROT_STA);
	u32 md = read_once(IFRAO_BASE + MD_MFGSYS_PROT_STA);
	u32 ebpll;

	pr_info("MFG0_PWR_CON %08x INFRASYS_PROT %08x MD_MFGSYS_PROT %08x\n", mfg0, infra, md);
	if ((mfg0 & SPM_ACKS) != SPM_ACKS) {
		pr_err("MFG0 is off: the bootloader did not leave GPUEB powered\n");
		return -ENODEV;
	}
	if ((infra & INFRASYS_PROT_MFG0) || (md & MD_MFGSYS_PROT_MFG0)) {
		pr_err("MFG0 bus protection is on\n");
		return -ENODEV;
	}
	/*
	 * Mainline MT8196 needs its EB clock on for GPR reads; here the DT gives
	 * no clock to enable.
	 */
	ebpll = read_once(PLL_BASE + GPUEBPLL_CON0);
	pr_info("GPUEBPLL_CON0 %08x\n", ebpll);
	if (!(ebpll & BIT(0))) {
		pr_err("GPUEB PLL is off\n");
		return -ENODEV;
	}
	return 0;
}

static void show_inside(void)
{
	u32 pma = readl(eb_sram + EB_GPR(EB_GPR_PMA));
	u32 magic = readl(eb_sram + EB_GPR(EB_GPR_IPI_MAGIC));
	void __iomem *pll;
	u32 pc0, pc1;

	pr_info("GPR6 %08x GPR10 %08x GPR13 %08x\n", pma, readl(eb_sram + EB_GPR(EB_GPR_LP_STATE)),
		magic);
	if (!pma && !magic) {
		pr_err("empty GPRs: not reading the GPUEB registers\n");
		return;
	}
	pc0 = readl(eb_regs + EB_DBG_PC);
	msleep(20);
	pc1 = readl(eb_regs + EB_DBG_PC);
	pr_info("EB PC %08x then %08x, RPC status %08x\n", pc0, pc1, readl(rpc + RPC_PWR_STATUS));
	pll = ioremap(PLL_BASE, SZ_4K);
	if (pll) {
		pr_info("MFGPLL %08x %08x, GPUEBPLL %08x %08x, MFGSCPLL %08x %08x\n",
			readl(pll + 0x008), readl(pll + 0x00c), readl(pll + 0x808),
			readl(pll + 0x80c), readl(pll + 0xc08), readl(pll + 0xc0c));
		iounmap(pll);
	}
}

/* One request and its reply, polled like the vendor IPI_SEND_POLLING. */
static int eb_call(struct eb_msg *msg)
{
	u32 *words = (u32 *)msg;
	u32 sts;
	int i, ret;

	msg->magic = ipi_magic;
	mutex_lock(&ipi_lock);
	ret = readl_poll_timeout(eb_ctl + CTL_TX_STS, sts, !(sts & BIT(CH_GPUFREQ)), 50, 100000);
	if (ret) {
		pr_err("gpufreq channel stays busy: %08x\n", sts);
		goto out;
	}
	/*
	 * A reply arriving after an earlier call timed out must not pass for the
	 * answer to this one.
	 */
	writel(BIT(CH_GPUFREQ), eb_ctl + CTL_IRQ_CLR);
	for (i = 0; i < MSG_WORDS; i++)
		writel(words[i], eb_sram + EB_MBOX + GPUFREQ_TX + i * 4);
	writel(BIT(CH_GPUFREQ), eb_ctl + CTL_IRQ_SET);

	ret = readl_poll_timeout(eb_ctl + CTL_RX_STS, sts, sts & BIT(CH_GPUFREQ), 50, 1000000);
	if (sts & ~BIT(CH_GPUFREQ)) {
		/* Nothing else listens yet; a stuck pin could block the firmware. */
		pr_warn("other pins pending: %08x\n", sts);
		writel(sts & ~BIT(CH_GPUFREQ), eb_ctl + CTL_IRQ_CLR);
	}
	if (ret) {
		pr_err("no reply to command %u: %08x\n", msg->cmd, sts);
		goto out;
	}
	writel(BIT(CH_GPUFREQ), eb_ctl + CTL_IRQ_CLR);
	for (i = 0; i < MSG_WORDS; i++)
		words[i] = readl(eb_sram + EB_MBOX + GPUFREQ_RX + i * 4);
	if (msg->u.return_value < 0) {
		pr_err_ratelimited("command %u returned %d\n", msg->cmd, msg->u.return_value);
		ret = -EPROTO;
	}
out:
	mutex_unlock(&ipi_lock);
	return ret;
}

static int set_opp(int cmd, int value)
{
	struct eb_msg msg = { .cmd = cmd, .target = TARGET_GPU, .u.oppidx = value };

	return eb_call(&msg);
}

static int opp_param_set(const char *val, const struct kernel_param *kp)
{
	int value, ret;

	ret = kstrtoint(val, 0, &value);
	if (ret)
		return ret;
	if (value < -1 || (shared && value >= (int)readl(shared + ST_OPP_NUM)))
		return -ERANGE;
	mutex_lock(&power_lock);
	if (gpu_on) {
		ret = set_opp(CMD_FIX_TARGET_OPPIDX, value);
		if (ret) {
			mutex_unlock(&power_lock);
			return ret;
		}
	}
	opp = value;
	mutex_unlock(&power_lock);
	return 0;
}

static const struct kernel_param_ops opp_param_ops = {
	.set = opp_param_set,
	.get = param_get_int,
};
module_param_cb(opp, &opp_param_ops, &opp, 0644);
MODULE_PARM_DESC(opp, "OPP index to hold, -1 lets the governor choose");

/* Exported for t2_devfreq.c and panthor_device.c */
int titan2_gpueb_opp_count(void)
{
	return shared ? readl(shared + ST_OPP_NUM) : 0;
}
EXPORT_SYMBOL_GPL(titan2_gpueb_opp_count);

unsigned int titan2_gpueb_opp_khz(int index)
{
	int count;

	if (!shared || index < 0)
		return 0;
	count = (int)readl(shared + ST_OPP_NUM);
	if (index >= count)
		return 0;
	return readl(shared + ST_TABLE + index * ST_TABLE_ROW);
}
EXPORT_SYMBOL_GPL(titan2_gpueb_opp_khz);

/* Refused while a number is held or MFG is powered off. */
int titan2_gpueb_commit(int index)
{
	int ret;

	mutex_lock(&power_lock);
	if (opp >= 0 || !gpu_on)
		ret = -EBUSY;
	else
		ret = set_opp(CMD_COMMIT, index);
	mutex_unlock(&power_lock);
	return ret;
}
EXPORT_SYMBOL_GPL(titan2_gpueb_commit);

/* Degrees C, as the firmware last read them. It keeps this current while the GPU has power. */
int titan2_gpueb_temperature(void)
{
	return shared ? (int)readl(shared + ST_TEMPERATURE) : 0;
}
EXPORT_SYMBOL_GPL(titan2_gpueb_temperature);

static void show_status(const char *when)
{
	pr_info("%s: magic %08x oppidx %d of %d, %u kHz, vgpu %u x10uV, power_count %d, power_control %u, shader_present %08x, dual_buck %u\n",
		when, readl(shared), readl(shared + ST_OPPIDX), readl(shared + ST_OPP_NUM),
		readl(shared + ST_FGPU), readl(shared + ST_VGPU), readl(shared + ST_POWER_COUNT),
		readl(shared + ST_POWER_CONTROL), readl(shared + ST_SHADER_PRESENT),
		readl(shared + ST_DUAL_BUCK));
}

static int init_shared(void)
{
	struct eb_msg msg = { .cmd = CMD_INIT_SHARED_MEM };
	int ret;

	ipi_magic = readl(eb_sram + EB_GPR(EB_GPR_IPI_MAGIC));
	if (!ipi_magic) {
		pr_err("GPR13 is zero: no GPUEB firmware has published its IPI magic\n");
		return -ENODEV;
	}
	/* The vendor clears GPR13 after reading it. Leave it, so this module can load again. */
	shared = ioremap_wc(SHARED_PA, SHARED_SIZE);
	if (!shared)
		return -ENOMEM;
	/*
	 * The magic word can survive a reboot; firmware restarted by LK must be
	 * told again.
	 */
	memset_io(shared, 0, SHARED_SIZE);
	msg.u.shared_mem.base = SHARED_PA;
	msg.u.shared_mem.size = SHARED_SIZE;
	ret = eb_call(&msg);
	if (ret)
		return ret;
	if (readl(shared) != SHARED_MAGIC) {
		pr_err("firmware did not fill the shared status: %08x\n", readl(shared));
		return -EIO;
	}
	show_status("shared");
	return 0;
}

static int power_control(bool on)
{
	struct eb_msg msg = { .cmd = CMD_POWER_CONTROL, .u.power_state = on };
	int ret;

	/* The vendor gpufreq_power_control skips the IPI when the firmware reports this as 0. */
	if (!readl(shared + ST_POWER_CONTROL))
		return 0;
	ret = eb_call(&msg);
	if (!ret)
		gpu_on = on;
	return ret;
}

/*
 * Returns 0 if MFG was already powered on, 1 if it transitioned OFF -> ON (caller must perform
 * a full slow reset), or a negative errno if MFG did not power on.
 */
int titan2_gpueb_power_on(void)
{
	u32 status;
	int ret;

	mutex_lock(&power_lock);
	if (gpu_on) {
		mutex_unlock(&power_lock);
		return 0;
	}
	ret = power_control(true);
	if (!ret) {
		ret = readl_poll_timeout(rpc + RPC_PWR_STATUS, status,
					 status & RPC_MFG1, 50, 10000);
		if (ret) {
			pr_err("MFG1 stayed off after runtime power on: %08x\n", status);
			power_control(false);
		}
	}
	if (!ret && opp >= 0)
		set_opp(CMD_FIX_TARGET_OPPIDX, opp);
	if (!ret) {
		power_on_count++;
		ret = 1;
	}
	mutex_unlock(&power_lock);
	return ret;
}
EXPORT_SYMBOL_GPL(titan2_gpueb_power_on);

int titan2_gpueb_power_off(void)
{
	int ret = 0;

	mutex_lock(&power_lock);
	if (READ_ONCE(idle_power_off) && gpu_on) {
		ret = power_control(false);
		if (!ret)
			power_off_count++;
	}
	mutex_unlock(&power_lock);
	return ret;
}
EXPORT_SYMBOL_GPL(titan2_gpueb_power_off);

/* The firmware keeps a held OPP after this module has gone. */
static void release_hold(void)
{
	if (gpu_on && opp >= 0)
		set_opp(CMD_FIX_TARGET_OPPIDX, -1);
}

static int power_gpu_and_look(void)
{
	void __iomem *gpu;
	u32 status, id, present, features;
	int ret;

	ret = power_control(true);
	if (ret)
		return ret;
	status = readl(rpc + RPC_PWR_STATUS);
	pr_info("after power on: RPC status %08x (all MFG is %08lx)\n", status, RPC_ALL_MFG);
	show_status("on");
	if (!(status & RPC_MFG1)) {
		/* power_control 0 means always on, and the same register still tells. */
		pr_err("MFG1 is off, not reading the GPU\n");
		return -EIO;
	}
	gpu = ioremap(GPU_BASE, SZ_4K);
	if (!gpu)
		return -ENOMEM;
	id = readl(gpu);
	present = readl(gpu + GPU_SHADER_PRESENT_LO);
	/* Mesa 26.3 pan_get_model wants variant 4 for G615: the low byte of this register. */
	features = readl(gpu + GPU_CORE_FEATURES);
	iounmap(gpu);
	eb_shader_present = readl(shared + ST_SHADER_PRESENT);
	pr_info("GPU_ID %08x (arch %u.%u product %u), CORE_FEATURES %08x, SHADER_PRESENT %08x, firmware mask %08x\n",
		id, id >> 28, (id >> 24) & 0xf, (id >> 16) & 0xf, features, present,
		eb_shader_present);
	if (opp >= 0) {
		ret = set_opp(CMD_FIX_TARGET_OPPIDX, opp);
		if (ret)
			return ret;
	}
	show_status("set");
	return 0;
}

/* For panthor_hw.c, as kbase does at mali_kbase_gpuprops.c:155-172. */
u32 titan2_gpueb_shader_present(void)
{
	return eb_shader_present;
}
EXPORT_SYMBOL_GPL(titan2_gpueb_shader_present);

/*
 * The DT node has compatible mediatek,mali and suppliers nothing binds to here, so fw_devlink would
 * hold it back, and titan2-lk-kms already uses a device of its own. Panthor binds to this by name.
 */
static int add_panthor_device(void)
{
	struct device_node *np = of_find_compatible_node(NULL, NULL, "mediatek,mali");
	struct resource res[4] = {
		DEFINE_RES_MEM(GPU_BASE, GPU_SIZE),
	};
	static const char *const names[][2] = {
		{ "JOB", "job" },
		{ "MMU", "mmu" },
		{ "GPU", "gpu" },
	};
	struct platform_device_info info = {
		.name = "panthor",
		.id = PLATFORM_DEVID_NONE,
		.res = res,
		.num_res = ARRAY_SIZE(res),
		.dma_mask = DMA_BIT_MASK(40),
	};
	int i;

	if (!np)
		return -ENODEV;
	for (i = 0; i < ARRAY_SIZE(names); i++) {
		int irq = of_irq_get_byname(np, names[i][0]);

		if (irq <= 0) {
			of_node_put(np);
			return irq ?: -EINVAL;
		}
		res[i + 1] = DEFINE_RES_IRQ_NAMED(irq, names[i][1]);
	}
	of_node_put(np);
	panthor_pdev = platform_device_register_full(&info);
	return PTR_ERR_OR_ZERO(panthor_pdev);
}

static void unmap_all(void)
{
	if (shared)
		iounmap(shared);
	if (rpc)
		iounmap(rpc);
	if (eb_regs)
		iounmap(eb_regs);
	if (eb_ctl)
		iounmap(eb_ctl);
	if (eb_sram)
		iounmap(eb_sram);
}

static int __init titan2_gpueb_init(void)
{
	int ret;

	if (!right_device())
		return -ENODEV;
	ret = check_outside();
	if (ret)
		return ret;
	eb_sram = ioremap(EB_SRAM_PAGE, SZ_4K);
	eb_ctl = ioremap(EB_CTL, SZ_4K);
	eb_regs = ioremap(EB_REGS, SZ_4K);
	rpc = ioremap(RPC_PAGE, SZ_4K);
	if (!eb_sram || !eb_ctl || !eb_regs || !rpc) {
		ret = -ENOMEM;
		goto err;
	}
	show_inside();
	/*
	 * Nothing has changed up to here. Not staying loaded reports state
	 * without leaving a driver bound.
	 */
	ret = -ECANCELED;
	if (stage < 1)
		goto err;
	ret = init_shared();
	if (ret)
		goto err;
	ret = -ECANCELED;
	if (stage < 2)
		goto err;
	ret = power_gpu_and_look();
	if (ret)
		goto err_off;
	ret = -ECANCELED;
	if (!keep)
		goto err_off;
	ret = add_panthor_device();
	if (ret)
		goto err_off;
	return 0;

err_off:
	release_hold();
	if (gpu_on)
		power_control(false);
	show_inside();
err:
	unmap_all();
	return ret;
}

static void __exit titan2_gpueb_exit(void)
{
	platform_device_unregister(panthor_pdev);
	release_hold();
	if (gpu_on)
		power_control(false);
	unmap_all();
}

module_init(titan2_gpueb_init);
module_exit(titan2_gpueb_exit);

MODULE_DESCRIPTION("Titan 2: GPU power through the GPUEB firmware the bootloader started");
MODULE_LICENSE("GPL");
