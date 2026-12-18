"""Recovery actions chosen on the touch menu's recovery page.

Nothing here mounts, formats, flashes or changes a slot.  The actions are a
normal restart, the bootloader's Fastboot, power off, and the initial-RAM
rescue shell on the USB serial port.  Linux never starts after the shell was
offered: the only ways out are the restart, Fastboot and power-off buttons.
"""
import ctypes
import os
import time

import reboot_mode

REBOOT = 3
FASTBOOT = 4
SHELL = 5
POWEROFF = 6
SPLIT = 7  # not an action here: it only leaves a request for the native boot path
ACTIONS = (REBOOT, FASTBOOT, SHELL, POWEROFF)

SYS_REBOOT_ARM64 = 142
MAGIC1 = 0xFEE1DEAD
MAGIC2 = 0x28121969
CMD_RESTART = 0x01234567
CMD_POWER_OFF = 0x4321FEDC

BUSYBOX = '/bin/busybox'
DISPLAY = '/r89/menu-display'
SERIAL = '/dev/ttyGS0'
GETTY = (BUSYBOX, 'setsid', BUSYBOX, 'getty', '-L', '-n', '-l', '/r89/rescue.sh',
         '115200', 'ttyGS0', 'vt100')


def _request(command, libc=None):
    os.sync()
    if libc is None:
        libc = ctypes.CDLL(None, use_errno=True)
    result = libc.syscall(SYS_REBOOT_ARM64, MAGIC1, MAGIC2, command, 0)
    if result != 0:
        errno = ctypes.get_errno()
        raise OSError(errno, f'reboot request {command:#x} failed: {errno}')
    return result


def restart(libc=None):
    return _request(CMD_RESTART, libc)


def power_off(libc=None):
    return _request(CMD_POWER_OFF, libc)


ANDROID = 2  # like SPLIT: only a request for the native boot path, which owns the storage


def request_android(path='/run/titan2-android-request'):
    """Leave the confirmed request; slot_boot.py switches the slot once storage is up."""
    fd = os.open(path, os.O_WRONLY | os.O_CREAT | os.O_EXCL | os.O_NOFOLLOW, 0o400)
    os.close(fd)


def request_split(path='/run/titan2-split-request'):
    """Leave the confirmed request; split_disk.py acts on it once storage is up."""
    fd = os.open(path, os.O_WRONLY | os.O_CREAT | os.O_EXCL | os.O_NOFOLLOW, 0o400)
    os.close(fd)


def _spawn_shell():
    if not os.path.exists(SERIAL):
        return None
    return os.spawnv(os.P_NOWAIT, BUSYBOX, list(GETTY))


def _display_shell_page():
    return os.spawnv(os.P_WAIT, DISPLAY, ['menu-display', 'shell'])


def _hold():
    while True:
        time.sleep(60)


def shell(libc=None, spawn=None, display=None, hold=None):
    """Offer the rescue shell once, then wait for a way out that is not Linux."""
    (spawn or _spawn_shell)()
    try:
        action = (display or _display_shell_page)()
    except OSError:
        action = -1
    if action in (REBOOT, FASTBOOT, POWEROFF):
        return run(action, libc)
    return (hold or _hold)()


def run(action, libc=None, **shell_hooks):
    """Execute exactly one recovery action; unknown values are refused."""
    if action == REBOOT:
        return restart(libc)
    if action == FASTBOOT:
        return reboot_mode.enter_fastboot(libc)
    if action == POWEROFF:
        return power_off(libc)
    if action == SHELL:
        return shell(libc, **shell_hooks)
    raise ValueError(f'unknown recovery action: {action}')
