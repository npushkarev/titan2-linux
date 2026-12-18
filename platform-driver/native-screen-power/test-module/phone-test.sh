#!/bin/bash
# Screen power on the phone, with no person: the keys come from titan2-screen-test.ko. Run as root
# with the daemon installed and Lomiri up. /run is noexec here, so: bash phone-test.sh [module.ko]
# It prints PASS, FAIL and INFO lines and exits 1 on any FAIL. Physical sight is a separate check.
# It ends with Lomiri's power dialog open, for a person to cancel by touch.
# The real key, with a person, once its module is loaded: bash phone-test.sh key
set -u
# The phone's Russian locale writes 0,89 for a number, which gdbus and awk arguments here do not take.
export LC_ALL=C
ko=${1:-/var/lib/titan2-native-dev/$(uname -r)/work/titan2-screen-test/titan2-screen-test.ko}
unit=titan2-native-screen-power.service
B=/sys/class/backlight/titan2-front
T=/sys/module/titan2_screen_test/parameters
S="com.canonical.Unity.Screen /com/canonical/Unity/Screen com.canonical.Unity.Screen"
R="com.lomiri.Repowerd /com/lomiri/Repowerd com.lomiri.Repowerd"
uid=$(id -u t2-lomiri)
as_user() { runuser -u t2-lomiri -- env DBUS_SESSION_BUS_ADDRESS="unix:path=/run/user/$uid/bus" "$@"; }
log=/var/tmp/screen-test
mkdir -p "$log"
failures=0
ok() { echo "PASS $1"; }
bad() { echo "FAIL $1: ${2:-}"; failures=$((failures + 1)); }
is() { if [ "$2" = "$3" ]; then ok "$1"; else bad "$1" "got '$2', want '$3'"; fi; }
info() { echo "INFO $1"; }

current_ma() {
	local sum=0 i
	for i in 1 2 3 4 5 6 7 8; do
		sum=$((sum + $(cat /sys/class/power_supply/battery/current_now)))
		sleep 1
	done
	echo $((sum / 8000))
}
cpu_ticks() {
	local pid
	pid=$(pidof -s "$1") && awk '{print $14 + $15}' "/proc/$pid/stat" 2>/dev/null || echo 0
}
inhibited_names() {
	local d
	for d in /sys/class/input/input*; do
		[ "$(cat "$d/inhibited")" = 1 ] && cat "$d/name"
	done | sort | tr '\n' ','
}
event_of() { basename "$(dirname "$(dirname "$(grep -lx "$1" /sys/class/input/event*/device/name | head -1)")")"; }
bytes_from() {	# how much a reader of this device gets while its key is pressed and released
	local reader
	timeout 2 cat "/dev/input/$1" > "$log/read.bin" &
	reader=$!
	sleep 0.5
	echo 1 > "$T/other_key"
	echo 0 > "$T/other_key"
	wait "$reader"
	wc -c < "$log/read.bin"
}
press() { echo 1 > "$T/power_key"; echo 0 > "$T/power_key"; }
states_in() {	# what a dbus-monitor log says the daemon told Lomiri, as state:reason
	awk '/member=DisplayPowerStateChange/ { getline a; getline b; split(a, x, " "); split(b, y, " ")
		printf "%s:%s ", x[2], y[2] }' "$1" | sed 's/ $//'
}

# --- Before anything changes.
serial=$(tr -d '\0' < /proc/device-tree/unihertz,reviewed-device-serial)
case "$serial" in TITAN2*) ;; *) echo "not a Titan 2 device"; exit 2 ;; esac

# --- The real key, read only. The service trusts this key with --key-proven, because a person saw bit
# 1 of the status flip. Run this after any change to the module or the kernel, and take the argument
# out if it fails. Polling is 13 jiffies of 4 ms, about 19 a second.
if [ "${1:-}" = key ]; then
	P=/sys/module/titan2_power_key/parameters
	status_bit() { echo $(($(cat "$P/status") & 2)); }
	wait_for_bit() {	# at most 30 s
		local i
		for i in $(seq 600); do
			[ "$(status_bit)" = "$1" ] && return 0
			sleep 0.05
		done
		return 1
	}
	[ -e "$P/status" ] || { bad "key module" "not loaded"; exit 1; }
	is "service active" "$(systemctl is-active "$unit")" active
	polls=$(cat "$P/polls")
	sleep 1
	polls=$(($(cat "$P/polls") - polls))
	info "polls in 1 s: $polls"
	if [ "$polls" -ge 15 ]; then ok "the key is being read"; else bad "the key is being read" "$polls"; fi
	is "read errors" "$(cat "$P/errors")" 0
	is "bit 1 with the key released" "$(status_bit)" 2
	presses=$(cat "$P/presses")
	echo "PERSON: press the power key and keep it down, but only until the next line:"
	echo "PERSON: a hold of 2 s opens the power dialog and a long one can restart the phone."
	if wait_for_bit 0; then
		ok "bit 1 clears while the key is held"
		echo "PERSON: let go."
		wait_for_bit 2 && ok "bit 1 is back after the release" || bad "bit 1 after the release" "still clear"
		is "presses counted" "$(cat "$P/presses")" $((presses + 1))
		info "the screen followed the key: if it went off, press once more to wake it"
	else
		bad "bit 1 clears while the key is held" "no change in 30 s: this key cannot arm idle off"
	fi
	echo "failures: $failures"
	[ "$failures" = 0 ]
	exit
