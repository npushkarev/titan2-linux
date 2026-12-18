#!/usr/bin/python3 -I
"""Input-to-frame and power-key wake timing, window cadence and terminal launch, from titan2-lk-kms's
frame counter, so it works with any compositor. Injects keys into the phone's own event devices."""
import glob, os, struct, subprocess, sys, time
K = dict(META=125, W=17, A=30, ESC=1, CTRL=29, ALT=56, T=20, BACK=14, ENTER=28)
dev = [d for d in glob.glob('/sys/class/input/event*') if open(d + '/device/name').read().strip() == 'TitanKey'][0]
fd = os.open('/dev/input/' + os.path.basename(dev), os.O_WRONLY)
frames = os.open('/sys/class/backlight/titan2-front/frames', os.O_RDONLY)
def ev(t, c, v, target=None):
    now = time.time()
    os.write(fd if target is None else target, struct.pack('qqHHi', int(now), int((now % 1) * 1e6), t, c, v))
def key(c, v, target=None):
    ev(1, c, v, target); ev(0, 0, 0, target)
def tap(c, target=None):
    key(c, 1, target); time.sleep(0.03); key(c, 0, target)
def chord(*names):
    for n in names:
        key(K[n], 1); time.sleep(0.03)
    time.sleep(0.15)
    for n in reversed(names):
        key(K[n], 0); time.sleep(0.03)
def count():
    return int(os.pread(frames, 64, 0).split()[0])
def stats(v, unit='ms'):
    if not v:
        return 'none'
    v = sorted(v)
    return 'n=%d median %.1f p90 %.1f max %.1f %s' % (len(v), v[len(v) // 2], v[len(v) * 9 // 10], v[-1], unit)
what = sys.argv[1]
if what == 'launch':
    before = subprocess.run(['pgrep', '-c', '-x', 'lomiri-terminal'], capture_output=True, text=True).stdout.strip()
    t0 = time.monotonic()
    chord('CTRL', 'ALT', 'T')
    seen = None
    last, last_t, quiet_from = count(), t0, None
    while time.monotonic() - t0 < 15:
        n = count()
        now = time.monotonic()
        if n != last:
            last, last_t = n, now
        if seen is None and subprocess.run(['pgrep', '-c', '-x', 'lomiri-terminal'], capture_output=True, text=True).stdout.strip() != before:
            seen = now - t0
        if seen is not None and now - last_t > 1.5:
            break
        time.sleep(0.01)
    print('terminal: process after %.2f s, last screen change after %.2f s' % (seen or -1, last_t - t0))
elif what == 'keys':
    samples = int(sys.argv[2]) if len(sys.argv) > 2 else 24
    if not 1 <= samples <= 1000:
        raise SystemExit('choose between 1 and 1000 samples')
    v, timeouts = [], 0
    for i in range(samples):
        time.sleep(0.35)
        c = K['A'] if i % 2 == 0 else K['BACK']
        n0 = count(); t0 = time.monotonic()
        key(c, 1)
        while count() == n0 and time.monotonic() - t0 < 0.3:
            time.sleep(0.0005)
        if count() != n0:
            v.append((time.monotonic() - t0) * 1000)
        else:
            timeouts += 1
        key(c, 0)
    print('samples=%d timeouts=%d' % (samples, timeouts))
    print('key press to frame start:', stats(v))
    sys.exit(bool(timeouts))
elif what == 'wake':
    samples = int(sys.argv[2]) if len(sys.argv) > 2 else 3
    if not 1 <= samples <= 10:
        raise SystemExit('choose between 1 and 10 samples')
    power = [d for d in glob.glob('/sys/class/input/event*')
             if open(d + '/device/name').read().strip() == 'titan2-power-key']
    if len(power) != 1 or not os.path.exists(dev + '/device/inhibited'):
        raise SystemExit('the power key or keyboard inhibit state is missing')
    power_fd = os.open('/dev/input/' + os.path.basename(power[0]), os.O_WRONLY)
    brightness = '/sys/class/backlight/titan2-front/actual_brightness'
    if int(open(brightness).read()) == 0:
        raise SystemExit('start the wake test with the screen on')
    for i in range(samples):
        tap(116, power_fd)
        started = time.monotonic()
        while int(open(brightness).read()) != 0 and time.monotonic() - started < 5:
            time.sleep(0.01)
        if int(open(brightness).read()) != 0:
            raise SystemExit('the screen did not turn off')
        time.sleep(2)
        t0 = time.monotonic()
        key(116, 1, power_fd)
        bright_t = input_t = None
        released = False
        while time.monotonic() - t0 < 10 and (bright_t is None or input_t is None):
            if not released and time.monotonic() - t0 >= 0.08:
                key(116, 0, power_fd)
                released = True
            if bright_t is None and int(open(brightness).read()) > 0:
                bright_t = time.monotonic() - t0
            if input_t is None and int(open(dev + '/device/inhibited').read()) == 0:
                input_t = time.monotonic() - t0
            time.sleep(0.005)
        if not released:
            key(116, 0, power_fd)
        if bright_t is None or input_t is None:
            raise SystemExit('wake timed out: panel %s keyboard %s' % (bright_t, input_t))
        print('wake %d: panel %.1f ms, keyboard enabled %.1f ms' %
              (i + 1, bright_t * 1000, input_t * 1000))
        time.sleep(1)
elif what == 'anim':
    stamps, last = [], count()
    t_end = time.monotonic() + 9
    pid = os.fork()
    if pid == 0:
        for i in range(2):
            chord('META', 'W'); time.sleep(1.2)
            chord('ESC'); time.sleep(0.8)
        os._exit(0)
    while time.monotonic() < t_end:
        n = count()
        if n != last:
            stamps.append(time.monotonic()); last = n
        time.sleep(0.0005)
    os.waitpid(pid, 0)
    gaps = [(b - a) * 1000 for a, b in zip(stamps, stamps[1:])]
    active = [g for g in gaps if g < 100]
    one = sum(g < 22 for g in active)
    print('window animation: frames %d, in motion %s, one period %d%%' % (len(stamps), stats(active), 100 * one // max(len(active), 1)))
