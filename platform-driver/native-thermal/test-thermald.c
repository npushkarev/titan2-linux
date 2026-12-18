// SPDX-License-Identifier: GPL-2.0
/* Runs the real titan2-thermald binary against a sparse file standing in for /dev/mem and a fake
 * /sys and /proc. The expected values come from the vendor formulas, written out separately here.
 * Usage: test-thermald BINARY WORKDIR */
#include <fcntl.h>
#include <signal.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

static const char *bin;
static char work[200], mem[256], rootdir[256];
static int fd, failures;

static uint32_t rd(uint32_t a)
{
	uint32_t v = 0;

	if (pread(fd, &v, 4, a) != 4)
		abort();
	return v;
}

static void wr(uint32_t a, uint32_t v)
{
	if (pwrite(fd, &v, 4, a) != 4)
		abort();
}

static void put(const char *tail, const void *data, size_t len)
{
	char p[512], cmd[600];

	snprintf(p, sizeof(p), "%s%s", rootdir, tail);
	snprintf(cmd, sizeof(cmd), "mkdir -p \"$(dirname '%s')\"", p);
	if (system(cmd))
		abort();
	/* Whole or not at all: the daemon reads /proc/stat every tick, and an empty read looks like load. */
	char temp[520];

	snprintf(temp, sizeof(temp), "%s.new", p);
	int f = open(temp, O_CREAT | O_TRUNC | O_WRONLY, 0644);

	if (f < 0 || write(f, data, len) != (ssize_t)len)
		abort();
	close(f);
	if (rename(temp, p))
		abort();
}

static void put_text(const char *tail, const char *text)
{
	put(tail, text, strlen(text));
}

static const struct { uint32_t base; int n; } tcs[7] = {
	{ 0x10316000, 4 }, { 0x10316100, 4 }, { 0x10316200, 4 }, { 0x10316300, 2 },
	{ 0x10315000, 3 }, { 0x10315100, 2 }, { 0x10315200, 4 },
};
/* Deliberately different per sensor, so that a mapping error shows. The phone's are 14436..14611. */
static uint32_t count_r(int s) { return 14000 + 37 * s; }
#define GOLDEN 62

static int coef(int s) { return -60040 + (int)(280000u * count_r(s) / 14437u); }
static unsigned to_raw(int s, int mc) { return ((int64_t)coef(s) << 14) / (mc - GOLDEN * 500 + coef(s)); }

static void fill_fuses(void)
{
	static uint32_t tag[401];
	uint32_t *w = tag + 1;

	memset(tag, 0xee, sizeof(tag));
	tag[0] = 400;
	w[0x1ac / 4] = 1u << 31 | 170 << 8 | GOLDEN;	/* cali_mode set: all MT6878 controllers are NT */
	for (int s = 0; s < 19; s++) {			/* TS1_0 .. TS6_1 */
		uint32_t *word = &w[0x1ac / 4 + 1 + s / 2];

		*word = s & 1 ? (*word & 0xffff0000) | count_r(s) : (uint32_t)count_r(s) << 16;
	}
	w[0x1d4 / 4] = (w[0x1d4 / 4] & 0xffff0000) | 11111;	/* TS8_0, the GPU, unused */
	w[0x1d8 / 4] = count_r(19) << 16 | count_r(20);		/* TS7_0, TS7_1 */
	w[0x140 / 4] = count_r(21) << 16 | count_r(22);		/* TS7_2, TS7_3 */
	put("/sys/firmware/devicetree/base/chosen/atag,devinfo", tag, sizeof(tag));
}

static void set_temp(int mc, int wiggle)
{
	int s = 0;

	for (int t = 0; t < 7; t++)
		for (int j = 0; j < tcs[t].n; j++, s++) {
			/* One A78 sensor is the hottest, the rest a little cooler. */
			int here = s == 3 ? mc : mc - 3000;

			wr(tcs[t].base + 0x90 + 4 * j, 1u << 16 | (to_raw(s, here) + wiggle));
		}
}

