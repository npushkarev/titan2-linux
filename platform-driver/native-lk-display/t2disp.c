// SPDX-License-Identifier: GPL-2.0-only
/*
 * t2disp: Titan 2 (MT6878) display state probe and test patterns, for the
 * pipeline the bootloader leaves running. Userspace, /dev/mem, no module.
 *
 *   t2disp dump                 read-only, each block only if its power and
 *                               clock gate words say it is reachable; starts
 *                               with the backlight route (DISP_PWM0, GPIO91)
 *   t2disp tile --go [X Y SIZE] paints a red SIZExSIZE square (default centre,
 *                               128 px, 8x8 DCS tiles, low-power mode). Touches
 *                               only the DSI0 command queue, never power,
 *                               clocks, PHY, GPIO, reset or the panel rails.
 *   t2disp kick --go            sends one full frame from the current OVL0 layers
 *
 * Register sources: vendor clkchk-mt6878.c, clk-mt6878-mmsys.c, mtk_dsi.c,
 * mtk_disp_ovl.c, mtk_drm_ddp.c, mtk_mipi_tx.c; upstream-derived R87 mtk_dsi.c
 * (mtk_dsi_cmdq, mtk_dsi_irq).
 */
#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <time.h>
#include <unistd.h>

#define BIT(n) (1u << (n))
#define SERIAL_PREFIX "TITAN2"
#define SERIAL_PATH "/sys/firmware/devicetree/base/unihertz,reviewed-device-serial"
#define BOARD_LEAF "/sys/kernel/debug/titan2_g1_board_history"

#define SPM 0x1c001000ull
#define TOP 0x10000000ull
#define IFRAO 0x10001000ull
#define MMSYS 0x14000000ull
#define MUTEX 0x14001000ull
#define OVL0 0x14002000ull
#define OVL1 0x14003000ull
#define OVL2 0x14004000ull
#define DSI0 0x1401a000ull
#define MIPITX 0x11e50000ull
#define PERAO 0x11036000ull
#define GPIO 0x10005000ull
#define DISP_PWM0 0x1100e000ull

#define DSI_START 0x00
#define DSI_INTSTA 0x0c
#define DSI_BUSY BIT(31)
#define CMD_DONE BIT(1)
#define DSI_MODE_CTRL 0x14
#define DSI_CMDQ_SIZE 0x60
#define CMDQ_SIZE_SEL BIT(15)
#define DSI_RACK 0x84
#define DSI_CMDQ0 0xd00

static int memfd = -1;
static int map_prot = PROT_READ; /* dump can never write, even by mistake */

struct page { uint64_t pa; volatile uint32_t *va; };
static struct page pages[16];

static volatile uint32_t *reg(uint64_t pa)
{
	uint64_t base = pa & ~0xfffull;
	unsigned int i;

	for (i = 0; i < sizeof(pages) / sizeof(pages[0]); i++) {
		if (pages[i].va && pages[i].pa == base)
			return pages[i].va + (pa & 0xfff) / 4;
		if (!pages[i].va) {
			void *p = mmap(NULL, 0x1000, map_prot, MAP_SHARED,
				       memfd, (off_t)base);
			if (p == MAP_FAILED) {
				fprintf(stderr, "mmap %#llx: %s\n",
					(unsigned long long)base, strerror(errno));
				exit(3);
			}
			pages[i].pa = base;
			pages[i].va = p;
			return pages[i].va + (pa & 0xfff) / 4;
		}
	}
	fprintf(stderr, "page table full\n");
	exit(3);
}
static uint32_t rd(uint64_t pa) { return *reg(pa); }
static void wr(uint64_t pa, uint32_t v) { *reg(pa) = v; }

static void show(const char *name, uint64_t base, const unsigned int *off, unsigned int n)
{
	unsigned int i;

	for (i = 0; i < n; i++)
		printf("%-7s %#010llx = %08x\n", name,
		       (unsigned long long)(base + off[i]), rd(base + off[i]));
}
#define SHOW(name, base, list) show(name, base, list, sizeof(list) / sizeof(list[0]))

