// SPDX-License-Identifier: GPL-2.0-only
/*
 * Titan 2 rear OLED screen (CO5300, 410x502) as a DRM/KMS device on the
 * bootloader's OVL3 -> MUTEX3 -> DSI1 display pipeline.
 *
 * Strictly separate from the front display (OVL0/MUTEX0/DSI0/DISP_PWM0):
 * touches only OVL3 (0x14005000), MUTEX3 (0x14001080), and DSI1 (0x1401b000).
 * Brightness and power use CO5300 DCS commands (0x51, 0x28/0x29, optional 0x10/0x11)
 * and the panel's +44 column offset (0x2c..0x1c5, 0x00..0x1f5).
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

#define DRIVER_NAME "titan2-rear-kms"
#define TITAN2_SERIAL_PREFIX	"TITAN2"

static char *expected_serial = "";
module_param(expected_serial, charp, 0444);
MODULE_PARM_DESC(expected_serial, "Optional exact Titan 2 device serial pin");

#define REAR_W 410
#define REAR_H 502
#define REAR_COL_OFFSET 44 /* CO5300 GRAM column start 0x002c..0x01c5 */

#define SPM_BASE 0x1c001000
#define SPM_DIS0_PWR_CON 0xe70
#define SPM_MM_INFRA_PWR_CON 0xe78
#define SPM_ACKS GENMASK(31, 30)

#define TOP_BASE 0x10000000
#define TOP_CLK_CFG_1 0x20
#define TOP_DISP0_GATE BIT(7)
#define TOP_MMINFRA_GATE BIT(15)

#define IFRAO_BASE 0x10001000
#define IFRAO_DISP_BUS_PROTECT 0xc10
#define IFRAO_DISP_BUS_MASK 0x40003

#define MMSYS_BASE 0x14000000
#define MMSYS_CG_CON0 0x100
#define MMSYS_CG_CON1 0x110
#define CG0_OVL3 BIT(3)
#define CG0_DSI1 BIT(25)
#define CG0_APB_BUS BIT(27)
#define CG0_MUTEX0 BIT(30)
#define CG1_DSI1 BIT(1)

#define MUTEX_BASE 0x14001000
#define MUTEX3_EN 0x80

#define OVL3_BASE 0x14005000
#define OVL_SRC_CON 0x2c
#define OVL_SRC_L0_ONLY 1
#define OVL_L0_CON 0x30
#define OVL_L0_CON_XRGB ((2 << 12) | 0xff)
#define OVL_L0_CON_RGBSWAP BIT(8)
#define OVL_L0_SRC_SIZE 0x38
#define OVL_L0_PITCH 0x44
#define OVL_L0_PITCH_MASK GENMASK(15, 0)
#define OVL_L0_ADDR 0xf40
#define OVL_L0_ADDR_MSB 0xf4c

#define DSI1_BASE 0x1401b000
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
#define DSI_PIPELINE_MEMORY_WRITE 0x002c3909
#define DSI_LONG_PACKET_LP 0x3902

#define BRIGHTNESS_MAX 255
#define BRIGHTNESS_DEFAULT 160
#define POLL_US 200
#define FRAME_TIMEOUT_US 200000

enum rear_panel_state {
	REAR_PANEL_ON,
	REAR_PANEL_DISPLAY_OFF,
	REAR_PANEL_SLEEPING,
};

struct titan2_rear_kms {
	struct drm_device drm;
	struct drm_simple_display_pipe pipe;
	struct drm_connector connector;
	void __iomem *mutex;
	void __iomem *ovl;
	void __iomem *dsi;
	int dsi_irq;
	u32 saved_dsi_inten;
	struct completion cmd_done;
	struct completion frame_done;
	atomic_t irq_count;
	atomic_t irq_timeouts;
	u32 saved_src_con;
	u32 saved_l0_con;
	u32 saved_l0_pitch;
	u32 saved_l0_addr;
	u32 saved_l0_addr_msb;
	struct mutex lock; /* serializes DSI1 commands, panel power state, and frame flushes */
	enum rear_panel_state panel;
	bool dark;
	unsigned int brightness;
	unsigned int dcs_level;
	wait_queue_head_t dark_wait;
	unsigned long frames_sent;
	unsigned long commits_dark;
};

