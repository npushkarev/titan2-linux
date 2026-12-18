"""Select Android or native Linux through the device's A/B boot-control metadata.

The LK bootloader remains in charge of the actual handoff.  This module only
updates the reviewed misc metadata, verifies the complete readback, and asks
for a normal restart.  No kexec image is loaded.
"""
import os
import struct
import zlib

MISC = '/dev/sdc1'
MISC_SIZE = 512 * 1024
SUFFIX_OFFSET = 0x800
MAGIC_OFFSET = 0x804
SLOT_INFO_OFFSET = 0x80c
CRC_OFFSET = 0x81c
CRC_DATA_END = CRC_OFFSET
MAGIC = b'BCAB'
MAGIC1 = 0xFEE1DEAD
MAGIC2 = 0x28121969
REBOOT_RESTART = 0x1234567


def _read(path=MISC):
    fd = os.open(path, os.O_RDONLY | os.O_CLOEXEC)
    try:
        data = os.pread(fd, MISC_SIZE, 0)
    finally:
        os.close(fd)
    if len(data) != MISC_SIZE:
        raise ValueError('short misc read')
    if data[SUFFIX_OFFSET + 2:SUFFIX_OFFSET + 4] != b'\0\0':
        raise ValueError('invalid slot suffix')
    if data[SUFFIX_OFFSET:SUFFIX_OFFSET + 2] not in (b'_a', b'_b'):
        raise ValueError('unknown slot suffix')
    if data[MAGIC_OFFSET:MAGIC_OFFSET + 4] != MAGIC:
        raise ValueError('unknown boot-control magic')
    if data[MAGIC_OFFSET + 4] != 1 or (data[MAGIC_OFFSET + 5] & 7) != 2:
        raise ValueError('unsupported boot-control layout')
    stored = struct.unpack_from('<I', data, CRC_OFFSET)[0]
    if zlib.crc32(data[SUFFIX_OFFSET:CRC_DATA_END]) & 0xffffffff != stored:
        raise ValueError('boot-control CRC mismatch')
    return data


def _slot_info(priority, tries, successful, second):
    first = (priority & 0x0f) | ((tries & 7) << 4)
    if successful:
        first |= 0x80
    return bytes((first, second & 0xff))


def _active_candidate(data, slot):
    if slot not in (0, 1):
        raise ValueError('slot must be 0 or 1')
    candidate = bytearray(data)
    a_second = data[SLOT_INFO_OFFSET + 1]
    b_second = data[SLOT_INFO_OFFSET + 3]
    if slot == 1:
        candidate[SUFFIX_OFFSET:SUFFIX_OFFSET + 4] = b'_b\0\0'
        candidate[SLOT_INFO_OFFSET:SLOT_INFO_OFFSET + 2] = _slot_info(14, 7, True, a_second)
        candidate[SLOT_INFO_OFFSET + 2:SLOT_INFO_OFFSET + 4] = _slot_info(15, 7, False, b_second)
    else:
        candidate[SUFFIX_OFFSET:SUFFIX_OFFSET + 4] = b'_a\0\0'
        candidate[SLOT_INFO_OFFSET:SLOT_INFO_OFFSET + 2] = _slot_info(15, 7, True, a_second)
        candidate[SLOT_INFO_OFFSET + 2:SLOT_INFO_OFFSET + 4] = _slot_info(14, 7, False, b_second)
    crc = zlib.crc32(candidate[SUFFIX_OFFSET:CRC_DATA_END]) & 0xffffffff
    struct.pack_into('<I', candidate, CRC_OFFSET, crc)
    return bytes(candidate)


def _write(path, candidate):
    fd = os.open(path, os.O_RDWR | os.O_CLOEXEC)
    try:
        if os.pwrite(fd, candidate, 0) != len(candidate):
            raise OSError('short misc write')
        os.fsync(fd)
        readback = os.pread(fd, len(candidate), 0)
    finally:
        os.close(fd)
    if readback != candidate:
        raise ValueError('misc readback mismatch')


def _enter(slot, libc=None, path=MISC):
    current = _read(path)
    candidate = _active_candidate(current, slot)
    _write(path, candidate)
    if libc is None:
        import ctypes
        libc = ctypes.CDLL(None, use_errno=True)
    result = libc.syscall(142, MAGIC1, MAGIC2, REBOOT_RESTART, 0)
    if result != 0:
        import ctypes
        raise OSError(ctypes.get_errno(), 'normal restart failed')
    return 0


def enter_android(libc=None, path=MISC):
    return _enter(1, libc, path)


def _find_misc(sys_block='/sys/class/block'):
    """Return (disk, partition) device paths of the GPT partition named misc."""
    found = []
    for name in sorted(os.listdir(sys_block)):
        try:
            with open(f'{sys_block}/{name}/uevent') as stream:
                fields = dict(line.split('=', 1) for line in stream.read().splitlines() if '=' in line)
        except OSError:
            continue
        if fields.get('PARTNAME') == 'misc' and fields.get('PARTN') == '1':
            found.append(name)
    if len(found) != 1:
        raise ValueError('exactly one misc partition expected')
    disk = os.path.basename(os.path.dirname(os.path.realpath(f'{sys_block}/{found[0]}')))
    return '/dev/' + disk, '/dev/' + found[0]


def enter_android_after_storage(libc=None, find=_find_misc):
    """Called by early.py when the menu asked for Android: unprotect misc only, switch, restart."""
    import fcntl
    disk, misc = find()
    for path in (disk, misc):
        fd = os.open(path, os.O_RDONLY | os.O_CLOEXEC)
        try:
            fcntl.ioctl(fd, 0x125d, struct.pack('i', 0))  # BLKROSET off
        finally:
            os.close(fd)
    os.sync()
    return _enter(1, libc, misc)


def enter_native(libc=None, path=MISC):
    return _enter(0, libc, path)
