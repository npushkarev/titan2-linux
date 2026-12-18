// SPDX-License-Identifier: GPL-2.0-only
/*
 * Titan 2 (MT6878): staged SCP & SensorHub Linux IIO driver.
 *
 * Boots the MediaTek MT6878 RISC-V SCP firmware loaded by LK (scp_a), talks to
 * the SensorHub firmware (sensor/2.0) over MBOX1 + non-secure shared DRAM, and
 * exposes hardware sensors through standard Linux IIO (direct sysfs + streaming
 * kfifo buffers on motion/fusion sensors) with on-demand activation and
 * automatic idle power-down:
 *   - titan2-accel        (sh3201_acc,  IIO_ACCEL,     m/s^2,  kfifo stream)
 *   - titan2-gyro         (sh3201_gyro, IIO_ANGL_VEL,  rad/s,  kfifo stream)
 *   - titan2-magn         (st480ms,     IIO_MAGN,      Gauss,  kfifo stream)
 *   - titan2-als          (stk3a5x_als, IIO_LIGHT,     lux)
 *   - titan2-proximity    (stk3a5x_ps,  IIO_PROXIMITY, near=100 / far=0, nearlevel=50)
 *   - titan2-gravity      (gravity,     IIO_GRAVITY,   m/s^2,  kfifo stream)
 *   - titan2-linear-accel (linear_acc,  IIO_ACCEL,     m/s^2,  kfifo stream)
 *   - titan2-rotvec       (rot_vec,     IIO_ROT,       unit q, kfifo stream)
 *   - titan2-step-counter (step_count,  IIO_STEPS,     cumulative steps)
 *
 *   stage=0  strictly read-only outside check (VLP_CKSYS, VLPCFG_REG, shared DRAM).
 *   stage=1  SMC RESOURCE_REQ(26M) + NS CFGREG_AP, MBOX1, CORE0, TCM read.
 *   stage=2  boot/attach SCP + SensorHub; keep=0 probes & unloads, keep=1 registers IIO.
 */
#define pr_fmt(fmt) "titan2-scp: " fmt

#include <linux/arm-smccc.h>
#include <linux/atomic.h>
#include <linux/bits.h>
#include <linux/completion.h>
#include <linux/delay.h>
#include <linux/iio/buffer.h>
#include <linux/iio/buffer_impl.h>
#include <linux/iio/iio.h>
#include <linux/interrupt.h>
#include <linux/io.h>
#include <linux/jiffies.h>
#include <linux/kfifo.h>
#include <linux/math64.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/of_irq.h>
#include <linux/platform_device.h>
#include <linux/poll.h>
#include <linux/sizes.h>
#include <linux/slab.h>
#include <linux/spinlock.h>
#include <linux/string.h>
#include <linux/wait.h>
#include <linux/workqueue.h>

#include "titan2-scp-proto.h"

#define TITAN2_SERIAL_PREFIX	"TITAN2"

static char *expected_serial = "";
module_param(expected_serial, charp, 0444);
MODULE_PARM_DESC(expected_serial, "Optional exact Titan 2 device serial pin");

/* MT6878 ATF SIP SMC IDs (vendor mtk_sip_svc.h, ARM64 SMC64 convention) */
#define MTK_SIP_SMC64(fn) \
	ARM_SMCCC_CALL_VAL(ARM_SMCCC_FAST_CALL, ARM_SMCCC_SMC_64, \
			   ARM_SMCCC_OWNER_SIP, (fn))
#define MTK_SIP_SCP_DVFS_CONTROL	MTK_SIP_SMC64(0x232)
#define MTK_SIP_TINYSYS_SCP_CONTROL	MTK_SIP_SMC64(0x528)

/* SCP DVFS SMC ops (vendor scp_dvfs.h) */
#define SCP_DVFS_OP_RESOURCE_REQ	1
#define SCP_REQ_RELEASE			0U
#define SCP_REQ_26M			BIT(0)

/* SCP Control SMC ops (vendor scp_helper.h) */
#define SCP_OP_RESET_RELEASE		3

/* MT6878 VLP always-on non-secure blocks (verified from live DT) */
#define VLP_CKSYS_BASE		0x1c012000
#define VLP_CLK_CFG_0		0x0008
#define VLP_CLK_CFG_3		0x002c
#define VLP_SCP_PDN_BIT		BIT(7)

#define VLPCFG_REG_BASE		0x1c00c000
#define VLP_AXI_PROT_STA	0x0220

/* INFRACFG_AO awake handshake registers (vendor scp_reg.h / scp_awake.c) */
#define INFRACFG_AO_BASE	0x10001000
#define INFRA_IRQ_SET_OFF	0x0b14
#define INFRA_IRQ_CLR_OFF	0x0b18
#define AP_AWAKE_LOCK_BIT	BIT(0)
#define AP_AWAKE_UNLOCK_BIT	BIT(1)

/* Non-secure SCP shared DRAM (mblock-28-reserve-memory-scp_share) */
#define SCP_SHARE_PA		0x8e000000
#define SCP_SHARE_SIZE		0x011c8000

/* Non-secure SCP blocks (never touch 0xb8000000, 0x1cb21000, or 0x1cb2a000) */
#define SCP_SRAM_BASE		0x1c400000
#define SCP_CORE0_BASE		0x1cb30000
#define SCP_CFGREG_AP_BASE	0x1cb50000
#define SCP_MBOX1_BASE		0x1cbb0000

#define CORE_STATUS		0x0070
#define CORE_MON_PC		0x0080
#define CORE_T1_MON_PC		0x0160
#define CFGREG_AP_IPC_CLR	0x0018

#define MBOX_SET_OFF		0x0100
#define MBOX_CLR_OFF		0x010c

/*
 * MBOX1 slot offsets (4-byte slots) and IRQ bit indices verified against
 * vendor mbox_setup_pin_table(1) with is64d=1 from live DT send/recv-table.
 */
#define PIN_TX_CTRL_SLOT	10
#define PIN_TX_CTRL_BIT		BIT(5)
#define PIN_TX_NOTIFY_SLOT	26
#define PIN_TX_NOTIFY_BIT	BIT(13)

#define PIN_RX_ERR1_SLOT	34
#define PIN_RX_ERR1_BIT		BIT(17)
#define PIN_RX_READY1_SLOT	50
#define PIN_RX_READY1_BIT	BIT(25)
#define PIN_RX_CTRL_SLOT	52
#define PIN_RX_CTRL_BIT		BIT(26)
#define PIN_RX_NOTIFY_SLOT	54
#define PIN_RX_NOTIFY_BIT	BIT(27)

/* Reserved memory IDs from vendor scp.h */
#define MEM_ID_SENS		2
#define MEM_ID_SENS_SUPER	8
#define MEM_ID_SENS_LIST	9
#define MEM_ID_SENS_DEBUG	10
#define MEM_ID_SENS_CUST_W	11
#define MEM_ID_SENS_CUST_R	12
#define MEM_ID_NUM		20

#define MAX_DISCOVERED_SENSORS	32
#define SENSOR_IDLE_MS		5000
#define SENSOR_DEFAULT_HZ	20U
#define SENSOR_MIN_HZ		5U
#define SENSOR_MAX_HZ		100U
#define SENSOR_SAMPLE_DELAY_NS	50000000LL	/* 20 Hz */

enum t2_iio_kind {
	T2_IIO_ACCEL = 0,
	T2_IIO_GYRO,
	T2_IIO_MAGN,
	T2_IIO_ALS,
	T2_IIO_PROX,
	T2_IIO_GRAVITY,
	T2_IIO_LINEAR_ACCEL,
	T2_IIO_ROTVEC,
	T2_IIO_STEPS,
	T2_IIO_COUNT,
};

struct scp_mem_region {
	u32 phys;
	u32 size;
	void __iomem *virt;
};

struct t2_sensor_slot {
	u8 sensor_type;
	u32 gain;
	bool discovered;
	bool active;
	bool streaming;
	bool has_sample;
	u32 samp_freq_hz;
	s64 sample_delay_ns;
	s32 val[4];
	u64 sample_seq;
	unsigned long last_read_jiffies;
};

struct t2_scp_ctx {
	struct platform_device *pdev;
	void __iomem *mbox;
	void __iomem *cfg_ap;
	void __iomem *core0;
	void __iomem *infra;
	void __iomem *share;
	int mbox_irq;

