// SPDX-License-Identifier: GPL-2.0-only
/*
 * Titan 2 front screen as a KMS device, on the display pipeline the bootloader leaves running.
 *
 * LK initialises power, clocks, DSI0, the panel and the OVL0 -> DSI0 route, and Linux keeps them
 * alive through clk_ignore_unused and pd_ignore_unused. This driver points OVL0 layer 0 at a CMA
 * buffer and starts one command-mode frame for every commit. It owns no power, clock, PHY, GPIO
 * or panel rail, so it does not survive suspend. Brightness uses the DISP_PWM0 block LK left
 * running, and screen off stays within DCS commands: no rail or reset line moves.
 */
#include <linux/atomic.h>
#include <linux/bitfield.h>
#include <linux/completion.h>
#include <linux/delay.h>
#include <linux/device.h>
#include <linux/dma-mapping.h>
#include <linux/interrupt.h>
#include <linux/io.h>
#include <linux/iopoll.h>
#include <linux/jiffies.h>
#include <linux/kstrtox.h>
#include <linux/module.h>
#include <linux/mutex.h>
#include <linux/of.h>
#include <linux/of_irq.h>
#include <linux/of_reserved_mem.h>
#include <linux/platform_device.h>
#include <linux/sysfs.h>
#include <linux/wait.h>

#include <video/mipi_display.h>

#include <drm/drm_atomic_helper.h>
#include <drm/drm_connector.h>
#include <drm/drm_drv.h>
#include <drm/drm_fb_dma_helper.h>
#include <drm/drm_fourcc.h>
#include <drm/drm_framebuffer.h>
#include <drm/drm_gem_atomic_helper.h>
#include <drm/drm_gem_dma_helper.h>
#include <drm/drm_gem_framebuffer_helper.h>
#include <drm/drm_managed.h>
#include <drm/drm_modeset_helper_vtables.h>
#include <drm/drm_print.h>
#include <drm/drm_probe_helper.h>
#include <drm/drm_simple_kms_helper.h>
#include <drm/drm_vblank.h>

#define DRIVER_NAME "titan2-lk-kms"
#define TITAN2_SERIAL_PREFIX	"TITAN2"

static char *expected_serial = "";
module_param(expected_serial, charp, 0444);
MODULE_PARM_DESC(expected_serial, "Optional exact Titan 2 device serial pin");
#define SIDE 1440
#define PITCH (SIDE * 4)

#define SPM_BASE 0x1c001000
#define SPM_DIS0_PWR_CON 0xe70
#define SPM_MM_INFRA_PWR_CON 0xe78
#define SPM_ACKS GENMASK(31, 30)

#define TOP_BASE 0x10000000
#define TOP_CLK_CFG_1 0x20
#define TOP_DISP0_GATE BIT(7)
#define TOP_MMINFRA_GATE BIT(15)
#define TOP_CLK_CFG_PWM 0x80
#define TOP_PWM_MUX GENMASK(26, 24)
#define TOP_PWM_MUX_OSC_D4 3 /* the device tree's pwm-config, which LK applies */
#define TOP_PWM_GATE BIT(31)

#define PERAO_BASE 0x11036000
#define PERAO_CG0_STA 0x10
#define PERAO_PWM0_GATE BIT(10)

#define GPIO_BASE 0x10005000
#define GPIO91_MODE_REG 0x3b0
#define GPIO91_MODE GENMASK(15, 12)
#define GPIO91_MODE_DISP_PWM 1

#define PWM0_BASE 0x1100e000
#define PWM_EN 0x00
#define PWM_EN_BIT BIT(0)
#define PWM_COMMIT 0x0c
#define PWM_COMMIT_BIT BIT(0)
#define PWM_CON0 0x18
#define PWM_CLKDIV GENMASK(25, 16)
#define PWM_CON1 0x1c
#define PWM_PERIOD GENMASK(11, 0)
#define PWM_HIGH GENMASK(28, 16)
/* What stock pwm-mtk-disp computes for the device tree's 157538 ns on 65 MHz: 6.35 kHz. */
#define PWM_STOCK_CLKDIV 2
#define PWM_STOCK_STEPS 3413

#define BRIGHTNESS_MAX 255
/* The device tree's mtk-leds scale: max-hw-brightness and min-hw-brightness. */
#define STOCK_LEVEL_MAX 4095
#define STOCK_LEVEL_MIN 60

#define IFRAO_BASE 0x10001000
#define IFRAO_DISP_BUS_PROTECT 0xc10
#define IFRAO_DISP_BUS_MASK 0x40003

#define MMSYS_BASE 0x14000000
#define MMSYS_CG_CON0 0x100
#define MMSYS_CG_CON1 0x110
#define CG0_OVL0 BIT(0)
#define CG0_DSI0 BIT(24)
#define CG0_APB_BUS BIT(27)
#define CG0_MUTEX0 BIT(30)
#define CG1_DSI0 BIT(0)

#define MUTEX_BASE 0x14001000
#define MUTEX0_EN 0x20

#define OVL0_BASE 0x14002000
#define OVL_SRC_CON 0x2c
#define OVL_SRC_L0_ONLY 1
#define OVL_L0_CON 0x30
#define OVL_L0_CON_XRGB ((2 << 12) | 0xff) /* CFMT 2 as LK sets it, constant alpha, AEN off */
#define OVL_L0_SRC_SIZE 0x38
#define OVL_L0_PITCH 0x44
#define OVL_L0_PITCH_MASK GENMASK(15, 0)
#define OVL_L0_ADDR 0xf40
#define OVL_L0_ADDR_MSB 0xf4c

#define DSI0_BASE 0x1401a000
#define DSI_START 0x00
#define DSI_INTEN 0x08
#define DSI_INTSTA 0x0c
#define DSI_CMD_DONE BIT(1)
#define DSI_FRAME_DONE BIT(4)
#define DSI_BUSY BIT(31)
#define DSI_CON_CTRL 0x10
#define DSI_RESET BIT(0)
#define DSI_EN BIT(1)
#define DSI_MODE_CTRL 0x14
#define DSI_MODE_MASK GENMASK(1, 0)
#define DSI_CMDQ_SIZE 0x60
#define DSI_CMDQ_SIZE_MASK GENMASK(7, 0)
#define DSI_CMDQ_SIZE_SEL BIT(15)
#define DSI_RACK 0x84
#define DSI_RACK_BIT BIT(0)
#define DSI_CMDQ0 0xd00
#define DSI_PIPELINE_MEMORY_WRITE 0x002c3909 /* DCS 2C, HS, payload from the pipeline */
#define DSI_LONG_PACKET_LP 0x3902

