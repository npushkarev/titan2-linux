// SPDX-License-Identifier: GPL-2.0-only
/*
 * Screen power for Lomiri on the Titan 2.
 *
 * Lomiri, qtmir and the indicators talk to repowerd over the system bus, and repowerd expects
 * lomiri-system-compositor for the panel, the power key and user activity. Neither runs here, and
 * Ubuntu's repowerd is built with its timers cut out. This daemon owns the two bus names, reads
 * the input devices itself and switches the panel through titan2-lk-kms.
 *
 * Power key: a press wakes, a release turns off, a 2 s hold asks Lomiri for its power dialog.
 * Inactivity: dims, then turns off, with the timeouts Lomiri sends from its settings.
 * Off: every input device except the power and volume keys is inhibited in the input core, which
 * releases what is held and then drops all events, so nothing reaches Weston. Only the power key,
 * a notification or a keepDisplayOn request wakes the screen.
 *
 * Without a working power key the screen must not stay dark. Inactivity does nothing until the key
 * has delivered a press since this daemon started, unless --key-proven says that the status bit
 * behind the real key is known to move on this phone. While off the key is checked every few
 * seconds: if it fails the screen wakes, and the volume keys wake it too. When the daemon stops,
 * ExecStopPost turns the screen on and lets the input devices go.
 */
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <grp.h>
#include <linux/input.h>
#include <poll.h>
#include <pwd.h>
#include <signal.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/inotify.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <time.h>
#include <unistd.h>

#include <systemd/sd-bus.h>

#define BACKLIGHT "/sys/class/backlight/titan2-front"
/* titan2-pwm's keyboard light (platform-driver/native-pwm), which follows the screen. */
#define KBD_LIGHT "/sys/class/leds/titan2::kbd_backlight/brightness"
#define TOUCH_SLEEP_DIR "/sys/bus/i2c/drivers/titan2-touch"
#define TRACKPAD_SLEEP_DIR "/sys/bus/i2c/drivers/titan2-trackpad"
#define KEYBOARD_SLEEP_DIR "/sys/bus/i2c/drivers/titan2-keyboard"
#define INPUT_CLASS "/sys/class/input"
#define DEV_INPUT "/dev/input"
#define POWER_KEY_NAME "titan2-power-key"	/* a prefix, for the test module */
#define VOLUME_KEYS_NAME "gpio-keys"
#define SIDE_KEY_NAME "gpio_key-func"
#define REAR_TOUCH_NAME "titan2-rear-touch"
#define SIDE_KEY_CODE 250
#define POWER_KEY_ERRORS "/sys/module/titan2_power_key/parameters/errors"
#define SAVED_BRIGHTNESS "/run/titan2-screen-brightness"
#define AUTOBRIGHTNESS_STATE "/var/lib/titan2-native/autobrightness"
#define KBD_BRIGHTNESS_STATE "/var/lib/titan2-native/kbd-brightness"
#define HW_CTL_BIN "/usr/local/sbin/titan2-hw-ctl"
#define IIO_DEVICES "/sys/bus/iio/devices"
#define ALS_SENSOR_NAME "titan2-als"
#define PROX_SENSOR_NAME "titan2-proximity"
#define PHONE_NAME "org.titan2.Phone"
#define PHONE_PATH "/org/titan2/Phone"
#define SESSION_USER "t2-lomiri"

#define SCREEN_NAME "com.canonical.Unity.Screen"
#define SCREEN_PATH "/com/canonical/Unity/Screen"
#define REPOWERD_NAME "com.lomiri.Repowerd"
#define REPOWERD_PATH "/com/lomiri/Repowerd"

#define MAX_DEVICES 32
#define MAX_KEEPS 16
#define MAX_WAKEUPS 16

/* These three are repowerd's values, default_state_machine_options.cpp. */
#define LONG_PRESS_MS 2000
#define NOTIFICATION_MS 60000
#define AFTER_NOTIFICATION_MS 5000

#define KEY_CHECK_MS 5000
#define DIALOG_TIMEOUT_S 5
#define ALS_POLL_MS 2500
#define ALS_MANUAL_HOLD_MS 15000
#define ALS_HYSTERESIS 12
#define KBD_ALS_OFF_LUX 120
#define KBD_ALS_ON_LUX 60
#define SIDE_KEY_LONG_MS 600
#define PROX_POLL_MS 250
#define PROX_DEFAULT_NEARLEVEL 50

/* Also repowerd's, config-default.xml. Stock's own minimum is 60 of 4095, about 4 of 255. */
#define BRIGHTNESS_MIN 10
#define BRIGHTNESS_DIM 10

/* DisplayStateChangeReason in Lomiri's plugins/Powerd/Powerd.h. */
enum { REASON_UNKNOWN, REASON_INACTIVITY, REASON_POWER_KEY, REASON_PROXIMITY, REASON_NOTIFICATION,
       REASON_SNAP_DECISION };

struct device {
	int fd;
	int number;
	bool power;
	bool side_key;
	bool pressed;		/* it has delivered a press since this daemon started, or is proven */
	bool stays_on;
	char inhibited[128];
};

struct keep {
	int id;
	char *sender;
};

struct wakeup {
	unsigned int cookie;
	int64_t at_ms;
};

static sd_bus *bus;
static sd_bus_slot *phone_calls_slot, *phone_speaker_slot;
static const char *root = "";
static char panel_path[256], brightness_path[256], saved_path[256], kbd_path[256];
static char autobrightness_path[256], kbd_state_path[256], hw_ctl_path[256];
static char als_raw_path[512], prox_raw_path[512];

static struct device devices[MAX_DEVICES];
static struct keep keeps[MAX_KEEPS];
static struct wakeup wakeups[MAX_WAKEUPS];
static int nr_keeps, nr_notifications;
static int next_keep_id = 1;
static unsigned int next_cookie = 1;

static bool screen_on = true, dimmed;
static bool als_available, prox_available;
static bool autobrightness_enabled, kbd_als_dark = true;
static bool call_prox_active, proximity_blanked;
static int prox_nearlevel = PROX_DEFAULT_NEARLEVEL;
static int user_brightness, default_brightness, max_brightness;
static int off_timeout_s = 60, dim_timeout_s = 45;	/* until Lomiri sends its settings */
static int64_t last_activity_ms, off_deadline_ms, long_press_ms, key_check_ms;
static int64_t als_poll_ms, prox_poll_ms, side_long_ms;
static bool on_at_press, long_press_fired;
static bool side_on_at_press, side_long_fired;