	struct scp_mem_region regions[MEM_ID_NUM];
	u32 data_rp;
	u32 data_wp;

	struct mutex tx_lock;		/* serializes SCP mailbox TX requests */
	struct mutex state_lock;	/* protects sensor slot state and enable/disable */
	spinlock_t rx_lock;		/* protects RX ack/sample fields shared with IRQ */
	u8 seq;

	struct completion scp_ready_done;
	struct completion sh_ready_done;
	struct completion list_done;
	struct completion ctrl_done;

	u32 ready_tcm_size;
	u32 list_wp;
	struct titan2_sh_ack last_ack;

	struct work_struct rx_work;
	struct delayed_work idle_work;
	wait_queue_head_t sample_wq;

	atomic64_t irq_count;
	atomic64_t sample_count;
	bool ready;

	struct titan2_sh_mem_info discovered[MAX_DISCOVERED_SENSORS];
	int discovered_count;

	struct t2_sensor_slot slots[T2_IIO_COUNT];
	struct iio_dev *indio[T2_IIO_COUNT];
};

struct t2_scan3 {
	s32 ch[3];
	s32 pad;
	aligned_s64 ts;
};

struct t2_scan4 {
	s32 ch[4];
	aligned_s64 ts;
};

struct t2_iio_priv {
	struct t2_scp_ctx *ctx;
	enum t2_iio_kind kind;
};

static int stage = 2;
module_param(stage, int, 0444);
MODULE_PARM_DESC(stage, "0 outside read, 1 NS SCP probe, 2 boot SCP + SensorHub");

static bool keep = true;
module_param(keep, bool, 0444);
MODULE_PARM_DESC(keep, "With stage=2: stay loaded and expose Linux IIO sensors");

static struct t2_scp_ctx *g_ctx;

static const u8 kind_to_sensor_type[T2_IIO_COUNT] = {
	[T2_IIO_ACCEL]        = T2_SENS_ACCEL,
	[T2_IIO_GYRO]         = T2_SENS_GYRO,
	[T2_IIO_MAGN]         = T2_SENS_MAG,
	[T2_IIO_ALS]          = T2_SENS_LIGHT,
	[T2_IIO_PROX]         = T2_SENS_PROXIMITY,
	[T2_IIO_GRAVITY]      = T2_SENS_GRAVITY,
	[T2_IIO_LINEAR_ACCEL] = T2_SENS_LINEAR_ACCEL,
	[T2_IIO_ROTVEC]       = T2_SENS_ROT_VEC,
	[T2_IIO_STEPS]        = T2_SENS_STEP_COUNTER,
};

static const char *const kind_to_name[T2_IIO_COUNT] = {
	[T2_IIO_ACCEL]        = "titan2-accel",
	[T2_IIO_GYRO]         = "titan2-gyro",
	[T2_IIO_MAGN]         = "titan2-magn",
	[T2_IIO_ALS]          = "titan2-als",
	[T2_IIO_PROX]         = "titan2-proximity",
	[T2_IIO_GRAVITY]      = "titan2-gravity",
	[T2_IIO_LINEAR_ACCEL] = "titan2-linear-accel",
	[T2_IIO_ROTVEC]       = "titan2-rotvec",
	[T2_IIO_STEPS]        = "titan2-step-counter",
};

static const bool kind_has_buffer[T2_IIO_COUNT] = {
	[T2_IIO_ACCEL]        = true,
	[T2_IIO_GYRO]         = true,
	[T2_IIO_MAGN]         = true,
	[T2_IIO_ALS]          = false,
	[T2_IIO_PROX]         = false,
	[T2_IIO_GRAVITY]      = true,
	[T2_IIO_LINEAR_ACCEL] = true,
	[T2_IIO_ROTVEC]       = true,
	[T2_IIO_STEPS]        = false,
};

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

static u32 read_reg_once(phys_addr_t pa)
{
	void __iomem *p = ioremap(pa, 4);
	u32 v;

	if (!p)
		return 0xdeadbeef;
	v = readl(p);
	iounmap(p);
	return v;
}

static unsigned long smc_scp_resource_req(u32 req)
{
	struct arm_smccc_res res;

	arm_smccc_smc(MTK_SIP_SCP_DVFS_CONTROL, SCP_DVFS_OP_RESOURCE_REQ,
		      req, 0, 0, 0, 0, 0, &res);
	return res.a0;
}

static unsigned long smc_scp_reset_release(void)
{
	struct arm_smccc_res res;

	arm_smccc_smc(MTK_SIP_TINYSYS_SCP_CONTROL, SCP_OP_RESET_RELEASE,
		      0, 0, 0, 0, 0, 0, &res);
	return res.a0;
}

static bool scp_awake_pulse(struct t2_scp_ctx *ctx, u32 bit)
{
	int t;
	bool acked = false;

	if (!ctx->infra)
		return false;
	writel(0xa0 | bit, ctx->infra + INFRA_IRQ_SET_OFF);
	for (t = 0; t < 2000; t++) {
		u32 tmp = readl(ctx->infra + INFRA_IRQ_SET_OFF);

		if ((tmp & 0xa0) != 0xa0)
			break;
		if (!(tmp & bit)) {
			acked = true;
			break;
		}
		usleep_range(10, 20);
	}
	writel(0xa0 | bit, ctx->infra + INFRA_IRQ_CLR_OFF);
	return acked;
}

static void mbox_write_words(void __iomem *mbox, u32 slot, const void *src, size_t bytes)
{
	const u32 *w = src;
	size_t words = (bytes + 3) / 4;
	size_t i;

	for (i = 0; i < words; i++)
		writel(w[i], mbox + (slot + i) * 4);
	/* Ensure mailbox payload words reach SRAM before ringing the SCP doorbell. */
	wmb();
}

static void mbox_read_words(void __iomem *mbox, u32 slot, void *dst, size_t bytes)
{
	u32 *w = dst;
	size_t words = (bytes + 3) / 4;
	size_t i;

	for (i = 0; i < words; i++)
		w[i] = readl(mbox + (slot + i) * 4);
}

static void mbox_clear_bits(struct t2_scp_ctx *ctx, u32 bits)
{
	writel(bits, ctx->mbox + MBOX_CLR_OFF);
	writel(0x1, ctx->cfg_ap + CFGREG_AP_IPC_CLR);
	/* Flush mailbox and IPC ACK writes before leaving the handler. */
	wmb();
}

static int wait_mbox_tx_free(struct t2_scp_ctx *ctx, u32 bit, int timeout_ms)
{
	int t;

	for (t = 0; t < timeout_ms * 10; t++) {
		if (!(readl(ctx->mbox + MBOX_SET_OFF) & bit))
			return 0;
		usleep_range(100, 150);
	}
	return -EBUSY;
}

static int parse_scp_mem_table(void __iomem *share_virt,
			       struct scp_mem_region regions[MEM_ID_NUM])
{
	struct device_node *np;
	u32 secdump_sz = 0;
	u32 sizes[MEM_ID_NUM] = { 0 };
	u32 aligns[MEM_ID_NUM] = { 0 };
	int elems, i;
	u32 off = 0;

	memset(regions, 0, sizeof(*regions) * MEM_ID_NUM);
	np = of_find_compatible_node(NULL, NULL, "mediatek,scp");
	if (!np)
		return -ENODEV;

	of_property_read_u32(np, "secure-dump-size", &secdump_sz);
	elems = of_property_count_u32_elems(np, "scp-mem-tbl");
	if (elems < 3) {
		of_node_put(np);
		return -EINVAL;
	}
	for (i = 0; i + 2 < elems; i += 3) {
		u32 id = 0, sz = 0, al = 0;

		of_property_read_u32_index(np, "scp-mem-tbl", i, &id);
		of_property_read_u32_index(np, "scp-mem-tbl", i + 1, &sz);
		of_property_read_u32_index(np, "scp-mem-tbl", i + 2, &al);
		if (i == 0 && secdump_sz)
			sz = secdump_sz;
		if (id < MEM_ID_NUM) {
			sizes[id] = sz;
			aligns[id] = al;
		}
	}
	of_node_put(np);