#define POLL_US 200
#define FRAME_TIMEOUT_US 200000

enum panel_state {
	PANEL_ON,
	PANEL_DISPLAY_OFF,	/* display-off was sent, the panel is awake */
	PANEL_SLEEPING,		/* sleep-in was sent too */
};

struct titan2_lk {
	struct drm_device drm;
	struct drm_simple_display_pipe pipe;
	struct drm_connector connector;
	void __iomem *mutex;
	void __iomem *ovl;
	void __iomem *dsi;
	void __iomem *pwm;	/* NULL when LK did not leave DISP_PWM0 running */
	int dsi_irq;
	u32 saved_dsi_inten;
	struct completion cmd_done;
	struct completion frame_done;
	atomic_t irq_count;
	atomic_t irq_timeouts;
	struct device *bl_dev;
	u32 saved_src_con;
	u32 saved_l0_con;
	u32 saved_l0_pitch;
	u32 saved_l0_addr;
	u32 saved_l0_addr_msb;
	u32 saved_pwm_con0;
	u32 saved_pwm_con1;
	struct mutex lock;	/* one user of the DSI queue at a time; guards everything below */
	enum panel_state panel;
	bool dark;		/* the screen was switched off and not on again */
	bool bl_off;		/* bl_power */
	bool pwm_lit;
	unsigned int brightness;
	unsigned int dcs_level;	/* the last DCS 51 value; LK leaves ff */
	wait_queue_head_t dark_wait; /* a commit paced while dark; screen_on() ends the wait */
	unsigned long frames_sent;
	unsigned long commits_dark;
};

static struct platform_device *titan2_lk_device;
static bool bl_class_registered;

static bool panel_sleep;
module_param(panel_sleep, bool, 0644);
MODULE_PARM_DESC(panel_sleep, "Screen off also sends DCS 10; stock never wakes it without a reset");

static bool dcs_backlight;
module_param(dcs_backlight, bool, 0644);
MODULE_PARM_DESC(dcs_backlight, "Set brightness with DCS 51 and leave DISP_PWM0 at its maximum");

static unsigned int dark_frame_ms = 1000;
module_param(dark_frame_ms, uint, 0644);
MODULE_PARM_DESC(dark_frame_ms, "Longest wait of a commit while the screen is off, in ms");

static bool use_irq = true;
module_param(use_irq, bool, 0644);
MODULE_PARM_DESC(use_irq, "Wait for DSI0 CMD_DONE and FRAME_DONE via GIC IRQ instead of polling");

static struct titan2_lk *to_titan2_lk(struct drm_device *drm)
{
	return container_of(drm, struct titan2_lk, drm);
}

static u32 read_word(phys_addr_t base, unsigned int offset)
{
	void __iomem *map = ioremap(base, offset + 4);
	u32 value;

	if (!map)
		return 0;
	value = readl(map + offset);
	iounmap(map);
	return value;
}

/* Every MM read below hangs the bus if LK did not leave these on, so check from the outside in. */
static int check_pipeline_alive(struct device *dev)
{
	u32 cg0, cg1;

	if ((read_word(SPM_BASE, SPM_DIS0_PWR_CON) & SPM_ACKS) != SPM_ACKS ||
	    (read_word(SPM_BASE, SPM_MM_INFRA_PWR_CON) & SPM_ACKS) != SPM_ACKS) {
		dev_err(dev, "display power domains are off\n");
		return -ENODEV;
	}
	if (read_word(TOP_BASE, TOP_CLK_CFG_1) & (TOP_DISP0_GATE | TOP_MMINFRA_GATE)) {
		dev_err(dev, "display top clocks are gated\n");
		return -ENODEV;
	}
	if (read_word(IFRAO_BASE, IFRAO_DISP_BUS_PROTECT) & IFRAO_DISP_BUS_MASK) {
		dev_err(dev, "display bus protection is on\n");
		return -ENODEV;
	}
	cg0 = read_word(MMSYS_BASE, MMSYS_CG_CON0);
	cg1 = read_word(MMSYS_BASE, MMSYS_CG_CON1);
	if ((cg0 & (CG0_APB_BUS | CG0_OVL0 | CG0_DSI0 | CG0_MUTEX0)) || (cg1 & CG1_DSI0)) {
		dev_err(dev, "display block clocks are gated: %08x %08x\n", cg0, cg1);
		return -ENODEV;
	}
	return 0;
}

static int wait_dsi_idle(struct titan2_lk *lk)
{
	u32 status;

	return readl_poll_timeout(lk->dsi + DSI_INTSTA, status, !(status & DSI_BUSY), POLL_US,
				  FRAME_TIMEOUT_US);
}

static void clear_dsi_done(struct titan2_lk *lk)
{
	u32 status = readl(lk->dsi + DSI_INTSTA);

	writel(status & ~(DSI_CMD_DONE | DSI_FRAME_DONE), lk->dsi + DSI_INTSTA);
}

static irqreturn_t titan2_dsi_irq(int irq, void *data)
{
	struct titan2_lk *lk = data;
	u32 status = readl(lk->dsi + DSI_INTSTA);
	u32 handled = status & (DSI_CMD_DONE | DSI_FRAME_DONE);

	if (!handled)
		return IRQ_NONE;
	writel(status & ~handled, lk->dsi + DSI_INTSTA);
	atomic_inc(&lk->irq_count);
	if (handled & DSI_CMD_DONE)
		complete(&lk->cmd_done);
	if (handled & DSI_FRAME_DONE)
		complete(&lk->frame_done);
	return IRQ_HANDLED;
}

static void setup_dsi_irq(struct device *dev, struct titan2_lk *lk)
{
	struct device_node *dsi_np;
	int irq, ret;

	init_completion(&lk->cmd_done);
	init_completion(&lk->frame_done);
	lk->saved_dsi_inten = readl(lk->dsi + DSI_INTEN);
	writel(0, lk->dsi + DSI_INTEN);
	clear_dsi_done(lk);

	dsi_np = of_find_node_by_path("/soc/dsi0@1401a000");
	if (!dsi_np)
		return;
	irq = of_irq_get(dsi_np, 0);
	of_node_put(dsi_np);
	if (irq <= 0)
		return;
	ret = devm_request_irq(dev, irq, titan2_dsi_irq, 0, "titan2-dsi0", lk);
	if (ret) {
		dev_warn(dev, "DSI0 IRQ %d unavailable (%d); using polling\n", irq, ret);
		return;
	}
	lk->dsi_irq = irq;
}

