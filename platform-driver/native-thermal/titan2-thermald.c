// SPDX-License-Identifier: GPL-2.0
/*
 * Heat guard and CPU clock for one Titan 2 (MT6878) on a kernel without CONFIG_THERMAL and
 * CONFIG_CPU_FREQ. It reads the LVTS sensors the firmware leaves running and asks MCUPM for a clock
 * by writing kHz to the domain PERF registers. MCUPM owns voltage, PLLs and the DSU; nothing else
 * is written. Every access is one 32-bit load or store through /dev/mem.
 *
 *   titan2-thermald --probe                    read only, prints sensors and the checks
 *   titan2-thermald --set A78 A55 [--enable]   one write in kHz (0 = leave), prints what MCUPM did
 *   titan2-thermald --safe                     writes the safe clocks and exits
 *   titan2-thermald [--a78-max KHZ] [--demand] the guard loop
 *
 * Sources: vendor drivers/thermal/mediatek/soc_temp_lvts.c and thermal_interface.c,
 * drivers/cpufreq/mediatek-cpufreq-hw_main.c, the phone's device tree and TF-A.
 */
#define _GNU_SOURCE
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/eventfd.h>
#include <sys/mman.h>
#include <sys/reboot.h>
#include <time.h>
#include <unistd.h>

#define PAGE		4096u
#define EXIT_REFUSED	78	/* not this board or firmware; the unit does not restart on it */
#define THERMAL_SYSFS	"/sys/devices/platform/titan2-thermal"
#define CPUFREQ_A55_MAX	"/sys/devices/system/cpu/cpufreq/policy0/scaling_max_freq"
#define CPUFREQ_A78_MAX	"/sys/devices/system/cpu/cpufreq/policy4/scaling_max_freq"

/* LVTS controller registers, soc_temp_lvts.h. */
#define MONCTL0		0x000
#define EDATA0		0x054
#define MSR0		0x090
#define PROTCTL		0x0c0
#define PROTTC		0x0cc
#define SPARE0		0x0f0
#define NSENSORS	23	/* The GPU's own controller at 0x13ff0000 is left alone: GPU domain. */

/* Order is the stock sensor index; a thermal zone's lvts cell is this index plus one. */
static const struct { uint32_t base; int n; } tcs[] = {
	{ 0x10316000, 4 }, { 0x10316100, 4 },	/* A78, two sensors per core */
	{ 0x10316200, 4 }, { 0x10316300, 2 },	/* A55, DSU */
	{ 0x10315000, 3 }, { 0x10315100, 2 },	/* soc-top1,2, apu; soc-bot1,2 */
	{ 0x10315200, 4 },			/* md1..4, read by --probe only: see below */
};
/* Firmware masks the modem controller's reset (PROTCTL 0x3fff, its own PROTTC, measured), and the
 * modem is off. So only the first six controllers count for the checks and the hottest sensor. */
#define GUARDED_TCS	6
#define BIG_SENSORS	8
static const char *const names[NSENSORS] = {
	"big0-1", "big0-2", "big1-1", "big1-2", "big2-1", "big2-2", "big3-1", "big3-2",
	"little0", "little1", "little2", "little3", "dsu1", "dsu2",
	"top1", "top2", "apu", "bot1", "bot2", "md1", "md2", "md3", "md4",
};

/* CPU DVFS registers, mediatek-cpufreq-hw_main.c on top of 0x11bc10 and 0x11bd30. */
#define LUT0		0x11bc10u
#define LUT1		0x11bd30u
#define ENABLE1		0x11bdb4u
#define PERF0		0x11bc98u
#define PERF1		0x11bdb8u
#define HW0		0x11bc9cu
#define HW1		0x11bdbcu
#define SCALING		0x11c0ccu	/* nonzero: PERF takes kHz */
#define CUR_KHZ_L	0x11cde0u
#define CUR_KHZ_B	0x11cde4u
#define CUR_KHZ_DSU	0x11cde8u

/* Clock steps on the hottest sensor. Stock CPU TTJ is 95 C (thermal_interface.c), the stock trip
 * and the firmware's hardware reset are 119 C. This loop is slower and coarser than MCUPM's, so it
 * starts 15 C early and powers off 9 C before the reset. A78 entry 0 is the --a78-max value. */
static const struct step { int on_mc; unsigned a78, a55; } steps[] = {
	{ INT_MIN, 2500000, 2000000 },
	{   80000, 1800000, 2000000 },
	{   85000, 1500000, 1700000 },
	{   90000, 1200000, 1500000 },
	{   95000,  800000, 1000000 },
};
#define NSTEPS		((int)(sizeof(steps) / sizeof(steps[0])))
#define HYST_MC		2000	/* the device tree's trip hysteresis */
#define CRIT_MC		110000
#define SAFE_A78	1400000	/* firmware's own value */
#define SAFE_A55	1500000	/* measured to work; cooler than the firmware's 2000 MHz */
#define LOW_KHZ		500000
#define IDLE_A78	800000
#define IDLE_A55	1000000
#define IDLE_PCT	15
#define DARK_A78	600000
#define DARK_A55	600000
#define DARK_IDLE_PCT	30
#define DARK_TICK_MS	500