static struct platform_device *titan2_rear_device;

static bool panel_sleep = true;
module_param(panel_sleep, bool, 0644);
MODULE_PARM_DESC(panel_sleep, "Send DCS 0x10 (Sleep In) when turning the rear OLED off");

static bool rgb_swap;
module_param(rgb_swap, bool, 0644);
MODULE_PARM_DESC(rgb_swap, "Swap R/B channels on OVL3 layer 0");

static unsigned int dark_frame_ms = 100;
module_param(dark_frame_ms, uint, 0644);
MODULE_PARM_DESC(dark_frame_ms, "Milliseconds to hold a flip back while the rear OLED is dark");

static bool use_irq = true;
module_param(use_irq, bool, 0644);
MODULE_PARM_DESC(use_irq, "Wait for DSI1 CMD_DONE and FRAME_DONE via GIC IRQ instead of polling");

static struct titan2_rear_kms *to_rear(struct drm_device *drm)
{
	return container_of(drm, struct titan2_rear_kms, drm);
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
	if ((cg0 & (CG0_APB_BUS | CG0_OVL3 | CG0_DSI1 | CG0_MUTEX0)) || (cg1 & CG1_DSI1)) {
		dev_err(dev, "rear display clocks are gated: %08x %08x\n", cg0, cg1);
		return -ENODEV;
	}
	return 0;
}

static int wait_dsi_idle(struct titan2_rear_kms *r)
{
	u32 status;

	return readl_poll_timeout(r->dsi + DSI_INTSTA, status, !(status & DSI_BUSY),
				  POLL_US, FRAME_TIMEOUT_US);
}

static void clear_dsi_done(struct titan2_rear_kms *r)
{
	writel(readl(r->dsi + DSI_INTSTA) & ~(DSI_CMD_DONE | DSI_FRAME_DONE),
	       r->dsi + DSI_INTSTA);
}

static irqreturn_t titan2_rear_dsi_irq(int irq, void *data)
{
	struct titan2_rear_kms *r = data;
	u32 status = readl(r->dsi + DSI_INTSTA);
	u32 handled = status & (DSI_CMD_DONE | DSI_FRAME_DONE);

	if (!handled)
		return IRQ_NONE;
	writel(status & ~handled, r->dsi + DSI_INTSTA);
	atomic_inc(&r->irq_count);
	if (handled & DSI_CMD_DONE)
		complete(&r->cmd_done);
	if (handled & DSI_FRAME_DONE)
		complete(&r->frame_done);
	return IRQ_HANDLED;
}

static void setup_dsi_irq(struct device *dev, struct titan2_rear_kms *r)
{
	struct device_node *dsi_np;
	int irq, ret;

	init_completion(&r->cmd_done);
	init_completion(&r->frame_done);
	r->saved_dsi_inten = readl(r->dsi + DSI_INTEN);
	writel(0, r->dsi + DSI_INTEN);
	clear_dsi_done(r);

	dsi_np = of_find_node_by_path("/soc/dsi1@1401b000");
	if (!dsi_np)
		return;
	irq = of_irq_get(dsi_np, 0);
	of_node_put(dsi_np);
	if (irq <= 0)
		return;
	ret = devm_request_irq(dev, irq, titan2_rear_dsi_irq, 0, "titan2-dsi1", r);
	if (ret) {
		dev_warn(dev, "DSI1 IRQ %d unavailable (%d); using polling\n", irq, ret);
		return;
	}
	r->dsi_irq = irq;
}

static void reset_dsi(struct titan2_rear_kms *r)
{
	u32 con = readl(r->dsi + DSI_CON_CTRL);

	writel(con | DSI_EN, r->dsi + DSI_CON_CTRL);
	writel(con | DSI_EN | DSI_RESET, r->dsi + DSI_CON_CTRL);
	writel(con | DSI_EN, r->dsi + DSI_CON_CTRL);
	writel(con, r->dsi + DSI_CON_CTRL);
}