/*
 * The vendor mtk_dsi_wait_for_irq_done() does this after a timeout and keeps sending. Without it a
 * trigger whose TE never comes leaves DSI busy, and no later command could wake the panel.
 */
static void reset_dsi(struct titan2_lk *lk)
{
	u32 con = readl(lk->dsi + DSI_CON_CTRL);

	writel(con | DSI_EN, lk->dsi + DSI_CON_CTRL);
	writel(con | DSI_EN | DSI_RESET, lk->dsi + DSI_CON_CTRL);
	writel(con | DSI_EN, lk->dsi + DSI_CON_CTRL);
	writel(con, lk->dsi + DSI_CON_CTRL);
}

static void start_dsi_queue(struct titan2_lk *lk, unsigned int words)
{
	u32 size = (readl(lk->dsi + DSI_CMDQ_SIZE) & ~DSI_CMDQ_SIZE_MASK) | words;

	writel(size, lk->dsi + DSI_CMDQ_SIZE);
	writel(size | DSI_CMDQ_SIZE_SEL, lk->dsi + DSI_CMDQ_SIZE);
	writel(0, lk->dsi + DSI_START);
	writel(1, lk->dsi + DSI_START);
	writel(0, lk->dsi + DSI_START);
}

/* One DCS write in low-power mode, in the packet type mipi_dsi_dcs_write_buffer() would pick. */
static int send_dcs(struct titan2_lk *lk, const u8 *data, unsigned int length)
{
	unsigned int words = length > 2 ? DIV_ROUND_UP(length, 4) : 0;
	unsigned int i;
	u32 status;
	bool irq_mode;
	int ret;

	ret = wait_dsi_idle(lk);
	if (ret)
		return ret;
	irq_mode = lk->dsi_irq > 0 && READ_ONCE(use_irq);
	writel(0, lk->dsi + DSI_INTEN);
	clear_dsi_done(lk);
	for (i = 0; i < words; i++) {
		u32 word = 0;

		memcpy(&word, data + i * 4, min(length - i * 4, 4U));
		writel(word, lk->dsi + DSI_CMDQ0 + 4 + i * 4);
	}
	if (words)
		status = (length << 16) | DSI_LONG_PACKET_LP;
	else if (length == 2)
		status = ((u32)data[1] << 24) | (data[0] << 16) |
			 (MIPI_DSI_DCS_SHORT_WRITE_PARAM << 8);
	else
		status = (data[0] << 16) | (MIPI_DSI_DCS_SHORT_WRITE << 8);
	writel(status, lk->dsi + DSI_CMDQ0);
	if (irq_mode) {
		reinit_completion(&lk->cmd_done);
		writel(DSI_CMD_DONE, lk->dsi + DSI_INTEN);
	}
	start_dsi_queue(lk, 1 + words);
	if (irq_mode) {
		unsigned long rem = wait_for_completion_timeout(&lk->cmd_done,
								usecs_to_jiffies(FRAME_TIMEOUT_US));
		writel(0, lk->dsi + DSI_INTEN);
		if (!rem) {
			status = readl(lk->dsi + DSI_INTSTA);
			if (!(status & DSI_CMD_DONE)) {
				atomic_inc(&lk->irq_timeouts);
				ret = -ETIMEDOUT;
			}
		}
	} else {
		ret = readl_poll_timeout(lk->dsi + DSI_INTSTA, status, status & DSI_CMD_DONE,
					 POLL_US, FRAME_TIMEOUT_US);
	}
	if (ret) {
		reset_dsi(lk);
		return ret;
	}
	writel(readl(lk->dsi + DSI_RACK) | DSI_RACK_BIT, lk->dsi + DSI_RACK);
	ret = wait_dsi_idle(lk);
	clear_dsi_done(lk);
	return ret;
}

static int set_full_window(struct titan2_lk *lk)
{
	static const u8 column[] = { 0x2a, 0, 0, (SIDE - 1) >> 8, (SIDE - 1) & 0xff };
	static const u8 page[] = { 0x2b, 0, 0, (SIDE - 1) >> 8, (SIDE - 1) & 0xff };
	int ret = send_dcs(lk, column, sizeof(column));

	return ret ?: send_dcs(lk, page, sizeof(page));
}

/*
 * Vendor order: mutex enable, then a memory write fed by the pipeline, paced by the panel's TE.
 * The panel may stop TE while it is off, so no trigger then: the layer registers stay current and
 * screen_on() sends the frame.
 */
static int start_frame(struct titan2_lk *lk)
{
	int ret = wait_dsi_idle(lk);
	bool irq_mode = lk->dsi_irq > 0 && READ_ONCE(use_irq);

	if (ret)
		return ret;
	writel(0, lk->dsi + DSI_INTEN);
	clear_dsi_done(lk);
	if (irq_mode) {
		reinit_completion(&lk->frame_done);
		writel(DSI_FRAME_DONE, lk->dsi + DSI_INTEN);
	}
	lk->frames_sent++;
	writel(1, lk->mutex + MUTEX0_EN);
	writel(DSI_PIPELINE_MEMORY_WRITE, lk->dsi + DSI_CMDQ0);
	start_dsi_queue(lk, 1);
	return 0;
}

static int finish_frame(struct titan2_lk *lk)
{
	u32 status = 0;
	int ret = 0;

	if (lk->dsi_irq > 0 && (readl(lk->dsi + DSI_INTEN) & DSI_FRAME_DONE)) {
		unsigned long rem = wait_for_completion_timeout(&lk->frame_done,
								usecs_to_jiffies(FRAME_TIMEOUT_US));
		writel(0, lk->dsi + DSI_INTEN);
		if (rem) {
			ret = wait_dsi_idle(lk);
			status = readl(lk->dsi + DSI_INTSTA);
		} else {
			status = readl(lk->dsi + DSI_INTSTA);
			if ((status & DSI_FRAME_DONE) && !(status & DSI_BUSY)) {
				ret = 0;
			} else {
				atomic_inc(&lk->irq_timeouts);
				ret = -ETIMEDOUT;
			}
		}
	} else {
		ret = readl_poll_timeout(lk->dsi + DSI_INTSTA, status,
					 (status & DSI_FRAME_DONE) && !(status & DSI_BUSY), POLL_US,
					 FRAME_TIMEOUT_US);
	}
	writel(0, lk->mutex + MUTEX0_EN);
	if (ret) {
		drm_err_ratelimited(&lk->drm, "frame did not complete: %d, status %08x\n", ret,
				    status);
		reset_dsi(lk);
	}
	clear_dsi_done(lk);
	return ret;
}