struct clocks { unsigned a78, a55; };

static int memfd = -1, writable, test_mode, use_kernel_sysfs, use_kernel_cpufreq, tick_ms = 100;
static const char *root = "";
static volatile sig_atomic_t stop;

static void die(const char *what)
{
	perror(what);
	exit(1);
}

static const char *path(const char *tail)
{
	static _Thread_local char buf[256];	/* the threads below use this too */

	snprintf(buf, sizeof(buf), "%s%s", root, tail);
	return buf;
}

/* Only the page holding ENABLE and PERF is ever mapped writable. */
static volatile uint32_t *reg(uint32_t addr)
{
	static struct { uint32_t page; volatile uint32_t *map; } maps[16];
	uint32_t page = addr & ~(PAGE - 1);
	int i;

	for (i = 0; i < 16 && maps[i].map; i++)
		if (maps[i].page == page)
			return maps[i].map + (addr - page) / 4;
	if (i == 16)
		die("too many register pages");
	void *map = mmap(NULL, PAGE, PROT_READ | (writable && page == (PERF1 & ~(PAGE - 1)) ? PROT_WRITE : 0),
			 MAP_SHARED, memfd, page);
	if (map == MAP_FAILED)
		die("mmap");
	maps[i].page = page;
	maps[i].map = map;
	return maps[i].map + (addr - page) / 4;
}

static uint32_t rd(uint32_t addr)
{
	return *reg(addr);
}

static void wr(uint32_t addr, uint32_t value)
{
	if (addr != PERF0 && addr != PERF1 && addr != ENABLE1)
		abort();
	*reg(addr) = value;
}

static int read_long(const char *tail, long *value)
{
	char text[32];
	int fd = open(path(tail), O_RDONLY | O_CLOEXEC);
	ssize_t got = fd < 0 ? -1 : read(fd, text, sizeof(text) - 1);

	if (fd >= 0)
		close(fd);
	if (got <= 0)
		return -1;
	text[got] = 0;
	*value = strtol(text, NULL, 10);
	return 0;
}

static int write_text(const char *tail, const char *text)
{
	int fd = open(path(tail), O_WRONLY | O_CLOEXEC);
	size_t len = strlen(text);
	ssize_t put = fd < 0 ? -1 : write(fd, text, len);

	if (fd >= 0)
		close(fd);
	return put == (ssize_t)len ? 0 : -1;
}

static void print_sysfs_file(const char *label, const char *tail)
{
	char buf[2048];
	int fd = open(path(tail), O_RDONLY | O_CLOEXEC);
	ssize_t got = fd < 0 ? -1 : read(fd, buf, sizeof(buf) - 1);

	if (fd >= 0)
		close(fd);
	if (got <= 0)
		return;
	buf[got] = 0;
	printf("%s:\n%s", label, buf);
}

static double now(void)
{
	struct timespec ts;

	clock_gettime(CLOCK_MONOTONIC, &ts);
	return ts.tv_sec + ts.tv_nsec / 1e9;
}

/* ---- Calibration and reading ---- */

static int coef[NSENSORS];	/* coeff.a of soc_temp_lvts.c, 0 for a sensor we cannot use */
static int golden;

static int raw_to_mc(int a, unsigned raw)	/* lvts_raw_to_temp_v2 */
{
	return (int)(((int64_t)a << 14) / raw) + golden * 500 - a;
}

static unsigned mc_to_raw(int a, int mc)	/* lvts_temp_to_raw_v2 */
{
	return ((int64_t)a << 14) / (mc - golden * 500 + a);
}

static int coef_from_count(uint32_t count)	/* mt6878_update_coef_data */
{
	/* Stock multiplies in 32 bits and wraps above 15339; such a fuse would give it nonsense. */
	if (!count || count > 15339)
		return 0;
	return 219960 - 280000 + (int)(280000u * count / 14437u);
}

/* The fuses as LK hands them over: chosen/atag,devinfo, a count then words by byte offset / 4. */
static int read_fuses(uint32_t w[13])
{
	static uint32_t tag[401];
	int fd = open(path("/sys/firmware/devicetree/base/chosen/atag,devinfo"), O_RDONLY);
	ssize_t got = fd < 0 ? -1 : read(fd, tag, sizeof(tag));

	if (fd >= 0)
		close(fd);
	/* lvts_e_data1 is 12 words at 0x1ac, lvts_e_data2 starts at 0x140. */
	if (got < 8 || tag[0] > 400 || tag[0] <= 0x1d8 / 4 || (size_t)got < (tag[0] + 1) * 4)
		return -1;
	for (int i = 0; i < 12; i++)
		w[i] = tag[1 + 0x1ac / 4 + i];
	w[12] = tag[1 + 0x140 / 4];
	return 0;
}

