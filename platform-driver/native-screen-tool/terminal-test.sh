#!/bin/bash
set -euo pipefail
umask 077
export LC_ALL=C
unit=${1:-titan2-terminal-acceptance}
results=${2:-/var/tmp/titan2-terminal-acceptance-results}
manager=${3:-user}
case "$unit" in -*|*[!A-Za-z0-9_.-]*) echo 'invalid terminal unit' >&2; exit 2 ;; esac
case "$results" in /var/tmp/titan2-terminal-acceptance-*) ;; *) echo 'invalid result directory' >&2; exit 2 ;; esac
result_base=${results##*/}
case "$result_base" in ''|*..*|*[!A-Za-z0-9_.-]*) echo 'invalid result directory' >&2; exit 2 ;; esac
[ "$results" = "/var/tmp/$result_base" ] || { echo 'invalid result directory' >&2; exit 2; }
case "$manager" in user|system) ;; *) echo 'invalid service manager' >&2; exit 2 ;; esac
[ ! -L "$results" ] || { echo 'result directory must not be a symlink' >&2; exit 2; }
[ ! -e "$results" ] || { echo 'result directory already exists' >&2; exit 2; }
serial=$(tr -d '\0' < /proc/device-tree/unihertz,reviewed-device-serial)
case "$serial" in TITAN2*) ;; *) echo 'not a Titan 2 device' >&2; exit 2 ;; esac
if [ "$manager" = user ]; then
	systemd=(runuser -u t2-lomiri -- env DBUS_SESSION_BUS_ADDRESS=unix:path=/run/user/5010/bus systemctl --user)
else
	systemd=(systemctl)
fi
tool=/usr/local/libexec/titan2-native/titan2-screen
pid=$("${systemd[@]}" show -p MainPID --value -- "$unit.service")
case "$pid" in ''|*[!0-9]*) echo 'terminal has no valid PID' >&2; exit 2 ;; esac
[ "$pid" -gt 0 ] && [ "$(readlink "/proc/$pid/exe")" = /usr/bin/lomiri-terminal-app ] || {
	echo 'the ordinary terminal is not running' >&2; exit 2;
}
grep -q '^.* /usr/lib/aarch64-linux-gnu/qt5/qml/QMLTermWidget/libqmltermwidget.so$' "/proc/$pid/maps" || {
	echo 'the terminal is not using the installed QML library' >&2; exit 2;
}
keyboard_input=
for input in /sys/class/input/input*; do
	if [ "$(cat "$input/name")" = TitanKey ]; then
		keyboard_input=$input
		break
	fi
done
[ -n "$keyboard_input" ] || { echo 'TitanKey is missing' >&2; exit 2; }
if [ "$(cat /sys/class/backlight/titan2-front/actual_brightness)" -eq 0 ]; then
	"$tool" key POWER
	sleep 2
fi
[ "$(cat /sys/class/backlight/titan2-front/actual_brightness)" -gt 0 ] && \
	[ "$(cat "$keyboard_input/inhibited")" -eq 0 ] || {
	echo 'the screen or keyboard did not wake' >&2; exit 2;
}
session=$(loginctl list-sessions --no-legend --no-pager | awk '$3 == "t2-lomiri" { print $1; exit }')
if [ -n "$session" ]; then
	loginctl unlock-session "$session"
fi
sleep 1
timeline_pid=
helper=
cleanup() {
	timeout 3 busctl --system call com.canonical.Unity.Screen /com/canonical/Unity/Screen \
		com.canonical.Unity.Screen setInactivityTimeouts ii 60 45 > /dev/null 2>&1 || :
	if [ -n "$timeline_pid" ]; then
		kill "$timeline_pid" 2>/dev/null || :
		wait "$timeline_pid" 2>/dev/null || :
	fi
	if [ -n "$helper" ]; then
		rm -f -- "$helper"
	fi
}
trap cleanup EXIT
busctl --system call com.canonical.Unity.Screen /com/canonical/Unity/Screen \
	com.canonical.Unity.Screen setInactivityTimeouts ii 3600 3550 > /dev/null
if ! mkdir -m 0700 -- "$results"; then
	echo 'result directory already exists or cannot be created exclusively' >&2
	exit 1
fi
chown t2-lomiri:t2-lomiri "$results"
install -d -m 0700 -o t2-lomiri -g t2-lomiri "$results/completion"
touch "$results/completion/titan2-tab-unique.txt" "$results/completion/titan2-tab-alpha" "$results/completion/titan2-tab-beta"
chown t2-lomiri:t2-lomiri "$results/completion/titan2-tab-unique.txt" \
	"$results/completion/titan2-tab-alpha" "$results/completion/titan2-tab-beta"
