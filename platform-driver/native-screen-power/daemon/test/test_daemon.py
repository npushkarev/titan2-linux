#!/usr/bin/env python3
# Host test of screen-powerd: the real binary and a real dbus-daemon with the phone's bus policy,
# in the arm64 builder image. Input devices are FIFOs and the sysfs tree is plain files, so this
# shows the daemon's logic and its bus interface, not the kernel or the phone.
import os, re, select, signal, struct, subprocess, sys, time

ROOT = '/t/root'
BUS = 'unix:path=/t/system_bus'
SESSION_BUS = f'unix:path={ROOT}/run/user/4242/bus'
# The session bus admits only its owner, so it runs as the phone's does: not as root.
AS_SESSION_USER = ['setpriv', '--reuid=4242', '--regid=4242', '--clear-groups']
ENV = dict(os.environ, DBUS_SYSTEM_BUS_ADDRESS=BUS, LD_LIBRARY_PATH='/debs/usr/lib/aarch64-linux-gnu',
           TITAN2_SCREEN_ROOT=ROOT)
DBUS_BIN = '/debs/usr/bin/'
SCREEN = ('com.canonical.Unity.Screen', '/com/canonical/Unity/Screen')
REPOWERD = ('com.lomiri.Repowerd', '/com/lomiri/Repowerd')
EV_KEY, KEY_POWER, KEY_A = 1, 116, 30
failures = 0


def check(name, ok, detail=''):
    global failures
    print(('ok   ' if ok else 'FAIL ') + name + (' ' + str(detail) if detail and not ok else ''))
    failures += not ok


def write(path, text):
    os.makedirs(os.path.dirname(path), exist_ok=True)
    with open(path, 'w') as f:
        f.write(text)


def read(path):
    with open(path) as f:
        return f.read().strip()


class Device:
    def __init__(self, number, name):
        self.sys = f'{ROOT}/sys/class/input/event{number}/device'
        write(f'{self.sys}/name', name + '\n')
        write(f'{self.sys}/inhibited', '0')
        self.node = f'{ROOT}/dev/input/event{number}'
        os.mkfifo(self.node)
        self.fd = os.open(self.node, os.O_RDWR)  # held open so that the reader sees no hangup

    def event(self, code, value):
        os.write(self.fd, struct.pack('qqHHi', 0, 0, EV_KEY, code, value))
        os.write(self.fd, struct.pack('qqHHi', 0, 0, 0, 0, 0))

    def inhibited(self):
        return read(f'{self.sys}/inhibited')

    def unplug(self):
        os.unlink(self.node)
        os.close(self.fd)


def call(target, member, *args, user=None, reply=True):
    command = [DBUS_BIN + 'dbus-send', '--system', '--dest=' + target[0]]
    if reply:
        command.append('--print-reply')
    command += [target[1], target[0] + '.' + member] + list(args)
    if user is not None:
        command = ['setpriv', f'--reuid={user}', '--clear-groups'] + command
    run = subprocess.run(command, env=ENV, capture_output=True, text=True, timeout=10)
    return run.stdout + run.stderr


class Lines:
    """Non-blocking line reader for a child's stdout."""

    def __init__(self, process):
        self.fd, self.lines, self.buffer = process.stdout.fileno(), [], ''
        os.set_blocking(self.fd, False)

    def drain(self):
        while True:
            try:
                data = os.read(self.fd, 65536)
            except BlockingIOError:
                break
            if not data:
                break
            self.buffer += data.decode()
        while '\n' in self.buffer:
            line, self.buffer = self.buffer.split('\n', 1)
            self.lines.append(line)

    def wait_for(self, pattern, timeout=5):
        end = time.time() + timeout
        while time.time() < end:
            self.drain()
            for i, line in enumerate(self.lines):
                if re.search(pattern, line):
                    del self.lines[: i + 1]
                    return True
            time.sleep(0.02)
        return False


def wait_until(test, timeout=5):
    end = time.time() + timeout
    while time.time() < end:
        if test():
            return True
        time.sleep(0.02)
    return test()