static void start_dsi_queue(struct titan2_rear_kms *r, unsigned int words)
{
	u32 size = (readl(r->dsi + DSI_CMDQ_SIZE) & ~DSI_CMDQ_SIZE_MASK) | words;

	writel(size, r->dsi + DSI_CMDQ_SIZE);
	writel(size | DSI_CMDQ_SIZE_SEL, r->dsi + DSI_CMDQ_SIZE);
	writel(0, r->dsi + DSI_START);
	writel(1, r->dsi + DSI_START);
	writel(0, r->dsi + DSI_START);
}

static int send_dcs(struct titan2_rear_kms *r, const u8 *data, unsigned int length)
{
	unsigned int words = length > 2 ? DIV_ROUND_UP(length, 4) : 0;
	unsigned int i;
	u32 status;
	bool irq_mode;
	int ret;

	ret = wait_dsi_idle(r);
	if (ret)
		return ret;
	irq_mode = r->dsi_irq > 0 && READ_ONCE(use_irq);
	writel(0, r->dsi + DSI_INTEN);
	clear_dsi_done(r);
	for (i = 0; i < words; i++) {
		u32 word = 0;

		memcpy(&word, data + i * 4, min(length - i * 4, 4U));
		writel(word, r->dsi + DSI_CMDQ0 + 4 + i * 4);
	}
	if (words)
		status = (length << 16) | DSI_LONG_PACKET_LP;
	else if (length == 2)
		status = ((u32)data[1] << 24) | (data[0] << 16) |
			 (MIPI_DSI_DCS_SHORT_WRITE_PARAM << 8);
	else
		status = (data[0] << 16) | (MIPI_DSI_DCS_SHORT_WRITE << 8);
	writel(status, r->dsi + DSI_CMDQ0);
	if (irq_mode) {
		reinit_completion(&r->cmd_done);
		writel(DSI_CMD_DONE, r->dsi + DSI_INTEN);
	}
	start_dsi_queue(r, 1 + words);
	if (irq_mode) {
		unsigned long rem = wait_for_completion_timeout(&r->cmd_done,
								usecs_to_jiffies(FRAME_TIMEOUT_US));
		writel(0, r->dsi + DSI_INTEN);
		if (!rem) {
			status = readl(r->dsi + DSI_INTSTA);
			if (!(status & DSI_CMD_DONE)) {
				atomic_inc(&r->irq_timeouts);
				ret = -ETIMEDOUT;
			}
		}
	} else {
		ret = readl_poll_timeout(r->dsi + DSI_INTSTA, status, status & DSI_CMD_DONE,
					 POLL_US, FRAME_TIMEOUT_US);
	}
	if (ret) {
		reset_dsi(r);
		return ret;
	}
	writel(readl(r->dsi + DSI_RACK) | DSI_RACK_BIT, r->dsi + DSI_RACK);
	ret = wait_dsi_idle(r);
	clear_dsi_done(r);
	return ret;
}

static int set_full_window(struct titan2_rear_kms *r)
{
	static const u8 column[] = {
		0x2a,
		(REAR_COL_OFFSET >> 8) & 0xff,
		REAR_COL_OFFSET & 0xff,
		((REAR_COL_OFFSET + REAR_W - 1) >> 8) & 0xff,
		(REAR_COL_OFFSET + REAR_W - 1) & 0xff,
	};
	static const u8 page[] = {
		0x2b, 0x00, 0x00,
		((REAR_H - 1) >> 8) & 0xff,
		(REAR_H - 1) & 0xff,
	};
	int ret = send_dcs(r, column, sizeof(column));

	return ret ?: send_dcs(r, page, sizeof(page));
}