	for (i = 0; i < MEM_ID_NUM; i++) {
		if (aligns[i])
			off = (off + aligns[i] - 1) & ~(aligns[i] - 1);
		if (off + sizes[i] > SCP_SHARE_SIZE)
			return -ENOSPC;
		regions[i].phys = SCP_SHARE_PA + off;
		regions[i].size = sizes[i];
		regions[i].virt = share_virt + off;
		off += sizes[i];
	}
	return 0;
}

static void init_ring_mem(const struct scp_mem_region *r, u32 item_size)
{
	u32 usable = titan2_sh_ring_usable_bytes(r->size, item_size);
	struct titan2_sh_mem_hdr hdr = {
		.rp = 0,
		.wp = 0,
		.buffer_size = usable,
		.item_size = item_size,
	};

	if (!r->virt || !usable)
		return;
	memcpy_toio(r->virt, &hdr, sizeof(hdr));
	/* Commit ring header in WC shared memory before advertising buffers to SCP. */
	wmb();
}

static irqreturn_t titan2_mbox1_isr(int irq, void *dev_id)
{
	struct t2_scp_ctx *ctx = dev_id;
	u32 clr, handled = 0;
	unsigned long flags;

	clr = readl(ctx->mbox + MBOX_CLR_OFF);
	if (!clr)
		return IRQ_NONE;

	atomic64_inc(&ctx->irq_count);

	if (clr & PIN_RX_READY1_BIT) {
		ctx->ready_tcm_size = readl(ctx->mbox + PIN_RX_READY1_SLOT * 4);
		handled |= PIN_RX_READY1_BIT;
		complete(&ctx->scp_ready_done);
	}

	if (clr & PIN_RX_CTRL_BIT) {
		struct titan2_sh_ack ack;

		mbox_read_words(ctx->mbox, PIN_RX_CTRL_SLOT, &ack, sizeof(ack));
		spin_lock_irqsave(&ctx->rx_lock, flags);
		ctx->last_ack = ack;
		spin_unlock_irqrestore(&ctx->rx_lock, flags);
		handled |= PIN_RX_CTRL_BIT;
		complete(&ctx->ctrl_done);
	}

	if (clr & PIN_RX_NOTIFY_BIT) {
		struct titan2_sh_notify ntf;

		mbox_read_words(ctx->mbox, PIN_RX_NOTIFY_SLOT, &ntf, sizeof(ntf));
		handled |= PIN_RX_NOTIFY_BIT;
		if (titan2_sh_verify_notify(&ntf)) {
			switch (ntf.command) {
			case SH_NOTIFY_READY:
				complete(&ctx->sh_ready_done);
				break;
			case SH_NOTIFY_LIST:
				ctx->list_wp = (u32)ntf.value[0];
				complete(&ctx->list_done);
				break;
			case SH_NOTIFY_DATA:
			case SH_NOTIFY_FULL:
				spin_lock_irqsave(&ctx->rx_lock, flags);
				ctx->data_wp = (u32)ntf.value[0];
				spin_unlock_irqrestore(&ctx->rx_lock, flags);
				schedule_work(&ctx->rx_work);
				break;
			default:
				break;
			}
		}
	}

	if (clr & PIN_RX_ERR1_BIT) {
		char errbuf[44] = { 0 };

		mbox_read_words(ctx->mbox, PIN_RX_ERR1_SLOT, errbuf, 40);
		handled |= PIN_RX_ERR1_BIT;
		pr_warn_ratelimited("SCP ERR1: %.40s\n", errbuf);
	}

	/* Clear any other unexpected bits on mbox1 so the GIC line cannot storm */
	mbox_clear_bits(ctx, clr | handled);
	return IRQ_HANDLED;
}

static void titan2_rx_work_fn(struct work_struct *work)
{
	struct t2_scp_ctx *ctx = container_of(work, struct t2_scp_ctx, rx_work);
	struct scp_mem_region *data_r = &ctx->regions[MEM_ID_SENS];
	struct titan2_sh_mem_hdr hdr;
	unsigned long flags;
	u32 wp, rp, avail;
	int budget = 256;
	bool updated = false;

	if (!data_r->virt)
		return;

	memcpy_fromio(&hdr, data_r->virt, sizeof(hdr));
	if (!hdr.buffer_size || hdr.item_size != sizeof(struct titan2_sh_mem_data))
		return;

	spin_lock_irqsave(&ctx->rx_lock, flags);
	wp = ctx->data_wp;
	rp = ctx->data_rp;
	spin_unlock_irqrestore(&ctx->rx_lock, flags);

	if (wp >= hdr.buffer_size || rp >= hdr.buffer_size)
		return;

	/* Fast-forward stale backlog (e.g. after re-attach) to the latest 8 samples */
	avail = titan2_sh_ring_available(rp, wp, hdr.buffer_size);
	if (avail > 32 * sizeof(struct titan2_sh_mem_data)) {
		u32 keep_bytes = 8 * sizeof(struct titan2_sh_mem_data);

		rp = (wp + hdr.buffer_size - keep_bytes) % hdr.buffer_size;
	}

	while (rp != wp && budget-- > 0) {
		struct titan2_sh_mem_data d;
		int k;

		memcpy_fromio(&d, data_r->virt + sizeof(hdr) + rp, sizeof(d));
		rp = (rp + sizeof(d)) % hdr.buffer_size;
		atomic64_inc(&ctx->sample_count);

		/* Ignore non-data actions (flush/bias/cali/temp/test) */
		if (d.action != 0)
			continue;

		for (k = 0; k < T2_IIO_COUNT; k++) {
			if (ctx->slots[k].sensor_type == d.sensor_type) {
				struct iio_dev *indio = ctx->indio[k];

				spin_lock_irqsave(&ctx->rx_lock, flags);
				ctx->slots[k].val[0] = d.value[0];
				ctx->slots[k].val[1] = d.value[1];
				ctx->slots[k].val[2] = d.value[2];
				ctx->slots[k].val[3] = d.value[3];
				WRITE_ONCE(ctx->slots[k].has_sample, true);
				WRITE_ONCE(ctx->slots[k].sample_seq,
					   ctx->slots[k].sample_seq + 1);
				spin_unlock_irqrestore(&ctx->rx_lock, flags);

				if (indio && READ_ONCE(ctx->slots[k].streaming) &&
				    iio_buffer_enabled(indio)) {
					if (k == T2_IIO_ROTVEC) {
						struct t2_scan4 scan4 = {
							.ch = {
								d.value[0], d.value[1],
								d.value[2], d.value[3],
							},
						};

						iio_push_to_buffers_with_timestamp(indio, &scan4,
										   d.timestamp);
					} else {
						struct t2_scan3 scan3 = {
							.ch = {
								d.value[0], d.value[1], d.value[2],
							},
						};

						iio_push_to_buffers_with_timestamp(indio, &scan3,
										   d.timestamp);
					}
				}
				updated = true;
				break;
			}
		}
	}

	spin_lock_irqsave(&ctx->rx_lock, flags);
	ctx->data_rp = rp;
	spin_unlock_irqrestore(&ctx->rx_lock, flags);

	/* Order local sample copy and rp update before publishing rp to SCP. */
	smp_wmb();
	writel(rp, data_r->virt);

	if (updated)
		wake_up_all(&ctx->sample_wq);
	/* Continue draining if the per-invocation budget ran out before catching up to wp. */
	if (rp != wp && READ_ONCE(ctx->ready))
		schedule_work(&ctx->rx_work);
}

static int send_sh_notify(struct t2_scp_ctx *ctx, u8 sensor_type, u8 cmd,
			  const s32 *vals, u8 val_bytes)
{
	struct titan2_sh_notify ntf;
	int ret;

	mutex_lock(&ctx->tx_lock);
	scp_awake_pulse(ctx, AP_AWAKE_LOCK_BIT);
	ret = wait_mbox_tx_free(ctx, PIN_TX_NOTIFY_BIT, 200);
	if (!ret) {
		titan2_sh_build_notify(&ntf, ctx->seq++, sensor_type, cmd, vals, val_bytes);
		mbox_write_words(ctx->mbox, PIN_TX_NOTIFY_SLOT, &ntf, sizeof(ntf));
		writel(PIN_TX_NOTIFY_BIT, ctx->mbox + MBOX_SET_OFF);
	}
	scp_awake_pulse(ctx, AP_AWAKE_UNLOCK_BIT);
	mutex_unlock(&ctx->tx_lock);
	return ret;
}