def start_daemon(*args):
    process = subprocess.Popen([DAEMON, *args], env=ENV, stdout=subprocess.PIPE, stderr=subprocess.STDOUT)
    log = Lines(process)
    if not wait_until(lambda: 'com.canonical.Unity.Screen' in call(
            ('org.freedesktop.DBus', '/org/freedesktop/DBus'), 'ListNames')):
        sys.exit('daemon did not get its names')
    check('a start tells Lomiri the screen is on', next_signal('state', 1, 0))
    check('a start turns the keyboard light on', keyboard_light() == '255', keyboard_light())
    return process, log


def stop_daemon(process):
    check('the daemon was still running', process.poll() is None)
    process.kill()
    process.wait()


def press_and_release(device=None):
    device = device or key
    device.event(KEY_POWER, 1)
    device.event(KEY_POWER, 0)


def params():
    return call(REPOWERD, 'getBrightnessParams', user=65534)


def has_default(text, level):
    return re.search(r'struct \{\s+int32 10\s+int32 10\s+int32 255\s+int32 %d\s+boolean false' % level, text)


DAEMON = sys.argv[1]
os.makedirs(f'{ROOT}/run/user/4242', exist_ok=True)
os.chown(f'{ROOT}/run/user/4242', 4242, 4242)
os.chmod('/t', 0o755)
os.chmod(ROOT, 0o755)
for path in ('panel', 'brightness', 'max_brightness'):
    write(f'{ROOT}/sys/class/backlight/titan2-front/{path}', {'panel': 'on', 'brightness': '230',
                                                              'max_brightness': '255'}[path])
os.makedirs(f'{ROOT}/dev/input', exist_ok=True)
write(f'{ROOT}/sys/class/leds/titan2::kbd_backlight/brightness', '0')
panel = lambda: read(f'{ROOT}/sys/class/backlight/titan2-front/panel')
keyboard_light = lambda: read(f'{ROOT}/sys/class/leds/titan2::kbd_backlight/brightness')
brightness = lambda: read(f'{ROOT}/sys/class/backlight/titan2-front/brightness')

bus = subprocess.Popen([DBUS_BIN + 'dbus-daemon', '--nofork', '--nopidfile',
                        '--config-file=/src/daemon/test/system-bus.conf'], env=ENV)
session = subprocess.Popen(AS_SESSION_USER + [DBUS_BIN + 'dbus-daemon', '--nofork', '--nopidfile',
                                              '--config-file=/src/daemon/test/session-bus.conf'], env=ENV)
time.sleep(0.3)
shell = subprocess.Popen(AS_SESSION_USER + ['/out/fake-shell', SESSION_BUS], stdout=subprocess.PIPE, env=ENV)
shell_log = Lines(shell)
check('fake shell up', shell_log.wait_for('ready'))
out = subprocess.run([DBUS_BIN + 'dbus-send', '--print-reply', '--bus=' + SESSION_BUS, '--dest=com.lomiri.Shell',
                      '/com/lomiri/Shell/Session', 'com.lomiri.Shell.Session.RequestShutdown'],
                     env=ENV, capture_output=True, text=True, timeout=30)
check('the session bus refuses root', out.returncode != 0 and not shell_log.wait_for('RequestShutdown', 0.3), out.stdout)
signals = subprocess.Popen([DBUS_BIN + 'dbus-monitor', '--system',
                            "type='signal',interface='com.canonical.Unity.Screen'",
                            "type='signal',interface='com.lomiri.Repowerd'"],
                           env=ENV, stdout=subprocess.PIPE)
signal_log = Lines(signals)
time.sleep(0.2)


def next_signal(member, state=None, reason=None, timeout=8):
    end = time.time() + timeout
    while time.time() < end:
        signal_log.drain()
        text = '\n'.join(signal_log.lines)
        if member == 'Wakeup':
            if re.search(r'member=Wakeup', text):
                signal_log.lines.clear()
                return True
        else:
            match = re.search(r'member=DisplayPowerStateChange\n\s+int32 (\d+)\n\s+int32 (\d+)', text)
            if match:
                signal_log.lines = text[match.end():].split('\n')
                return int(match[1]) == state and int(match[2]) == reason
        time.sleep(0.02)
    return False