static int64_t now_ms(clockid_t clock)
{
	struct timespec t;

	clock_gettime(clock, &t);
	return t.tv_sec * 1000LL + t.tv_nsec / 1000000;
}

static int64_t later(int64_t a, int64_t b)
{
	return a > b ? a : b;
}

static void write_text(const char *path, const char *text)
{
	int fd = open(path, O_WRONLY | O_TRUNC | O_CLOEXEC);

	if (fd < 0 || write(fd, text, strlen(text)) < 0)
		fprintf(stderr, "%s: %s: %s\n", path, text, strerror(errno));
	if (fd >= 0)
		close(fd);
}

static int read_int(const char *path, int fallback);

/* Without the module there is no file, and nothing to say about it. */
static void set_keyboard_light(bool on)
{
	char text[16];
	int level;

	if (access(kbd_path, W_OK) != 0)
		return;
	if (!on) {
		write_text(kbd_path, "0");
		return;
	}
	level = read_int(kbd_state_path, 255);
	if (level < 0)
		level = 0;
	if (level > 255)
		level = 255;
	if (autobrightness_enabled && !kbd_als_dark)
		level = 0;
	snprintf(text, sizeof(text), "%d", level);
	write_text(kbd_path, text);
}

static int read_int(const char *path, int fallback)
{
	char text[32];
	int fd = open(path, O_RDONLY | O_CLOEXEC);
	ssize_t length = fd < 0 ? -1 : read(fd, text, sizeof(text) - 1);

	if (fd >= 0)
		close(fd);
	if (length <= 0)
		return fallback;
	text[length] = 0;
	return atoi(text);
}

static void set_brightness(int value)
{
	char text[16];

	snprintf(text, sizeof(text), "%d", value);
	write_text(brightness_path, text);
}

static int clamp_brightness(int value)
{
	if (value < BRIGHTNESS_MIN)
		return BRIGHTNESS_MIN;
	return value > max_brightness ? max_brightness : value;
}

/* The same length every time, so no truncation: being killed cannot leave an empty file. */
static void save_user_brightness(void)
{
	char text[16];
	int length = snprintf(text, sizeof(text), "%3d\n", user_brightness);
	int fd = open(saved_path, O_WRONLY | O_CREAT | O_CLOEXEC, 0644);

	if (fd < 0 || write(fd, text, length) < 0)
		fprintf(stderr, "%s: %s\n", saved_path, strerror(errno));
	if (fd >= 0)
		close(fd);
}

static void ensure_parent_dir(const char *path)
{
	char copy[256];
	char *slash;

	if (snprintf(copy, sizeof(copy), "%s", path) >= (int)sizeof(copy))
		return;
	for (slash = copy + 1; *slash; slash++) {
		if (*slash == '/') {
			*slash = 0;
			mkdir(copy, 0755);
			*slash = '/';
		}
	}
}