static int send_sh_ctrl_sync(struct t2_scp_ctx *ctx, u8 sensor_type, u8 cmd,
			     const void *payload, u8 payload_len)
{
	u8 buf[64];
	size_t n;
	u8 cur_seq;
	int ret;
	unsigned long rem, flags;
	struct titan2_sh_ack ack;

	mutex_lock(&ctx->tx_lock);
	cur_seq = ctx->seq;
	n = titan2_sh_build_ctrl(buf, sizeof(buf), cur_seq, sensor_type, cmd,
				 payload, payload_len);
	if (!n) {
		mutex_unlock(&ctx->tx_lock);
		return -EINVAL;
	}

	scp_awake_pulse(ctx, AP_AWAKE_LOCK_BIT);
	ret = wait_mbox_tx_free(ctx, PIN_TX_CTRL_BIT, 200);
	if (ret)
		goto out_unlock;

	reinit_completion(&ctx->ctrl_done);
	ctx->seq++;
	mbox_write_words(ctx->mbox, PIN_TX_CTRL_SLOT, buf, n);
	writel(PIN_TX_CTRL_BIT, ctx->mbox + MBOX_SET_OFF);

	rem = wait_for_completion_timeout(&ctx->ctrl_done, msecs_to_jiffies(250));
	if (!rem) {
		ret = -ETIMEDOUT;
		goto out_unlock;
	}

	spin_lock_irqsave(&ctx->rx_lock, flags);
	ack = ctx->last_ack;
	spin_unlock_irqrestore(&ctx->rx_lock, flags);

	if (!titan2_sh_verify_ack(&ack, cur_seq, sensor_type, cmd)) {
		pr_warn_ratelimited("bad ctrl ack: seq=%u/%u type=%u cmd=%u ret=%d\n",
				    ack.sequence, cur_seq, ack.sensor_type,
				    ack.command, ack.ret_val);
		ret = -EBADMSG;
	} else {
		ret = ack.ret_val < 0 ? -EREMOTEIO : 0;
	}

out_unlock:
	scp_awake_pulse(ctx, AP_AWAKE_UNLOCK_BIT);
	mutex_unlock(&ctx->tx_lock);
	return ret;
}

static int set_sensor_active(struct t2_scp_ctx *ctx, enum t2_iio_kind kind,
			     bool on, bool force_rate)
{
	struct t2_sensor_slot *slot = &ctx->slots[kind];
	int ret;

	if (!slot->discovered)
		return -ENODEV;
	if (slot->active == on && !(on && force_rate))
		return 0;

	if (on) {
		struct titan2_sh_batch batch = {
			.delay_ns = slot->sample_delay_ns ?: SENSOR_SAMPLE_DELAY_NS,
			.latency_ns = 0,
		};

		ret = send_sh_ctrl_sync(ctx, slot->sensor_type, SH_CTRL_ENABLE,
					&batch, sizeof(batch));
		if (!ret) {
			slot->active = true;
			slot->last_read_jiffies = jiffies;
		}
	} else {
		ret = send_sh_ctrl_sync(ctx, slot->sensor_type, SH_CTRL_DISABLE,
					NULL, 0);
		slot->active = false;
	}
	return ret;
}

static void titan2_idle_work_fn(struct work_struct *work)
{
	struct t2_scp_ctx *ctx = container_of(to_delayed_work(work),
					      struct t2_scp_ctx, idle_work);
	unsigned long now = jiffies;
	bool any_active = false;
	int k;

	mutex_lock(&ctx->state_lock);
	for (k = 0; k < T2_IIO_COUNT; k++) {
		if (!ctx->slots[k].active)
			continue;
		if (ctx->slots[k].streaming)
			continue;
		if (time_after_eq(now, ctx->slots[k].last_read_jiffies +
				       msecs_to_jiffies(SENSOR_IDLE_MS))) {
			set_sensor_active(ctx, k, false, false);
		} else {
			any_active = true;
		}
	}
	mutex_unlock(&ctx->state_lock);

	if (any_active)
		schedule_delayed_work(&ctx->idle_work, msecs_to_jiffies(1000));
}

static int ensure_fresh_sample(struct t2_scp_ctx *ctx, enum t2_iio_kind kind,
			       s32 out_val[4])
{
	struct t2_sensor_slot *slot = &ctx->slots[kind];
	unsigned long flags;
	u64 seq_before;
	bool need_wait = false;
	int ret = 0;

	/*
	 * Snapshot sample_seq BEFORE enabling the sensor so an initial on-change
	 * sample (ALS/proximity/step_counter) arriving during the ENABLE ACK
	 * handshake is never missed by wait_event_timeout().
	 */
	spin_lock_irqsave(&ctx->rx_lock, flags);
	seq_before = slot->sample_seq;
	if (!slot->has_sample)
		need_wait = true;
	spin_unlock_irqrestore(&ctx->rx_lock, flags);

	mutex_lock(&ctx->state_lock);
	if (!slot->discovered) {
		mutex_unlock(&ctx->state_lock);
		return -ENODEV;
	}
	slot->last_read_jiffies = jiffies;
	if (!slot->active) {
		ret = set_sensor_active(ctx, kind, true, false);
		if (!ret)
			need_wait = true;
	}
	if (!slot->streaming)
		schedule_delayed_work(&ctx->idle_work, msecs_to_jiffies(1500));
	mutex_unlock(&ctx->state_lock);

	if (ret)
		return ret;

	if (need_wait) {
		wait_event_timeout(ctx->sample_wq,
				   READ_ONCE(slot->sample_seq) != seq_before &&
				   READ_ONCE(slot->has_sample),
				   msecs_to_jiffies(250));
	}

	spin_lock_irqsave(&ctx->rx_lock, flags);
	if (!slot->has_sample) {
		spin_unlock_irqrestore(&ctx->rx_lock, flags);
		/* Step counter only emits on-change; 0 steps before first step is valid. */
		if (kind == T2_IIO_STEPS) {
			out_val[0] = 0;
			out_val[1] = 0;
			out_val[2] = 0;
			out_val[3] = 0;
			return 0;
		}
		return -EAGAIN;
	}
	out_val[0] = slot->val[0];
	out_val[1] = slot->val[1];
	out_val[2] = slot->val[2];
	out_val[3] = slot->val[3];
	spin_unlock_irqrestore(&ctx->rx_lock, flags);
	return 0;
}

/* ---------- Linux IIO callbacks ---------- */

static const struct iio_mount_matrix titan2_identity_matrix = {
	.rotation = {
		"1", "0", "0",
		"0", "1", "0",
		"0", "0", "1",
	},
};

static const struct iio_mount_matrix *
titan2_get_mount_matrix(const struct iio_dev *indio_dev,
			const struct iio_chan_spec *chan)
{
	return &titan2_identity_matrix;
}

static const struct iio_chan_spec_ext_info titan2_accel_ext_info[] = {
	IIO_MOUNT_MATRIX(IIO_SHARED_BY_DIR, titan2_get_mount_matrix),
	{ }
};

static ssize_t titan2_prox_nearlevel_read(struct iio_dev *indio_dev,
					  uintptr_t private,
					  const struct iio_chan_spec *chan,
					  char *buf)
{
	return sysfs_emit(buf, "50\n");
}

static const struct iio_chan_spec_ext_info titan2_prox_ext_info[] = {
	{
		.name = "nearlevel",
		.shared = IIO_SHARED_BY_TYPE,
		.read = titan2_prox_nearlevel_read,
	},
	{ }
};

/* ---------- Self-contained kfifo IIO streaming buffer (uses vmlinux exports only) ---------- */

struct t2_iio_kfifo {
	struct iio_buffer buffer;
	struct kfifo kf;
	struct mutex user_lock;		/* serializes userspace reads and kfifo resize */
	bool update_needed;
};

#define t2_to_kfifo(r) container_of(r, struct t2_iio_kfifo, buffer)