# --- no power key: inactivity must not turn the screen off or dim it.
touch = Device(1, 'Synaptics s3706')
keyboard = Device(2, 'TitanKey')
swipes = Device(3, 'touchPad')
daemon, log = start_daemon()
call(SCREEN, 'setInactivityTimeouts', 'int32:1', 'int32:-1')
check('no power key, stays on', log.wait_for('no working power key') and panel() == 'on')
call(SCREEN, 'setUserBrightness', 'int32:128')
call(SCREEN, 'setInactivityTimeouts', 'int32:3', 'int32:1')
check('no power key, never dims', not wait_until(lambda: brightness() != '128' or panel() != 'on', 5), brightness())
stop_daemon(daemon)

# --- with one.
key = Device(0, 'titan2-power-key')
volume = Device(4, 'gpio-keys')
daemon, log = start_daemon()
wait_until(lambda: (log.drain(), len(log.lines))[1] >= 5)
seen = '\n'.join(log.lines)
check('all devices seen', all(p in seen for p in ('event0: titan2-power-key, stays on', 'event1: Synaptics',
                                                  'event2: TitanKey', 'event3: touchPad',
                                                  'event4: gpio-keys, stays on')), seen)

# With --key-proven the real key arms inactivity from the start, and a key of another name does not.
stop_daemon(daemon)
daemon, log = start_daemon('--key-proven')
wait_until(lambda: (log.drain(), len(log.lines))[1] >= 5)
call(SCREEN, 'setInactivityTimeouts', 'int32:2', 'int32:1')
check('--key-proven: it dims with no press', wait_until(lambda: brightness() == '10', 3.5), brightness())
check('--key-proven: it goes off with no press', wait_until(lambda: panel() == 'off', 3.5), panel())
check('the keyboard light goes off with the screen', keyboard_light() == '0', keyboard_light())
next_signal('state', 0, 1)
press_and_release()
check('--key-proven: the key wakes it', wait_until(lambda: panel() == 'on'), panel())
check('the keyboard light comes on with the screen', wait_until(lambda: keyboard_light() == '255'), keyboard_light())
next_signal('state', 1, 2)
call(SCREEN, 'setInactivityTimeouts', 'int32:600', 'int32:0')
call(SCREEN, 'setUserBrightness', 'int32:128')
stop_daemon(daemon)
daemon, log = start_daemon()
wait_until(lambda: (log.drain(), len(log.lines))[1] >= 5)

# A key that has not delivered a press arms nothing.
log.lines.clear()
call(SCREEN, 'setInactivityTimeouts', 'int32:2', 'int32:1')
check('before the first press nothing dims or goes off',
      not wait_until(lambda: brightness() != '128' or panel() != 'on', 3.5), brightness())
check('and the log says why', log.wait_for('no working power key', 0.5))
call(SCREEN, 'setInactivityTimeouts', 'int32:600', 'int32:0')

out = params()
check('getBrightnessParams as a plain user, with the saved level as default', has_default(out, 128), out)
call(SCREEN, 'setUserBrightness', 'int32:140', user=65534)
check('setUserBrightness', brightness() == '140', brightness())
call(SCREEN, 'setUserBrightness', 'int32:0')
check('brightness 0 is clamped', brightness() == '10', brightness())
call(SCREEN, 'setUserBrightness', 'int32:999')
check('brightness is capped', brightness() == '255', brightness())
call(SCREEN, 'setUserBrightness', 'int32:128')

key.event(KEY_POWER, 1)
check('press with the screen on changes nothing yet', not wait_until(lambda: panel() != 'on', 0.3))
key.event(KEY_POWER, 0)
check('release turns it off', wait_until(lambda: panel() == 'off'))
check('signal off, power key', next_signal('state', 0, 2))
check('touch, keyboard, swipes inhibited',
      [d.inhibited() for d in (touch, keyboard, swipes)] == ['1', '1', '1'])
check('power and volume keys not inhibited', [key.inhibited(), volume.inhibited()] == ['0', '0'])

volume.event(115, 1)
volume.event(115, 0)
check('volume key does not wake', not wait_until(lambda: panel() != 'off', 0.3))
new = Device(5, 'late device')
check('a device that appears while dark is inhibited', wait_until(lambda: new.inhibited() == '1'))
call(SCREEN, 'setUserBrightness', 'int32:77')
check('brightness set while dark is stored', brightness() == '77', brightness())