static int start_frame(struct titan2_rear_kms *r)
{
	int ret = wait_dsi_idle(r);
	bool irq_mode = r->dsi_irq > 0 && READ_ONCE(use_irq);

	if (ret)
		return ret;
	writel(0, r->dsi + DSI_INTEN);
	clear_dsi_done(r);
	if (irq_mode) {
		reinit_completion(&r->frame_done);
		writel(DSI_FRAME_DONE, r->dsi + DSI_INTEN);
	}
	r->frames_sent++;
	writel(1, r->mutex + MUTEX3_EN);
	writel(DSI_PIPELINE_MEMORY_WRITE, r->dsi + DSI_CMDQ0);
	start_dsi_queue(r, 1);
	return 0;
}

static int finish_frame(struct titan2_rear_kms *r)
{
	u32 status = 0;
	int ret = 0;

	if (r->dsi_irq > 0 && (readl(r->dsi + DSI_INTEN) & DSI_FRAME_DONE)) {
		unsigned long rem = wait_for_completion_timeout(&r->frame_done,
								usecs_to_jiffies(FRAME_TIMEOUT_US));
		writel(0, r->dsi + DSI_INTEN);
		if (rem) {
			ret = wait_dsi_idle(r);
			status = readl(r->dsi + DSI_INTSTA);
		} else {
			status = readl(r->dsi + DSI_INTSTA);
			if ((status & DSI_FRAME_DONE) && !(status & DSI_BUSY)) {
				ret = 0;
			} else {
				atomic_inc(&r->irq_timeouts);
				ret = -ETIMEDOUT;
			}
		}
	} else {
		ret = readl_poll_timeout(r->dsi + DSI_INTSTA, status,
					 (status & DSI_FRAME_DONE) && !(status & DSI_BUSY),
					 POLL_US, FRAME_TIMEOUT_US);
	}
	writel(0, r->mutex + MUTEX3_EN);
	if (ret) {
		drm_err_ratelimited(&r->drm, "rear frame timeout: %d, status %08x\n", ret, status);
		reset_dsi(r);
	}
	clear_dsi_done(r);
	return ret;
}

static int send_frame(struct titan2_rear_kms *r)
{
	if (r->panel != REAR_PANEL_ON)
		return 0;
	return start_frame(r) ?: finish_frame(r);
}

static int apply_brightness(struct titan2_rear_kms *r)
{
	unsigned int level = r->dark ? 0 : r->brightness;
	u8 cmd[2] = { MIPI_DCS_SET_DISPLAY_BRIGHTNESS, (u8)level };
	int ret = 0;

	if (level != r->dcs_level) {
		ret = send_dcs(r, cmd, sizeof(cmd));
		if (!ret)
			r->dcs_level = level;
	}
	return ret;
}

static int screen_off(struct titan2_rear_kms *r)
{
	static const u8 display_off[] = { MIPI_DCS_SET_DISPLAY_OFF };
	static const u8 enter_sleep[] = { MIPI_DCS_ENTER_SLEEP_MODE };
	int ret;

	if (r->dark)
		return 0;
	WRITE_ONCE(r->dark, true);
	ret = apply_brightness(r);
	r->panel = REAR_PANEL_DISPLAY_OFF;
	ret = send_dcs(r, display_off, sizeof(display_off)) ?: ret;
	msleep(50);
	if (READ_ONCE(panel_sleep)) {
		r->panel = REAR_PANEL_SLEEPING;
		ret = send_dcs(r, enter_sleep, sizeof(enter_sleep)) ?: ret;
		msleep(120);
	}
	return ret;
}