fi

for package in repowerd powerd lomiri-system-compositor; do
	dpkg-query -W -f='${Status}' "$package" 2>/dev/null | grep -q 'install ok' &&
		bad "no $package" "installed; it would fight for the names"
done
for file in "$B/panel" "$B/brightness" /usr/local/libexec/titan2-native/screen-powerd \
	/etc/dbus-1/system.d/titan2-screen-power.conf "$ko"; do
	[ -e "$file" ] || { bad "file $file" missing; exit 1; }
done
info "account: $(passwd -S t2-lomiri)"
# The dialog's Power off button calls logind as this user. Decide on that button from this answer.
info "CanPowerOff as t2-lomiri: $(as_user busctl --system call org.freedesktop.login1 \
	/org/freedesktop/login1 org.freedesktop.login1.Manager CanPowerOff 2>&1)"

# --- The daemon and its bus interface.
systemctl restart "$unit"
# The indicator sets its saved brightness as soon as the name appears.
sleep 1
is "service active" "$(systemctl is-active "$unit")" active
original=$(cat "$B/brightness")
parameters=$(busctl --system call $R getBrightnessParams)
case "$parameters" in
"(iiiib) 10 10 255 "*" false") ok "brightness parameters" ;;
*) bad "brightness parameters" "$parameters" ;;
esac
busctl --system call $S setUserBrightness i 128
is "setUserBrightness reaches sysfs" "$(cat "$B/brightness")" 128
busctl --system call $S setUserBrightness i "$original"
if as_user gdbus call --session --dest org.ayatana.indicator.power \
	--object-path /org/ayatana/indicator/power \
	--method org.gtk.Actions.SetState brightness '<0.5>' '{}' > /dev/null; then
	sleep 0.5
	is "the slider's action reaches sysfs" "$(cat "$B/brightness")" 132
	as_user gdbus call --session --dest org.ayatana.indicator.power \
		--object-path /org/ayatana/indicator/power --method org.gtk.Actions.SetState brightness \
		"<$(awk "BEGIN{printf \"%.8f\\n\", ($original - 10) / 245}")>" '{}' > /dev/null
	sleep 0.5
	info "brightness back at $(cat "$B/brightness"), was $original"
else
	bad "indicator's action" "ayatana-indicator-power is not on the session bus"
fi

# --- Test keys. A guard first: without the udev rule logind would power the phone off.
insmod "$ko" || { bad "test module" "insmod failed"; exit 1; }
sleep 1
power_event=$(event_of titan2-power-key-test)
other_event=$(event_of titan2-keys-test)
for event in "$power_event" "$other_event"; do
	properties=$(udevadm info "/dev/input/$event")
	if ! grep -q 'LIBINPUT_IGNORE_DEVICE=1' <<< "$properties" ||
		grep -Eq '^E: CURRENT_TAGS=.*:power-switch:' <<< "$properties"; then
		bad "udev rule on $event" "$properties"
		rmmod titan2_screen_test
		exit 1
	fi
done
ok "udev keeps the test keys from libinput and logind"
is "a reader gets events while on" "$(bytes_from "$other_event")" 96

dbus-monitor --system "type='signal',interface='com.canonical.Unity.Screen'" > "$log/system.txt" &
system_monitor=$!
as_user timeout 180 dbus-monitor --session "type='signal',interface='com.lomiri.Shell.Session'" \
	> "$log/session.txt" &
sleep 0.5

# --- Off by the key.
on_ma=$(current_ma)
frames_on=$(cat "$B/frames" 2>/dev/null)
press
sleep 1
is "key press and release: panel" "$(cat "$B/panel")" display-off
is "LEDs off" "$(cat "$B/actual_brightness")" 0
is "keyboard light off" "$(cat /sys/class/leds/titan2::kbd_backlight/brightness)" 0
info "inhibited while off: $(inhibited_names)"
inhibited=$(inhibited_names)
for name in TitanKey touchPad gpio_key-func titan2-keys-test; do
	case ",$inhibited" in *",$name,"*) ok "$name inhibited" ;; *) bad "$name inhibited" "$inhibited" ;; esac