key.event(KEY_POWER, 1)
check('press wakes at once', wait_until(lambda: panel() == 'on'))
check('signal on, power key', next_signal('state', 1, 2))
check('input let go', [d.inhibited() for d in (touch, keyboard, swipes, new)] == ['0'] * 4)
key.event(KEY_POWER, 0)
check('release of the waking press stays on', not wait_until(lambda: panel() != 'on', 0.3))

key.event(KEY_POWER, 1)
check('2 s hold asks for the power dialog', shell_log.wait_for('RequestShutdown', 3))
key.event(KEY_POWER, 0)
check('release after the hold stays on', not wait_until(lambda: panel() != 'on', 0.3))
check('a call that went through logs no failure', not log.wait_for('power dialog', 0.1))

# --- inactivity.
call(SCREEN, 'setUserBrightness', 'int32:128')
call(SCREEN, 'setInactivityTimeouts', 'int32:3', 'int32:1')
keyboard.event(KEY_A, 1)
keyboard.event(KEY_A, 0)
check('dims after 1 s', wait_until(lambda: brightness() == '10', 2.5))
keyboard.event(KEY_A, 1)
keyboard.event(KEY_A, 0)
check('activity restores it', wait_until(lambda: brightness() == '128', 1))
t0 = time.time()
check('dims again', wait_until(lambda: brightness() == '10', 2.5))
check('off after 3 s', wait_until(lambda: panel() == 'off', 3))
check('signal off, inactivity', next_signal('state', 0, 1))
check('next wake has the full level', brightness() == '128', brightness())

out = call(SCREEN, 'setScreenPowerMode', 'string:on', 'int32:0')
check('other reasons do not switch', 'boolean false' in out and panel() == 'off', out)
out = call(SCREEN, 'setScreenPowerMode', 'string:on', 'int32:4')
check('notification wakes', 'boolean true' in out and panel() == 'on', out)
check('signal on, notification', next_signal('state', 1, 4))
check('notification holds past the normal timeout', not wait_until(lambda: panel() != 'on', 3.5))
call(SCREEN, 'setScreenPowerMode', 'string:off', 'int32:4')
check('off 5 s after the notification', wait_until(lambda: panel() == 'off', 6.5))
check('signal off after notification', next_signal('state', 0, 1))

call(SCREEN, 'setInactivityTimeouts', 'int32:2', 'int32:0')
holder = subprocess.Popen(['/out/fake-shell', 'keep'], env=ENV, stdin=subprocess.PIPE, stdout=subprocess.PIPE)
holder_log = Lines(holder)
check('keepDisplayOn answers', holder_log.wait_for('kept'))
check('keepDisplayOn wakes', panel() == 'on')
check('signal on, unknown', next_signal('state', 1, 0))
check('a held request stops inactivity', not wait_until(lambda: panel() != 'on', 3))
holder.stdin.write(b'remove\n')
holder.stdin.flush()
check('removeDisplayOnRequest answers', holder_log.wait_for('removed'))
check('after removal inactivity counts again', wait_until(lambda: panel() == 'off', 4))
next_signal('state', 0, 1)
holder.stdin.close()
holder.wait()
holder = subprocess.Popen(['/out/fake-shell', 'keep'], env=ENV, stdin=subprocess.PIPE, stdout=subprocess.PIPE)
check('held again', Lines(holder).wait_for('kept') and panel() == 'on')
next_signal('state', 1, 0)
check('still held', not wait_until(lambda: panel() != 'on', 3))
holder.kill()
holder.wait()
check('a client that dies lets go', wait_until(lambda: panel() == 'off', 4))
next_signal('state', 0, 1)
out = call(SCREEN, 'keepDisplayOn')
check('dbus-send\'s own request ends with it', wait_until(lambda: panel() == 'off', 4))
next_signal('state', 1, 0)
next_signal('state', 0, 1)

key.event(KEY_POWER, 1)
key.event(KEY_POWER, 0)
wait_until(lambda: panel() == 'on')
next_signal('state', 1, 2)
call(SCREEN, 'setInactivityTimeouts', 'int32:0', 'int32:0')
check('timeout 0 is never', not wait_until(lambda: panel() != 'on', 1.5))

