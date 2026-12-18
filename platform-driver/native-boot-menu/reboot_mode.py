"""Minimal ARM64 reboot-mode adapter for the boot-menu; no partition operation."""
import ctypes

SYS_REBOOT_ARM64 = 142
MAGIC1 = 0xFEE1DEAD
MAGIC2 = 0x28121969
RESTART2 = 0xA1B2C3D4


def enter_fastboot(libc=None):
    """Ask the existing reboot-mode driver for LK Fastboot exactly once.

    The caller must have already established device/DT/reboot-mode acceptance.
    This adapter performs no unlock, flash, slot or partition operation.
    """
    if libc is None:
        libc = ctypes.CDLL(None, use_errno=True)
    result = libc.syscall(SYS_REBOOT_ARM64, MAGIC1, MAGIC2, RESTART2, b'bootloader')
    if result != 0:
        errno = ctypes.get_errno()
        raise OSError(errno, f'reboot-mode bootloader failed: {errno}')
    return result