static int send_frame(struct titan2_lk *lk)
{
	if (lk->panel != PANEL_ON)
		return 0;
	return start_frame(lk) ?: finish_frame(lk);
}

/* Stock leds-mtk keeps a lit level at or above the minimum; stock leds-mtk-pwm drives 90% of it. */
static u32 pwm_high_width(unsigned int brightness)
{
	u32 level = DIV_ROUND_CLOSEST(brightness * STOCK_LEVEL_MAX, BRIGHTNESS_MAX);

	if (!level)
		return 0;
	level = max_t(u32, level, STOCK_LEVEL_MIN);
	return level * PWM_STOCK_STEPS / STOCK_LEVEL_MAX * 9 / 10;
}

/* The order bl2_ext's disp_pwm_set_backlight() uses; the commit pulse takes the new values. */
static void write_pwm(struct titan2_lk *lk, u32 con0, u32 con1, bool enable)
{
	writel(0, lk->pwm + PWM_COMMIT);
	writel(con0, lk->pwm + PWM_CON0);
	writel(con1, lk->pwm + PWM_CON1);
	writel(enable ? PWM_EN_BIT : 0, lk->pwm + PWM_EN);
	writel(PWM_COMMIT_BIT, lk->pwm + PWM_COMMIT);
	writel(0, lk->pwm + PWM_COMMIT);
}

/*
 * Set the LEDs for the current state. Only one route dims: stock leaves the panel's 51 at ff and
 * dims with DISP_PWM0, and the other route is held at its maximum, so that a switch of
 * dcs_backlight cannot leave the screen dark through the route no longer in use.
 */
static int apply_backlight(struct titan2_lk *lk)
{
	unsigned int level = lk->dark || lk->bl_off ? 0 : lk->brightness;
	bool use_dcs = !lk->pwm || READ_ONCE(dcs_backlight);
	unsigned int dcs_level = use_dcs ? level : BRIGHTNESS_MAX;
	int ret = 0;

	if (dcs_level != lk->dcs_level) {
		u8 command[] = { MIPI_DCS_SET_DISPLAY_BRIGHTNESS, dcs_level };

		ret = send_dcs(lk, command, sizeof(command));
		if (!ret)
			lk->dcs_level = dcs_level;
	}
	if (lk->pwm) {
		u32 high = pwm_high_width(use_dcs ? BRIGHTNESS_MAX : level);
		u32 con0 = readl(lk->pwm + PWM_CON0) & ~PWM_CLKDIV;
		u32 con1 = readl(lk->pwm + PWM_CON1) & ~(PWM_PERIOD | PWM_HIGH);

		/* Stock leds-mtk-pwm waits this long before lighting up from zero. */
		if (high && !lk->pwm_lit)
			msleep(100);
		write_pwm(lk, con0 | FIELD_PREP(PWM_CLKDIV, PWM_STOCK_CLKDIV),
			  con1 | FIELD_PREP(PWM_PERIOD, PWM_STOCK_STEPS - 1) |
			  FIELD_PREP(PWM_HIGH, high), high);
		lk->pwm_lit = high;
	}
	return ret;
}

/* Sets the state first: a command that times out may still have reached the panel. */
static int screen_off(struct titan2_lk *lk)
{
	static const u8 display_off[] = { MIPI_DCS_SET_DISPLAY_OFF };
	static const u8 enter_sleep[] = { MIPI_DCS_ENTER_SLEEP_MODE };
	int ret;

	if (lk->dark)
		return 0;
	lk->dark = true;
	/* Stock order: backlight, display off, 50 ms, sleep in, 150 ms. Then it cuts the rails. */
	ret = apply_backlight(lk);
	lk->panel = PANEL_DISPLAY_OFF;
	ret = send_dcs(lk, display_off, sizeof(display_off)) ?: ret;
	msleep(50);
	if (!READ_ONCE(panel_sleep))
		return ret;
	lk->panel = PANEL_SLEEPING;
	ret = send_dcs(lk, enter_sleep, sizeof(enter_sleep)) ?: ret;
	msleep(150);
	return ret;
}

/* The settings in LK's A61QWERTY46 table, without rails or reset, in case sleep-out lost them. */
static int restore_panel_settings(struct titan2_lk *lk)
{
	static const struct {
		u8 length;
		u8 data[3];
	} settings[] = {
		{ 2, { MIPI_DCS_WRITE_CONTROL_DISPLAY, 0x2c } },
		{ 2, { MIPI_DCS_SET_TEAR_ON, 0x00 } },
		{ 2, { MIPI_DCS_SET_ADDRESS_MODE, 0x00 } },
		{ 2, { MIPI_DCS_SET_PIXEL_FORMAT, 0x77 } },
		{ 3, { MIPI_DCS_SET_TEAR_SCANLINE, 0x03, 0xe8 } },
		{ 2, { MIPI_DCS_WRITE_POWER_SAVE, 0x01 } },
		{ 2, { 0x5e, 0x00 } },	/* CABC minimum brightness */
	};
	u8 brightness[] = { MIPI_DCS_SET_DISPLAY_BRIGHTNESS, lk->dcs_level };
	unsigned int i;
	int ret;

	for (i = 0; i < ARRAY_SIZE(settings); i++) {
		ret = send_dcs(lk, settings[i].data, settings[i].length);
		if (ret)
			return ret;
	}
	return send_dcs(lk, brightness, sizeof(brightness));
}

/*
 * Stock always wakes through rails, reset and the full init, so sleep-out without a reset comes
 * from the DCS standard: 120 ms as in LK's table, display on, then a frame, and the LEDs last so
 * that nothing old shows. The first frame only runs in the state where TE is known to work.
 */