out = call(REPOWERD, 'requestSysState', 'string:active', 'int32:1', user=65534)
check('requestSysState gives a cookie', 'string "' in out, out)
check('clearSysState answers', 'Error' not in call(REPOWERD, 'clearSysState', 'string:1', user=65534))
check('requestSysState refuses another state',
      'Invalid state' in call(REPOWERD, 'requestSysState', 'string:x', 'int32:2'))
out = call(REPOWERD, 'requestWakeup', 'string:t', f'uint64:{int(time.time()) + 600}')
cookie = re.search(r'string "(\d+)"', out)[1]
check('clearWakeup answers', 'Error' not in call(REPOWERD, 'clearWakeup', f'string:{cookie}'))
call(REPOWERD, 'requestWakeup', 'string:t', f'uint64:{int(time.time()) + 1}')
check('Wakeup signal at its time', next_signal('Wakeup', timeout=4))
out = call(SCREEN, 'getDoubleTapToWakeSupported', user=65534)
check('double tap is not supported', 'boolean false' in out, out)
for member, argument in (('userAutobrightnessEnable', 'boolean:false'),
                         ('setDoubleTapToWakeEnabled', 'boolean:false')):
    check(member, 'Error' not in call(SCREEN, member, argument, user=65534))
out = subprocess.run([DBUS_BIN + 'dbus-send', '--system', '--print-reply', '--dest=' + SCREEN[0], SCREEN[1],
                      'org.freedesktop.DBus.Introspectable.Introspect'], env=ENV, capture_output=True, text=True).stdout
check('introspection names the signal', 'DisplayPowerStateChange' in out)
out = subprocess.run(['setpriv', '--reuid=65534', '--clear-groups', DBUS_BIN + 'dbus-send', '--system', '--print-reply',
                      '--dest=' + REPOWERD[0], REPOWERD[1], 'org.freedesktop.DBus.Properties.GetAll',
                      'string:com.lomiri.Repowerd'], env=ENV, capture_output=True, text=True)
check('the indicator proxy\'s GetAll answers', 'Error' not in out.stdout + out.stderr, out.stderr)

errors = f'{ROOT}/sys/module/titan2_power_key/parameters/errors'
write(errors, '3\n')
call(SCREEN, 'setInactivityTimeouts', 'int32:1', 'int32:0')
check('a failing key module counts as no key', log.wait_for('no working power key') and panel() == 'on')
os.unlink(errors)
call(SCREEN, 'setInactivityTimeouts', 'int32:600', 'int32:0')
press_and_release()
check('power key still turns off', wait_until(lambda: panel() == 'off'))
next_signal('state', 0, 2)

# --- while off the key is checked every few seconds.
check('a key that keeps working leaves it off', not wait_until(lambda: panel() != 'off', 5.5))
write(errors, '3\n')
check('a key that starts failing wakes the screen', wait_until(lambda: panel() == 'on', 6))
check('signal on, unknown, after the failure', next_signal('state', 1, 0))
check('input let go after that wake', [d.inhibited() for d in (touch, keyboard, swipes, new)] == ['0'] * 4)
press_and_release()
check('a press still turns off a failing key', wait_until(lambda: panel() == 'off'))
next_signal('state', 0, 2)
volume.event(115, 1)
volume.event(115, 0)
check('a volume key wakes while the key is not working', wait_until(lambda: panel() == 'on', 1))
check('signal on, unknown, by the volume key', next_signal('state', 1, 0))
os.unlink(errors)

press_and_release()
check('off before a restart', wait_until(lambda: panel() == 'off'))
next_signal('state', 0, 2)
stop_daemon(daemon)
daemon, log = start_daemon()
check('a restart turns the screen on', panel() == 'on')
check('and lets input go', [d.inhibited() for d in (touch, keyboard, swipes, new)] == ['0'] * 4)

