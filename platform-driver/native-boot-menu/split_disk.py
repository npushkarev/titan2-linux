"""One-time split of the Titan 2 data partition into Linux and Android parts.

Runs inside the initramfs after the storage stack is up and before any
filesystem is mounted, and only when the recovery menu left a request.

    before: 75 userdata  (ext4, Linux)  465.8 GiB     76 mrdump  256 MiB
    after:  75 linuxdata (ext4, Linux)  300 GiB       76 userdata (empty, Android)

The partition count, every GUID, the disk GUID and all other entries stay
byte-identical; entry 76 (the unused crash-dump partition) becomes Android's
data partition.  Order: check and shrink ext4, verify it, clear the head of
the new partition, write the backup table, then the primary table, read both
back.  Any failure raises; the caller holds with the rescue shell.
"""
import ctypes
import fcntl
import hashlib
import json
import os
import struct
import subprocess
import time
import zlib
from pathlib import Path

LB = 4096
DISK_BYTES = 511839305728
COUNT, WIDTH = 77, 128
ENTRIES_SHA256 = 'd6f67eb87a0c3a4fcbd8380f707c30f0028faab91fd063992e8b879c22e93eaf'
OLD_FIRST, OLD_LAST = 2793472, 124891127
DUMP_FIRST, DUMP_LAST = 124891128, 124956663
LINUX_BLOCKS = 78643200  # 300 GiB
LINUX_INODES = 19660800  # 2400 groups of 8192
LINUX_LAST = OLD_FIRST + LINUX_BLOCKS - 1
DATA_FIRST = LINUX_LAST + 1
PRIMARY_HEADER, PRIMARY_ENTRIES = 1, 2
BACKUP_ENTRIES, BACKUP_HEADER = 124960760, 124960767
CLEAR_BLOCKS = 4096  # 16 MiB of zeros so the new partition reads as never used
REQUEST = Path('/run/titan2-split-request')
RESULT = Path('/run/titan2-split-result.json')
TOOLS = Path('/r89/fs-tools')
DISPLAY = '/r89/menu-display'
BLKROSET, BLKFLSBUF, BLKRRPART = 0x125d, 0x1261, 0x125f


def need(ok, why):
    if not ok:
        raise ValueError(why)


def name_field(text):
    raw = text.encode('utf-16le')
    need(len(raw) <= 72, 'partition name too long')
    return raw + bytes(72 - len(raw))


def entry_fields(entry):
    first, last, attributes = struct.unpack_from('<QQQ', entry, 32)
    return first, last, attributes, entry[56:128].decode('utf-16le').rstrip('\0')


def check_header(raw, lba):
    need(len(raw) == LB and raw[:8] == b'EFI PART', 'GPT signature')
    revision, length, crc = struct.unpack_from('<III', raw, 8)
    need(revision == 0x10000 and length == 92, 'GPT revision/length')
    plain = bytearray(raw[:92])
    plain[16:20] = bytes(4)
    need(zlib.crc32(plain) & 0xffffffff == crc, 'GPT header CRC')
    current, backup, first, last = struct.unpack_from('<QQQQ', raw, 24)
    entries_lba, count, width, array_crc = struct.unpack_from('<QIII', raw, 72)
    primary = lba == PRIMARY_HEADER
    need(current == lba and backup == (BACKUP_HEADER if primary else PRIMARY_HEADER), 'GPT header position')
    need(first == 8 and last == 124960759 and count == COUNT and width == WIDTH, 'GPT geometry')
    need(entries_lba == (PRIMARY_ENTRIES if primary else BACKUP_ENTRIES), 'GPT entry array position')
    need(any(raw[92:]) is False, 'GPT header padding')
    return array_crc


def new_header(raw, entries):
    """Same header with only the entry-array CRC and the header CRC replaced."""
    header = bytearray(raw)
    struct.pack_into('<I', header, 88, zlib.crc32(entries) & 0xffffffff)
    header[16:20] = bytes(4)
    struct.pack_into('<I', header, 16, zlib.crc32(bytes(header[:92])) & 0xffffffff)
    return bytes(header)


