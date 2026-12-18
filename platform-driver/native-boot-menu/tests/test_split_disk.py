import importlib.util
from pathlib import Path
import struct
import sys
import unittest
import zlib

HERE = Path(__file__).resolve().parents[1]
SAVED = HERE.parent / '.cache/native-r90-split-r1'
spec = importlib.util.spec_from_file_location('split_disk', HERE / 'split_disk.py')
split = importlib.util.module_from_spec(spec)
spec.loader.exec_module(split)
LB = split.LB


class Disk:
    """The real saved tables of the phone, mapped at their real offsets."""
    def __init__(self):
        self.head = bytearray((SAVED / 'gpt-primary.bin').read_bytes())   # LBA 0..7
        self.tail = bytearray((SAVED / 'gpt-backup.bin').read_bytes())    # LBA 124960760..124960767
        self.tail_start = split.BACKUP_ENTRIES * LB

    def read(self, offset, size):
        if offset >= self.tail_start:
            return bytes(self.tail[offset - self.tail_start:offset - self.tail_start + size])
        return bytes(self.head[offset:offset + size])

    def write(self, offset, raw):
        if offset >= self.tail_start:
            self.tail[offset - self.tail_start:offset - self.tail_start + len(raw)] = raw
        else:
            self.head[offset:offset + len(raw)] = raw


def entries_of(disk, primary=True):
    return disk.read((split.PRIMARY_ENTRIES if primary else split.BACKUP_ENTRIES) * LB, 77 * 128)


@unittest.skipUnless((SAVED / 'gpt-primary.bin').exists(), 'saved partition tables are local-only')
class SplitTests(unittest.TestCase):
    def test_plan_changes_only_two_entries_and_keeps_every_guid(self):
        disk = Disk()
        old = entries_of(disk)
        writes = split.plan(disk.read)
        self.assertEqual([offset // LB for offset, _ in writes],
                         [split.BACKUP_ENTRIES, split.BACKUP_HEADER, split.PRIMARY_ENTRIES, split.PRIMARY_HEADER])
        for offset, raw in writes:
            self.assertEqual(len(raw) % LB, 0)
            disk.write(offset, raw)
        new = entries_of(disk)
        self.assertEqual(new, entries_of(disk, primary=False))
        for index in range(77):
            a, b = old[index * 128:(index + 1) * 128], new[index * 128:(index + 1) * 128]
            self.assertEqual(a[:32], b[:32])                      # type and unique GUID
            self.assertEqual(a[48:56], b[48:56])                  # attributes
            if index not in (74, 75):
                self.assertEqual(a, b)
        self.assertEqual(split.entry_fields(new[74 * 128:75 * 128]),
                         (2793472, 2793472 + 78643200 - 1, 0, 'linuxdata'))
        self.assertEqual(split.entry_fields(new[75 * 128:76 * 128]),
                         (2793472 + 78643200, 124956663, 0, 'userdata'))
        # Both rewritten headers are valid and agree on the new array.
        crc = zlib.crc32(new) & 0xffffffff
        self.assertEqual(split.check_header(disk.read(LB, LB), 1), crc)
        self.assertEqual(split.check_header(disk.read(split.BACKUP_HEADER * LB, LB), split.BACKUP_HEADER), crc)
        # Only the two CRC fields of each header changed.
        fresh = Disk()
        for lba in (1, split.BACKUP_HEADER):
            a, b = fresh.read(lba * LB, LB), disk.read(lba * LB, LB)
            self.assertEqual([i for i in range(LB) if a[i] != b[i]][0] >= 16, True)
            self.assertTrue(set(i for i in range(LB) if a[i] != b[i]) <= set(range(16, 20)) | set(range(88, 92)))
        # Sizes: 300 GiB for Linux, the rest (about 166 GiB) for Android, nothing lost.
        self.assertEqual(78643200 * LB, 300 * 1024 ** 3)
        self.assertEqual((124956663 - (2793472 + 78643200) + 1) * LB // 1024 ** 3, 166)

    def test_split_table_is_refused_a_second_time(self):
        disk = Disk()
        for offset, raw in split.plan(disk.read):
            disk.write(offset, raw)
        with self.assertRaises(ValueError):
            split.plan(disk.read)

    def test_any_table_damage_or_disagreement_is_refused(self):
        for target, offset in (('head', 2 * LB + 74 * 128 + 40), ('head', LB + 90), ('tail', 5), ('tail', 7 * LB + 30)):
            disk = Disk()
            getattr(disk, target)[offset] ^= 1
            with self.assertRaises(ValueError):
                split.plan(disk.read)

    def test_new_filesystem_fits_the_new_partition_exactly(self):
        self.assertEqual(split.LINUX_LAST - split.OLD_FIRST + 1, split.LINUX_BLOCKS)
        self.assertEqual(split.LINUX_BLOCKS % 32768, 0)
        self.assertEqual(split.LINUX_BLOCKS // 32768 * 8192, split.LINUX_INODES)
        self.assertEqual(split.DATA_FIRST * LB % (1024 ** 2), 0)

    def test_superblock_parser(self):
        raw = bytearray(1024)
        struct.pack_into('<II', raw, 0, 19660800, 78643200)
        struct.pack_into('<I', raw, 24, 2)
        struct.pack_into('<HH', raw, 56, 0xef53, 1)
        self.assertEqual(split.superblock(bytes(raw)),
                         {'inodes': 19660800, 'blocks': 78643200, 'log_block': 2, 'state': 1, 'incompat': 0})
        raw[56] = 0
        with self.assertRaises(ValueError):
            split.superblock(bytes(raw))

    def test_run_without_a_request_does_nothing(self):
        self.assertFalse(split.REQUEST.exists())
        with self.assertRaises(ValueError):
            split.run(finish=lambda: self.fail('finished'))


if __name__ == '__main__':
    unittest.main()