static int serial_ok(void)
{
	char buf[64] = { 0 };
	FILE *f = fopen(SERIAL_PATH, "r");

	if (!f || !fgets(buf, sizeof(buf), f)) {
		fprintf(stderr, "cannot read %s\n", SERIAL_PATH);
		if (f)
			fclose(f);
		return 0;
	}
	fclose(f);
	if (strncmp(buf, SERIAL_PREFIX, sizeof(SERIAL_PREFIX) - 1)) {
		fprintf(stderr, "wrong device serial\n");
		return 0;
	}
	return 1;
}

/* Native board owner must not be active: this tool bypasses it. */
static int native_owner_idle(void)
{
	char buf[1024] = { 0 };
	FILE *f;
	size_t n;

	if (!access("/sys/module/titan2_lk_kms", F_OK)) {
		fprintf(stderr, "titan2_lk_kms uses this command queue; unload it first\n");
		return 0;
	}
	f = fopen(BOARD_LEAF, "r");
	if (!f) {
		fprintf(stderr, "warning: no %s\n", BOARD_LEAF);
		return 1;
	}
	n = fread(buf, 1, sizeof(buf) - 1, f);
	fclose(f);
	buf[n] = 0;
	if (strstr(buf, "board_consumed=1")) {
		fprintf(stderr, "native board owner already consumed; refusing\n");
		return 0;
	}
	return 1;
}

struct gates { int dsi, mutex, ovl0, ovl1, ovl2; };

/* Returns 0 when the MM block is reachable. Stops before any MM read otherwise. */
static int aon_and_gates(struct gates *g)
{
	uint32_t dis0 = rd(SPM + 0xe70), mm = rd(SPM + 0xe78);
	uint32_t top = rd(TOP + 0x20), bp = rd(IFRAO + 0xc10), bs = rd(IFRAO + 0xc1c);
	uint32_t cg0, cg1;

	printf("SPM DIS0_PWR_CON      %#010llx = %08x ack1=%u ack2=%u\n",
	       SPM + 0xe70, dis0, (dis0 >> 30) & 1, dis0 >> 31);
	printf("SPM MM_INFRA_PWR_CON  %#010llx = %08x ack1=%u ack2=%u\n",
	       SPM + 0xe78, mm, (mm >> 30) & 1, mm >> 31);
	printf("TOP CLK_CFG_1         %#010llx = %08x disp0_mux=%u disp0_gated=%u mminfra_mux=%u mminfra_gated=%u\n",
	       TOP + 0x20, top, top & 7, (top >> 7) & 1, (top >> 8) & 0xf, (top >> 15) & 1);
	printf("IFRAO DISP_BP_EN      %#010llx = %08x (mask 0x40003 must be 0)\n", IFRAO + 0xc10, bp);
	printf("IFRAO DISP_BP_STA     %#010llx = %08x\n", IFRAO + 0xc1c, bs);
	if ((dis0 >> 30) != 3 || (mm >> 30) != 3 || (top & BIT(7)) || (top & BIT(15)) ||
	    (bp & 0x40003)) {
		printf("STOP: display power/clock/bus state does not allow MM reads\n");
		return 2;
	}
	cg0 = rd(MMSYS + 0x100);
	cg1 = rd(MMSYS + 0x110);
	printf("MMSYS CG_CON0         %#010llx = %08x (1 = gated)\n", MMSYS + 0x100, cg0);
	printf("MMSYS CG_CON1         %#010llx = %08x (1 = gated)\n", MMSYS + 0x110, cg1);
	if (cg0 & BIT(27)) {
		printf("STOP: mm_disp_apb_bus gated\n");
		return 2;
	}
	g->dsi = !(cg0 & BIT(24)) && !(cg1 & BIT(0));
	g->mutex = !(cg0 & BIT(30));
	g->ovl0 = !(cg0 & BIT(0));
	g->ovl1 = !(cg0 & BIT(1));
	g->ovl2 = !(cg0 & BIT(2));
	printf("gates: dsi=%d mutex=%d ovl0=%d ovl1=%d ovl2=%d\n",
	       g->dsi, g->mutex, g->ovl0, g->ovl1, g->ovl2);
	return 0;
}