static uint32_t sensor_count(const uint32_t w[13], int s)	/* mt6878_efuse_to_cal_data */
{
	int rest = s >= 19 ? s - 19 : s;
	uint32_t word = s >= 19 ? w[11 + rest / 2] : w[1 + rest / 2];

	return rest & 1 ? word & 0xffff : word >> 16;
}

/* Returns 0 only when the fuses reproduce the raw value the firmware programmed for 119 C. */
static int calibrate(void)
{
	uint32_t w[13];
	int s = 0, ok = 0, nonzero = 0;

	if (use_kernel_sysfs) {
		long cal = 0;

		return read_long(THERMAL_SYSFS "/calibrated", &cal) == 0 && cal == 1 ? 0 : -1;
	}
	if (read_fuses(w)) {
		printf("calibration: no chosen/atag,devinfo\n");
		return -1;
	}
	golden = w[0] & 0xff;
	for (int i = 0; i < NSENSORS; i++)
		nonzero |= sensor_count(w, i) != 0;
	if (!golden && !(w[0] & 0xff00) && !nonzero)	/* mt6878_check_cal_data: unfused sample */
		golden = 60;
	for (int i = 0; i < NSENSORS; i++)
		coef[i] = coef_from_count(nonzero ? sensor_count(w, i) : 14437);
	for (unsigned t = 0; t < GUARDED_TCS; t++) {
		unsigned want = 0, have = rd(tcs[t].base + PROTTC);

		for (int j = 0; j < tcs[t].n; j++, s++) {
			if (coef[s] && mc_to_raw(coef[s], 119000) > want)
				want = mc_to_raw(coef[s], 119000);
		}
		if (want && have + 2 >= want && have <= want + 2)
			ok++;
		else
			printf("calibration: controller %x reset raw %x, fuses say %x\n",
			       tcs[t].base, have, want);
	}
	return ok == GUARDED_TCS ? 0 : -1;
}

/* Hottest sensor in millidegrees, or INT_MIN if the reading cannot be trusted. */
static int read_hottest(int step_ms)
{
	static uint16_t last[NSENSORS];
	static int unchanged_ms;
	int s = 0, big = 0, best = INT_MIN, moved = 0;

	if (use_kernel_sysfs) {
		long mc = 0;

		return read_long(THERMAL_SYSFS "/temp_max_mc", &mc) == 0 ? (int)mc : INT_MIN;
	}
	for (unsigned t = 0; t < GUARDED_TCS; t++) {
		/* A nonzero offset makes every sensor read very cold: disable_hw_reboot_interrupt. */
		if (rd(tcs[t].base + PROTCTL) & 0xffff || !(rd(tcs[t].base + MONCTL0) & 0xf))
			return INT_MIN;
		for (int j = 0; j < tcs[t].n; j++, s++) {
			unsigned raw = rd(tcs[t].base + MSR0 + 4 * j) & 0xffff;

			if (raw != last[s])
				moved = 1;
			last[s] = raw;
			if (!raw || !coef[s])
				continue;
			int mc = raw_to_mc(coef[s], raw);

			if (mc < -20000 || mc > 130000)
				continue;
			if (mc > best)
				best = mc;
			big += s < BIG_SENSORS;
		}
	}
	/* A live 26 mC/count sensor moves all the time; all of them frozen for 10 s are a dead controller. */
	unchanged_ms = moved ? 0 : unchanged_ms + step_ms;
	return big < BIG_SENSORS / 2 || unchanged_ms >= 10000 ? INT_MIN : best;
}

/* ---- Battery and panel state, on a non-RT thread: gauge I2C and sysfs may block ---- */

static _Atomic int bat_tenths, bat_mv, screen_dark;
static _Atomic double bat_stamp;
static atomic_int wake_fd = -1;

static int read_screen_dark(void)
{
	char text[32];
	int fd = open(path("/sys/class/backlight/titan2-front/panel"), O_RDONLY | O_CLOEXEC);
	ssize_t got = fd < 0 ? -1 : read(fd, text, sizeof(text) - 1);

	if (fd >= 0)
		close(fd);
	if (got <= 0)
		return 0;
	text[got] = 0;
	return !strncmp(text, "off", 3) || !strncmp(text, "display-off", 11) ||
	       !strncmp(text, "sleeping", 8);
}