static int screen_on(struct titan2_rear_kms *r)
{
	static const u8 exit_sleep[] = { MIPI_DCS_EXIT_SLEEP_MODE };
	static const u8 display_on[] = { MIPI_DCS_SET_DISPLAY_ON };
	static const u8 te_on[] = { MIPI_DCS_SET_TEAR_ON, 0x00 };
	static const u8 ctrl_disp[] = { MIPI_DCS_WRITE_CONTROL_DISPLAY, 0x20 };
	int ret = 0;

	if (r->panel == REAR_PANEL_SLEEPING) {
		ret = send_dcs(r, exit_sleep, sizeof(exit_sleep));
		msleep(120);
		ret = ret ?: send_dcs(r, te_on, sizeof(te_on));
		ret = ret ?: send_dcs(r, ctrl_disp, sizeof(ctrl_disp));
		if (!ret)
			r->panel = REAR_PANEL_DISPLAY_OFF;
	}
	if (r->panel == REAR_PANEL_DISPLAY_OFF && !ret) {
		ret = send_dcs(r, display_on, sizeof(display_on));
		if (!ret) {
			msleep(50);
			ret = set_full_window(r);
		}
		if (!ret) {
			r->panel = REAR_PANEL_ON;
			ret = send_frame(r);
		}
	}
	if (r->dark) {
		WRITE_ONCE(r->dark, false);
		wake_up_all(&r->dark_wait);
		r->dcs_level = BRIGHTNESS_MAX + 1; /* force DCS 0x51 write */
		ret = apply_brightness(r) ?: ret;
	}
	return ret;
}

static void set_layer(struct titan2_rear_kms *r, u32 con, u32 pitch, u32 addr, u32 addr_msb)
{
	u32 reg = readl(r->ovl + OVL_L0_PITCH) & ~OVL_L0_PITCH_MASK;

	writel(addr, r->ovl + OVL_L0_ADDR);
	writel(addr_msb, r->ovl + OVL_L0_ADDR_MSB);
	writel(reg | pitch, r->ovl + OVL_L0_PITCH);
	writel(con, r->ovl + OVL_L0_CON);
}

static void select_lk_layer(struct titan2_rear_kms *r)
{
	set_layer(r, r->saved_l0_con, r->saved_l0_pitch, r->saved_l0_addr, r->saved_l0_addr_msb);
	writel(r->saved_src_con, r->ovl + OVL_SRC_CON);
}

static void pipe_update(struct drm_simple_display_pipe *pipe, struct drm_plane_state *old_state)
{
	struct titan2_rear_kms *r = to_rear(pipe->crtc.dev);
	struct drm_plane_state *state = pipe->plane.state;
	dma_addr_t addr;
	u32 con;
	int ret;

	if (state->fb && !pipe->crtc.state->active)
		return;
	mutex_lock(&r->lock);
	ret = wait_dsi_idle(r);
	if (ret) {
		drm_err_ratelimited(&r->drm, "rear DSI1 stayed busy: %d\n", ret);
		goto out;
	}
	if (!state->fb) {
		select_lk_layer(r);
		goto out;
	}
	addr = drm_fb_dma_get_gem_addr(state->fb, state, 0);
	con = OVL_L0_CON_XRGB | (READ_ONCE(rgb_swap) ? OVL_L0_CON_RGBSWAP : 0);
	set_layer(r, con, state->fb->pitches[0], lower_32_bits(addr), upper_32_bits(addr));
	writel(OVL_SRC_L0_ONLY, r->ovl + OVL_SRC_CON);
	if (r->panel != REAR_PANEL_ON)
		r->commits_dark++;
	if (r->panel == REAR_PANEL_ON && !start_frame(r)) {
		spin_lock_irq(&pipe->crtc.dev->event_lock);
		if (pipe->crtc.state->event) {
			drm_crtc_send_vblank_event(&pipe->crtc, pipe->crtc.state->event);
			pipe->crtc.state->event = NULL;
		}
		spin_unlock_irq(&pipe->crtc.dev->event_lock);
		finish_frame(r);
	}
out:
	mutex_unlock(&r->lock);
	/*
	 * While the rear OLED is dark no DSI transfer runs to pace commits. Hold the flip event
	 * back just like titan2-lk-kms so a client that animates while dark does not spin the CPU.
	 */
	if (state->fb && READ_ONCE(r->dark))
		wait_event_timeout(r->dark_wait, !READ_ONCE(r->dark),
				   msecs_to_jiffies(READ_ONCE(dark_frame_ms)));
}