static void set_up(void)
{
	static const char compat[] = "mediatek,mt6878-lvts";
	int s = 0;

	if (ftruncate(fd, 0) || ftruncate(fd, 0x1d000000))
		abort();
	put("/sys/firmware/devicetree/base/soc/lvts@10315000/compatible", compat, sizeof(compat));
	put_text("/sys/class/power_supply/battery/temp", "300\n");
	put_text("/sys/class/power_supply/battery/voltage_now", "3900000\n");
	put_text("/proc/stat", "cpu 1 1 1 1 1 1 1 1\n");
	fill_fuses();
	for (int t = 0; t < 7; t++) {
		unsigned want = 0;

		wr(tcs[t].base + 0x00, 0x200 | ((1u << tcs[t].n) - 1));
		wr(tcs[t].base + 0xf0, 0x777);
		wr(tcs[t].base + 0xc0, 1u << 16);
		for (int j = 0; j < tcs[t].n; j++, s++)
			if (to_raw(s, 119000) > want)
				want = to_raw(s, 119000);
		wr(tcs[t].base + 0xcc, want);
	}
	for (int i = 0; i < 18; i++)
		wr(0x11bc10 + 4 * i, 2000 - 100 * i);
	wr(0x11bc10 + 4 * 16, 450);
	wr(0x11bc10 + 4 * 17, 450);
	for (int i = 0; i < 22; i++)
		wr(0x11bd30 + 4 * i, 2500 - 100 * i);
	wr(0x11bd30 + 4 * 22, 400);
	wr(0x11bc94, 0x101);
	wr(0x11bc9c, 3);
	wr(0x11bdb4, 0);
	wr(0x11bdb8, 0xb);
	wr(0x11bdbc, 3);
	wr(0x11c0cc, 1);
	wr(0x11cde0, 2000000);
	wr(0x11cde4, 1400000);
	wr(0x11cde8, 1400003);
	set_temp(60000, 0);
}

static pid_t start(const char *a, const char *b, const char *c, const char *d)
{
	pid_t pid = fork();

	if (!pid) {
		char log[300];

		snprintf(log, sizeof(log), "%s/log", work);
		if (!freopen(log, "a", stdout))
			_exit(99);
		setenv("THERMALD_ROOT", rootdir, 1);
		setenv("THERMALD_MEM", mem, 1);
		execl(bin, bin, a, b, c, d, (char *)NULL);
		_exit(98);
	}
	return pid;
}

static int finish(pid_t pid)
{
	int st;

	waitpid(pid, &st, 0);
	return WIFEXITED(st) ? WEXITSTATUS(st) : 200 + WTERMSIG(st);
}

/* Let the sensors look alive for ms milliseconds. Toggle every 100 ms (period 200 ms)
 * so consecutive 100 ms thermald polls always land in opposite halves regardless of phase. */
static void run_for(int mc, int ms)
{
	static unsigned step = 10;

	for (int i = 0; i < ms / 10; i++) {
		set_temp(mc, (step++ / 10) & 1);
		usleep(10000);
	}
}

static void check(const char *what, uint32_t got, uint32_t want)
{
	printf("%s %-46s got %u want %u\n", got == want ? "ok  " : "FAIL", what, got, want);
	failures += got != want;
}

static void clocks(const char *what, unsigned a78, unsigned a55)
{
	char label[128];

	snprintf(label, sizeof(label), "%s: A78", what);
	check(label, rd(0x11bdb8), a78);
	snprintf(label, sizeof(label), "%s: A55", what);
	check(label, rd(0x11bc98), a55);
}