static void *battery_thread(void *unused)
{
	unsigned polls = 0;

	(void)unused;
	for (;;) {
		int dark = read_screen_dark();
		int prev = atomic_exchange(&screen_dark, dark);
		unsigned bat_every = dark ? 8 : 4;	/* 4 s dark, 2 s active at 500 ms poll */

		if (prev && !dark) {
			int wfd = atomic_load(&wake_fd);
			const uint64_t one = 1;

			if (wfd >= 0 && write(wfd, &one, sizeof(one)) < 0) {
				/* the loop comes round by itself within a tick */
			}
		}
		if (test_mode || polls % bat_every == 0) {
			long temp, volt;

			if (!read_long("/sys/class/power_supply/battery/temp", &temp) &&
			    !read_long("/sys/class/power_supply/battery/voltage_now", &volt)) {
				bat_tenths = temp;
				bat_mv = volt / 1000;
				bat_stamp = now();
			}
		}
		polls++;
		usleep((test_mode ? 10 : 500) * 1000);
	}
	return NULL;
}

static void cap(struct clocks *c, unsigned a78, unsigned a55)
{
	if (c->a78 > a78)
		c->a78 = a78;
	if (c->a55 > a55)
		c->a55 = a55;
}

/* Stock limits, polled here, so the volts get 100 mV of margin. Device tree low-battery-throttling
 * rows by battery temperature, cpu-power-throttling lv2 and lv3, charger JEITA T3 and T4. */
static void battery_limits(struct clocks *c)
{
	static const struct { int min_tenths, lv2_mv, lv3_mv; } rows[] = {
		{ 100, 3100, 2900 }, { 0, 3400, 3100 }, { INT_MIN, 4900, 4400 },
	};
	int tenths = bat_tenths, mv = bat_mv, i = 0;

	if (now() - bat_stamp > (test_mode ? 1 : 30))
		return;
	while (tenths < rows[i].min_tenths)
		i++;
	if (mv < rows[i].lv3_mv + 100)
		cap(c, 900000, 900000);
	else if (mv < rows[i].lv2_mv + 100)
		cap(c, 1700000, 1200000);
	if (tenths >= 500)
		cap(c, steps[4].a78, steps[4].a55);
	else if (tenths >= 450)
		cap(c, steps[3].a78, steps[3].a55);
}

/* ---- Demand, optional: without cpufreq the voltage otherwise stays up while cores sit in WFI ---- */

/* A key or a touch is about to become work for the A78. input_thread tells the loop at once, which
 * saves up to a tick at the lowest clock on the first frame after a pause. */
static atomic_int input_seen, a78_resting;

static void demand_limits(struct clocks *c, int step_ms)
{
	static long long last_busy[8], last_all[8];
	static int calm_ms[2];
	static int was_dark;
	int peak[2] = { 100, 100 };
	int dark = atomic_load(&screen_dark);
	int idle_pct = dark ? DARK_IDLE_PCT : IDLE_PCT;
	unsigned idle_a78 = dark ? DARK_A78 : IDLE_A78;
	unsigned idle_a55 = dark ? DARK_A55 : IDLE_A55;
	char text[1024];
	int fd = open(path("/proc/stat"), O_RDONLY | O_CLOEXEC);
	ssize_t got = fd < 0 ? -1 : read(fd, text, sizeof(text) - 1);
	char *line = text;

	if (fd >= 0)
		close(fd);
	if (got > 0) {
		text[got] = 0;
		peak[0] = peak[1] = 0;
		while ((line = strstr(line, "\ncpu"))) {
			long long u, n, s, idle, io, irq, soft, st;
			int cpu;

			line++;
			if (sscanf(line, "cpu%d %lld %lld %lld %lld %lld %lld %lld %lld", &cpu, &u, &n, &s,
				   &idle, &io, &irq, &soft, &st) != 9 || cpu < 0 || cpu > 7)
				continue;
			long long busy = u + n + s + irq + soft + st, all = busy + idle + io;
			long long span = all - last_all[cpu];
			int pct = span > 0 ? (int)(100 * (busy - last_busy[cpu]) / span) : 0;

			last_busy[cpu] = busy;
			last_all[cpu] = all;
			if (pct > peak[cpu >= 4])
				peak[cpu >= 4] = pct;
		}
	}
	/* Up at once, down after 2 s without work. */
	for (int d = 0; d < 2; d++)
		calm_ms[d] = peak[d] < idle_pct ? calm_ms[d] + step_ms : 0;
	/* Waking the screen boosts A78 immediately so the first frame renders without lag. */
	if (was_dark && !dark)
		calm_ms[1] = 0;
	was_dark = dark;
	if (atomic_exchange(&input_seen, 0) && !dark)
		calm_ms[1] = 0;
	atomic_store(&a78_resting, calm_ms[1] >= 2000);
	if (atomic_load(&a78_resting))
		cap(c, idle_a78, UINT32_MAX);
	if (calm_ms[0] >= 2000)
		cap(c, UINT32_MAX, idle_a55);
}