static int t2_kfifo_request_update(struct iio_buffer *r)
{
	struct t2_iio_kfifo *kf = t2_to_kfifo(r);
	unsigned int len = r->length;
	size_t bpd = r->bytes_per_datum;
	int ret = 0;

	mutex_lock(&kf->user_lock);
	if (kf->update_needed) {
		kfifo_free(&kf->kf);
		if (!len || !bpd || roundup_pow_of_two(len) > UINT_MAX / bpd) {
			ret = -EINVAL;
		} else {
			ret = __kfifo_alloc((struct __kfifo *)&kf->kf, len, bpd, GFP_KERNEL);
			if (!ret)
				kf->update_needed = false;
		}
	} else {
		kfifo_reset_out(&kf->kf);
	}
	mutex_unlock(&kf->user_lock);
	return ret;
}

static int t2_kfifo_set_bpd(struct iio_buffer *r, size_t bpd)
{
	if (r->bytes_per_datum != bpd) {
		r->bytes_per_datum = bpd;
		t2_to_kfifo(r)->update_needed = true;
	}
	return 0;
}

static int t2_kfifo_set_length(struct iio_buffer *r, unsigned int length)
{
	if (length < 2)
		length = 2;
	if (r->length != length) {
		r->length = length;
		t2_to_kfifo(r)->update_needed = true;
	}
	return 0;
}

static int t2_kfifo_store_to(struct iio_buffer *r, const void *data)
{
	struct t2_iio_kfifo *kf = t2_to_kfifo(r);

	return kfifo_in(&kf->kf, data, 1) == 1 ? 0 : -EBUSY;
}

static int t2_kfifo_read(struct iio_buffer *r, size_t n, char __user *buf)
{
	struct t2_iio_kfifo *kf = t2_to_kfifo(r);
	unsigned int copied = 0;
	int ret;

	if (mutex_lock_interruptible(&kf->user_lock))
		return -ERESTARTSYS;
	if (!kfifo_initialized(&kf->kf) || n < kfifo_esize(&kf->kf))
		ret = -EINVAL;
	else
		ret = kfifo_to_user(&kf->kf, buf, n, &copied);
	mutex_unlock(&kf->user_lock);
	return ret < 0 ? ret : (int)copied;
}

static size_t t2_kfifo_data_available(struct iio_buffer *r)
{
	struct t2_iio_kfifo *kf = t2_to_kfifo(r);
	size_t samples;

	mutex_lock(&kf->user_lock);
	samples = kfifo_len(&kf->kf);
	mutex_unlock(&kf->user_lock);
	return samples;
}

static void t2_kfifo_release(struct iio_buffer *r)
{
	struct t2_iio_kfifo *kf = t2_to_kfifo(r);

	mutex_destroy(&kf->user_lock);
	kfifo_free(&kf->kf);
	kfree(kf);
}

static const struct iio_buffer_access_funcs titan2_kfifo_access_funcs = {
	.store_to = t2_kfifo_store_to,
	.read = t2_kfifo_read,
	.data_available = t2_kfifo_data_available,
	.request_update = t2_kfifo_request_update,
	.set_bytes_per_datum = t2_kfifo_set_bpd,
	.set_length = t2_kfifo_set_length,
	.release = t2_kfifo_release,
	.modes = INDIO_BUFFER_SOFTWARE,
};

static struct iio_buffer *titan2_kfifo_alloc(void)
{
	struct t2_iio_kfifo *kf = kzalloc_obj(*kf, GFP_KERNEL);

	if (!kf)
		return NULL;
	kf->update_needed = true;
	iio_buffer_init(&kf->buffer);
	kf->buffer.access = &titan2_kfifo_access_funcs;
	kf->buffer.length = 64;
	mutex_init(&kf->user_lock);
	return &kf->buffer;
}

static int titan2_buf_postenable(struct iio_dev *indio_dev)
{
	struct t2_iio_priv *priv = iio_priv(indio_dev);
	struct t2_scp_ctx *ctx = priv->ctx;
	int ret;

	mutex_lock(&ctx->state_lock);
	ctx->slots[priv->kind].streaming = true;
	ret = set_sensor_active(ctx, priv->kind, true, true);
	if (ret)
		ctx->slots[priv->kind].streaming = false;
	mutex_unlock(&ctx->state_lock);
	return ret;
}

static int titan2_buf_predisable(struct iio_dev *indio_dev)
{
	struct t2_iio_priv *priv = iio_priv(indio_dev);
	struct t2_scp_ctx *ctx = priv->ctx;
	int ret;

	mutex_lock(&ctx->state_lock);
	ctx->slots[priv->kind].streaming = false;
	ret = set_sensor_active(ctx, priv->kind, false, false);
	mutex_unlock(&ctx->state_lock);
	return ret;
}

static const struct iio_buffer_setup_ops titan2_buf_setup_ops = {
	.postenable = titan2_buf_postenable,
	.predisable = titan2_buf_predisable,
};

/* ---------- Linux IIO callbacks ---------- */

#define T2_AXIS_CHAN(_type, _axis, _idx, _ext) {			\
	.type = (_type),						\
	.modified = 1,							\
	.channel2 = (_axis),						\
	.scan_index = (_idx),						\
	.scan_type = {							\
		.sign = 's',						\
		.realbits = 32,						\
		.storagebits = 32,					\
		.endianness = IIO_CPU,					\
	},								\
	.info_mask_separate = BIT(IIO_CHAN_INFO_RAW),			\
	.info_mask_shared_by_type = BIT(IIO_CHAN_INFO_SCALE),		\
	.info_mask_shared_by_all = BIT(IIO_CHAN_INFO_SAMP_FREQ),	\
	.ext_info = (_ext),						\
}

#define T2_QUAT_CHAN(_chan, _scan) {					\
	.type = IIO_ROT,						\
	.indexed = 1,							\
	.channel = (_chan),						\
	.scan_index = (_scan),						\
	.scan_type = {							\
		.sign = 's',						\
		.realbits = 32,						\
		.storagebits = 32,					\
		.endianness = IIO_CPU,					\
	},								\
	.info_mask_separate = BIT(IIO_CHAN_INFO_RAW),			\
	.info_mask_shared_by_type = BIT(IIO_CHAN_INFO_SCALE),		\
	.info_mask_shared_by_all = BIT(IIO_CHAN_INFO_SAMP_FREQ),	\
}

static const struct iio_chan_spec titan2_accel_chans[] = {
	T2_AXIS_CHAN(IIO_ACCEL, IIO_MOD_X, 0, titan2_accel_ext_info),
	T2_AXIS_CHAN(IIO_ACCEL, IIO_MOD_Y, 1, titan2_accel_ext_info),
	T2_AXIS_CHAN(IIO_ACCEL, IIO_MOD_Z, 2, titan2_accel_ext_info),
	IIO_CHAN_SOFT_TIMESTAMP(3),
};

static const struct iio_chan_spec titan2_gyro_chans[] = {
	T2_AXIS_CHAN(IIO_ANGL_VEL, IIO_MOD_X, 0, NULL),
	T2_AXIS_CHAN(IIO_ANGL_VEL, IIO_MOD_Y, 1, NULL),
	T2_AXIS_CHAN(IIO_ANGL_VEL, IIO_MOD_Z, 2, NULL),
	IIO_CHAN_SOFT_TIMESTAMP(3),
};

static const struct iio_chan_spec titan2_magn_chans[] = {
	T2_AXIS_CHAN(IIO_MAGN, IIO_MOD_X, 0, NULL),
	T2_AXIS_CHAN(IIO_MAGN, IIO_MOD_Y, 1, NULL),
	T2_AXIS_CHAN(IIO_MAGN, IIO_MOD_Z, 2, NULL),
	IIO_CHAN_SOFT_TIMESTAMP(3),
};

static const struct iio_chan_spec titan2_gravity_chans[] = {
	T2_AXIS_CHAN(IIO_GRAVITY, IIO_MOD_X, 0, NULL),
	T2_AXIS_CHAN(IIO_GRAVITY, IIO_MOD_Y, 1, NULL),
	T2_AXIS_CHAN(IIO_GRAVITY, IIO_MOD_Z, 2, NULL),
	IIO_CHAN_SOFT_TIMESTAMP(3),
};

static const struct iio_chan_spec titan2_linear_accel_chans[] = {
	T2_AXIS_CHAN(IIO_ACCEL, IIO_MOD_X, 0, NULL),
	T2_AXIS_CHAN(IIO_ACCEL, IIO_MOD_Y, 1, NULL),
	T2_AXIS_CHAN(IIO_ACCEL, IIO_MOD_Z, 2, NULL),
	IIO_CHAN_SOFT_TIMESTAMP(3),
};

