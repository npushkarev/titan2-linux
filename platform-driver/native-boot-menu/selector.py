"""Connect the touch and serial selectors to one native handoff or one recovery action."""
import fcntl
import os
import subprocess
import sys
import time
import termios
import tty

sys.path.insert(0, '/r89')

import menu
import reboot_mode
import recovery

EXPECTED_RELEASE = '7.2.0-native-t2-vt-no-binder-native-front-r89'
EXPECTED_SERIAL = os.environ.get('TITAN2_DEVICE_SERIAL', '').encode() + b'\0'
EXPECTED_SERIAL_PREFIX = b'TITAN2'
SERIAL_NODE = '/sys/firmware/devicetree/base/unihertz,reviewed-device-serial'


def enter(fd, native, libc=None):
    """Execute native once on Enter/timeout/EOF; Fastboot only on an explicit f/F."""
    action = menu.serve(fd)
    if action == menu.NATIVE:
        return native()
    if action == menu.FASTBOOT:
        return reboot_mode.enter_fastboot(libc)
    raise AssertionError(f'unknown boot action: {action}')


def _exec_native():
    os.execv('/usr/bin/python3.12', ['python3.12', '-I', '-B', '/r89/early.py', ''])


def _read_serial():
    fd = os.open(SERIAL_NODE, os.O_RDONLY | os.O_NOFOLLOW | os.O_CLOEXEC)
    try:
        return os.read(fd, 128)
    finally:
        os.close(fd)


SPLIT_COMMAND = b'titan2-split-disk-yes'
ANDROID_COMMAND = b'titan2-android-yes'
SERIAL_NOTE = '/run/selector-serial'


def _prefer_big_cores():
    """Migrate onto fast Cortex-A78 cores when online; menu-display inherits affinity."""
    try:
        os.sched_setaffinity(0, {4, 5, 6, 7})
    except (AttributeError, OSError):
        pass


def touch_or_serial(start=None, open_serial=None, sleep=time.sleep):
    """Show the touch menu; two exact commands on the USB serial port select the split or Android.

    The commands exist so that the owner's computer can do what the confirmed
    buttons do without a finger on the screen.  Nothing else is accepted from the port here.
    Other bytes (a modem prober on the computer) may surround the command.
    """
    process = (start or (lambda: subprocess.Popen(['/r89/menu-display'])))()
    try:
        fd = (open_serial or _open_serial)()
    except OSError:
        fd = None
    seen, total, opened = b'', 0, fd is not None
    try:
        while True:
            status = process.poll()
            if status is not None:
                return status
            if fd is not None:
                try:
                    chunk = os.read(fd, 256)
                    total += len(chunk)
                    seen = (seen + chunk)[-512:]
                except BlockingIOError:
                    pass
                except OSError:
                    os.close(fd)
                    fd = None
                for command, action in ((SPLIT_COMMAND, recovery.SPLIT), (ANDROID_COMMAND, recovery.ANDROID)):
                    if command in seen:
                        process.terminate()
                        process.wait()
                        return action
            sleep(0.02)
    finally:
        if fd is not None:
            os.close(fd)
        try:
            with open(SERIAL_NOTE, 'w') as note:
                note.write(f'opened={opened} bytes={total} command={SPLIT_COMMAND in seen or ANDROID_COMMAND in seen}\n')
        except OSError:
            pass


def _open_serial():
    fd = os.open('/dev/ttyGS0', os.O_RDWR | os.O_NOCTTY | os.O_NONBLOCK | os.O_CLOEXEC)
    try:
        tty.setraw(fd)
    except (OSError, termios.error):
        pass
    return fd


def main(fd=None, native=None, libc=None, release=None, serial_reader=None, graphics=None):
    """Run the reviewed early selector; unexpected errors propagate to /init's hold path."""
    actual_release = os.uname().release if release is None else release
    if actual_release != EXPECTED_RELEASE:
        raise RuntimeError('unexpected kernel release')
    serial = _read_serial() if serial_reader is None else serial_reader()
    serial_ok = (serial == EXPECTED_SERIAL) if len(EXPECTED_SERIAL) > 1 else (
        serial.startswith(EXPECTED_SERIAL_PREFIX) and serial.endswith(b'\0') and len(serial) > 7
    )
    if not serial_ok:
        raise RuntimeError('unexpected device identity')
    _prefer_big_cores()
    native = (lambda: 0) if native is None else native
    if graphics is None and os.path.exists('/r89/menu-display'):
        graphics = touch_or_serial
    if graphics is not None:
        try:
            action = graphics()
        except OSError:
            action = -1
        if action == 0:
            return native()
        if action in recovery.ACTIONS:
            return recovery.run(action, libc)
        if action == recovery.SPLIT:
            recovery.request_split()
            return native()
        if action == recovery.ANDROID:
            recovery.request_android()
            return native()
    owned = fd is None
    if owned:
        fd = os.open('/dev/ttyGS0', os.O_RDWR | os.O_NOCTTY | os.O_NONBLOCK | os.O_CLOEXEC)
    try:
        if os.isatty(fd):
            fcntl.ioctl(fd, termios.TIOCEXCL)
            tty.setraw(fd)
        return enter(fd, native, libc)
    finally:
        if owned:
            os.close(fd)


if __name__ == '__main__':
    main()