done
case "$inhibited" in *Synaptics*) ok "touch inhibited" ;; *) bad "touch inhibited" "$inhibited" ;; esac
for name in titan2-power-key titan2-power-key-test gpio-keys; do
	case ",$inhibited" in *",$name,"*) bad "$name not inhibited" "$inhibited" ;; *) ok "$name not inhibited" ;; esac
done
is "a reader gets nothing while off" "$(bytes_from "$other_event")" 0
frames_a=$(cat "$B/frames" 2>/dev/null)
weston_a=$(cpu_ticks weston)
lomiri_a=$(cpu_ticks lomiri)
off_ma=$(current_ma)
frames_b=$(cat "$B/frames" 2>/dev/null)
[ -n "$frames_a" ] && is "no frame sent while off" "${frames_b%% *}" "${frames_a%% *}"
info "frames on, off start, off end: $frames_on / $frames_a / $frames_b"
info "CPU over 8 s while off, ticks of 800 per core: weston $(($(cpu_ticks weston) - weston_a)), lomiri $(($(cpu_ticks lomiri) - lomiri_a))"
info "battery current on $on_ma mA, off $off_ma mA, difference $((off_ma - on_ma)) mA at brightness $original"

# --- On by the key.
echo 1 > "$T/power_key"
sleep 0.5
is "press wakes" "$(cat "$B/panel")" on
echo 0 > "$T/power_key"
sleep 0.5
is "its release leaves it on" "$(cat "$B/panel")" on
is "LEDs back" "$(cat "$B/actual_brightness")" "$(cat "$B/brightness")"
is "keyboard light back" "$(cat /sys/class/leds/titan2::kbd_backlight/brightness)" 255
is "nothing inhibited" "$(inhibited_names)" ""

# --- Inactivity: the person must leave the phone alone for 12 s.
busctl --system call $S setInactivityTimeouts ii 10 5
sleep 6.5
is "dimmed after 5 s" "$(cat "$B/actual_brightness")" 10
sleep 5
is "off after 10 s" "$(cat "$B/panel")" display-off
busctl --system call $S setInactivityTimeouts ii 60 45
press
sleep 1
is "woken again" "$(cat "$B/panel")" on

# --- What Lomiri was told.
sleep 0.5
kill "$system_monitor" 2>/dev/null
is "signals: off by key, on by key, off idle, on by key" "$(states_in "$log/system.txt")" "0:2 1:2 0:1 1:2"
grep -q member=LockRequested "$log/session.txt" && ok "Lomiri asked its greeter to lock" ||
	bad "Lomiri locked" "no LockRequested on the session bus"

# --- The way back when the daemon dies.
press
sleep 1
level=$(cat "$B/brightness")
dbus-monitor --system "type='signal',interface='com.canonical.Unity.Screen'" > "$log/restart.txt" &
restart_monitor=$!
sleep 0.5
kill -9 "$(pidof -s screen-powerd)"
sleep 3
kill "$restart_monitor" 2>/dev/null
is "after kill -9: panel" "$(cat "$B/panel")" on
is "after kill -9: nothing inhibited" "$(inhibited_names)" ""
is "after kill -9: service back" "$(systemctl is-active "$unit")" active
is "after kill -9: Lomiri is told the screen is on" "$(states_in "$log/restart.txt")" "1:0"
is "after kill -9: the same brightness" "$(cat "$B/brightness")" "$level"

# --- A 2 s hold, last, as it opens Lomiri's power dialog, and only a touch can close that.
if [ -n "${SKIP_HOLD:-}" ]; then
	pkill -u t2-lomiri -x dbus-monitor
	rmmod titan2_screen_test
	echo "failures: $failures"
	[ "$failures" = 0 ]
	exit
fi
echo 1 > "$T/power_key"
sleep 2.5
is "a hold leaves the screen on" "$(cat "$B/panel")" on
echo 0 > "$T/power_key"
sleep 0.5
is "so does its release" "$(cat "$B/panel")" on
for i in 1 2 3 4 5 6 7 8 9 10; do
	grep -q member=ShutdownRequested "$log/session.txt" && break
	sleep 0.5
done
pkill -u t2-lomiri -x dbus-monitor
grep -q member=ShutdownRequested "$log/session.txt" && ok "the hold reached Lomiri: ShutdownRequested" ||
	bad "the hold reached Lomiri" "no ShutdownRequested on the session bus; see journalctl -u $unit"
# With a physical keyboard Power off has the focus (Dialogs.qml), so a key could power the phone off.
info "Lomiri now shows its power dialog: tap Cancel, and do not press Enter or Space before that"

rmmod titan2_screen_test
for parameter in polls presses errors status; do
	[ -e "/sys/module/titan2_power_key/parameters/$parameter" ] &&
		info "power key $parameter: $(cat "/sys/module/titan2_power_key/parameters/$parameter")"
done
echo "failures: $failures"
[ "$failures" = 0 ]