static int screen_on(struct titan2_lk *lk)
{
	static const u8 exit_sleep[] = { MIPI_DCS_EXIT_SLEEP_MODE };
	static const u8 display_on[] = { MIPI_DCS_SET_DISPLAY_ON };
	int ret = 0;

	if (lk->panel == PANEL_SLEEPING) {
		ret = send_dcs(lk, exit_sleep, sizeof(exit_sleep));
		msleep(120);
		ret = ret ?: restore_panel_settings(lk);
		if (!ret)
			lk->panel = PANEL_DISPLAY_OFF;
	}
	if (lk->panel == PANEL_DISPLAY_OFF && !ret) {
		ret = send_dcs(lk, display_on, sizeof(display_on));
		if (!ret) {
			msleep(20);
			ret = set_full_window(lk);
		}
		if (!ret) {
			lk->panel = PANEL_ON;
			ret = send_frame(lk);
		}
	}
	if (ret)
		drm_err(&lk->drm, "panel did not wake cleanly: %d\n", ret);
	/* No reason to stay dark on a failure: the panel RAM may still show. */
	if (lk->dark) {
		lk->dark = false;
		wake_up_all(&lk->dark_wait);
		ret = apply_backlight(lk) ?: ret;
	}
	return ret;
}

static void set_layer(struct titan2_lk *lk, u32 con, u32 pitch, u32 addr, u32 addr_msb)
{
	u32 reg = readl(lk->ovl + OVL_L0_PITCH) & ~OVL_L0_PITCH_MASK;

	writel(addr, lk->ovl + OVL_L0_ADDR);
	writel(addr_msb, lk->ovl + OVL_L0_ADDR_MSB);
	writel(reg | pitch, lk->ovl + OVL_L0_PITCH);
	writel(con, lk->ovl + OVL_L0_CON);
}

static void select_lk_layer(struct titan2_lk *lk)
{
	set_layer(lk, lk->saved_l0_con, lk->saved_l0_pitch, lk->saved_l0_addr,
		  lk->saved_l0_addr_msb);
	writel(lk->saved_src_con, lk->ovl + OVL_SRC_CON);
}

static void pipe_update(struct drm_simple_display_pipe *pipe, struct drm_plane_state *old_state)
{
	struct titan2_lk *lk = to_titan2_lk(pipe->crtc.dev);
	struct drm_plane_state *state = pipe->plane.state;
	dma_addr_t addr;
	int ret;

	if (state->fb && !pipe->crtc.state->active)
		return;
	mutex_lock(&lk->lock);
	ret = wait_dsi_idle(lk);
	if (ret) {
		drm_err_ratelimited(&lk->drm, "DSI stayed busy: %d\n", ret);
		goto out;
	}
	/* The buffer is going away, and a later screen_on() frame must not read it. */
	if (!state->fb) {
		select_lk_layer(lk);
		goto out;
	}
	addr = drm_fb_dma_get_gem_addr(state->fb, state, 0);
	set_layer(lk, OVL_L0_CON_XRGB, state->fb->pitches[0], lower_32_bits(addr),
		  upper_32_bits(addr));
	writel(OVL_SRC_L0_ONLY, lk->ovl + OVL_SRC_CON);
	if (lk->panel != PANEL_ON)
		lk->commits_dark++;
	if (lk->panel == PANEL_ON && !start_frame(lk)) {
		/*
		 * A transfer takes most of a 60 Hz period. Waiting for its end
		 * before reporting the flip leaves the compositor too little
		 * time, and every frame misses the next TE. It draws into the
		 * other buffer anyway, and the next commit runs only after
		 * this one returns.
		 */
		spin_lock_irq(&pipe->crtc.dev->event_lock);
		if (pipe->crtc.state->event) {
			drm_crtc_send_vblank_event(&pipe->crtc, pipe->crtc.state->event);
			pipe->crtc.state->event = NULL;
		}
		spin_unlock_irq(&pipe->crtc.dev->event_lock);
		finish_frame(lk);
	}
out:
	mutex_unlock(&lk->lock);
	/*
	 * With the panel on, the next commit waits for this one's transfer,
	 * which paces a client. While dark no transfer runs, and the flip
	 * event, sent once this returns, would follow at once, so a client
	 * that animates would draw as fast as the CPU allows. Hold the event
	 * back. Weston waits for it, and Mir's swap waits for Weston for at
	 * most 100 ms.
	 */
	if (state->fb)
		wait_event_timeout(lk->dark_wait, !READ_ONCE(lk->dark),
				   msecs_to_jiffies(READ_ONCE(dark_frame_ms)));
}

/*
 * The atomic helpers update the plane before they enable the CRTC, so on DPMS on pipe_update has
 * only programmed the layer: the panel is still off, and screen_on() sends that frame.
 */
static void pipe_enable(struct drm_simple_display_pipe *pipe, struct drm_crtc_state *crtc_state,
			struct drm_plane_state *plane_state)
{
	struct titan2_lk *lk = to_titan2_lk(pipe->crtc.dev);

	mutex_lock(&lk->lock);
	screen_on(lk);
	mutex_unlock(&lk->lock);
}

/*
 * Only DPMS off keeps the mode with the CRTC inactive. A client that exits and module removal drop
 * the mode: the screen keeps its last frame then, as it always has, so a compositor that stops or
 * crashes does not take the screen with it.
 */
static void pipe_disable(struct drm_simple_display_pipe *pipe)
{
	struct titan2_lk *lk = to_titan2_lk(pipe->crtc.dev);

	if (!pipe->crtc.state->enable || pipe->crtc.state->active)
		return;
	mutex_lock(&lk->lock);
	screen_off(lk);
	mutex_unlock(&lk->lock);
}

static const struct drm_simple_display_pipe_funcs pipe_funcs = {
	.enable = pipe_enable,
	.disable = pipe_disable,
	.update = pipe_update,
};

static const u32 pipe_formats[] = { DRM_FORMAT_XRGB8888 };

static const struct drm_display_mode panel_mode = {
	.type = DRM_MODE_TYPE_DRIVER,
	/* Flips measure 14.6 ms apart (68.5 Hz); stock reports 60 Hz here. */
	.clock = 149590,
	.hdisplay = SIDE,
	.hsync_start = 1465,
	.hsync_end = 1475,
	.htotal = 1500,
	.vdisplay = SIDE,
	.vsync_start = 1450,
	.vsync_end = 1454,
	.vtotal = 1456,
	.width_mm = 81,
	.height_mm = 81,
};

static int connector_get_modes(struct drm_connector *connector)
{
	return drm_connector_helper_get_modes_fixed(connector, &panel_mode);
}