/* Stock and the bootloader dim through DISP_PWM0 on GPIO91. Reading it gated hangs the bus. */
static void dump_backlight(void)
{
	static const unsigned int pw[] = { 0x00, 0x0c, 0x18, 0x1c };
	uint32_t cg = rd(PERAO + 0x10), top = rd(TOP + 0x80), mode = rd(GPIO + 0x3b0);
	uint32_t con0, con1;

	printf("PERAO CG_STA0         %#010llx = %08x disp_pwm0_gated=%u\n", PERAO + 0x10, cg,
	       (cg >> 10) & 1);
	printf("TOP CLK_CFG           %#010llx = %08x disp_pwm_mux=%u (3 = osc_d4) disp_pwm_gated=%u\n",
	       TOP + 0x80, top, (top >> 24) & 7, top >> 31);
	printf("GPIO MODE             %#010llx = %08x gpio91_mode=%u (1 = DISP_PWM)\n", GPIO + 0x3b0,
	       mode, (mode >> 12) & 0xf);
	if (((cg >> 10) & 1) || (top >> 31)) {
		printf("DISP_PWM0 clock gated, not read\n");
		return;
	}
	SHOW("PWM0", DISP_PWM0, pw);
	con0 = rd(DISP_PWM0 + 0x18);
	con1 = rd(DISP_PWM0 + 0x1c);
	printf("PWM0 en=%u clkdiv=%u period=%u high=%u\n", rd(DISP_PWM0) & 1, (con0 >> 16) & 0x3ff,
	       con1 & 0xfff, (con1 >> 16) & 0x1fff);
}

static int cmd_dump(void)
{
	static const unsigned int mm[] = { 0x00, 0x04, 0x08, 0x0c, 0xf0, 0x170, 0x174, 0x178, 0x17c };
	static const unsigned int mx[] = { 0x00, 0x04, 0x08, 0x20, 0x24, 0x28, 0x2c, 0x30, 0x34 };
	static const unsigned int ov[] = { 0x0c, 0x20, 0x24, 0x2c, 0x30, 0x38, 0x3c, 0x40, 0x44,
					   0x4c, 0x50, 0x58, 0x5c, 0x60, 0x64, 0x6c, 0xc0, 0xe0,
					   0x324, 0xf40, 0xf4c, 0xf60, 0xf6c };
	static const unsigned int ds[] = { 0x00, 0x04, 0x08, 0x0c, 0x10, 0x14, 0x18, 0x1c, 0x2c,
					   0x38, 0x60, 0x64, 0x84, 0x90, 0x100, 0x104, 0x10c,
					   0x110, 0x114, 0x118, 0x11c, 0x200, 0xc00, 0xd00, 0xd04 };
	static const unsigned int tx[] = { 0x08, 0x0c, 0x10, 0x28, 0x2c, 0x30, 0x34, 0x38, 0x40,
					   0x44, 0x48 };
	struct gates g;
	int ret;

	dump_backlight();
	ret = aon_and_gates(&g);
	if (ret)
		return ret;
	SHOW("MMSYS", MMSYS, mm);
	if (g.mutex)
		SHOW("MUTEX", MUTEX, mx);
	if (g.ovl0)
		SHOW("OVL0", OVL0, ov);
	if (g.ovl1)
		SHOW("OVL1", OVL1, ov);
	if (g.ovl2)
		SHOW("OVL2", OVL2, ov);
	if (g.dsi)
		SHOW("DSI0", DSI0, ds);
	SHOW("MIPITX", MIPITX, tx);
	return 0;
}

static int wait_bits(uint64_t pa, uint32_t mask, uint32_t want, unsigned int ms)
{
	struct timespec a, b;

	clock_gettime(CLOCK_MONOTONIC, &a);
	for (;;) {
		if ((rd(pa) & mask) == want)
			return 0;
		clock_gettime(CLOCK_MONOTONIC, &b);
		if ((b.tv_sec - a.tv_sec) * 1000 + (b.tv_nsec - a.tv_nsec) / 1000000 > (long)ms)
			return -1;
	}
}