/* ---- Writing clocks ---- */

static unsigned lut_khz(uint32_t lut, unsigned khz)	/* highest LUT entry not above khz */
{
	unsigned prev = 0, best = 0;

	for (int i = 0; i < 32; i++) {
		unsigned mhz = rd(lut + 4 * i) & 0xfff;

		if (mhz == prev)
			break;
		best = mhz * 1000;
		if (best <= khz)
			break;
		prev = mhz;
	}
	return best;
}

static struct clocks written;

static void set_clocks(struct clocks c)
{
	if (use_kernel_cpufreq) {
		char buf[32];

		if (c.a78 != written.a78) {
			snprintf(buf, sizeof(buf), "%u\n", c.a78);
			if (write_text(CPUFREQ_A78_MAX, buf) == 0)
				written.a78 = c.a78;
		}
		if (c.a55 != written.a55) {
			snprintf(buf, sizeof(buf), "%u\n", c.a55);
			if (write_text(CPUFREQ_A55_MAX, buf) == 0)
				written.a55 = c.a55;
		}
		return;
	}
	if (use_kernel_sysfs) {
		if (c.a78 != written.a78 || c.a55 != written.a55) {
			char buf[64];

			snprintf(buf, sizeof(buf), "%u %u\n", c.a78, c.a55);
			if (write_text(THERMAL_SYSFS "/clocks_khz", buf) == 0)
				written = c;
		}
		return;
	}
	if (c.a78 != written.a78)
		wr(PERF1, lut_khz(LUT1, c.a78));
	if (c.a55 != written.a55)
		wr(PERF0, lut_khz(LUT0, c.a55));
	written = c;
}

static int check_board(void)
{
	char text[128] = "";
	int fd;

	if (use_kernel_sysfs)
		return access(path(THERMAL_SYSFS "/clocks_khz"), W_OK) == 0 ? 0 : -1;
	fd = open(path("/sys/firmware/devicetree/base/soc/lvts@10315000/compatible"), O_RDONLY);

	if (fd >= 0) {
		if (read(fd, text, sizeof(text) - 1) < 0)
			text[0] = 0;
		close(fd);
	}
	if (strcmp(text, "mediatek,mt6878-lvts")) {
		printf("refused: not the MT6878 device tree\n");
		return -1;
	}
	if (!rd(SCALING) || (rd(HW0) & 3) != 3 || (rd(HW1) & 3) != 3 ||
	    (rd(LUT0) & 0xfff) != 2000 || (rd(LUT1) & 0xfff) != 2500) {
		printf("refused: scaling=%x hw=%x,%x top=%u,%u MHz\n", rd(SCALING), rd(HW0), rd(HW1),
		       rd(LUT0) & 0xfff, rd(LUT1) & 0xfff);
		return -1;
	}
	return 0;
}

/* Stock enables the domain before use (mtk_cpufreq_hw_cpu_init). PERF1 still holds a firmware
 * index, 0xb; put the same clock there in kHz first so that enabling cannot read it as 11 kHz. */
static void enable_a78(unsigned khz)
{
	double deadline = now() + 0.3;

	if (rd(ENABLE1) & 1)
		return;
	wr(PERF1, khz);
	wr(ENABLE1, 1);
	while ((rd(HW1) & 3) != 3 && now() < deadline)
		usleep(1000);
}

/* ---- The modes ---- */

static void print_dvfs(const char *when)
{
	printf("%s enable1=%x perf0=%x perf1=%x hw=%x,%x opp=%x,%x khz=%u,%u,%u cci_con1=%08x armbl_con1=%08x\n",
	       when, rd(ENABLE1), rd(PERF0), rd(PERF1), rd(HW0), rd(HW1), rd(0x11c144), rd(0x11c148),
	       rd(CUR_KHZ_L), rd(CUR_KHZ_B), rd(CUR_KHZ_DSU), rd(0x1000c228), rd(0x1000c218));
}

static void print_words(const char *label, uint32_t addr, int count)
{
	printf("%s %x:", label, addr);
	for (int i = 0; i < count; i++)
		printf(" %x", rd(addr + 4 * i));
	printf("\n");
}