static const struct drm_connector_helper_funcs connector_helpers = {
	.get_modes = connector_get_modes,
};

static const struct drm_connector_funcs connector_funcs = {
	.reset = drm_atomic_helper_connector_reset,
	.fill_modes = drm_helper_probe_single_connector_modes,
	.destroy = drm_connector_cleanup,
	.atomic_duplicate_state = drm_atomic_helper_connector_duplicate_state,
	.atomic_destroy_state = drm_atomic_helper_connector_destroy_state,
};

static const struct drm_mode_config_funcs mode_config_funcs = {
	.fb_create = drm_gem_fb_create_with_dirty,
	.atomic_check = drm_atomic_helper_check,
	.atomic_commit = drm_atomic_helper_commit,
};

DEFINE_DRM_GEM_DMA_FOPS(titan2_lk_fops);

static const struct drm_driver titan2_lk_driver = {
	.driver_features = DRIVER_GEM | DRIVER_MODESET | DRIVER_ATOMIC,
	.fops = &titan2_lk_fops,
	.name = DRIVER_NAME,
	.desc = "Titan 2 front screen on the bootloader's display pipeline",
	.major = 1,
	.minor = 0,
	DRM_GEM_DMA_DRIVER_OPS,
};

static int map_blocks(struct device *dev, struct titan2_lk *lk)
{
	lk->mutex = devm_ioremap(dev, MUTEX_BASE, SZ_4K);
	lk->ovl = devm_ioremap(dev, OVL0_BASE, SZ_4K);
	lk->dsi = devm_ioremap(dev, DSI0_BASE, SZ_4K);
	return lk->mutex && lk->ovl && lk->dsi ? 0 : -ENOMEM;
}

/*
 * bl2_ext lights the backlight through DISP_PWM0 and nothing here touches its clocks or its pin.
 * Reading the block with a gate closed hangs the bus, so check from the outside in. Without a
 * running block brightness falls back to DCS 51, and the screen itself does not depend on this.
 */
static void map_pwm(struct device *dev, struct titan2_lk *lk)
{
	u32 top = read_word(TOP_BASE, TOP_CLK_CFG_PWM);
	u32 peri = read_word(PERAO_BASE, PERAO_CG0_STA);
	u32 pin = read_word(GPIO_BASE, GPIO91_MODE_REG);
	void __iomem *pwm;
	u32 steps, high;

	lk->brightness = BRIGHTNESS_MAX;
	lk->dcs_level = BRIGHTNESS_MAX;
	if ((top & TOP_PWM_GATE) || FIELD_GET(TOP_PWM_MUX, top) != TOP_PWM_MUX_OSC_D4 ||
	    (peri & PERAO_PWM0_GATE) || FIELD_GET(GPIO91_MODE, pin) != GPIO91_MODE_DISP_PWM) {
		dev_warn(dev, "DISP_PWM0 clocks %08x %08x, pin %08x: brightness uses DCS 51\n", top,
			 peri, pin);
		return;
	}
	pwm = devm_ioremap(dev, PWM0_BASE, SZ_4K);
	if (!pwm)
		return;
	if (!(readl(pwm + PWM_EN) & PWM_EN_BIT)) {
		dev_warn(dev, "LK left DISP_PWM0 disabled: brightness uses DCS 51\n");
		return;
	}
	lk->pwm = pwm;
	lk->pwm_lit = true;
	lk->saved_pwm_con0 = readl(pwm + PWM_CON0);
	lk->saved_pwm_con1 = readl(pwm + PWM_CON1);
	steps = FIELD_GET(PWM_PERIOD, lk->saved_pwm_con1) + 1;
	high = FIELD_GET(PWM_HIGH, lk->saved_pwm_con1);
	lk->brightness = min_t(u32, DIV_ROUND_CLOSEST(high * 10 * BRIGHTNESS_MAX, steps * 9),
			       BRIGHTNESS_MAX);
}

static int check_inherited_layout(struct device *dev, struct titan2_lk *lk)
{
	u32 size = readl(lk->ovl + OVL_L0_SRC_SIZE);

	if (size != ((SIDE << 16) | SIDE)) {
		dev_err(dev, "unexpected OVL0 layer size %08x\n", size);
		return -ENODEV;
	}
	if (readl(lk->dsi + DSI_MODE_CTRL) & DSI_MODE_MASK) {
		dev_err(dev, "DSI0 is not in command mode\n");
		return -ENODEV;
	}
	return 0;
}

static void save_layer(struct titan2_lk *lk)
{
	lk->saved_src_con = readl(lk->ovl + OVL_SRC_CON);
	lk->saved_l0_con = readl(lk->ovl + OVL_L0_CON);
	lk->saved_l0_pitch = readl(lk->ovl + OVL_L0_PITCH) & OVL_L0_PITCH_MASK;
	lk->saved_l0_addr = readl(lk->ovl + OVL_L0_ADDR);
	lk->saved_l0_addr_msb = readl(lk->ovl + OVL_L0_ADDR_MSB);
}

static void restore_layer(struct titan2_lk *lk)
{
	if (wait_dsi_idle(lk))
		return;
	select_lk_layer(lk);
	send_frame(lk);
}

/* Leave what LK left: a lit panel, its layer, its brightness. */
static void restore_lk_state(struct titan2_lk *lk)
{
	static const u8 full_brightness[] = { MIPI_DCS_SET_DISPLAY_BRIGHTNESS, BRIGHTNESS_MAX };

	mutex_lock(&lk->lock);
	screen_on(lk);
	restore_layer(lk);
	if (lk->dcs_level != BRIGHTNESS_MAX)
		send_dcs(lk, full_brightness, sizeof(full_brightness));
	if (lk->pwm)
		write_pwm(lk, lk->saved_pwm_con0, lk->saved_pwm_con1, true);
	writel(lk->saved_dsi_inten, lk->dsi + DSI_INTEN);
	mutex_unlock(&lk->lock);
}

/* The sysfs files of a backlight class device, so that a real one can replace this later. */
static ssize_t brightness_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	struct titan2_lk *lk = dev_get_drvdata(dev);

	return sysfs_emit(buf, "%u\n", READ_ONCE(lk->brightness));
}