/* Same register order as R87 mtk_dsi_host_send_cmd()/mtk_dsi_cmdq()/mtk_dsi_irq(),
 * polled, long DCS packet, low-power (no HSTX bit), virtual channel 0. */
static int dcs_long(const uint8_t *data, unsigned int len)
{
	uint32_t words = (len + 3) / 4, i, w;

	if (wait_bits(DSI0 + DSI_INTSTA, DSI_BUSY, 0, 2000)) {
		fprintf(stderr, "DSI busy before send, INTSTA=%08x\n", rd(DSI0 + DSI_INTSTA));
		return -1;
	}
	wr(DSI0 + DSI_INTSTA, rd(DSI0 + DSI_INTSTA) & ~CMD_DONE);
	for (i = 0; i < words; i++) {
		w = 0;
		memcpy(&w, data + i * 4, (len - i * 4) < 4 ? (len - i * 4) : 4);
		wr(DSI0 + DSI_CMDQ0 + 4 + i * 4, w);
	}
	wr(DSI0 + DSI_CMDQ0, ((len >> 8) << 24) | ((len & 0xff) << 16) | (0x39u << 8) | 0x02u);
	w = (rd(DSI0 + DSI_CMDQ_SIZE) & ~0xffu) | (1 + words);
	wr(DSI0 + DSI_CMDQ_SIZE, w);
	wr(DSI0 + DSI_CMDQ_SIZE, w | CMDQ_SIZE_SEL);
	wr(DSI0 + DSI_START, 0);
	wr(DSI0 + DSI_START, 1);
	wr(DSI0 + DSI_START, 0);
	if (wait_bits(DSI0 + DSI_INTSTA, CMD_DONE, CMD_DONE, 2000)) {
		fprintf(stderr, "no CMD_DONE, INTSTA=%08x\n", rd(DSI0 + DSI_INTSTA));
		return -1;
	}
	do {
		wr(DSI0 + DSI_RACK, rd(DSI0 + DSI_RACK) | 1u);
	} while (rd(DSI0 + DSI_INTSTA) & DSI_BUSY);
	wr(DSI0 + DSI_INTSTA, rd(DSI0 + DSI_INTSTA) & ~CMD_DONE);
	return 0;
}

/* Same order as vendor mtk_dsi_trigger: mutex enable, then a memory write from the pipeline. */
static int cmd_kick(void)
{
	struct gates g;
	uint32_t w, sta;
	int ret = aon_and_gates(&g);
	unsigned int i;

	if (ret)
		return ret;
	if (!g.dsi || !g.mutex || !g.ovl0) {
		printf("STOP: a block of the pipeline is gated\n");
		return 2;
	}
	if (rd(DSI0 + DSI_MODE_CTRL) & 3) {
		printf("STOP: DSI0 is not in command mode\n");
		return 2;
	}
	if (wait_bits(DSI0 + DSI_INTSTA, DSI_BUSY, 0, 500)) {
		printf("STOP: DSI busy before the kick, INTSTA=%08x\n", rd(DSI0 + DSI_INTSTA));
		return 4;
	}
	wr(DSI0 + DSI_INTSTA, rd(DSI0 + DSI_INTSTA) & ~(CMD_DONE | BIT(4)));
	wr(MUTEX + 0x20, 1);
	wr(DSI0 + DSI_CMDQ0, 0x002c3909);
	w = rd(DSI0 + DSI_CMDQ_SIZE) & ~0xffu;
	wr(DSI0 + DSI_CMDQ_SIZE, w | 1);
	wr(DSI0 + DSI_CMDQ_SIZE, w | 1 | CMDQ_SIZE_SEL);
	wr(DSI0 + DSI_START, 0);
	wr(DSI0 + DSI_START, 1);
	wr(DSI0 + DSI_START, 0);
	for (i = 0; i < 400; i++) {
		sta = rd(DSI0 + DSI_INTSTA);
		if ((sta & BIT(4)) && !(sta & DSI_BUSY))
			break;
		usleep(1000);
	}
	sta = rd(DSI0 + DSI_INTSTA);
	printf("after %u ms: INTSTA=%08x (frame_done=%u busy=%u) OVL_STA=%08x\n", i, sta,
	       (sta >> 4) & 1, sta >> 31, rd(OVL0 + 0));
	wr(MUTEX + 0x20, 0);
	wr(DSI0 + DSI_INTSTA, rd(DSI0 + DSI_INTSTA) & ~(CMD_DONE | BIT(4)));
	return (sta & BIT(4)) ? 0 : 4;
}