static int probe(void)
{
	int cal = calibrate(), s = 0;

	if (use_kernel_sysfs) {
		long golden_mc = 0, max_mc = 0;

		read_long(THERMAL_SYSFS "/golden_mc", &golden_mc);
		read_long(THERMAL_SYSFS "/temp_max_mc", &max_mc);
		printf("driver=kernel calibrated=%d golden_mc=%ld max_mc=%ld\n",
		       cal == 0 ? 1 : 0, golden_mc, max_mc);
		print_sysfs_file("temps", THERMAL_SYSFS "/temps");
		print_sysfs_file("clocks_khz", THERMAL_SYSFS "/clocks_khz");
		print_sysfs_file("dsu_cur_khz", THERMAL_SYSFS "/dsu_cur_khz");
		print_sysfs_file("lut_a78_khz", THERMAL_SYSFS "/lut_a78_khz");
		print_sysfs_file("lut_a55_khz", THERMAL_SYSFS "/lut_a55_khz");
		return cal ? 1 : 0;
	}
	printf("calibration %s, golden=%d (%d.%d C)\n", cal ? "FAILED" : "matches the firmware's reset point",
	       golden, golden / 2, golden % 2 * 5);
	for (unsigned t = 0; t < sizeof(tcs) / sizeof(tcs[0]); t++) {
		uint32_t b = tcs[t].base;

		printf("tc %x mon=%x protctl=%x prottc=%x spare0=%x\n", b, rd(b + MONCTL0), rd(b + PROTCTL),
		       rd(b + PROTTC), rd(b + SPARE0));
		for (int j = 0; j < tcs[t].n; j++, s++) {
			uint32_t msr = rd(b + MSR0 + 4 * j);
			unsigned raw = msr & 0xffff;
			int mc = raw && coef[s] ? raw_to_mc(coef[s], raw) : 0;

			printf("  %-8s msr=%x edata=%x a=%d %d.%03d C\n", names[s], msr, rd(b + EDATA0 + 4 * j),
			       coef[s], mc / 1000, abs(mc) % 1000);
		}
	}
	/* thermal_interface.h; 0x27bc86aa means nothing ever wrote it. */
	print_words("therm_sram cpu_temp_mC", 0x114000, 8);
	print_words("therm_sram dsu_temp", 0x114098, 1);
	print_words("therm_sram ttj_cpu_gpu_apu", 0x114100, 3);
	print_words("therm_sram limit_khz", 0x114200, 2);
	print_words("therm_sram limit_opp", 0x114260, 2);
	print_words("therm_sram reboot_temp", 0x11439c, 1);
	print_dvfs("dvfs");
	print_words("scaling", SCALING, 1);
	print_words("cci_tbl_mode", 0x11cb9c, 1);	/* 0 normal "50%", 1 perf "70%": cpufreq-dbg-lite */
	print_words("lut_a55", LUT0, 18);
	print_words("lut_a78", LUT1, 23);
	print_words("lut_dsu", 0x11bf70, 16);
	print_words("em_a55", 0x11bca0, 18);
	print_words("em_a78", 0x11bdc0, 23);
	print_words("capacity_u16", 0x11cba0, 24);
	print_words("volt_a55", 0xc56f010, 18);
	print_words("volt_a78", 0xc56f094, 23);
	print_words("volt_dsu", 0xc56f118, 16);
	print_words("rgu_req_mode_irq", 0x1c00a030, 2);
	print_words("dvfsrc_level", 0x1c00f5f0, 1);	/* last: first read of this block */
	return cal ? 1 : 0;
}

static int set_once(unsigned a78, unsigned a55, int enable)
{
	if (use_kernel_sysfs) {
		char buf[64];

		print_sysfs_file("before", THERMAL_SYSFS "/clocks_khz");
		snprintf(buf, sizeof(buf), "%u %u\n", a78, a55);
		if (write_text(THERMAL_SYSFS "/clocks_khz", buf))
			return 1;
		usleep(300000);
		print_sysfs_file("after", THERMAL_SYSFS "/clocks_khz");
		return 0;
	}
	print_dvfs("before");
	if (a78)
		wr(PERF1, lut_khz(LUT1, a78));
	if (a55)
		wr(PERF0, lut_khz(LUT0, a55));
	if (enable)
		enable_a78(a78 ? lut_khz(LUT1, a78) : SAFE_A78);
	usleep(300000);
	print_dvfs("after ");
	return 0;
}

static void on_signal(int sig)
{
	(void)sig;
	stop = 1;
}

static int next_level(int level, int mc, int *calm_ms, int step_ms)
{
	int want = 0;

	while (want + 1 < NSTEPS && mc >= steps[want + 1].on_mc)
		want++;
	if (want >= level) {
		*calm_ms = 0;
		return want;
	}
	if (mc >= steps[level].on_mc - HYST_MC) {
		*calm_ms = 0;
		return level;
	}
	*calm_ms += step_ms;
	if (*calm_ms < 5000)
		return level;
	*calm_ms = 0;
	return level - 1;
}

/* ---- Input ---- */

#define NINPUTS		16
#define RESCAN_MS	5000