static ssize_t brightness_store(struct device *dev, struct device_attribute *attr,
				const char *buf, size_t count)
{
	struct titan2_lk *lk = dev_get_drvdata(dev);
	unsigned int value;
	int ret;

	ret = kstrtouint(buf, 0, &value);
	if (ret)
		return ret;
	if (value > BRIGHTNESS_MAX)
		return -EINVAL;
	mutex_lock(&lk->lock);
	lk->brightness = value;
	if (!lk->dark)
		ret = apply_backlight(lk);
	mutex_unlock(&lk->lock);
	return ret ?: count;
}
static DEVICE_ATTR_RW(brightness);

static ssize_t actual_brightness_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	struct titan2_lk *lk = dev_get_drvdata(dev);
	unsigned int level;

	mutex_lock(&lk->lock);
	level = lk->dark || lk->bl_off ? 0 : lk->brightness;
	mutex_unlock(&lk->lock);
	return sysfs_emit(buf, "%u\n", level);
}
static DEVICE_ATTR_RO(actual_brightness);

static ssize_t max_brightness_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	return sysfs_emit(buf, "%u\n", BRIGHTNESS_MAX);
}
static DEVICE_ATTR_RO(max_brightness);

static ssize_t type_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	return sysfs_emit(buf, "raw\n");
}
static DEVICE_ATTR_RO(type);

/* Only the LEDs: 0 lights them and anything else is off, as with the FB_BLANK values. */
static ssize_t bl_power_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	struct titan2_lk *lk = dev_get_drvdata(dev);

	return sysfs_emit(buf, "%u\n", READ_ONCE(lk->bl_off) ? 4 : 0);
}

static ssize_t bl_power_store(struct device *dev, struct device_attribute *attr,
			      const char *buf, size_t count)
{
	struct titan2_lk *lk = dev_get_drvdata(dev);
	unsigned int value;
	int ret;

	ret = kstrtouint(buf, 0, &value);
	if (ret)
		return ret;
	mutex_lock(&lk->lock);
	lk->bl_off = value;
	if (!lk->dark)
		ret = apply_backlight(lk);
	mutex_unlock(&lk->lock);
	return ret ?: count;
}
static DEVICE_ATTR_RW(bl_power);

/*
 * Not part of the class ABI: the same switch as DPMS, without being the DRM master. It is the way
 * back over SSH when no compositor can do it, and it stops frames while the compositor runs on.
 */
static ssize_t panel_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	static const char * const names[] = {
		[PANEL_ON] = "on",
		[PANEL_DISPLAY_OFF] = "display-off",
		[PANEL_SLEEPING] = "sleeping",
	};
	struct titan2_lk *lk = dev_get_drvdata(dev);
	enum panel_state panel;

	mutex_lock(&lk->lock);
	panel = lk->panel;
	mutex_unlock(&lk->lock);
	return sysfs_emit(buf, "%s\n", names[panel]);
}

static ssize_t panel_store(struct device *dev, struct device_attribute *attr,
			   const char *buf, size_t count)
{
	struct titan2_lk *lk = dev_get_drvdata(dev);
	int ret;

	if (sysfs_streq(buf, "on")) {
		mutex_lock(&lk->lock);
		ret = screen_on(lk);
		mutex_unlock(&lk->lock);
	} else if (sysfs_streq(buf, "off")) {
		mutex_lock(&lk->lock);
		ret = screen_off(lk);
		mutex_unlock(&lk->lock);
	} else {
		ret = -EINVAL;
	}
	return ret ?: count;
}
static DEVICE_ATTR_RW(panel);

/* Not part of the class ABI: frames sent to the panel, and commits that sent none as it was off. */
static ssize_t frames_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	struct titan2_lk *lk = dev_get_drvdata(dev);
	unsigned long sent, dark;

	mutex_lock(&lk->lock);
	sent = lk->frames_sent;
	dark = lk->commits_dark;
	mutex_unlock(&lk->lock);
	return sysfs_emit(buf, "%lu %lu\n", sent, dark);
}
static DEVICE_ATTR_RO(frames);

static ssize_t irq_stats_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	struct titan2_lk *lk = dev_get_drvdata(dev);

	return sysfs_emit(buf, "irq=%d count=%d timeouts=%d enabled=%d\n",
			  lk->dsi_irq, atomic_read(&lk->irq_count),
			  atomic_read(&lk->irq_timeouts),
			  (lk->dsi_irq > 0 && READ_ONCE(use_irq)) ? 1 : 0);
}
static DEVICE_ATTR_RO(irq_stats);

static struct attribute *titan2_bl_attrs[] = {
	&dev_attr_brightness.attr,
	&dev_attr_actual_brightness.attr,
	&dev_attr_max_brightness.attr,
	&dev_attr_type.attr,
	&dev_attr_bl_power.attr,
	&dev_attr_panel.attr,
	&dev_attr_frames.attr,
	&dev_attr_irq_stats.attr,
	NULL,
};
ATTRIBUTE_GROUPS(titan2_bl);

/* R87 builds the real class as a module that nothing installs, hence this one of our own. */
static const struct class titan2_bl_class = {
	.name = "backlight",
	.dev_groups = titan2_bl_groups,
};

static void release_display_cma(struct drm_device *drm, void *data)
{
	of_reserved_mem_device_release(data);
}

static int select_display_cma(struct device *dev, struct drm_device *drm)
{
	struct device_node *pool;
	struct reserved_mem *region;
	struct property link;
	struct device_node node = {};
	__be32 phandle;
	u32 value;
	int ret;

	pool = of_find_node_by_path("/reserved-memory/ssmr-reserved-cma-memory");
	if (!pool)
		return -ENODEV;
	ret = -EINVAL;
	if (!of_device_is_compatible(pool, "shared-dma-pool") ||
	    !of_find_property(pool, "reusable", NULL) ||
	    of_find_property(pool, "no-map", NULL) ||
	    of_property_read_u32(pool, "phandle", &value))
		goto out;
	region = of_reserved_mem_lookup(pool);
	if (!region || strcmp(region->name, "ssmr-reserved-cma-memory")) {
		ret = -ENODEV;
		goto out;
	}
	if (region->size < 3U * SIDE * SIDE * 4) {
		ret = -ENOSPC;
		goto out;
	}
	if (region->base > DMA_BIT_MASK(34) ||
	    region->size - 1 > DMA_BIT_MASK(34) - region->base) {
		ret = -EADDRNOTAVAIL;
		goto out;
	}

	/*
	 * This synthetic device has no DT node. Give the normal binder the existing pool's phandle
	 * in a stack-only node; neither dev->of_node nor the live device tree changes.
	 */
	phandle = cpu_to_be32(value);
	link = (struct property) { .name = "memory-region", .length = sizeof(phandle),
				  .value = &phandle };
	node.full_name = DRIVER_NAME;
	node.properties = &link;
	ret = of_reserved_mem_device_init_by_idx(dev, &node, 0);
	if (ret)
		goto out;
	if (!dev->cma_area) {
		of_reserved_mem_device_release(dev);
		ret = -ENODEV;
		goto out;
	}
	/*
	 * Keep the pool until the final DRM reference, including userspace GEM/VMA releases,
	 * has gone away. Device-managed cleanup runs too early at unbind.
	 */
	ret = drmm_add_action_or_reset(drm, release_display_cma, dev);
	if (!ret)
		dev_info(dev, "framebuffer CMA %s: base %pa, size %pa\n", region->name,
			 &region->base, &region->size);
out:
	of_node_put(pool);
	return ret;
}