def new_entries(entries):
    """Return the split entry array; refuse anything but the one reviewed table."""
    need(len(entries) == COUNT * WIDTH, 'entry array size')
    need(hashlib.sha256(entries).hexdigest() == ENTRIES_SHA256, 'partition table differs from the reviewed one')
    linux, dump = entries[74 * WIDTH:75 * WIDTH], entries[75 * WIDTH:76 * WIDTH]
    need(entry_fields(linux)[:2] == (OLD_FIRST, OLD_LAST) and entry_fields(linux)[3] == 'userdata', 'entry 75')
    need(entry_fields(dump)[:2] == (DUMP_FIRST, DUMP_LAST) and entry_fields(dump)[3] == 'mrdump', 'entry 76')
    need(OLD_FIRST < LINUX_LAST < DATA_FIRST < OLD_LAST < DUMP_FIRST <= DUMP_LAST, 'split arithmetic')
    linux, dump = bytearray(linux), bytearray(dump)
    struct.pack_into('<Q', linux, 40, LINUX_LAST)
    linux[56:128] = name_field('linuxdata')
    struct.pack_into('<Q', dump, 32, DATA_FIRST)
    dump[56:128] = name_field('userdata')
    result = entries[:74 * WIDTH] + bytes(linux) + bytes(dump) + entries[76 * WIDTH:]
    need(len(result) == len(entries), 'entry array size after edit')
    ranges = sorted(entry_fields(result[i * WIDTH:(i + 1) * WIDTH])[:2] for i in range(COUNT))
    need(all(a[1] < b[0] for a, b in zip(ranges, ranges[1:])), 'overlapping partitions')
    need(sum(result[i] != entries[i] for i in range(len(entries))) <= 8 + 8 + 72 + 72, 'unexpected table change')
    return result


def plan(read):
    """Read and verify both tables; return everything to be written. No writes."""
    primary, backup = read(PRIMARY_HEADER * LB, LB), read(BACKUP_HEADER * LB, LB)
    crc = check_header(primary, PRIMARY_HEADER)
    need(check_header(backup, BACKUP_HEADER) == crc, 'primary and backup GPT disagree')
    entries = read(PRIMARY_ENTRIES * LB, COUNT * WIDTH)
    need(read(BACKUP_ENTRIES * LB, COUNT * WIDTH) == entries, 'primary and backup entries disagree')
    need(zlib.crc32(entries) & 0xffffffff == crc, 'entry array CRC')
    changed = new_entries(entries)
    padded = changed + bytes(-len(changed) % LB)
    return [(BACKUP_ENTRIES * LB, padded), (BACKUP_HEADER * LB, new_header(backup, changed)),
            (PRIMARY_ENTRIES * LB, padded), (PRIMARY_HEADER * LB, new_header(primary, changed))]


def superblock(raw):
    need(len(raw) == 1024 and struct.unpack_from('<H', raw, 56)[0] == 0xef53, 'ext4 superblock')
    return {'inodes': struct.unpack_from('<I', raw, 0)[0], 'blocks': struct.unpack_from('<I', raw, 4)[0],
            'log_block': struct.unpack_from('<I', raw, 24)[0], 'state': struct.unpack_from('<H', raw, 58)[0],
            'incompat': struct.unpack_from('<I', raw, 96)[0]}


# ---- device side -----------------------------------------------------------

def log(text):
    try:
        with open('/dev/kmsg', 'w') as stream:
            stream.write('<5>TITAN2_SPLIT ' + text[:200] + '\n')
    except OSError:
        pass


def find_devices(sys_block=Path('/sys/class/block')):
    disks = [node for node in sys_block.iterdir() if not (node / 'partition').exists()
             and int((node / 'size').read_text()) * 512 == DISK_BYTES
             and (node / 'queue/logical_block_size').read_text().strip() == '4096']
    need(len(disks) == 1, 'exactly one disk of the reviewed size')
    disk = disks[0].name
    parts = [node.name for node in sys_block.iterdir() if node.name.startswith(disk)
             and (node / 'partition').exists() and (node / 'partition').read_text().strip() == '75']
    need(len(parts) == 1, 'exactly one partition 75')
    node = sys_block / parts[0]
    need(int((node / 'start').read_text()) * 512 == OLD_FIRST * LB
         and int((node / 'size').read_text()) * 512 == (OLD_LAST - OLD_FIRST + 1) * LB, 'partition 75 extent')
    return '/dev/' + disk, '/dev/' + parts[0]


def no_physical_mounts():
    for line in Path('/proc/self/mountinfo').read_text().splitlines():
        source = line.split(' - ', 1)[1].split()[1]
        need(not source.startswith(('/dev/sd', '/dev/mmcblk', '/dev/mapper/')), 'a physical filesystem is mounted')


def set_read_only(path, value):
    fd = os.open(path, os.O_RDONLY | os.O_CLOEXEC)
    try:
        fcntl.ioctl(fd, BLKROSET, struct.pack('i', value))
    finally:
        os.close(fd)