/* A thread of its own, with no real-time priority: opening an input device can reach its driver, and
 * none of that may stall the heat guard. Events are only counted: what was pressed is thrown away. */
static void *input_thread(void *unused)
{
	struct pollfd inputs[NINPUTS];
	const uint64_t one = 1;

	(void)unused;
	for (int i = 0; i < NINPUTS; i++) {
		inputs[i].fd = -1;
		inputs[i].events = POLLIN;
	}
	for (;;) {
		int seen = 0;

		/* Their modules load after this starts, and a device can go away. */
		for (int i = 0; i < NINPUTS; i++) {
			char name[32];

			if (inputs[i].fd >= 0)
				continue;
			snprintf(name, sizeof(name), "/dev/input/event%d", i);
			inputs[i].fd = open(path(name), O_RDONLY | O_NONBLOCK | O_CLOEXEC);
		}
		int got = poll(inputs, NINPUTS, RESCAN_MS);

		if (got < 0 && errno != EINTR) {
			sleep(1);
			continue;
		}
		for (int i = 0; got > 0 && i < NINPUTS; i++) {
			char events[512];

			if (!inputs[i].revents)
				continue;
			ssize_t n = read(inputs[i].fd, events, sizeof(events));

			if (n > 0) {
				seen = 1;
			} else if (n == 0 || errno != EAGAIN) {
				close(inputs[i].fd);
				inputs[i].fd = -1;
			}
		}
		if (!seen)
			continue;
		if (atomic_load(&screen_dark)) {
			if (read_screen_dark())
				continue;
			atomic_store(&screen_dark, 0);
		}
		atomic_store(&input_seen, 1);
		{
			int wfd = atomic_load(&wake_fd);

			if (wfd >= 0 && atomic_load(&a78_resting) &&
			    write(wfd, &one, sizeof(one)) < 0)
				continue;	/* the loop comes round by itself within a tick */
		}
	}
	return NULL;
}

/* One tick, or less when input_thread / battery_thread has news. */
static void wait_tick(int ms)
{
	int wfd = atomic_load(&wake_fd);
	struct pollfd wake = { .fd = wfd, .events = POLLIN };
	uint64_t count;

	if (wfd < 0) {
		usleep(ms * 1000);
		return;
	}
	int got = poll(&wake, 1, ms);

	if (got < 0 && errno != EINTR) {
		usleep(ms * 1000);
	} else if (got > 0 && read(wfd, &count, sizeof(count)) < 0 && errno != EAGAIN) {
		/* Never spin on a descriptor that cannot be emptied: this loop is real-time. */
		atomic_store(&wake_fd, -1);
	}
}

