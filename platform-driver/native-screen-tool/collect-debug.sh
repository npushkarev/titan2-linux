#!/bin/bash
# Capture graphics and input metadata without raw key-event logging. Full journals and process
# metadata can contain sensitive runtime data; keep this root-only capture outside Git.
set -euo pipefail
umask 077
seconds=${1:-8}
case "$seconds" in
	''|*[!0-9]*) echo 'seconds must be an integer from 1 to 60' >&2; exit 2 ;;
esac
if [ "$seconds" -lt 1 ] || [ "$seconds" -gt 60 ]; then
	echo 'seconds must be an integer from 1 to 60' >&2
	exit 2
fi
serial=$(tr -d '\0' < /proc/device-tree/unihertz,reviewed-device-serial)
case "$serial" in
	TITAN2*) ;;
	*) echo 'not a Titan 2 device' >&2; exit 2 ;;
esac
base=/var/tmp/titan2-graphics-debug
if [ "$(id -u)" -ne 0 ]; then
	echo 'diagnostic capture must run as root' >&2
	exit 2
fi
if [ -L "$base" ]; then
	echo 'diagnostic directory must not be a symlink' >&2
	exit 2
fi
if [ -e "$base" ]; then
	[ -d "$base" ] && [ "$(stat -c %u -- "$base")" -eq 0 ] || {
		echo 'diagnostic directory must be root-owned' >&2
		exit 2
	}
else
	install -d -m 0700 -o root -g root "$base"
fi
chmod 700 "$base"
out=$(mktemp -d "$base/capture.XXXXXX")
date -Ins > "$out/started.txt"
dmesg > "$out/dmesg.log"
dmesg --level=emerg,alert,crit,err,warn > "$out/kernel-warnings.log"
journalctl -b --no-pager -o short-precise > "$out/journal.log"
journalctl --list-boots --no-pager > "$out/boots.txt"
journalctl -b -1 --no-pager -o short-precise > "$out/previous-journal.log" || true
systemd-analyze time > "$out/boot-time.txt" 2>&1 || true
systemd-analyze blame --no-pager > "$out/boot-blame.txt" 2>&1 || true
ps -eLo pid,ppid,tid,stat,etime,time,wchan:32,comm --sort=-pcpu > "$out/processes.txt"
for pid in $(pidof weston lomiri lomiri-terminal); do
	echo "PID=$pid"
	cat "/proc/$pid/wchan"
	cat "/proc/$pid/stack"
done > "$out/stacks.txt"
for device in /sys/class/input/input*; do
	printf '%s ' "$(cat "$device/name")"
	cat "$device/inhibited"
done > "$out/input-state.txt"
cat /proc/meminfo > "$out/meminfo.txt"
cat /proc/interrupts > "$out/interrupts.txt"
cat /sys/class/backlight/titan2-front/panel /sys/class/backlight/titan2-front/actual_brightness \
	/sys/class/backlight/titan2-front/frames > "$out/panel.txt"
cat /sys/kernel/debug/dri/0/framebuffer /sys/kernel/debug/dri/0/clients \
	/sys/kernel/debug/dri/1/clients > "$out/drm.txt"
cat /sys/kernel/debug/dma_buf/bufinfo > "$out/dma-buf.txt"
cat /sys/kernel/debug/dri/128/gpuvas > "$out/gpuvas.txt"
if [ -e /home/t2-lomiri/.local/state/titan2-lomiri-r81/weston-drm.log ]; then
	cp /home/t2-lomiri/.local/state/titan2-lomiri-r81/weston-drm.log "$out/weston.log"
fi
vmstat 1 3 > "$out/vmstat.txt"
if [ -e /run/user/5010/titan2-lomiri-r81-host ]; then
	rc=0
	env XDG_RUNTIME_DIR=/run/user/5010 WAYLAND_DISPLAY=titan2-lomiri-r81-host \
		timeout "${seconds}s" weston-debug timeline > "$out/timeline.json" || rc=$?
	[ "$rc" -eq 124 ]
fi
date -Ins > "$out/finished.txt"
archive="$base/$(basename "$out").tar.gz"
tar -czf "$archive" -C "$out" .
sha256sum "$archive"
printf '%s\n' "$archive"