def tool(name, *arguments, accept=(0,), seconds=3600):
    environment = {'PATH': '/bin', 'LD_LIBRARY_PATH': str(TOOLS / 'lib'), 'E2FSPROGS_SKIP_PROGRESS': '1'}
    done = subprocess.run([str(TOOLS / name), *arguments], env=environment, stdin=subprocess.DEVNULL,
                          stdout=subprocess.PIPE, stderr=subprocess.STDOUT, timeout=seconds)
    tail = done.stdout.decode('utf-8', 'replace')[-600:]
    log(f'{name} rc={done.returncode}')
    need(done.returncode in accept, f'{name} failed rc={done.returncode}: {tail}')
    return {'tool': name, 'rc': done.returncode, 'tail': tail}


def notice(first, second):
    try:
        return subprocess.Popen([DISPLAY, 'notice', first, second], stdin=subprocess.DEVNULL,
                                stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    except OSError:
        return None


def restart():
    os.sync()
    libc = ctypes.CDLL(None, use_errno=True)
    libc.syscall(142, 0xFEE1DEAD, 0x28121969, 0x01234567, 0)
    raise OSError(ctypes.get_errno(), 'restart request failed')


def run(finish=restart):
    """Split once. Raises on any doubt; the caller then holds with the rescue shell."""
    need(REQUEST.exists(), 'no split request')
    no_physical_mounts()
    disk, part = find_devices()
    screen = notice('SPLITTING THE DISK', 'KEEP THE POWER ON')
    try:
        result = _split(disk, part)
    except BaseException as error:
        log('FAILED ' + str(error))
        if screen is not None:
            screen.terminate()
            screen.wait()
        notice('SPLIT STOPPED', 'NOTHING IS RETRIED. CONNECT USB.')
        raise
    RESULT.write_text(json.dumps(result, sort_keys=True))
    log('done; restarting')
    if screen is not None:
        screen.terminate()
    return finish()


def _split(disk, part):
    steps, started = [], time.monotonic()
    fd = os.open(disk, os.O_RDONLY | os.O_CLOEXEC)
    try:
        writes = plan(lambda offset, size: os.pread(fd, size, offset))
    finally:
        os.close(fd)
    log('table verified; checking the filesystem')
    set_read_only(disk, 0)  # a read-only disk also blocks writes to its partitions
    set_read_only(part, 0)
    steps.append(tool('e2fsck', '-f', '-p', part, accept=(0, 1)))
    steps.append(tool('resize2fs', part, str(LINUX_BLOCKS)))
    steps.append(tool('e2fsck', '-f', '-n', part))
    fd = os.open(part, os.O_RDONLY | os.O_CLOEXEC)
    try:
        fcntl.ioctl(fd, BLKFLSBUF)
        sb = superblock(os.pread(fd, 1024, 1024))
    finally:
        os.close(fd)
    need(sb['blocks'] == LINUX_BLOCKS and sb['log_block'] == 2 and sb['inodes'] == LINUX_INODES
         and sb['state'] == 1 and not sb['incompat'] & 4, f'filesystem after shrink: {sb}')
    set_read_only(part, 1)
    log('filesystem shrunk; writing the tables')
    fd = os.open(disk, os.O_RDWR | os.O_CLOEXEC)
    try:
        zeros = bytes(1024 * 1024)
        for index in range(CLEAR_BLOCKS * LB // len(zeros)):
            need(os.pwrite(fd, zeros, DATA_FIRST * LB + index * len(zeros)) == len(zeros), 'short clear')
        os.fsync(fd)
        for offset, raw in writes:
            need(os.pwrite(fd, raw, offset) == len(raw), 'short table write')
            os.fsync(fd)
        fcntl.ioctl(fd, BLKFLSBUF)
        for offset, raw in writes:
            need(os.pread(fd, len(raw), offset) == raw, 'table readback differs')
        need(not any(os.pread(fd, LB, DATA_FIRST * LB)), 'new partition head is not clear')
        try:
            fcntl.ioctl(fd, BLKRRPART)
            reread = True
        except OSError:
            reread = False
    finally:
        os.close(fd)
    set_read_only(disk, 1)
    result = {'split': True, 'linux_blocks': LINUX_BLOCKS, 'android_first_lba': DATA_FIRST,
              'android_last_lba': DUMP_LAST, 'steps': steps, 'superblock': sb,
              'partition_table_reread': reread, 'seconds': round(time.monotonic() - started, 1)}
    return result