static void pipe_enable(struct drm_simple_display_pipe *pipe, struct drm_crtc_state *crtc_state,
			struct drm_plane_state *plane_state)
{
	struct titan2_rear_kms *r = to_rear(pipe->crtc.dev);

	mutex_lock(&r->lock);
	screen_on(r);
	mutex_unlock(&r->lock);
}

static void pipe_disable(struct drm_simple_display_pipe *pipe)
{
	struct titan2_rear_kms *r = to_rear(pipe->crtc.dev);

	if (!pipe->crtc.state->enable || pipe->crtc.state->active)
		return;
	mutex_lock(&r->lock);
	screen_off(r);
	mutex_unlock(&r->lock);
}

static const struct drm_simple_display_pipe_funcs pipe_funcs = {
	.enable = pipe_enable,
	.disable = pipe_disable,
	.update = pipe_update,
};

static const u32 pipe_formats[] = { DRM_FORMAT_XRGB8888 };

static const struct drm_display_mode rear_mode = {
	.type = DRM_MODE_TYPE_DRIVER | DRM_MODE_TYPE_PREFERRED,
	.clock = 14426,
	.hdisplay = REAR_W,
	.hsync_start = 420,
	.hsync_end = 430,
	.htotal = 442,
	.vdisplay = REAR_H,
	.vsync_start = 512,
	.vsync_end = 514,
	.vtotal = 544,
	.width_mm = 33,
	.height_mm = 40,
};

static int connector_get_modes(struct drm_connector *connector)
{
	return drm_connector_helper_get_modes_fixed(connector, &rear_mode);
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

DEFINE_DRM_GEM_DMA_FOPS(titan2_rear_fops);

static const struct drm_driver titan2_rear_driver = {
	.driver_features = DRIVER_GEM | DRIVER_MODESET | DRIVER_ATOMIC,
	.fops = &titan2_rear_fops,
	.name = DRIVER_NAME,
	.desc = "Titan 2 rear CO5300 OLED on the bootloader's OVL3/DSI1 pipeline",
	.major = 1,
	.minor = 0,
	DRM_GEM_DMA_DRIVER_OPS,
};

static ssize_t brightness_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	struct titan2_rear_kms *r = dev_get_drvdata(dev);

	return sysfs_emit(buf, "%u\n", READ_ONCE(r->brightness));
}

static ssize_t brightness_store(struct device *dev, struct device_attribute *attr,
				const char *buf, size_t count)
{
	struct titan2_rear_kms *r = dev_get_drvdata(dev);
	unsigned int value;
	int ret;

	ret = kstrtouint(buf, 0, &value);
	if (ret)
		return ret;
	if (value > BRIGHTNESS_MAX)
		return -EINVAL;
	mutex_lock(&r->lock);
	r->brightness = value;
	if (!r->dark)
		ret = apply_brightness(r);
	mutex_unlock(&r->lock);
	return ret ?: count;
}
static DEVICE_ATTR_RW(brightness);

static ssize_t max_brightness_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	return sysfs_emit(buf, "%u\n", BRIGHTNESS_MAX);
}
static DEVICE_ATTR_RO(max_brightness);

static ssize_t panel_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	static const char * const names[] = {
		[REAR_PANEL_ON] = "on",
		[REAR_PANEL_DISPLAY_OFF] = "display-off",
		[REAR_PANEL_SLEEPING] = "sleeping",
	};
	struct titan2_rear_kms *r = dev_get_drvdata(dev);
	enum rear_panel_state state;

	mutex_lock(&r->lock);
	state = r->panel;
	mutex_unlock(&r->lock);
	return sysfs_emit(buf, "%s\n", names[state]);
}

static ssize_t panel_store(struct device *dev, struct device_attribute *attr,
			   const char *buf, size_t count)
{
	struct titan2_rear_kms *r = dev_get_drvdata(dev);
	int ret;

	if (sysfs_streq(buf, "on")) {
		mutex_lock(&r->lock);
		ret = screen_on(r);
		mutex_unlock(&r->lock);
	} else if (sysfs_streq(buf, "off")) {
		mutex_lock(&r->lock);
		ret = screen_off(r);
		mutex_unlock(&r->lock);
	} else {
		ret = -EINVAL;
	}
	return ret ?: count;
}
static DEVICE_ATTR_RW(panel);