static const struct iio_chan_spec titan2_rotvec_chans[] = {
	T2_QUAT_CHAN(0, 0),
	T2_QUAT_CHAN(1, 1),
	T2_QUAT_CHAN(2, 2),
	T2_QUAT_CHAN(3, 3),
	IIO_CHAN_SOFT_TIMESTAMP(4),
};

static const struct iio_chan_spec titan2_steps_chans[] = {
	{
		.type = IIO_STEPS,
		.info_mask_separate = BIT(IIO_CHAN_INFO_RAW),
	},
};

static const struct iio_chan_spec titan2_als_chans[] = {
	{
		.type = IIO_LIGHT,
		.info_mask_separate = BIT(IIO_CHAN_INFO_RAW) |
				      BIT(IIO_CHAN_INFO_SCALE),
	},
};

static const struct iio_chan_spec titan2_prox_chans[] = {
	{
		.type = IIO_PROXIMITY,
		.info_mask_separate = BIT(IIO_CHAN_INFO_RAW),
		.ext_info = titan2_prox_ext_info,
	},
};

static int titan2_iio_read_raw(struct iio_dev *indio_dev,
			       struct iio_chan_spec const *chan,
			       int *val, int *val2, long mask)
{
	struct t2_iio_priv *priv = iio_priv(indio_dev);
	s32 sample[4];
	int ret;

	if (mask == IIO_CHAN_INFO_SAMP_FREQ) {
		*val = (int)READ_ONCE(priv->ctx->slots[priv->kind].samp_freq_hz);
		return IIO_VAL_INT;
	}

	if (mask == IIO_CHAN_INFO_SCALE) {
		switch (priv->kind) {
		case T2_IIO_ACCEL:
			/* sh3201_acc gain=1000 -> 0.001 m/s^2 per LSB */
			*val = 0;
			*val2 = 1000;
			return IIO_VAL_INT_PLUS_MICRO;
		case T2_IIO_GYRO:
		case T2_IIO_GRAVITY:
		case T2_IIO_LINEAR_ACCEL:
		case T2_IIO_ROTVEC:
			/* gain=1000000 -> 0.000001 SI units per LSB */
			*val = 0;
			*val2 = 1;
			return IIO_VAL_INT_PLUS_MICRO;
		case T2_IIO_MAGN:
			/* st480ms gain=1000 -> 0.001 uT = 0.000010 Gauss per LSB */
			*val = 0;
			*val2 = 10;
			return IIO_VAL_INT_PLUS_MICRO;
		case T2_IIO_ALS:
			*val = 1;
			*val2 = 0;
			return IIO_VAL_INT_PLUS_MICRO;
		default:
			return -EINVAL;
		}
	}

	if (mask != IIO_CHAN_INFO_RAW)
		return -EINVAL;

	ret = ensure_fresh_sample(priv->ctx, priv->kind, sample);
	if (ret)
		return ret;

	switch (priv->kind) {
	case T2_IIO_ACCEL:
	case T2_IIO_GYRO:
	case T2_IIO_MAGN:
	case T2_IIO_GRAVITY:
	case T2_IIO_LINEAR_ACCEL:
		*val = sample[(unsigned int)chan->scan_index < 3 ? chan->scan_index : 0];
		return IIO_VAL_INT;
	case T2_IIO_ROTVEC:
		*val = sample[(unsigned int)chan->scan_index < 4 ? chan->scan_index : 0];
		return IIO_VAL_INT;
	case T2_IIO_STEPS:
		*val = sample[0] < 0 ? 0 : sample[0];
		return IIO_VAL_INT;
	case T2_IIO_ALS:
		*val = sample[0] < 0 ? 0 : sample[0];
		return IIO_VAL_INT;
	case T2_IIO_PROX:
		/*
		 * stk3a5x_ps reports distance in cm (0 = near, 5 = far).
		 * Linux IIO / iio-sensor-proxy treats raw >= nearlevel (50) as near.
		 */
		*val = (sample[0] == 0) ? 100 : 0;
		return IIO_VAL_INT;
	default:
		return -EINVAL;
	}
}

static int titan2_iio_write_raw(struct iio_dev *indio_dev,
				struct iio_chan_spec const *chan,
				int val, int val2, long mask)
{
	struct t2_iio_priv *priv = iio_priv(indio_dev);
	struct t2_scp_ctx *ctx = priv->ctx;
	struct t2_sensor_slot *slot = &ctx->slots[priv->kind];
	int ret = 0;

	if (mask != IIO_CHAN_INFO_SAMP_FREQ || val2 != 0)
		return -EINVAL;
	if (val < (int)SENSOR_MIN_HZ || val > (int)SENSOR_MAX_HZ)
		return -EINVAL;

	mutex_lock(&ctx->state_lock);
	WRITE_ONCE(slot->samp_freq_hz, (u32)val);
	slot->sample_delay_ns = div_u64(1000000000ULL, (u32)val);
	if (slot->active)
		ret = set_sensor_active(ctx, priv->kind, true, true);
	mutex_unlock(&ctx->state_lock);
	return ret;
}

static const struct iio_info titan2_iio_info = {
	.read_raw = titan2_iio_read_raw,
	.write_raw = titan2_iio_write_raw,
};

/* ---------- Platform sysfs summary ---------- */

static ssize_t status_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	struct t2_scp_ctx *ctx = g_ctx;

	if (!ctx)
		return sysfs_emit(buf, "ready=0\n");
	return sysfs_emit(buf, "ready=%d sensors=%d irqs=%lld samples=%lld\n",
			  ctx->ready ? 1 : 0, ctx->discovered_count,
			  (long long)atomic64_read(&ctx->irq_count),
			  (long long)atomic64_read(&ctx->sample_count));
}
static DEVICE_ATTR_RO(status);

static ssize_t sensors_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	struct t2_scp_ctx *ctx = g_ctx;
	int i, len = 0;

	if (!ctx)
		return 0;
	for (i = 0; i < ctx->discovered_count; i++) {
		len += sysfs_emit_at(buf, len, "%u %u %.16s %.16s\n",
				     ctx->discovered[i].sensor_type,
				     ctx->discovered[i].gain,
				     ctx->discovered[i].name,
				     ctx->discovered[i].vendor);
	}
	return len;
}
static DEVICE_ATTR_RO(sensors);

static struct attribute *titan2_scp_attrs[] = {
	&dev_attr_status.attr,
	&dev_attr_sensors.attr,
	NULL,
};
ATTRIBUTE_GROUPS(titan2_scp);

static int register_iio_devices(struct t2_scp_ctx *ctx)
{
	static const struct {
		const struct iio_chan_spec *chans;
		int num_chans;
	} table[T2_IIO_COUNT] = {
		[T2_IIO_ACCEL] = { titan2_accel_chans, ARRAY_SIZE(titan2_accel_chans) },
		[T2_IIO_GYRO] = { titan2_gyro_chans, ARRAY_SIZE(titan2_gyro_chans) },
		[T2_IIO_MAGN] = { titan2_magn_chans, ARRAY_SIZE(titan2_magn_chans) },
		[T2_IIO_ALS] = { titan2_als_chans, ARRAY_SIZE(titan2_als_chans) },
		[T2_IIO_PROX] = { titan2_prox_chans, ARRAY_SIZE(titan2_prox_chans) },
		[T2_IIO_GRAVITY] = { titan2_gravity_chans, ARRAY_SIZE(titan2_gravity_chans) },
		[T2_IIO_LINEAR_ACCEL] = {
			titan2_linear_accel_chans,
			ARRAY_SIZE(titan2_linear_accel_chans),
		},
		[T2_IIO_ROTVEC] = { titan2_rotvec_chans, ARRAY_SIZE(titan2_rotvec_chans) },
		[T2_IIO_STEPS] = { titan2_steps_chans, ARRAY_SIZE(titan2_steps_chans) },
	};
	int k, ret, registered = 0;

	for (k = 0; k < T2_IIO_COUNT; k++) {
		struct iio_dev *indio;
		struct t2_iio_priv *priv;

		if (!ctx->slots[k].discovered)
			continue;
		indio = iio_device_alloc(&ctx->pdev->dev, sizeof(*priv));
		if (!indio) {
			ret = -ENOMEM;
			goto err_unreg;
		}
		priv = iio_priv(indio);
		priv->ctx = ctx;
		priv->kind = k;

		indio->name = kind_to_name[k];
		indio->info = &titan2_iio_info;
		indio->modes = INDIO_DIRECT_MODE;
		indio->channels = table[k].chans;
		indio->num_channels = table[k].num_chans;

		if (kind_has_buffer[k]) {
			struct iio_buffer *buf = titan2_kfifo_alloc();

			if (!buf) {
				iio_device_free(indio);
				ret = -ENOMEM;
				goto err_unreg;
			}
			ret = iio_device_attach_buffer(indio, buf);
			iio_buffer_put(buf);
			if (ret) {
				iio_device_free(indio);
				goto err_unreg;
			}
			indio->modes |= INDIO_BUFFER_SOFTWARE;
			indio->setup_ops = &titan2_buf_setup_ops;
		}

		ret = iio_device_register(indio);
		if (ret) {
			iio_device_free(indio);
			goto err_unreg;
		}
		ctx->indio[k] = indio;
		registered++;
	}
	pr_info("registered %d Linux IIO sensor devices (with kfifo streaming buffers)\n",
		registered);
	return 0;

err_unreg:
	for (k = 0; k < T2_IIO_COUNT; k++) {
		if (ctx->indio[k]) {
			iio_device_unregister(ctx->indio[k]);
			iio_device_free(ctx->indio[k]);
			ctx->indio[k] = NULL;
		}
	}
	return ret;
}