static int titan2_lk_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct drm_device *drm;
	struct titan2_lk *lk;
	int ret;

	lk = devm_drm_dev_alloc(dev, &titan2_lk_driver, struct titan2_lk, drm);
	if (IS_ERR(lk))
		return PTR_ERR(lk);
	drm = &lk->drm;
	ret = select_display_cma(dev, drm);
	if (ret) {
		dev_err(dev, "cannot select framebuffer CMA: %d\n", ret);
		return ret;
	}
	ret = check_pipeline_alive(dev);
	if (ret)
		return ret;

	platform_set_drvdata(pdev, lk);

	ret = drmm_mutex_init(drm, &lk->lock);
	if (ret)
		return ret;
	init_waitqueue_head(&lk->dark_wait);
	ret = map_blocks(dev, lk);
	if (ret)
		return ret;
	ret = check_inherited_layout(dev, lk);
	if (ret)
		return ret;
	setup_dsi_irq(dev, lk);
	map_pwm(dev, lk);
	save_layer(lk);
	ret = set_full_window(lk);
	if (ret) {
		dev_err(dev, "panel window command failed: %d\n", ret);
		return ret;
	}

	ret = drmm_mode_config_init(drm);
	if (ret)
		return ret;
	drm->mode_config.min_width = SIDE;
	drm->mode_config.max_width = SIDE;
	drm->mode_config.min_height = SIDE;
	drm->mode_config.max_height = SIDE;
	drm->mode_config.preferred_depth = 24;
	drm->mode_config.funcs = &mode_config_funcs;

	ret = drm_connector_init(drm, &lk->connector, &connector_funcs, DRM_MODE_CONNECTOR_DSI);
	if (ret)
		return ret;
	drm_connector_helper_add(&lk->connector, &connector_helpers);

	ret = drm_simple_display_pipe_init(drm, &lk->pipe, &pipe_funcs, pipe_formats,
					   ARRAY_SIZE(pipe_formats), NULL, &lk->connector);
	if (ret)
		return ret;
	drm_mode_config_reset(drm);

	ret = drm_dev_register(drm, 0);
	if (ret)
		return ret;
	dev_info(dev, "front screen ready: %dx%d, inherited layer at %08x, dsi irq %d\n",
		 SIDE, SIDE, lk->saved_l0_addr, lk->dsi_irq);

	/* The screen works without this, so its failures stop nothing. */
	if (bl_class_registered) {
		struct device *bl = device_create(&titan2_bl_class, dev, MKDEV(0, 0), lk,
						  "titan2-front");

		if (IS_ERR(bl))
			dev_warn(dev, "no backlight device: %ld\n", PTR_ERR(bl));
		else
			lk->bl_dev = bl;
	}
	dev_info(dev, "brightness %u of %d through %s\n", lk->brightness, BRIGHTNESS_MAX,
		 lk->pwm ? "DISP_PWM0" : "DCS 51");
	return 0;
}

static void titan2_lk_remove(struct platform_device *pdev)
{
	struct titan2_lk *lk = platform_get_drvdata(pdev);

	if (lk->bl_dev)
		device_unregister(lk->bl_dev);
	drm_dev_unregister(&lk->drm);
	drm_atomic_helper_shutdown(&lk->drm);
	restore_lk_state(lk);
}

static void titan2_lk_shutdown(struct platform_device *pdev)
{
	struct titan2_lk *lk = platform_get_drvdata(pdev);

	drm_atomic_helper_shutdown(&lk->drm);
	restore_lk_state(lk);
}

static struct platform_driver titan2_lk_platform_driver = {
	.probe = titan2_lk_probe,
	.remove = titan2_lk_remove,
	.shutdown = titan2_lk_shutdown,
	.driver = {
		.name = DRIVER_NAME,
	},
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

static int __init titan2_lk_init(void)
{
	const struct platform_device_info info = {
		.name = DRIVER_NAME,
		.id = PLATFORM_DEVID_NONE,
		.dma_mask = DMA_BIT_MASK(34),
	};
	int ret;

	if (!right_device())
		return -ENODEV;
	ret = class_register(&titan2_bl_class);
	if (ret)
		pr_warn(DRIVER_NAME ": no backlight class: %d\n", ret);
	bl_class_registered = !ret;
	ret = platform_driver_register(&titan2_lk_platform_driver);
	if (ret)
		goto err_class;
	titan2_lk_device = platform_device_register_full(&info);
	if (IS_ERR(titan2_lk_device)) {
		ret = PTR_ERR(titan2_lk_device);
		goto err_driver;
	}
	/* Registering does not report a failed probe; do not stay loaded without a screen. */
	if (!titan2_lk_device->dev.driver) {
		platform_device_unregister(titan2_lk_device);
		ret = -ENODEV;
		goto err_driver;
	}
	return 0;

err_driver:
	platform_driver_unregister(&titan2_lk_platform_driver);
err_class:
	if (bl_class_registered)
		class_unregister(&titan2_bl_class);
	return ret;
}

static void __exit titan2_lk_exit(void)
{
	platform_device_unregister(titan2_lk_device);
	platform_driver_unregister(&titan2_lk_platform_driver);
	if (bl_class_registered)
		class_unregister(&titan2_bl_class);
}

module_init(titan2_lk_init);
module_exit(titan2_lk_exit);

MODULE_DESCRIPTION("Titan 2 front screen on the bootloader's display pipeline");
MODULE_LICENSE("GPL");