static ssize_t frames_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	struct titan2_rear_kms *r = dev_get_drvdata(dev);
	unsigned long sent, dark;

	mutex_lock(&r->lock);
	sent = r->frames_sent;
	dark = r->commits_dark;
	mutex_unlock(&r->lock);
	return sysfs_emit(buf, "%lu %lu\n", sent, dark);
}
static DEVICE_ATTR_RO(frames);

static ssize_t irq_stats_show(struct device *dev, struct device_attribute *attr, char *buf)
{
	struct titan2_rear_kms *r = dev_get_drvdata(dev);

	return sysfs_emit(buf, "irq=%d count=%d timeouts=%d enabled=%d\n",
			  r->dsi_irq, atomic_read(&r->irq_count),
			  atomic_read(&r->irq_timeouts),
			  r->dsi_irq > 0 && READ_ONCE(use_irq));
}
static DEVICE_ATTR_RO(irq_stats);

static struct attribute *rear_attrs[] = {
	&dev_attr_brightness.attr,
	&dev_attr_max_brightness.attr,
	&dev_attr_panel.attr,
	&dev_attr_frames.attr,
	&dev_attr_irq_stats.attr,
	NULL,
};
ATTRIBUTE_GROUPS(rear);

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
	if (region->size < 3U * REAR_W * REAR_H * 4) {
		ret = -ENOSPC;
		goto out;
	}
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
	ret = drmm_add_action_or_reset(drm, release_display_cma, dev);
out:
	of_node_put(pool);
	return ret;
}

static int titan2_rear_probe(struct platform_device *pdev)
{
	struct device *dev = &pdev->dev;
	struct drm_device *drm;
	struct titan2_rear_kms *r;
	u32 size;
	int ret;

	r = devm_drm_dev_alloc(dev, &titan2_rear_driver, struct titan2_rear_kms, drm);
	if (IS_ERR(r))
		return PTR_ERR(r);
	drm = &r->drm;

	ret = select_display_cma(dev, drm);
	if (ret)
		return dev_err_probe(dev, ret, "cannot select framebuffer CMA\n");
	ret = check_pipeline_alive(dev);
	if (ret)
		return ret;

	platform_set_drvdata(pdev, r);
	ret = drmm_mutex_init(drm, &r->lock);
	if (ret)
		return ret;
	init_waitqueue_head(&r->dark_wait);

	r->mutex = devm_ioremap(dev, MUTEX_BASE, SZ_4K);
	r->ovl = devm_ioremap(dev, OVL3_BASE, SZ_4K);
	r->dsi = devm_ioremap(dev, DSI1_BASE, SZ_4K);
	if (!r->mutex || !r->ovl || !r->dsi)
		return -ENOMEM;

	size = readl(r->ovl + OVL_L0_SRC_SIZE);
	if (size != ((REAR_H << 16) | REAR_W)) {
		dev_err(dev, "unexpected OVL3 layer size %08x\n", size);
		return -ENODEV;
	}
	if (readl(r->dsi + DSI_MODE_CTRL) & DSI_MODE_MASK) {
		dev_err(dev, "DSI1 is not in command mode\n");
		return -ENODEV;
	}

	r->saved_src_con = readl(r->ovl + OVL_SRC_CON);
	r->saved_l0_con = readl(r->ovl + OVL_L0_CON);
	r->saved_l0_pitch = readl(r->ovl + OVL_L0_PITCH) & OVL_L0_PITCH_MASK;
	r->saved_l0_addr = readl(r->ovl + OVL_L0_ADDR);
	r->saved_l0_addr_msb = readl(r->ovl + OVL_L0_ADDR_MSB);

	setup_dsi_irq(dev, r);

	r->panel = REAR_PANEL_ON;
	r->dark = false;
	r->brightness = BRIGHTNESS_DEFAULT;
	r->dcs_level = BRIGHTNESS_MAX + 1;

	ret = set_full_window(r);
	if (ret)
		return dev_err_probe(dev, ret, "CO5300 window command failed\n");

	ret = drmm_mode_config_init(drm);
	if (ret)
		return ret;
	drm->mode_config.min_width = REAR_W;
	drm->mode_config.max_width = REAR_W;
	drm->mode_config.min_height = REAR_H;
	drm->mode_config.max_height = REAR_H;
	drm->mode_config.preferred_depth = 24;
	drm->mode_config.funcs = &mode_config_funcs;

	ret = drm_connector_init(drm, &r->connector, &connector_funcs, DRM_MODE_CONNECTOR_DSI);
	if (ret)
		return ret;
	drm_connector_helper_add(&r->connector, &connector_helpers);

	ret = drm_simple_display_pipe_init(drm, &r->pipe, &pipe_funcs, pipe_formats,
					   ARRAY_SIZE(pipe_formats), NULL, &r->connector);
	if (ret)
		return ret;
	drm_mode_config_reset(drm);

	ret = drm_dev_register(drm, 0);
	if (ret)
		return ret;

	dev_info(dev, "rear CO5300 screen ready: %dx%d, inherited OVL3 layer at %08x, DSI1 IRQ %d\n",
		 REAR_W, REAR_H, r->saved_l0_addr, r->dsi_irq);
	return 0;
}