static void destroy_ctx(struct t2_scp_ctx *ctx)
{
	int k;

	if (!ctx)
		return;
	for (k = 0; k < T2_IIO_COUNT; k++) {
		if (ctx->indio[k]) {
			iio_device_unregister(ctx->indio[k]);
			iio_device_free(ctx->indio[k]);
			ctx->indio[k] = NULL;
		}
	}
	cancel_delayed_work_sync(&ctx->idle_work);
	if (READ_ONCE(ctx->ready)) {
		mutex_lock(&ctx->state_lock);
		for (k = 0; k < T2_IIO_COUNT; k++) {
			ctx->slots[k].streaming = false;
			if (ctx->slots[k].active)
				set_sensor_active(ctx, k, false, false);
		}
		mutex_unlock(&ctx->state_lock);
		WRITE_ONCE(ctx->ready, false);
	}
	if (ctx->mbox_irq > 0)
		free_irq(ctx->mbox_irq, ctx);
	cancel_work_sync(&ctx->rx_work);
	if (ctx->pdev)
		platform_device_unregister(ctx->pdev);
	if (ctx->share)
		iounmap(ctx->share);
	if (ctx->infra)
		iounmap(ctx->infra);
	if (ctx->core0)
		iounmap(ctx->core0);
	if (ctx->cfg_ap)
		iounmap(ctx->cfg_ap);
	if (ctx->mbox)
		iounmap(ctx->mbox);
	smc_scp_resource_req(SCP_REQ_RELEASE);
	kfree(ctx);
}