# A sourced shell function sees the preceding command's real exit status. Keeping the dollar
# expansion in this root-owned file also means the physical-key injector never types a dollar sign.
# The nonce and atomic rename reject stale or partially written status files; the terminal user
# still owns its ordinary command output, so these files are race evidence, not a security boundary.
run_nonce=$(cat /proc/sys/kernel/random/uuid)
helper=$(mktemp /var/tmp/titan2-terminal-status.XXXXXX)
cat > "$helper" <<'EOF'
titan2_terminal_status() {
	local status=$?
	local out=$1
	local tmp
	tmp=$(mktemp "$out.tmp.XXXXXX") || return 125
	printf '%s %s\n' "$status" '@NONCE@' > "$tmp" || { rm -f -- "$tmp"; return 125; }
	mv -f -- "$tmp" "$out" || { rm -f -- "$tmp"; return 125; }
	return "$status"
}
EOF
sed -i "s/@NONCE@/$run_nonce/g" "$helper"
printf 'printf 0 > %q/helper-loaded\n' "$results" >> "$helper"
chmod 0644 "$helper"
"$tool" tap 400 400
"$tool" key CTRL+C
"$tool" key CTRL+U
"$tool" type ". $helper"
"$tool" key ENTER
for _ in $(seq 1 100); do
	[ -s "$results/helper-loaded" ] && break
	sleep 0.1
done
[ -s "$results/helper-loaded" ] || { echo 'the terminal status helper did not load' >&2; exit 1; }
started_iso=$(date '+%Y-%m-%d %H:%M:%S')
frames_before=$(cut -d' ' -f1 /sys/class/backlight/titan2-front/frames)
env XDG_RUNTIME_DIR=/run/user/5010 WAYLAND_DISPLAY=titan2-lomiri-r81-host \
	timeout 900 weston-debug timeline > "$results/timeline.json" 2> "$results/timeline.stderr" &
timeline_pid=$!
failures=0
started=
pass() { printf 'PASS %s\n' "$1"; }
fail() { printf 'FAIL %s\n' "$1" >&2; failures=$((failures + 1)); }
finish_command() {
	local label=$1 expected=${2:-} timeout=${3:-120} status recorded_nonce extra valid deadline
	"$tool" key ENTER
	deadline=$((SECONDS + timeout))
	while [ ! -s "$results/$label.status" ]; do
		[ -d "/proc/$pid" ] || { fail "$label: terminal exited"; return 1; }
		[ "$SECONDS" -lt "$deadline" ] || { fail "$label: timeout"; return 1; }
		sleep 0.1
	done
	if [ -L "$results/$label.status" ] || [ ! -f "$results/$label.status" ]; then
		fail "$label: status is not a regular file"
		return 1
	fi
	IFS=' ' read -r status recorded_nonce extra < "$results/$label.status"
	case "$status" in
		[0-9]|[0-9][0-9]|1[0-9][0-9]|2[0-4][0-9]|25[0-5]) ;;
		*) fail "$label: invalid exit status"; return 1 ;;
	esac
	if [ "$recorded_nonce" != "$run_nonce" ] || [ -n "$extra" ]; then
		fail "$label: stale or malformed status"
		return 1
	fi
	valid=0
	if [ "$status" = 0 ]; then
		pass "$label: input and command $((($(date +%s%N) - started) / 1000000)) ms"
	else
		fail "$label: exit $status"
		valid=1
	fi
	if [ -n "$expected" ]; then
		if [ -f "$results/$label.hash" ] && [ "$(cut -d' ' -f1 "$results/$label.hash")" = "$expected" ]; then
			pass "$label: exact output hash"
		else
			fail "$label: output hash differs"
			valid=1
		fi
	fi
	return "$valid"
}
run_command() {
	local label=$1 command=$2 expected=${3:-} timeout=${4:-120}
	if [ -e "$results/$label.status" ] || [ -L "$results/$label.status" ]; then
		fail "$label: status already exists"
		return 1
	fi
	started=$(date +%s%N)
	if ! "$tool" type "( set -e
$command
)
titan2_terminal_status $results/$label.status"; then
		fail "$label: could not inject the command"
		return 1
	fi
	finish_command "$label" "$expected" "$timeout"
}
bash_count() { pgrep -P "$pid" -x bash | wc -l; }
wait_bash_count() {
	local expected=$1
	for _ in $(seq 1 100); do
		[ "$(bash_count)" -eq "$expected" ] && return 0
		sleep 0.1
	done
	return 1
}
finish() {
	printf 'failures: %s\n' "$failures"
	exit "$failures"
}