int main(int argc, char **argv)
{
	static uint8_t before[3][4096], after[3][4096];
	static const uint32_t pages[3] = { 0x10316000, 0x11b000, 0x11c000 };
	pid_t p;

	if (argc != 3)
		return 2;
	setvbuf(stdout, NULL, _IONBF, 0);
	bin = argv[1];
	snprintf(work, sizeof(work), "%s", argv[2]);
	snprintf(mem, sizeof(mem), "%s/mem", work);
	snprintf(rootdir, sizeof(rootdir), "%s/root", work);
	fd = open(mem, O_CREAT | O_RDWR, 0600);
	if (fd < 0)
		return 2;

	/* --probe reads and writes nothing, and reports the right numbers. */
	set_up();
	set_temp(40000, 0);
	for (int i = 0; i < 3; i++)
		if (pread(fd, before[i], 4096, pages[i]) != 4096)
			abort();
	check("probe exit status", finish(start("--probe", NULL, NULL, NULL)), 0);
	for (int i = 0; i < 3; i++)
		if (pread(fd, after[i], 4096, pages[i]) != 4096)
			abort();
	check("probe left registers alone", memcmp(before, after, sizeof(before)) != 0, 0);

	/* Not this board: no write at all. */
	set_up();
	wr(0x11bd30, 2600);
	check("wrong LUT is refused", finish(start(NULL, NULL, NULL, NULL)), 78);
	check("wrong LUT: A78 untouched", rd(0x11bdb8), 0xb);
	check("wrong LUT: ENABLE untouched", rd(0x11bdb4), 0);

	/* The steps, with the sensor that is 3 C above the rest deciding. */
	set_up();
	p = start("--a78-max", "2500000", NULL, NULL);
	run_for(60000, 200);
	clocks("60 C", 2500000, 2000000);
	check("ENABLE left alone", rd(0x11bdb4), 0);
	run_for(82000, 100);
	clocks("82 C", 1800000, 2000000);
	run_for(87000, 100);
	clocks("87 C", 1500000, 1700000);
	run_for(92000, 100);
	clocks("92 C", 1200000, 1500000);
	run_for(96000, 100);
	clocks("96 C", 800000, 1000000);
	run_for(94000, 500);
	clocks("94 C, inside the hysteresis", 800000, 1000000);
	run_for(92000, 1000);
	clocks("92 C, too soon to go up", 800000, 1000000);
	run_for(92000, 4500);
	clocks("92 C, after 5 s", 1200000, 1500000);
	run_for(60000, 16000);
	clocks("back at 60 C", 2500000, 2000000);

	/* Reading failures give the safe clocks and recover. */
	wr(0x10316000 + 0xc0, 1u << 16 | 0x3fff);
	run_for(60000, 100);
	clocks("offset that fakes cold", 1400000, 1500000);
	wr(0x10316000 + 0xc0, 1u << 16);
	wr(0x10315100, 0x200);
	run_for(60000, 100);
	clocks("a controller stopped sensing", 1400000, 1500000);
	wr(0x10315100, 0x203);
	run_for(60000, 100);
	clocks("recovered", 2500000, 2000000);
	for (int s = 0, t = 0; t < 2; t++)
		for (int j = 0; j < tcs[t].n; j++, s++)
			wr(tcs[t].base + 0x90 + 4 * j, 0);
	usleep(100000);
	clocks("all A78 sensors dead", 1400000, 1500000);
	run_for(60000, 100);
	clocks("recovered", 2500000, 2000000);
	set_temp(60000, 0);
	usleep(12000 * 1000);
	clocks("frozen sensors", 1400000, 1500000);
	run_for(60000, 250);

	/* Battery limits. */
	put_text("/sys/class/power_supply/battery/voltage_now", "3150000\n");
	run_for(60000, 100);
	clocks("3.15 V", 1700000, 1200000);
	put_text("/sys/class/power_supply/battery/voltage_now", "2950000\n");
	run_for(60000, 100);
	clocks("2.95 V", 900000, 900000);
	put_text("/sys/class/power_supply/battery/voltage_now", "3900000\n");
	put_text("/sys/class/power_supply/battery/temp", "460\n");
	run_for(60000, 100);
	clocks("battery 46 C", 1200000, 1500000);
	put_text("/sys/class/power_supply/battery/temp", "510\n");
	run_for(60000, 100);
	clocks("battery 51 C", 800000, 1000000);
	put_text("/sys/class/power_supply/battery/temp", "50\n");
	put_text("/sys/class/power_supply/battery/voltage_now", "3450000\n");
	run_for(60000, 100);
	clocks("battery 5 C at 3.45 V, the cold row", 1700000, 1200000);
	put_text("/sys/class/power_supply/battery/temp", "300\n");
	put_text("/sys/class/power_supply/battery/voltage_now", "3900000\n");
	run_for(60000, 100);
	clocks("battery fine again", 2500000, 2000000);

	/* A stop writes the safe clocks. */
	kill(p, SIGTERM);
	check("SIGTERM exit status", finish(p), 0);
	clocks("after SIGTERM", 1400000, 1500000);

	/* --a78-max caps every step and the default is 2000 MHz. */
	set_up();
	p = start(NULL, NULL, NULL, NULL);
	run_for(60000, 200);
	clocks("default ceiling", 2000000, 2000000);
	kill(p, SIGTERM);
	finish(p);

	/* Fuses that do not reproduce the reset point are not trusted. */
	set_up();
	wr(0x10316100 + 0xcc, to_raw(4, 119000) + 40);
	p = start(NULL, NULL, NULL, NULL);
	run_for(60000, 200);
	clocks("calibration mismatch", 1400000, 1500000);
	kill(p, SIGTERM);
	finish(p);

	/* Critical needs two readings, one is noise. */
	set_up();
	p = start(NULL, NULL, NULL, NULL);
	run_for(60000, 100);
	run_for(111000, 200);
	check("critical exits in test mode", finish(p), 3);

	/* Demand: idle cores drop to the floor, a busy core comes straight back. */
	set_up();
	put_text("/proc/stat", "cpu 0 0 0 0 0 0 0 0\ncpu0 100 0 0 900 0 0 0 0\ncpu4 100 0 0 900 0 0 0 0\n");
	p = start("--a78-max", "2500000", "--demand", NULL);
	for (int i = 0; i < 30; i++) {
		char text[128];

		snprintf(text, sizeof(text), "cpu 0 0 0 0 0 0 0 0\ncpu0 100 0 0 %d 0 0 0 0\ncpu4 100 0 0 %d 0 0 0 0\n",
			 900 + 50 * i, 900 + 50 * i);
		put_text("/proc/stat", text);
		run_for(60000, 100);
	}
	clocks("idle with --demand", 800000, 1000000);
	put_text("/proc/stat", "cpu 0 0 0 0 0 0 0 0\ncpu0 100 0 0 99999 0 0 0 0\ncpu4 90000 0 0 99999 0 0 0 0\n");
	run_for(60000, 100);
	clocks("A78 busy with --demand", 2500000, 1000000);
	kill(p, SIGTERM);
	finish(p);

	/* Input: a key brings a resting A78 up with no load, and it rests again 2 s later. */
	set_up();
	{
		char dir[600], fifo[600];

		snprintf(dir, sizeof(dir), "mkdir -p '%s/dev/input'", rootdir);
		snprintf(fifo, sizeof(fifo), "%s/dev/input/event0", rootdir);
		unlink(fifo);
		if (system(dir) || mkfifo(fifo, 0600))
			abort();
		int input = open(fifo, O_RDWR | O_NONBLOCK);

		if (input < 0)
			abort();
		p = start("--a78-max", "2500000", "--demand", NULL);
		run_for(60000, 6000);
		clocks("resting with --demand", 800000, 1000000);
		if (write(input, "x", 1) != 1)
			abort();
		run_for(60000, 100);
		clocks("just after a key", 2500000, 1000000);
		run_for(60000, 1000);
		clocks("a second after a key", 2500000, 1000000);
		run_for(60000, 6000);
		clocks("resting again", 800000, 1000000);
		close(input);	/* the device goes away */
		run_for(60000, 200);
		clocks("with the device gone", 800000, 1000000);
		kill(p, SIGTERM);
		finish(p);
		unlink(fifo);
	}

	/* Screen dark: deeper idle floor (600/600 MHz), input wakeup suppressed, real work and
	 * screen wake still restore clocks immediately. */
	set_up();
	{
		char dir[600], fifo[600], panel[600];

		snprintf(dir, sizeof(dir), "mkdir -p '%s/dev/input'", rootdir);
		snprintf(fifo, sizeof(fifo), "%s/dev/input/event0", rootdir);
		snprintf(panel, sizeof(panel), "%s/sys/class/backlight/titan2-front/panel", rootdir);
		unlink(fifo);
		if (system(dir) || mkfifo(fifo, 0600))
			abort();
		int input = open(fifo, O_RDWR | O_NONBLOCK);

		if (input < 0)
			abort();
		put_text("/sys/class/backlight/titan2-front/panel", "on\n");
		put_text("/proc/stat", "cpu 0 0 0 0 0 0 0 0\ncpu0 100 0 0 900 0 0 0 0\ncpu4 100 0 0 900 0 0 0 0\n");
		p = start("--a78-max", "2500000", "--demand", NULL);
		run_for(60000, 6000);
		clocks("screen on idle", 800000, 1000000);

		/* Panel sleeps: drops immediately to 600/600 MHz. */
		put_text("/sys/class/backlight/titan2-front/panel", "sleeping\n");
		run_for(60000, 100);
		clocks("screen dark idle", 600000, 600000);

		/* Stray input event while dark must NOT boost A78. */
		if (write(input, "x", 1) != 1)
			abort();
		run_for(60000, 100);
		clocks("input ignored while dark", 600000, 600000);

		/* Real CPU load (>= 30%) while dark still wakes A78. */
		put_text("/proc/stat", "cpu 0 0 0 0 0 0 0 0\ncpu0 100 0 0 99999 0 0 0 0\ncpu4 90000 0 0 99999 0 0 0 0\n");
		run_for(60000, 100);
		clocks("real load while dark", 2500000, 600000);

		/* Idle again while dark returns to 600/600 MHz. */
		run_for(60000, 6000);
		clocks("back to dark idle", 600000, 600000);

		/* Screen turns back on: boosts A78 immediately and restores A55 idle floor. */
		put_text("/sys/class/backlight/titan2-front/panel", "on\n");
		run_for(60000, 100);
		clocks("screen wake boost", 2500000, 1000000);

		close(input);
		kill(p, SIGTERM);
		finish(p);
		unlink(fifo);
		unlink(panel);
	}

	/* Kernel sysfs backend: operates without opening /dev/mem at all. */
	{
		char clk_path[512], safe_path[512], buf[64];
		FILE *f;
		unsigned got_a78 = 0, got_a55 = 0;

		put_text("/sys/devices/platform/titan2-thermal/calibrated", "1\n");
		put_text("/sys/devices/platform/titan2-thermal/golden_mc", "31000\n");
		put_text("/sys/devices/platform/titan2-thermal/temp_max_mc", "87000\n");
		put_text("/sys/devices/platform/titan2-thermal/a78_cur_khz", "1500000\n");
		put_text("/sys/devices/platform/titan2-thermal/a55_cur_khz", "1700000\n");
		put_text("/sys/devices/platform/titan2-thermal/clocks_khz", "0 0 1500000 1700000\n");
		put_text("/sys/devices/platform/titan2-thermal/safe", "0\n");
		snprintf(clk_path, sizeof(clk_path), "%s/sys/devices/platform/titan2-thermal/clocks_khz", rootdir);
		snprintf(safe_path, sizeof(safe_path), "%s/sys/devices/platform/titan2-thermal/safe", rootdir);

		p = fork();
		if (!p) {
			setenv("THERMALD_ROOT", rootdir, 1);
			unsetenv("THERMALD_MEM");
			execl(bin, bin, "--a78-max", "2500000", (char *)NULL);
			_exit(98);
		}
		usleep(120000);
		f = fopen(clk_path, "r");
		if (f) {
			if (fgets(buf, sizeof(buf), f))
				sscanf(buf, "%u %u", &got_a78, &got_a55);
			fclose(f);
		}
		check("kernel sysfs 87 C: A78", got_a78, 1500000);
		check("kernel sysfs 87 C: A55", got_a55, 1700000);
		kill(p, SIGTERM);
		finish(p);

		/* --safe uses sysfs /safe without /dev/mem. */
		p = fork();
		if (!p) {
			setenv("THERMALD_ROOT", rootdir, 1);
			unsetenv("THERMALD_MEM");
			execl(bin, bin, "--safe", (char *)NULL);
			_exit(98);
		}
		check("kernel sysfs --safe exit", finish(p), 0);
		buf[0] = 0;
		f = fopen(safe_path, "r");
		if (f) {
			if (!fgets(buf, sizeof(buf), f))
				buf[0] = 0;
			fclose(f);
		}
		check("kernel sysfs --safe wrote 1", buf[0] == '1', 1);
	}

	printf("%s: %d failures\n", failures ? "FAILED" : "PASSED", failures);
	return failures != 0;
}