static int stage2_start(void)
{
	static const struct {
		u8 payload_type;
		u32 mem_id;
		u32 item_size;
	} shm_map[SH_MEM_MAX] = {
		{ SH_MEM_DATA,       MEM_ID_SENS,        sizeof(struct titan2_sh_mem_data) },
		{ SH_MEM_SUPER_DATA, MEM_ID_SENS_SUPER,  sizeof(struct titan2_sh_mem_super_data) },
		{ SH_MEM_LIST,       MEM_ID_SENS_LIST,   sizeof(struct titan2_sh_mem_info) },
		{ SH_MEM_DEBUG,      MEM_ID_SENS_DEBUG,  sizeof(struct titan2_sh_mem_debug) },
		{ SH_MEM_CUSTOM_W,   MEM_ID_SENS_CUST_W, sizeof(struct titan2_sh_mem_cmd) },
		{ SH_MEM_CUSTOM_R,   MEM_ID_SENS_CUST_R, sizeof(struct titan2_sh_mem_cmd) },
	};
	struct t2_scp_ctx *ctx;
	struct device_node *scp_np;
	struct platform_device_info pinfo = {
		.name = "titan2-scp-sensors",
		.id = PLATFORM_DEVID_NONE,
		.properties = NULL,
	};
	bool already_running;
	u32 clr_before;
	unsigned long rem;
	int i, k, ret;

	ctx = kzalloc_obj(*ctx, GFP_KERNEL);
	if (!ctx)
		return -ENOMEM;

	mutex_init(&ctx->tx_lock);
	mutex_init(&ctx->state_lock);
	spin_lock_init(&ctx->rx_lock);
	init_completion(&ctx->scp_ready_done);
	init_completion(&ctx->sh_ready_done);
	init_completion(&ctx->list_done);
	init_completion(&ctx->ctrl_done);
	INIT_WORK(&ctx->rx_work, titan2_rx_work_fn);
	INIT_DELAYED_WORK(&ctx->idle_work, titan2_idle_work_fn);
	init_waitqueue_head(&ctx->sample_wq);

	for (k = 0; k < T2_IIO_COUNT; k++) {
		ctx->slots[k].sensor_type = kind_to_sensor_type[k];
		ctx->slots[k].samp_freq_hz = SENSOR_DEFAULT_HZ;
		ctx->slots[k].sample_delay_ns = SENSOR_SAMPLE_DELAY_NS;
	}

	ctx->mbox = ioremap(SCP_MBOX1_BASE, SZ_4K);
	ctx->cfg_ap = ioremap(SCP_CFGREG_AP_BASE, SZ_4K);
	ctx->core0 = ioremap(SCP_CORE0_BASE, SZ_4K);
	ctx->infra = ioremap(INFRACFG_AO_BASE, SZ_4K);
	ctx->share = ioremap_wc(SCP_SHARE_PA, SCP_SHARE_SIZE);
	if (!ctx->mbox || !ctx->cfg_ap || !ctx->core0 || !ctx->infra || !ctx->share) {
		ret = -ENOMEM;
		goto err;
	}

	ret = parse_scp_mem_table(ctx->share, ctx->regions);
	if (ret) {
		pr_err("parse_scp_mem_table failed: %d\n", ret);
		goto err;
	}
	for (i = 0; i < SH_MEM_MAX; i++)
		init_ring_mem(&ctx->regions[shm_map[i].mem_id], shm_map[i].item_size);

	scp_np = of_find_compatible_node(NULL, NULL, "mediatek,scp");
	if (!scp_np) {
		ret = -ENODEV;
		goto err;
	}
	ctx->mbox_irq = of_irq_get_byname(scp_np, "mbox1");
	of_node_put(scp_np);
	if (ctx->mbox_irq <= 0) {
		pr_err("failed to get mbox1 IRQ (%d)\n", ctx->mbox_irq);
		ret = ctx->mbox_irq ?: -EINVAL;
		goto err;
	}

	clr_before = readl(ctx->mbox + MBOX_CLR_OFF);
	if (clr_before)
		mbox_clear_bits(ctx, clr_before);

	ret = request_irq(ctx->mbox_irq, titan2_mbox1_isr,
			  IRQF_NO_SUSPEND | IRQF_TRIGGER_NONE,
			  "titan2-scp-mbox1", ctx);
	if (ret) {
		pr_err("request_irq(%d) failed: %d\n", ctx->mbox_irq, ret);
		ctx->mbox_irq = 0;
		goto err;
	}

	/*
	 * Probe whether SCP is already booted (possibly in deep sleep where
	 * CORE_MON_PC reads 0) using the AP_AWAKE_LOCK handshake. Only a live
	 * SCP firmware clears AP_AWAKE_LOCK_BIT.
	 */
	already_running = scp_awake_pulse(ctx, AP_AWAKE_LOCK_BIT);
	if (!already_running) {
		unsigned long smc_ret = smc_scp_reset_release();

		pr_info("SMC RESET_RELEASE -> %lu\n", smc_ret);
		rem = wait_for_completion_timeout(&ctx->scp_ready_done,
						  msecs_to_jiffies(3000));
		if (!rem) {
			pr_err("SCP READY_1 timeout (pc=%08x)\n",
			       readl(ctx->core0 + CORE_MON_PC));
			ret = -ETIMEDOUT;
			goto err;
		}
		pr_info("SCP READY_1 (tcm=%#x irq=%d)\n",
			ctx->ready_tcm_size, ctx->mbox_irq);
	} else {
		pr_info("re-attaching to live SCP (awake ack, pc=%08x irq=%d)\n",
			readl(ctx->core0 + CORE_MON_PC), ctx->mbox_irq);
		scp_awake_pulse(ctx, AP_AWAKE_UNLOCK_BIT);
	}

	/* SensorHub ready handshake (best-effort if re-attaching) */
	reinit_completion(&ctx->sh_ready_done);
	ret = send_sh_notify(ctx, T2_SENS_INVALID, SH_NOTIFY_READY, NULL, 0);
	if (!ret) {
		rem = wait_for_completion_timeout(&ctx->sh_ready_done,
						  msecs_to_jiffies(already_running ? 300 : 1500));
		if (!rem && !already_running) {
			pr_err("SensorHub READY timeout\n");
			ret = -ETIMEDOUT;
			goto err;
		}
	}

	/* Program shared memory rings in 2 batches of up to 4 entries */
	for (i = 0; i < SH_MEM_MAX; i += 4) {
		struct titan2_sh_share_mem_cfg cfg;
		int j, cnt = 0;

		memset(&cfg, 0, sizeof(cfg));
		for (j = 0; j < 4 && (i + j) < SH_MEM_MAX; j++) {
			cfg.base_info[j].payload_type = shm_map[i + j].payload_type;
			cfg.base_info[j].payload_base = ctx->regions[shm_map[i + j].mem_id].phys;
			cnt++;
		}
		cfg.available_num = cnt;
		ret = send_sh_ctrl_sync(ctx, 0, SH_CTRL_SHARE_MEMORY, &cfg, sizeof(cfg));
		if (ret) {
			pr_err("SHARE_MEMORY batch %d failed: %d\n", i / 4, ret);
			goto err;
		}
	}

	/* When re-attaching to an already-running SCP, stop any lingering sensor streams first */
	if (already_running) {
		for (k = 0; k < T2_IIO_COUNT; k++)
			send_sh_ctrl_sync(ctx, kind_to_sensor_type[k],
					  SH_CTRL_DISABLE, NULL, 0);
		init_ring_mem(&ctx->regions[MEM_ID_SENS],
			      sizeof(struct titan2_sh_mem_data));
		ctx->data_rp = 0;
		ctx->data_wp = 0;
	}

	/* Query physical sensor inventory */
	{
		struct scp_mem_region *list_r = &ctx->regions[MEM_ID_SENS_LIST];
		struct titan2_sh_mem_hdr hdr;
		u32 pos = 0;

		init_ring_mem(list_r, sizeof(struct titan2_sh_mem_info));
		reinit_completion(&ctx->list_done);
		ret = send_sh_notify(ctx, T2_SENS_INVALID, SH_NOTIFY_LIST, NULL, 0);
		if (ret)
			goto err;
		rem = wait_for_completion_timeout(&ctx->list_done,
						  msecs_to_jiffies(1000));
		if (!rem) {
			pr_err("sensor list timeout\n");
			ret = -ETIMEDOUT;
			goto err;
		}
		memcpy_fromio(&hdr, list_r->virt, sizeof(hdr));
		while (pos + sizeof(struct titan2_sh_mem_info) <= ctx->list_wp &&
		       pos + sizeof(struct titan2_sh_mem_info) <= hdr.buffer_size &&
		       ctx->discovered_count < MAX_DISCOVERED_SENSORS) {
			struct titan2_sh_mem_info info;

			memcpy_fromio(&info, list_r->virt + sizeof(hdr) + pos, sizeof(info));
			pos += sizeof(info);
			ctx->discovered[ctx->discovered_count++] = info;
			for (k = 0; k < T2_IIO_COUNT; k++) {
				if (ctx->slots[k].sensor_type == info.sensor_type) {
					ctx->slots[k].discovered = true;
					ctx->slots[k].gain = info.gain;
				}
			}
		}
		writel(ctx->list_wp, list_r->virt);
		pr_info("discovered %d SCP sensors (accel=%d gyro=%d magn=%d als=%d prox=%d grav=%d linacc=%d rotvec=%d steps=%d)\n",
			ctx->discovered_count,
			ctx->slots[T2_IIO_ACCEL].discovered,
			ctx->slots[T2_IIO_GYRO].discovered,
			ctx->slots[T2_IIO_MAGN].discovered,
			ctx->slots[T2_IIO_ALS].discovered,
			ctx->slots[T2_IIO_PROX].discovered,
			ctx->slots[T2_IIO_GRAVITY].discovered,
			ctx->slots[T2_IIO_LINEAR_ACCEL].discovered,
			ctx->slots[T2_IIO_ROTVEC].discovered,
			ctx->slots[T2_IIO_STEPS].discovered);
	}

	WRITE_ONCE(ctx->ready, true);
	g_ctx = ctx;

	if (!keep) {
		s32 v[4];

		for (k = 0; k < T2_IIO_COUNT; k++) {
			if (!ensure_fresh_sample(ctx, k, v))
				pr_info("probe %s: [%d, %d, %d, %d]\n",
					kind_to_name[k], v[0], v[1], v[2], v[3]);
		}
		g_ctx = NULL;
		destroy_ctx(ctx);
		return -ECANCELED;
	}

	ctx->pdev = platform_device_register_full(&pinfo);
	if (IS_ERR(ctx->pdev)) {
		ret = PTR_ERR(ctx->pdev);
		ctx->pdev = NULL;
		goto err_clear_g;
	}
	ret = sysfs_create_groups(&ctx->pdev->dev.kobj, titan2_scp_groups);
	if (ret)
		pr_warn("sysfs_create_groups failed: %d\n", ret);

	ret = register_iio_devices(ctx);
	if (ret)
		goto err_clear_g;

	return 0;

err_clear_g:
	g_ctx = NULL;
err:
	destroy_ctx(ctx);
	return ret;
}

static int __init titan2_scp_init(void)
{
	u32 clk0, clk3, vlp_prot;

	if (!right_device())
		return -ENODEV;

	clk0 = read_reg_once(VLP_CKSYS_BASE + VLP_CLK_CFG_0);
	clk3 = read_reg_once(VLP_CKSYS_BASE + VLP_CLK_CFG_3);
	vlp_prot = read_reg_once(VLPCFG_REG_BASE + VLP_AXI_PROT_STA);
	pr_info("stage0: VLP_CLK_CFG_0=%08x (scp_pdn=%d sel=%u) VLP_CLK_CFG_3=%08x VLP_PROT_STA=%08x\n",
		clk0, !!(clk0 & VLP_SCP_PDN_BIT), clk0 & 0xf, clk3, vlp_prot);

	if (stage < 1)
		return -ECANCELED;
	if (clk0 & VLP_SCP_PDN_BIT) {
		pr_err("VLP SCP clock is gated (PDN=1); aborting\n");
		return -ENODEV;
	}

	smc_scp_resource_req(SCP_REQ_26M);
	if (stage == 1) {
		pr_info("stage1: CORE0 sts=%08x pc=%08x MBOX1 set=%08x clr=%08x\n",
			read_reg_once(SCP_CORE0_BASE + CORE_STATUS),
			read_reg_once(SCP_CORE0_BASE + CORE_MON_PC),
			read_reg_once(SCP_MBOX1_BASE + MBOX_SET_OFF),
			read_reg_once(SCP_MBOX1_BASE + MBOX_CLR_OFF));
		smc_scp_resource_req(SCP_REQ_RELEASE);
		return -ECANCELED;
	}

	return stage2_start();
}

static void __exit titan2_scp_exit(void)
{
	struct t2_scp_ctx *ctx = g_ctx;

	g_ctx = NULL;
	if (ctx && ctx->pdev)
		sysfs_remove_groups(&ctx->pdev->dev.kobj, titan2_scp_groups);
	destroy_ctx(ctx);
}

module_init(titan2_scp_init);
module_exit(titan2_scp_exit);

MODULE_DESCRIPTION("Titan 2 MT6878 SCP SensorHub Linux IIO driver");
MODULE_LICENSE("GPL");