run_command short "printf titan2-console-ok > $results/short.out
sha256sum $results/short.out > $results/short.hash" "$(printf titan2-console-ok | sha256sum | cut -d' ' -f1)" || finish
special='abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789 ()-_/:@*#+!.,?'
run_command characters "printf '$special' > $results/characters.out
printf \"'\" >> $results/characters.out
printf '\"' >> $results/characters.out
sha256sum $results/characters.out > $results/characters.hash" \
	"$({ printf %s "$special"; printf "'"; printf '"'; } | sha256sum | cut -d' ' -f1)" || finish
run_command quotes "printf \"'\" > $results/quotes.out
sha256sum $results/quotes.out > $results/quotes.hash" "$(printf %s "'" | sha256sum | cut -d' ' -f1)" || finish
long_text=$(printf 'abcdefghijklmnopqrstuvwxyz0123456789%.0s' {1..16})
run_command long-input "printf '$long_text' > $results/long-input.out
sha256sum $results/long-input.out > $results/long-input.hash" \
	"$(printf %s "$long_text" | sha256sum | cut -d' ' -f1)" 180 || finish

"$tool" type "ls $results/completion/titan2-tab-"
"$tool" key TAB
"$tool" key TAB
sleep 1
"$tool" shot "$results/tab-list.png"
"$tool" key CTRL+U
run_command double-tab "printf titan2-double-tab-ok > $results/double-tab.out
sha256sum $results/double-tab.out > $results/double-tab.hash" \
	"$(printf titan2-double-tab-ok | sha256sum | cut -d' ' -f1)" || finish
started=$(date +%s%N)
"$tool" type "( set -e
sha256sum $results/completion/titan2-tab-uni"
"$tool" key TAB
"$tool" type " > $results/tab-completion.hash
)
titan2_terminal_status $results/tab-completion.status"
finish_command tab-completion "$(sha256sum "$results/completion/titan2-tab-unique.txt" | cut -d' ' -f1)" || finish

run_command long-output 'seq 1 100000' '' 180 || finish
sleep 2
"$tool" shot "$results/long-output.png"
run_command long-output-hash "seq 1 100000 > $results/long-output.out
sha256sum $results/long-output.out > $results/long-output-hash.hash" \
	"$(seq 1 100000 | sha256sum | cut -d' ' -f1)" 180 || finish

initial_tabs=$(bash_count)
[ "$initial_tabs" -eq 1 ] || { fail "unexpected initial tab count $initial_tabs"; finish; }
"$tool" key CTRL+SHIFT+T
if wait_bash_count 2; then pass 'new terminal tab'; else fail 'new terminal tab'; finish; fi
"$tool" tap 1070 35
sleep 0.5
"$tool" tap 350 35
sleep 0.5
"$tool" shot "$results/tabs.png"
pass 'tab switching by touch'
"$tool" key CTRL+SHIFT+W
if wait_bash_count 1; then pass 'close terminal tab'; else fail 'close terminal tab'; finish; fi

if /usr/local/libexec/titan2-native/flip-bench.py keys 96 > "$results/input-latency.txt"; then
	pass '96 key-to-frame measurements'
else
	fail 'key-to-frame measurement timeout'
fi
"$tool" type exit
"$tool" key ENTER
for _ in $(seq 1 100); do
	"${systemd[@]}" is-active --quiet -- "$unit.service" || break
	sleep 0.1
done
if "${systemd[@]}" is-active --quiet -- "$unit.service"; then
	fail 'ordinary shell exit left the terminal running'
	finish
fi
result=$("${systemd[@]}" show -p Result --value -- "$unit.service")
[ "$result" = success ] && pass 'ordinary shell exit and terminal shutdown' || fail "terminal result $result"
journal_log=$results/journal-since-start.log
if ! journalctl --since "$started_iso" --no-pager > "$journal_log"; then
	fail 'could not read the new journal'
elif grep -Eq 'munmap_chunk|pure virtual|EGL_BAD_ALLOC|Failed to lock front buffer|CREATE_DUMB failed|Kernel panic|BUG:|Oops' "$journal_log"; then
	fail 'terminal or kernel failure in the new journal'
else
	grep_status=$?
	if [ "$grep_status" -eq 1 ]; then
		pass 'no terminal or kernel failure in the new journal'
	else
		fail 'could not search the new journal'
	fi
fi
frames_after=$(cut -d' ' -f1 /sys/class/backlight/titan2-front/frames)
printf 'INFO display frames advanced: %s\n' "$((frames_after - frames_before))"
finish