static void titan2_rear_remove(struct platform_device *pdev)
{
	struct titan2_rear_kms *r = platform_get_drvdata(pdev);

	mutex_lock(&r->lock);
	WRITE_ONCE(r->dark, false);
	wake_up_all(&r->dark_wait);
	mutex_unlock(&r->lock);
	drm_dev_unregister(&r->drm);
	drm_atomic_helper_shutdown(&r->drm);
	mutex_lock(&r->lock);
	writel(r->saved_dsi_inten, r->dsi + DSI_INTEN);
	select_lk_layer(r);
	mutex_unlock(&r->lock);
}

static void titan2_rear_shutdown(struct platform_device *pdev)
{
	struct titan2_rear_kms *r = platform_get_drvdata(pdev);

	drm_atomic_helper_shutdown(&r->drm);
	mutex_lock(&r->lock);
	screen_off(r);
	writel(r->saved_dsi_inten, r->dsi + DSI_INTEN);
	mutex_unlock(&r->lock);
}

static struct platform_driver titan2_rear_platform_driver = {
	.probe = titan2_rear_probe,
	.remove = titan2_rear_remove,
	.shutdown = titan2_rear_shutdown,
	.driver = {
		.name = DRIVER_NAME,
		.dev_groups = rear_groups,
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

static int __init titan2_rear_init(void)
{
	const struct platform_device_info info = {
		.name = DRIVER_NAME,
		.id = PLATFORM_DEVID_NONE,
		.dma_mask = DMA_BIT_MASK(34),
	};
	int ret;

	if (!right_device())
		return -ENODEV;
	ret = platform_driver_register(&titan2_rear_platform_driver);
	if (ret)
		return ret;
	titan2_rear_device = platform_device_register_full(&info);
	if (IS_ERR(titan2_rear_device)) {
		ret = PTR_ERR(titan2_rear_device);
		platform_driver_unregister(&titan2_rear_platform_driver);
		return ret;
	}
	if (!titan2_rear_device->dev.driver) {
		platform_device_unregister(titan2_rear_device);
		platform_driver_unregister(&titan2_rear_platform_driver);
		return -ENODEV;
	}
	return 0;
}

static void __exit titan2_rear_exit(void)
{
	platform_device_unregister(titan2_rear_device);
	platform_driver_unregister(&titan2_rear_platform_driver);
}

module_init(titan2_rear_init);
module_exit(titan2_rear_exit);

MODULE_DESCRIPTION("Titan 2 rear CO5300 OLED on the bootloader's OVL3/DSI1 pipeline");
MODULE_LICENSE("GPL");