static void save_autobrightness(void)
{
	const char *text = autobrightness_enabled ? "1\n" : "0\n";
	int fd;

	ensure_parent_dir(autobrightness_path);
	fd = open(autobrightness_path, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
	if (fd < 0 || write(fd, text, 2) < 0)
		fprintf(stderr, "%s: %s\n", autobrightness_path, strerror(errno));
	if (fd >= 0)
		close(fd);
}

/*
 * Scan IIO sysfs names only (never reading *_raw), so discovering SCP sensors does not wake
 * SensorHub from deep sleep. Re-scanning is safe and handles sensors appearing after startup.
 */
static void discover_iio_sensors(void)
{
	char dir_path[256];
	struct dirent *entry;
	DIR *dir;

	als_available = false;
	als_raw_path[0] = 0;
	prox_available = false;
	prox_raw_path[0] = 0;
	prox_nearlevel = PROX_DEFAULT_NEARLEVEL;

	if (snprintf(dir_path, sizeof(dir_path), "%s" IIO_DEVICES, root) >= (int)sizeof(dir_path))
		return;
	dir = opendir(dir_path);
	if (!dir)
		return;
	while ((entry = readdir(dir))) {
		char name_path[512], raw_path[512], near_path[512], name[64] = "";
		int fd, n;

		if (strncmp(entry->d_name, "iio:device", 10))
			continue;
		n = snprintf(name_path, sizeof(name_path), "%s/%s/name", dir_path, entry->d_name);
		if (n < 0 || (size_t)n >= sizeof(name_path))
			continue;
		fd = open(name_path, O_RDONLY | O_CLOEXEC);
		if (fd < 0)
			continue;
		if (read(fd, name, sizeof(name) - 1) < 0)
			name[0] = 0;
		close(fd);
		name[strcspn(name, "\n")] = 0;

		if (!strcmp(name, ALS_SENSOR_NAME)) {
			n = snprintf(raw_path, sizeof(raw_path), "%s/%s/in_illuminance_raw",
				     dir_path, entry->d_name);
			if (n > 0 && (size_t)n < sizeof(als_raw_path) && access(raw_path, R_OK) == 0) {
				memcpy(als_raw_path, raw_path, (size_t)n + 1);
				als_available = true;
			}
		} else if (!strcmp(name, PROX_SENSOR_NAME)) {
			n = snprintf(raw_path, sizeof(raw_path), "%s/%s/in_proximity_raw",
				     dir_path, entry->d_name);
			if (n > 0 && (size_t)n < sizeof(prox_raw_path) && access(raw_path, R_OK) == 0) {
				memcpy(prox_raw_path, raw_path, (size_t)n + 1);
				n = snprintf(near_path, sizeof(near_path), "%s/%s/in_proximity_nearlevel",
					     dir_path, entry->d_name);
				if (n > 0 && (size_t)n < sizeof(near_path)) {
					int near = read_int(near_path, PROX_DEFAULT_NEARLEVEL);

					prox_nearlevel = near > 0 ? near : PROX_DEFAULT_NEARLEVEL;
				}
				prox_available = true;
			}
		}
	}
	closedir(dir);
}

/*
 * Piecewise-linear logarithmic curve from ambient illuminance (lux) to 0..255 brightness, then
 * scaled to max_brightness. Pure integer arithmetic keeps the daemon independent of libm.
 */
static int lux_to_brightness(int lux)
{
	static const struct {
		int lux;
		int level;
	} curve[] = {
		{ 0, 22 },
		{ 5, 38 },
		{ 20, 62 },
		{ 60, 95 },
		{ 150, 130 },
		{ 400, 168 },
		{ 1000, 205 },
		{ 3000, 235 },
		{ 10000, 255 },
	};
	int level = 255;

	if (lux <= 0) {
		level = curve[0].level;
	} else if (lux < curve[sizeof(curve) / sizeof(curve[0]) - 1].lux) {
		for (size_t i = 1; i < sizeof(curve) / sizeof(curve[0]); i++) {
			if (lux <= curve[i].lux) {
				int x0 = curve[i - 1].lux, x1 = curve[i].lux;
				int y0 = curve[i - 1].level, y1 = curve[i].level;

				level = y0 + ((lux - x0) * (y1 - y0)) / (x1 - x0);
				break;
			}
		}
	}
	return clamp_brightness((level * max_brightness + 127) / 255);
}

static void apply_als_sample(bool force)
{
	int lux, target;

	if (!screen_on || dimmed || !autobrightness_enabled)
		return;
	if (!als_available || access(als_raw_path, R_OK) != 0)
		discover_iio_sensors();
	if (!als_available)
		return;
	lux = read_int(als_raw_path, -1);
	if (lux < 0)
		return;
	if (lux >= KBD_ALS_OFF_LUX && (force || kbd_als_dark)) {
		kbd_als_dark = false;
		set_keyboard_light(true);
	} else if (lux <= KBD_ALS_ON_LUX && (force || !kbd_als_dark)) {
		kbd_als_dark = true;
		set_keyboard_light(true);
	}
	target = lux_to_brightness(lux);
	if (!force && abs(target - user_brightness) < ALS_HYSTERESIS)
		return;
	if (target == user_brightness)
		return;
	user_brightness = target;
	save_user_brightness();
	set_brightness(user_brightness);
}

static void undim(void)
{
	if (dimmed) {
		set_brightness(user_brightness);
		if (autobrightness_enabled && screen_on)
			als_poll_ms = now_ms(CLOCK_MONOTONIC) + ALS_POLL_MS;
	}
	dimmed = false;
}

static void inhibit_inputs(bool inhibit)
{
	for (int i = 0; i < MAX_DEVICES; i++)
		if (devices[i].fd >= 0 && !devices[i].stays_on)
			write_text(devices[i].inhibited, inhibit ? "1" : "0");
}

/*
 * Put RMI4 input controllers (front touchscreen, keyboard trackpad) into F01 Sensor Sleep
 * while the front screen is dark. Best-effort: silently skipped when a module lacks `sleep`
 * (for instance, an older initramfs front-touch module before a boot_a rebuild).
 */
static void set_driver_sleep(const char *driver_dir, bool sleep)
{
	char dir_path[256];
	struct dirent *entry;
	DIR *dir;

	if (snprintf(dir_path, sizeof(dir_path), "%s%s", root, driver_dir) >= (int)sizeof(dir_path))
		return;
	dir = opendir(dir_path);
	if (!dir)
		return;
	while ((entry = readdir(dir))) {
		char sleep_path[512];
		int n;

		if (entry->d_name[0] == '.')
			continue;
		n = snprintf(sleep_path, sizeof(sleep_path), "%s/%s/sleep",
			     dir_path, entry->d_name);
		if (n < 0 || (size_t)n >= sizeof(sleep_path))
			continue;
		if (access(sleep_path, W_OK) == 0)
			write_text(sleep_path, sleep ? "1" : "0");
	}
	closedir(dir);
}

static void set_input_sleep(bool sleep)
{
	set_driver_sleep(TOUCH_SLEEP_DIR, sleep);
	set_driver_sleep(TRACKPAD_SLEEP_DIR, sleep);
	set_driver_sleep(KEYBOARD_SLEEP_DIR, sleep);
}

static void emit_state(bool on, int reason)
{
	int r = sd_bus_emit_signal(bus, SCREEN_PATH, SCREEN_NAME, "DisplayPowerStateChange", "ii",
				   on ? 1 : 0, reason);

	if (r < 0)
		fprintf(stderr, "DisplayPowerStateChange: %s\n", strerror(-r));
}

static void set_screen(bool on, int reason)
{
	if (on == screen_on)
		return;
	if (on) {
		/* The panel first: its frame and LEDs take about 150 ms, with input still held. */
		write_text(panel_path, "on");
		set_input_sleep(false);
		inhibit_inputs(false);
		set_keyboard_light(true);
		proximity_blanked = false;
		if (autobrightness_enabled)
			als_poll_ms = now_ms(CLOCK_MONOTONIC);
	} else {
		set_keyboard_light(false);
		inhibit_inputs(true);
		write_text(panel_path, "off");
		set_input_sleep(true);
		/* The driver only stores this while dark, for the next wake. */
		undim();
		last_activity_ms = 0;
		als_poll_ms = 0;
		key_check_ms = now_ms(CLOCK_MONOTONIC) + KEY_CHECK_MS;
	}
	screen_on = on;
	fprintf(stderr, "screen %s, reason %d\n", on ? "on" : "off", reason);
	emit_state(on, reason);
}

static void note_activity(void)
{
	if (!screen_on)
		return;
	last_activity_ms = now_ms(CLOCK_MONOTONIC);
	off_deadline_ms = later(off_deadline_ms, last_activity_ms + off_timeout_s * 1000LL);
	undim();
}

static void dialog_timed_out(int number)
{
	static const char text[] = "power dialog: no answer from the session bus\n";

	(void)number;
	_exit(write(STDERR_FILENO, text, sizeof(text) - 1) < 0 ? 2 : 1);
}

/*
 * Lomiri's power dialog, on the session bus of its user. That bus admits only its owner, so a child
 * that has become the user makes the call, and a stalled bus cannot hold up the main loop. The
 * alarm limits how long it can stall. It closes what it inherited, as an open system bus socket
 * would keep the bus names alive after the daemon dies.
 */
static void request_power_dialog(void)
{
	sd_bus_error error = SD_BUS_ERROR_NULL;
	sd_bus *session = NULL;
	struct passwd *user;
	char address[128];
	pid_t child = fork();
	int r;

	if (child < 0)
		fprintf(stderr, "power dialog: fork: %s\n", strerror(errno));
	if (child)
		return;
	signal(SIGALRM, dialog_timed_out);
	alarm(DIALOG_TIMEOUT_S);
	syscall(__NR_close_range, 3, ~0U, 0);
	user = getpwnam(SESSION_USER);
	if (!user || setgroups(0, NULL) < 0 || setgid(user->pw_gid) < 0 || setuid(user->pw_uid) < 0) {
		fprintf(stderr, "power dialog: cannot become %s\n", SESSION_USER);
		_exit(1);
	}
	snprintf(address, sizeof(address), "unix:path=%s/run/user/%u/bus", root, user->pw_uid);
	r = sd_bus_new(&session);
	r = r < 0 ? r : sd_bus_set_address(session, address);
	r = r < 0 ? r : sd_bus_set_bus_client(session, 1);
	r = r < 0 ? r : sd_bus_start(session);
	r = r < 0 ? r : sd_bus_call_method(session, "com.lomiri.Shell", "/com/lomiri/Shell/Session",
					   "com.lomiri.Shell.Session", "RequestShutdown", &error, NULL,
					   "");
	if (r < 0)
		fprintf(stderr, "power dialog: %s\n", error.message ? error.message : strerror(-r));
	_exit(r < 0);
}

/* The logic of handle_power_button_press and _release in repowerd's state machine. */
static void power_key(int value)
{
	if (value == 1) {
		on_at_press = screen_on;
		long_press_fired = false;
		long_press_ms = now_ms(CLOCK_MONOTONIC) + LONG_PRESS_MS;
		set_screen(true, REASON_POWER_KEY);
		note_activity();
	} else if (value == 0) {
		long_press_ms = 0;
		if (on_at_press && !long_press_fired)
			set_screen(false, REASON_POWER_KEY);
	}
}

static bool key_proven;

static void add_device(int number)
{
	struct device *dev = NULL;
	char path[192], name[64] = "";
	int fd;

	for (int i = 0; i < MAX_DEVICES; i++) {
		if (devices[i].fd >= 0 && devices[i].number == number)
			return;
		if (devices[i].fd < 0 && !dev)
			dev = &devices[i];
	}
	snprintf(path, sizeof(path), "%s" DEV_INPUT "/event%d", root, number);
	if (!dev || (fd = open(path, O_RDONLY | O_NONBLOCK | O_CLOEXEC)) < 0)
		return;
	dev->fd = fd;
	dev->number = number;
	snprintf(path, sizeof(path), "%s" INPUT_CLASS "/event%d/device/name", root, number);
	fd = open(path, O_RDONLY | O_CLOEXEC);
	if (fd >= 0) {
		if (read(fd, name, sizeof(name) - 1) < 0)
			name[0] = 0;
		close(fd);
		name[strcspn(name, "\n")] = 0;
	}
	/* titan2-rear-ui owns the rear touchscreen (tap-to-wake while front is dark). */
	if (!strcmp(name, REAR_TOUCH_NAME)) {
		snprintf(path, sizeof(path), "%s" INPUT_CLASS "/event%d/device/inhibited",
			 root, number);
		write_text(path, "0");
		close(dev->fd);
		dev->fd = -1;
		return;
	}
	dev->power = !strncmp(name, POWER_KEY_NAME, strlen(POWER_KEY_NAME));
	dev->side_key = !strcmp(name, SIDE_KEY_NAME);
	dev->pressed = key_proven && !strcmp(name, POWER_KEY_NAME);
	dev->stays_on = dev->power || dev->side_key || !strcmp(name, VOLUME_KEYS_NAME);
	snprintf(dev->inhibited, sizeof(dev->inhibited), "%s" INPUT_CLASS "/event%d/device/inhibited",
		 root, number);
	/* After a restart with a device left inhibited, and for one that comes while dark. */
	if (!dev->stays_on) {
		write_text(dev->inhibited, screen_on ? "0" : "1");
		if (!screen_on)
			set_input_sleep(true);
	}
	fprintf(stderr, "event%d: %s%s\n", number, name, dev->stays_on ? ", stays on" : "");
}

static void scan_devices(void)
{
	char path[128];
	struct dirent *entry;
	DIR *dir;
	int number;

	snprintf(path, sizeof(path), "%s" INPUT_CLASS, root);
	dir = opendir(path);
	if (!dir)
		return;
	while ((entry = readdir(dir)))
		if (sscanf(entry->d_name, "event%d", &number) == 1)
			add_device(number);
	closedir(dir);
}

/*
 * Only a press shows that the status bit behind a key moves, and a key can fail later. A module
 * that has reported a failed read counts as no key.
 */
static bool power_key_works(void)
{
	char path[128];

	snprintf(path, sizeof(path), "%s" POWER_KEY_ERRORS, root);
	if (read_int(path, 0) > 0)
		return false;
	for (int i = 0; i < MAX_DEVICES; i++)
		if (devices[i].fd >= 0 && devices[i].power && devices[i].pressed)
			return true;
	return false;
}

static void wake_without_key(void)
{
	if (screen_on || power_key_works())
		return;
	fprintf(stderr, "no working power key: waking\n");
	set_screen(true, REASON_UNKNOWN);
	note_activity();
}

static void trigger_side_key_action(const char *kind)
{
	pid_t child;

	if (access(hw_ctl_path, X_OK) != 0)
		return;
	child = fork();
	if (child < 0) {
		fprintf(stderr, "side key: fork: %s\n", strerror(errno));
		return;
	}
	if (child > 0)
		return;
	syscall(__NR_close_range, 3, ~0U, 0);
	execl(hw_ctl_path, hw_ctl_path, "side-key-action", kind, (char *)NULL);
	_exit(127);
}

static void read_device(struct device *dev)
{
	struct input_event events[16];
	ssize_t length = read(dev->fd, events, sizeof(events));

	if (length < 0 && (errno == EAGAIN || errno == EINTR))
		return;
	if (length <= 0) {
		close(dev->fd);
		dev->fd = -1;
		if (dev->power)
			wake_without_key();
		return;
	}
	if (dev->side_key) {
		for (size_t i = 0; i < length / sizeof(events[0]); i++) {
			if (events[i].type == EV_KEY && events[i].code == SIDE_KEY_CODE) {
				if (events[i].value == 1) {
					side_on_at_press = screen_on;
					side_long_fired = false;
					side_long_ms = now_ms(CLOCK_MONOTONIC) + SIDE_KEY_LONG_MS;
					if (screen_on)
						note_activity();
				} else if (events[i].value == 0) {
					side_long_ms = 0;
					if (!side_long_fired && side_on_at_press) {
						fprintf(stderr, "side key short press\n");
						trigger_side_key_action("short");
					}
				}
			}
		}
		return;
	}
	if (!dev->power) {
		/* The volume keys stay uninhibited: the way back while the power key fails. */
		if (dev->stays_on)
			wake_without_key();
		note_activity();
		return;
	}
	for (size_t i = 0; i < length / sizeof(events[0]); i++) {
		if (events[i].type == EV_KEY && events[i].code == KEY_POWER) {
			dev->pressed |= events[i].value == 1;
			power_key(events[i].value);
		}
	}
}

static bool idle_counts(void)
{
	return screen_on && off_timeout_s > 0 && !nr_keeps;
}

/* After a notification the deadline is short and not from the settings: no dimming then. */
static int64_t dim_deadline(void)
{
	int lead_s = off_timeout_s - dim_timeout_s;

	if (dimmed || dim_timeout_s <= 0 || lead_s <= 0 ||
	    off_deadline_ms != last_activity_ms + off_timeout_s * 1000LL)
		return 0;
	return off_deadline_ms - lead_s * 1000LL;
}

static void soonest(int64_t *next, int64_t at)
{
	if (at && (!*next || at < *next))
		*next = at;
}

static int next_timeout(void)
{
	int64_t now = now_ms(CLOCK_MONOTONIC), wall = now_ms(CLOCK_REALTIME), next = 0;
	uint64_t usec;

	soonest(&next, long_press_ms);
	soonest(&next, side_long_ms);
	if (idle_counts()) {
		soonest(&next, off_deadline_ms);
		soonest(&next, dim_deadline());
	}
	if (!screen_on)
		soonest(&next, key_check_ms);
	if (screen_on && !dimmed && autobrightness_enabled && als_poll_ms)
		soonest(&next, als_poll_ms);
	if (call_prox_active && prox_poll_ms)
		soonest(&next, prox_poll_ms);
	/* Wakeups are in wall time, which can be set: look at them at least once a minute. */
	for (int i = 0; i < MAX_WAKEUPS; i++) {
		if (wakeups[i].cookie) {
			int64_t in = wakeups[i].at_ms - wall;

			soonest(&next, now + (in < 60000 ? in : 60000));
		}
	}
	if (sd_bus_get_timeout(bus, &usec) >= 0 && usec != UINT64_MAX)
		soonest(&next, usec / 1000 + 1);
	if (!next)
		return -1;
	if (next - now > 3600000)
		return 3600000;
	return next > now ? next - now : 0;
}

/* Moves the deadlines on when the key does not work, so that dimming does not come and go. */
static bool idle_armed(int64_t now)
{
	static bool told;

	if (power_key_works()) {
		told = false;
		return true;
	}
	if (!told)
		fprintf(stderr, "no working power key: staying on\n");
	told = true;
	off_deadline_ms = now + off_timeout_s * 1000LL;
	last_activity_ms = now;
	undim();
	return false;
}

static void set_call_prox_active(bool active)
{
	if (active == call_prox_active)
		return;
	call_prox_active = active;
	if (active) {
		if (!prox_available || access(prox_raw_path, R_OK) != 0)
			discover_iio_sensors();
		prox_poll_ms = prox_available ? now_ms(CLOCK_MONOTONIC) : 0;
		fprintf(stderr, "call proximity: active (sensor %s, nearlevel %d)\n",
			prox_available ? "ready" : "absent", prox_nearlevel);
	} else {
		prox_poll_ms = 0;
		if (proximity_blanked) {
			proximity_blanked = false;
			set_screen(true, REASON_PROXIMITY);
			note_activity();
		}
		fprintf(stderr, "call proximity: inactive\n");
	}
}

static void poll_proximity(void)
{
	int raw;
	bool near;

	if (!call_prox_active || !prox_available)
		return;
	raw = read_int(prox_raw_path, -1);
	/* Treat read failures as far so the screen never gets stuck dark. */
	near = raw >= prox_nearlevel;
	if (near && !proximity_blanked) {
		if (screen_on && power_key_works()) {
			proximity_blanked = true;
			set_screen(false, REASON_PROXIMITY);
		}
	} else if (!near && proximity_blanked) {
		proximity_blanked = false;
		set_screen(true, REASON_PROXIMITY);
		note_activity();
	}
}

static void run_timers(void)
{
	int64_t now = now_ms(CLOCK_MONOTONIC), wall = now_ms(CLOCK_REALTIME);

	if (long_press_ms && long_press_ms <= now) {
		long_press_ms = 0;
		long_press_fired = true;
		note_activity();
		fprintf(stderr, "long press\n");
		request_power_dialog();
	}
	if (side_long_ms && side_long_ms <= now) {
		side_long_ms = 0;
		side_long_fired = true;
		fprintf(stderr, "side key long press\n");
		trigger_side_key_action("long");
	}
	if (!screen_on && key_check_ms <= now) {
		key_check_ms = now + KEY_CHECK_MS;
		wake_without_key();
	}
	if (call_prox_active && prox_poll_ms && prox_poll_ms <= now) {
		prox_poll_ms = now + PROX_POLL_MS;
		poll_proximity();
	}
	if (screen_on && !dimmed && autobrightness_enabled && als_poll_ms && als_poll_ms <= now) {
		als_poll_ms = now + ALS_POLL_MS;
		apply_als_sample(false);
	}
	if (idle_counts() && off_deadline_ms <= now) {
		if (idle_armed(now))
			set_screen(false, REASON_INACTIVITY);
	} else if (idle_counts() && dim_deadline() && dim_deadline() <= now && idle_armed(now)) {
		dimmed = true;
		als_poll_ms = 0;
		set_brightness(user_brightness < BRIGHTNESS_DIM ? user_brightness : BRIGHTNESS_DIM);
	}
	for (int i = 0; i < MAX_WAKEUPS; i++) {
		if (wakeups[i].cookie && wakeups[i].at_ms <= wall) {
			wakeups[i].cookie = 0;
			fprintf(stderr, "wakeup\n");
			sd_bus_emit_signal(bus, REPOWERD_PATH, REPOWERD_NAME, "Wakeup", "");
		}
	}
}

/* com.canonical.Unity.Screen */

static int set_screen_power_mode(sd_bus_message *m, void *data, sd_bus_error *error)
{
	int64_t now = now_ms(CLOCK_MONOTONIC);
	const char *mode;
	int reason, r;

	(void)data;
	(void)error;
	r = sd_bus_message_read(m, "si", &mode, &reason);
	if (r < 0)
		return r;
	/* As repowerd: only these two reasons. Lomiri's notifications are its only caller. */
	if (reason != REASON_NOTIFICATION && reason != REASON_SNAP_DECISION)
		return sd_bus_reply_method_return(m, "b", 0);
	if (!strcmp(mode, "on")) {
		nr_notifications++;
		set_screen(true, reason);
		undim();
		off_deadline_ms = later(off_deadline_ms, now + NOTIFICATION_MS);
	} else if (nr_notifications && !--nr_notifications) {
		off_deadline_ms = later(now + AFTER_NOTIFICATION_MS,
					last_activity_ms + off_timeout_s * 1000LL);
	}
	return sd_bus_reply_method_return(m, "b", 1);
}

static int keep_display_on(sd_bus_message *m, void *data, sd_bus_error *error)
{
	(void)data;
	if (nr_keeps == MAX_KEEPS)
		return sd_bus_error_set_const(error, SD_BUS_ERROR_LIMITS_EXCEEDED, "too many requests");
	keeps[nr_keeps].id = next_keep_id++;
	keeps[nr_keeps].sender = strdup(sd_bus_message_get_sender(m));
	nr_keeps++;
	set_screen(true, REASON_UNKNOWN);
	undim();
	return sd_bus_reply_method_return(m, "i", keeps[nr_keeps - 1].id);
}

static void drop_keep(int index)
{
	free(keeps[index].sender);
	keeps[index] = keeps[--nr_keeps];
	if (!nr_keeps)
		off_deadline_ms = later(off_deadline_ms,
					now_ms(CLOCK_MONOTONIC) + off_timeout_s * 1000LL);
}

static int remove_display_on_request(sd_bus_message *m, void *data, sd_bus_error *error)
{
	const char *sender = sd_bus_message_get_sender(m);
	int id, r;

	(void)data;
	(void)error;
	r = sd_bus_message_read(m, "i", &id);
	if (r < 0)
		return r;
	for (int i = 0; i < nr_keeps; i++) {
		if (keeps[i].id == id && !strcmp(keeps[i].sender, sender)) {
			drop_keep(i);
			break;
		}
	}
	return sd_bus_reply_method_return(m, "");
}

static int on_phone_speaker_reply(sd_bus_message *m, void *data, sd_bus_error *error)
{
	int speaker = 0;

	(void)data;
	(void)error;
	phone_speaker_slot = sd_bus_slot_unref(phone_speaker_slot);
	if (!sd_bus_message_is_method_error(m, NULL))
		sd_bus_message_read(m, "b", &speaker);
	set_call_prox_active(!speaker);
	return 0;
}

static int on_phone_calls_reply(sd_bus_message *m, void *data, sd_bus_error *error)
{
	bool active = false;
	int r;

	(void)data;
	(void)error;
	phone_calls_slot = sd_bus_slot_unref(phone_calls_slot);
	if (sd_bus_message_is_method_error(m, NULL)) {
		set_call_prox_active(false);
		return 0;
	}
	r = sd_bus_message_enter_container(m, 'a', "(ussb)");
	if (r >= 0) {
		uint32_t id;
		const char *state, *number;
		int incoming;

		while (sd_bus_message_read(m, "(ussb)", &id, &state, &number, &incoming) > 0) {
			(void)id;
			(void)number;
			(void)incoming;
			if (!strcmp(state, "dialing") || !strcmp(state, "alerting") ||
			    !strcmp(state, "active"))
				active = true;
		}
		sd_bus_message_exit_container(m);
	}
	if (!active) {
		phone_speaker_slot = sd_bus_slot_unref(phone_speaker_slot);
		set_call_prox_active(false);
		return 0;
	}
	phone_speaker_slot = sd_bus_slot_unref(phone_speaker_slot);
	if (sd_bus_call_method_async(bus, &phone_speaker_slot, PHONE_NAME, PHONE_PATH, PHONE_NAME,
				     "Speaker", on_phone_speaker_reply, NULL, "") < 0)
		set_call_prox_active(true);
	return 0;
}

static void query_phone_state(void)
{
	if (!bus)
		return;
	phone_calls_slot = sd_bus_slot_unref(phone_calls_slot);
	phone_speaker_slot = sd_bus_slot_unref(phone_speaker_slot);
	sd_bus_call_method_async(bus, &phone_calls_slot, PHONE_NAME, PHONE_PATH, PHONE_NAME,
				 "Calls", on_phone_calls_reply, NULL, "");
}

static int phone_changed(sd_bus_message *m, void *data, sd_bus_error *error)
{
	(void)m;
	(void)data;
	(void)error;
	query_phone_state();
	return 0;
}

static int name_owner_changed(sd_bus_message *m, void *data, sd_bus_error *error)
{
	const char *name, *old_owner, *new_owner;
	int r;

	(void)data;
	(void)error;
	r = sd_bus_message_read(m, "sss", &name, &old_owner, &new_owner);
	if (r < 0)
		return r;
	if (!new_owner[0]) {
		for (int i = nr_keeps - 1; i >= 0; i--)
			if (!strcmp(keeps[i].sender, name))
				drop_keep(i);
		if (!strcmp(name, PHONE_NAME)) {
			phone_calls_slot = sd_bus_slot_unref(phone_calls_slot);
			phone_speaker_slot = sd_bus_slot_unref(phone_speaker_slot);
			set_call_prox_active(false);
		}
	} else if (!strcmp(name, PHONE_NAME)) {
		query_phone_state();
	}
	return 0;
}

static int set_user_brightness(sd_bus_message *m, void *data, sd_bus_error *error)
{
	int value, clamped, r;

	(void)data;
	(void)error;
	r = sd_bus_message_read(m, "i", &value);
	if (r < 0)
		return r;
	/* The indicator sends 0 until it has our parameters, and restores what it saved. */
	clamped = clamp_brightness(value);
	if (autobrightness_enabled && screen_on && !dimmed && clamped != user_brightness)
		als_poll_ms = now_ms(CLOCK_MONOTONIC) + ALS_MANUAL_HOLD_MS;
	user_brightness = clamped;
	save_user_brightness();
	if (!dimmed)
		set_brightness(user_brightness);
	return sd_bus_reply_method_return(m, "");
}

static int user_autobrightness_enable(sd_bus_message *m, void *data, sd_bus_error *error)
{
	int enable, r;

	(void)data;
	(void)error;
	r = sd_bus_message_read(m, "b", &enable);
	if (r < 0)
		return r;
	autobrightness_enabled = enable != 0;
	save_autobrightness();
	if (autobrightness_enabled) {
		if (!als_available || access(als_raw_path, R_OK) != 0)
			discover_iio_sensors();
		fprintf(stderr, "autobrightness on (sensor %s)\n",
			als_available ? "ready" : "absent");
		if (screen_on && !dimmed) {
			apply_als_sample(true);
			als_poll_ms = now_ms(CLOCK_MONOTONIC) + ALS_POLL_MS;
		}
	} else {
		als_poll_ms = 0;
		kbd_als_dark = true;
		if (screen_on)
			set_keyboard_light(true);
		fprintf(stderr, "autobrightness off\n");
	}
	return sd_bus_reply_method_return(m, "");
}

static int set_inactivity_timeouts(sd_bus_message *m, void *data, sd_bus_error *error)
{
	int off, dim, r;

	(void)data;
	(void)error;
	r = sd_bus_message_read(m, "ii", &off, &dim);
	if (r < 0)
		return r;
	if (off >= 0)
		off_timeout_s = off;
	if (dim >= 0)
		dim_timeout_s = dim;
	off_deadline_ms = last_activity_ms + off_timeout_s * 1000LL;
	return sd_bus_reply_method_return(m, "");
}

/* Lomiri calls some of these at start and expects an answer. No sensor or wake gesture yet. */
static int answer_nothing(sd_bus_message *m, void *data, sd_bus_error *error)
{
	(void)data;
	(void)error;
	return sd_bus_reply_method_return(m, "");
}

static int answer_false(sd_bus_message *m, void *data, sd_bus_error *error)
{
	(void)data;
	(void)error;
	return sd_bus_reply_method_return(m, "b", 0);
}

/* com.lomiri.Repowerd. There is no suspend to hold off, so a system state request only counts. */

static int request_sys_state(sd_bus_message *m, void *data, sd_bus_error *error)
{
	const char *name;
	char cookie[16];
	int state, r;

	(void)data;
	r = sd_bus_message_read(m, "si", &name, &state);
	if (r < 0)
		return r;
	if (state != 1)
		return sd_bus_error_set_const(error, SD_BUS_ERROR_INVALID_ARGS, "Invalid state");
	snprintf(cookie, sizeof(cookie), "%u", next_cookie++);
	return sd_bus_reply_method_return(m, "s", cookie);
}

/* ayatana-indicator-datetime's alarms come only through this and the Wakeup signal. */
static int request_wakeup(sd_bus_message *m, void *data, sd_bus_error *error)
{
	const char *name;
	char cookie[16];
	uint64_t time;
	int r;

	(void)data;
	r = sd_bus_message_read(m, "st", &name, &time);
	if (r < 0)
		return r;
	for (int i = 0; i < MAX_WAKEUPS; i++) {
		if (!wakeups[i].cookie) {
			wakeups[i].cookie = next_cookie++;
			wakeups[i].at_ms = time * 1000LL;
			snprintf(cookie, sizeof(cookie), "%u", wakeups[i].cookie);
			return sd_bus_reply_method_return(m, "s", cookie);
		}
	}
	return sd_bus_error_set_const(error, SD_BUS_ERROR_LIMITS_EXCEEDED, "too many wakeups");
}

static int clear_wakeup(sd_bus_message *m, void *data, sd_bus_error *error)
{
	const char *cookie;
	int r;

	(void)data;
	(void)error;
	r = sd_bus_message_read(m, "s", &cookie);
	if (r < 0)
		return r;
	for (int i = 0; i < MAX_WAKEUPS; i++)
		if (wakeups[i].cookie && (unsigned int)atoi(cookie) == wakeups[i].cookie)
			wakeups[i].cookie = 0;
	return sd_bus_reply_method_return(m, "");
}

static int get_brightness_params(sd_bus_message *m, void *data, sd_bus_error *error)
{
	(void)data;
	(void)error;
	if (!als_available || access(als_raw_path, R_OK) != 0)
		discover_iio_sensors();
	return sd_bus_reply_method_return(m, "(iiiib)", BRIGHTNESS_DIM, BRIGHTNESS_MIN,
					  max_brightness, default_brightness,
					  als_available ? 1 : 0);
}

#define METHOD(name, in, out, handler) \
	SD_BUS_METHOD(name, in, out, handler, SD_BUS_VTABLE_UNPRIVILEGED)

static const sd_bus_vtable screen_vtable[] = {
	SD_BUS_VTABLE_START(0),
	METHOD("setScreenPowerMode", "si", "b", set_screen_power_mode),
	METHOD("keepDisplayOn", "", "i", keep_display_on),
	METHOD("removeDisplayOnRequest", "i", "", remove_display_on_request),
	METHOD("setUserBrightness", "i", "", set_user_brightness),
	METHOD("setInactivityTimeouts", "ii", "", set_inactivity_timeouts),
	METHOD("userAutobrightnessEnable", "b", "", user_autobrightness_enable),
	METHOD("setTouchVisualizationEnabled", "b", "", answer_nothing),
	METHOD("setDoubleTapToWakeEnabled", "b", "", answer_nothing),
	METHOD("getDoubleTapToWakeEnabled", "", "b", answer_false),
	METHOD("getDoubleTapToWakeSupported", "", "b", answer_false),
	SD_BUS_SIGNAL("DisplayPowerStateChange", "ii", 0),
	SD_BUS_VTABLE_END,
};

static const sd_bus_vtable repowerd_vtable[] = {
	SD_BUS_VTABLE_START(0),
	METHOD("requestSysState", "si", "s", request_sys_state),
	METHOD("clearSysState", "s", "", answer_nothing),
	METHOD("requestWakeup", "st", "s", request_wakeup),
	METHOD("clearWakeup", "s", "", clear_wakeup),
	METHOD("getBrightnessParams", "", "(iiiib)", get_brightness_params),
	SD_BUS_SIGNAL("Wakeup", "", 0),
	SD_BUS_VTABLE_END,
};

static void start_bus(void)
{
	int r = sd_bus_open_system(&bus);

	r = r < 0 ? r : sd_bus_add_object_vtable(bus, NULL, SCREEN_PATH, SCREEN_NAME, screen_vtable,
						 NULL);
	r = r < 0 ? r : sd_bus_add_object_vtable(bus, NULL, REPOWERD_PATH, REPOWERD_NAME,
						 repowerd_vtable, NULL);
	r = r < 0 ? r : sd_bus_match_signal(bus, NULL, "org.freedesktop.DBus",
					    "/org/freedesktop/DBus", "org.freedesktop.DBus",
					    "NameOwnerChanged", name_owner_changed, NULL);
	r = r < 0 ? r : sd_bus_match_signal(bus, NULL, PHONE_NAME, PHONE_PATH, PHONE_NAME,
					    "Changed", phone_changed, NULL);
	r = r < 0 ? r : sd_bus_request_name(bus, REPOWERD_NAME, 0);
	/* Last, as this is the name that tells systemd the daemon is ready. */
	r = r < 0 ? r : sd_bus_request_name(bus, SCREEN_NAME, 0);
	if (r < 0) {
		fprintf(stderr, "system bus: %s\n", strerror(-r));
		exit(1);
	}
}

int main(int argc, char **argv)
{
	struct pollfd fds[MAX_DEVICES + 2];
	struct device *polled[MAX_DEVICES];
	char path[128];
	int watch;

	key_proven = argc > 1 && !strcmp(argv[1], "--key-proven");
	/* Only the host test sets this. */
	if (getenv("TITAN2_SCREEN_ROOT"))
		root = getenv("TITAN2_SCREEN_ROOT");
	setvbuf(stderr, NULL, _IOLBF, 0);
	snprintf(panel_path, sizeof(panel_path), "%s" BACKLIGHT "/panel", root);
	snprintf(brightness_path, sizeof(brightness_path), "%s" BACKLIGHT "/brightness", root);
	snprintf(saved_path, sizeof(saved_path), "%s" SAVED_BRIGHTNESS, root);
	snprintf(kbd_path, sizeof(kbd_path), "%s" KBD_LIGHT, root);
	snprintf(autobrightness_path, sizeof(autobrightness_path), "%s" AUTOBRIGHTNESS_STATE, root);
	snprintf(kbd_state_path, sizeof(kbd_state_path), "%s" KBD_BRIGHTNESS_STATE, root);
	snprintf(hw_ctl_path, sizeof(hw_ctl_path), "%s" HW_CTL_BIN, root);
	snprintf(path, sizeof(path), "%s" BACKLIGHT "/max_brightness", root);
	max_brightness = read_int(path, 255);
	discover_iio_sensors();
	autobrightness_enabled = read_int(autobrightness_path, 0) != 0;
	/* After a restart the hardware may be at the dim level. /run starts empty at each boot. */
	user_brightness = default_brightness =
		clamp_brightness(read_int(saved_path, read_int(brightness_path, 128)));
	save_user_brightness();

	/* The dialog's child reports for itself, so nothing waits for it. */
	signal(SIGCHLD, SIG_IGN);
	for (int i = 0; i < MAX_DEVICES; i++)
		devices[i].fd = -1;
	/* The level first: the driver stores it while dark, and the wake lights at it. */
	set_brightness(user_brightness);
	write_text(panel_path, "on");
	set_input_sleep(false);
	set_keyboard_light(true);
	last_activity_ms = now_ms(CLOCK_MONOTONIC);
	off_deadline_ms = last_activity_ms + off_timeout_s * 1000LL;
	if (autobrightness_enabled && als_available)
		als_poll_ms = last_activity_ms;

	watch = inotify_init1(IN_NONBLOCK | IN_CLOEXEC);
	snprintf(path, sizeof(path), "%s" DEV_INPUT, root);
	if (watch >= 0)
		inotify_add_watch(watch, path, IN_CREATE);
	scan_devices();
	start_bus();
	query_phone_state();
	/* A restart lights the panel, and Lomiri still has the last state it was told. */
	emit_state(true, REASON_UNKNOWN);

	for (;;) {
		int used = 0, r;

		do {
			r = sd_bus_process(bus, NULL);
		} while (r > 0);
		if (r < 0) {
			fprintf(stderr, "system bus: %s\n", strerror(-r));
			return 1;
		}
		fds[0] = (struct pollfd){ .fd = sd_bus_get_fd(bus), .events = sd_bus_get_events(bus) };
		fds[1] = (struct pollfd){ .fd = watch, .events = POLLIN };
		for (int i = 0; i < MAX_DEVICES; i++) {
			if (devices[i].fd >= 0) {
				polled[used] = &devices[i];
				fds[2 + used++] = (struct pollfd){ .fd = devices[i].fd, .events = POLLIN };
			}
		}
		if (poll(fds, 2 + used, next_timeout()) > 0) {
			for (int i = 0; i < used; i++)
				if (fds[2 + i].revents)
					read_device(polled[i]);
			if (fds[1].revents) {
				char events[512];

				while (read(watch, events, sizeof(events)) > 0)
					;
				scan_devices();
			}
		}
		run_timers();
	}
}