# --- a press proves only the key it came from, and only while that key is there.
call(SCREEN, 'setInactivityTimeouts', 'int32:1', 'int32:0')
check('after a restart a new press is needed', not wait_until(lambda: panel() != 'on', 2.5))
call(SCREEN, 'setInactivityTimeouts', 'int32:600', 'int32:0')
second_key = Device(6, 'titan2-power-key-test')
check('second key seen', log.wait_for('event6: titan2-power-key-test, stays on'))
press_and_release(second_key)
check('the second key turns off', wait_until(lambda: panel() == 'off'))
next_signal('state', 0, 2)
second_key.unplug()
check('the screen wakes when the only key that worked goes away', wait_until(lambda: panel() == 'on', 1))
check('signal on, unknown, for that', next_signal('state', 1, 0))
press_and_release()
check('off by the first key', wait_until(lambda: panel() == 'off'))
next_signal('state', 0, 2)
third_key = Device(7, 'titan2-power-key-test')
check('third key seen', log.wait_for('event7: titan2-power-key-test, stays on'))
third_key.unplug()
check('a key that goes away leaves it off while another works', not wait_until(lambda: panel() != 'off', 0.5))
key.event(KEY_POWER, 1)
check('and that one wakes it', wait_until(lambda: panel() == 'on'))
next_signal('state', 1, 2)
key.event(KEY_POWER, 0)

# --- the user's level survives a restart while dimmed.
call(SCREEN, 'setUserBrightness', 'int32:77')
call(SCREEN, 'setInactivityTimeouts', 'int32:600', 'int32:1')
keyboard.event(KEY_A, 1)
keyboard.event(KEY_A, 0)
check('dimmed before the restart', wait_until(lambda: brightness() == '10', 2.5), brightness())
stop_daemon(daemon)
# ExecStopPost's script, with its paths under the test root.
write(f'{ROOT}/sys/class/input/input0/inhibited', '1')
write(f'{ROOT}/sys/class/backlight/titan2-front/panel', 'off')
with open('/role/screen-on') as f:
    script = f.read().replace('/sys/', ROOT + '/sys/').replace('/run/', ROOT + '/run/')
run = subprocess.run(['sh', '-c', script], capture_output=True, text=True)
check('screen-on has no errors', run.returncode == 0 and not run.stderr, run.stderr)
with open(f'{ROOT}/sys/class/backlight/titan2-front/brightness') as f:
    text = f.read()
check('screen-on restores the level, with no padding', text == '77\n', repr(text))
check('screen-on: panel and input', panel() == 'on' and read(f'{ROOT}/sys/class/input/input0/inhibited') == '0')
write(f'{ROOT}/sys/class/backlight/titan2-front/brightness', '10')
daemon, log = start_daemon()
check('a restart while dimmed goes back to the user level', brightness() == '77', brightness())
out = params()
check('and offers it as the default', has_default(out, 77), out)
call(SCREEN, 'setInactivityTimeouts', 'int32:600', 'int32:0')

# --- the power dialog when the session bus does not cooperate.
def hold_starts():
    key.event(KEY_POWER, 1)
    time.sleep(2.3)


os.kill(session.pid, signal.SIGSTOP)
hold_starts()
begin = time.time()
out = params()
check('a stalled session bus does not hold up the main loop', has_default(out, 77) and time.time() - begin < 1, out)
key.event(KEY_POWER, 0)
check('and the release is handled', not wait_until(lambda: panel() != 'on', 0.3))
check('a call with no answer is logged', log.wait_for('power dialog: no answer', 6))

hold_starts()
daemon.kill()
daemon.wait()
key.event(KEY_POWER, 0)
names = ('org.freedesktop.DBus', '/org/freedesktop/DBus')
check('a child in a stalled call does not keep the bus names',
      wait_until(lambda: 'com.canonical.Unity.Screen' not in call(names, 'ListNames'), 1))
os.kill(session.pid, signal.SIGCONT)
time.sleep(0.5)
shell_log.drain()
shell_log.lines.clear()
daemon, log = start_daemon()
key.event(KEY_POWER, 1)
check('after the stall the call goes through again', shell_log.wait_for('RequestShutdown', 3))
key.event(KEY_POWER, 0)

shell.kill()
shell.wait()
hold_starts()
check('a call with nobody on the bus is logged', log.wait_for('power dialog: ', 2))
key.event(KEY_POWER, 0)
session.kill()
session.wait()
hold_starts()
check('a session bus that is gone is logged', log.wait_for('power dialog: ', 2))
key.event(KEY_POWER, 0)
check('no child is left behind', wait_until(lambda: not subprocess.run(
    ['ps', '--ppid', str(daemon.pid), '-o', 'pid='], capture_output=True, text=True).stdout.strip(), 1))
stop_daemon(daemon)
bus.kill()
signals.kill()
print('failures:', failures)
sys.exit(1 if failures else 0)