static int window(uint8_t cmd, unsigned int a, unsigned int b)
{
	uint8_t p[5] = { cmd, (uint8_t)(a >> 8), (uint8_t)a, (uint8_t)(b >> 8), (uint8_t)b };

	return dcs_long(p, sizeof(p));
}

static int cmd_tile(unsigned int x0, unsigned int y0, unsigned int size)
{
	uint8_t px[1 + 8 * 8 * 3];
	struct gates g;
	unsigned int x, y, i;
	int ret = aon_and_gates(&g);

	if (ret)
		return ret;
	if (!g.dsi) {
		printf("STOP: DSI0 clocks gated\n");
		return 2;
	}
	if (rd(DSI0 + DSI_MODE_CTRL) & 3) {
		printf("STOP: DSI0 is not in command mode: %08x\n", rd(DSI0 + DSI_MODE_CTRL));
		return 2;
	}
	if (size < 8 || size > 1440 || x0 + size > 1440 || y0 + size > 1440 || (size & 7)) {
		printf("bad geometry\n");
		return 1;
	}
	px[0] = 0x2c;
	for (i = 1; i < sizeof(px); i += 3) {
		px[i] = 0xff;
		px[i + 1] = 0;
		px[i + 2] = 0;
	}
	for (y = y0; y < y0 + size; y += 8) {
		for (x = x0; x < x0 + size; x += 8) {
			if (window(0x2a, x, x + 7) || window(0x2b, y, y + 7) ||
			    dcs_long(px, sizeof(px))) {
				fprintf(stderr, "failed at %u,%u; no retry\n", x, y);
				return 4;
			}
		}
	}
	/* Same full-window restore as a61_drm_panel_finalize_full_window_locked(). */
	if (window(0x2a, 0, 0x59f) || window(0x2b, 0, 0x59f))
		return 4;
	printf("all commands completed; LOOK AT THE PANEL. Completion is not visibility.\n");
	return 0;
}

int main(int argc, char **argv)
{
	int tile, kick;

	/* Every line must leave the phone before a possible bus hang on the next read. */
	setvbuf(stdout, NULL, _IONBF, 0);
	if (argc < 2 || !serial_ok())
		return 1;
	kick = !strcmp(argv[1], "kick") && argc >= 3 && !strcmp(argv[2], "--go");
	tile = (!strcmp(argv[1], "tile") && argc >= 3 && !strcmp(argv[2], "--go")) || kick;
	if (!tile && strcmp(argv[1], "dump")) {
		fprintf(stderr, "usage: t2disp dump | t2disp tile --go [X Y SIZE] | t2disp kick --go\n");
		return 1;
	}
	if (tile)
		map_prot = PROT_READ | PROT_WRITE;
	memfd = open("/dev/mem", (tile ? O_RDWR : O_RDONLY) | O_SYNC);
	if (memfd < 0) {
		perror("/dev/mem");
		return 3;
	}
	if (!tile)
		return cmd_dump();
	if (!native_owner_idle())
		return 2;
	if (kick)
		return cmd_kick();
	return cmd_tile(argc > 3 ? (unsigned int)atoi(argv[3]) : 656,
			argc > 4 ? (unsigned int)atoi(argv[4]) : 656,
			argc > 5 ? (unsigned int)atoi(argv[5]) : 128);
}