static int guard(unsigned a78_max, int demand)
{
	int trusted = calibrate() == 0, level = 0, calm = 0, crit = 0, was_ok = -1, last_level = -1;
	double off_at = 0, checked_at = 0;
	struct clocks shown = { 0, 0 };
	pthread_attr_t attr;
	pthread_t thread;

	mlockall(MCL_CURRENT | MCL_FUTURE);
	pthread_attr_init(&attr);
	pthread_attr_setstacksize(&attr, 65536);
	pthread_attr_setinheritsched(&attr, PTHREAD_EXPLICIT_SCHED);	/* the loop is FIFO, it is not */
	if (demand)
		atomic_store(&wake_fd, eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC));
	if (pthread_create(&thread, &attr, battery_thread, NULL))
		die("pthread_create");
	if (demand) {
		/* Without it clocks just rise a tick later. */
		if (atomic_load(&wake_fd) >= 0 && pthread_create(&thread, &attr, input_thread, NULL))
			atomic_store(&wake_fd, -1);
	}
	signal(SIGTERM, on_signal);
	signal(SIGINT, on_signal);
	/* Measured: MCUPM obeys PERF1 with ENABLE1 at 0, and only a reboot undoes ENABLE. */
	printf("guard: driver=%s a78-max %u kHz, calibration %s\n",
	       use_kernel_cpufreq ? "kernel-cpufreq" : (use_kernel_sysfs ? "kernel" : "devmem"),
	       a78_max, trusted ? "ok" : "FAILED, safe clocks only");

	int step_ms = tick_ms;

	while (!stop) {
		int mc = trusted ? read_hottest(step_ms) : INT_MIN, ok = mc != INT_MIN;
		struct clocks c = { SAFE_A78, SAFE_A55 };

		if (ok) {
			level = next_level(level, mc, &calm, step_ms);
			c.a78 = level ? steps[level].a78 : a78_max;
			c.a55 = steps[level].a55;
			cap(&c, a78_max, UINT32_MAX);
			crit = mc >= CRIT_MC ? crit + 1 : 0;
		}
		battery_limits(&c);
		if (demand && ok && !use_kernel_cpufreq)
			demand_limits(&c, step_ms);
		if (crit >= 2 && !off_at) {
			printf("critical: %d mC, powering off\n", mc);
			if (test_mode)
				return 3;
			off_at = now();
			kill(1, SIGRTMIN + 4);	/* systemd: start poweroff.target, irreversibly */
		}
		if (off_at) {
			c.a78 = c.a55 = LOW_KHZ;
			if (now() - off_at > 30) {
				sync();
				reboot(RB_POWER_OFF);
			}
		}
		set_clocks(c);
		if (ok != was_ok || level != last_level || c.a78 != shown.a78 || c.a55 != shown.a55) {
			printf("%s %d mC level %d asks a78=%u a55=%u\n", ok ? "reading" : "NO READING",
			       ok ? mc : 0, level, c.a78, c.a55);
			was_ok = ok;
			last_level = level;
			shown = c;
			checked_at = now() + 1;
		}
		/* MCUPM may hold a clock lower than asked; that is its own limit, worth a log line. */
		if (checked_at && now() > checked_at) {
			checked_at = 0;
			if (use_kernel_cpufreq) {
				/* schedutil owns live clocks below scaling_max_freq. */
			} else if (use_kernel_sysfs) {
				long cur_b = 0, cur_l = 0;

				if (!read_long(THERMAL_SYSFS "/a78_cur_khz", &cur_b) &&
				    !read_long(THERMAL_SYSFS "/a55_cur_khz", &cur_l) &&
				    ((unsigned)cur_b + 100000 < c.a78 ||
				     (unsigned)cur_l + 100000 < c.a55))
					printf("MCUPM runs %ld,%ld kHz, asked %u,%u\n",
					       cur_l, cur_b, c.a55, c.a78);
			} else if (rd(CUR_KHZ_B) + 30000 < lut_khz(LUT1, c.a78) ||
				   rd(CUR_KHZ_L) + 30000 < lut_khz(LUT0, c.a55)) {
				printf("MCUPM runs %u,%u kHz, asked %u,%u\n",
				       rd(CUR_KHZ_L), rd(CUR_KHZ_B), c.a55, c.a78);
			}
		}
		step_ms = (!test_mode && ok && level == 0 && !off_at && atomic_load(&screen_dark))
			? DARK_TICK_MS : tick_ms;
		wait_tick(step_ms);
	}
	written.a78 = written.a55 = 0;
	set_clocks((struct clocks){ SAFE_A78, SAFE_A55 });
	printf("stopped: safe clocks written\n");
	return 0;
}

int main(int argc, char **argv)
{
	const char *mem = getenv("THERMALD_MEM");
	const char *mode = argc > 1 ? argv[1] : "";
	unsigned a78_max = 2000000;
	int demand = 0, enable = 0, is_probe = !strcmp(mode, "--probe");

	setvbuf(stdout, NULL, _IOLBF, 0);
	if (getenv("THERMALD_ROOT")) {
		root = getenv("THERMALD_ROOT");
		test_mode = 1;
		tick_ms = 20;
	}
	for (int i = 1; i < argc; i++) {
		if (!strcmp(argv[i], "--demand"))
			demand = 1;
		else if (!strcmp(argv[i], "--enable"))
			enable = 1;
		else if (!strcmp(argv[i], "--a78-max") && i + 1 < argc)
			a78_max = strtoul(argv[++i], NULL, 0);
	}
	writable = !is_probe;
	if (!mem && access(path(THERMAL_SYSFS "/calibrated"), R_OK) == 0) {
		use_kernel_sysfs = 1;
		if (access(path(CPUFREQ_A78_MAX), W_OK) == 0 &&
		    access(path(CPUFREQ_A55_MAX), W_OK) == 0)
			use_kernel_cpufreq = 1;
	} else {
		memfd = open(mem ? mem : "/dev/mem", (writable ? O_RDWR : O_RDONLY) | O_SYNC | O_CLOEXEC);
		if (memfd < 0)
			die("open memory");
	}
	if (is_probe)
		return probe();
	if (check_board())
		return EXIT_REFUSED;
	if (a78_max < 400000 || a78_max > 2500000) {
		printf("refused: a78-max %u\n", a78_max);
		return EXIT_REFUSED;
	}
	if (!strcmp(mode, "--safe")) {
		if (use_kernel_sysfs)
			return write_text(THERMAL_SYSFS "/safe", "1\n") ? 1 : 0;
		set_clocks((struct clocks){ SAFE_A78, SAFE_A55 });
		return 0;
	}
	if (!strcmp(mode, "--set") && argc >= 4)
		return set_once(strtoul(argv[2], NULL, 0), strtoul(argv[3], NULL, 0), enable);
	return guard(a78_max, demand);
}
