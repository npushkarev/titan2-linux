import importlib.util
from pathlib import Path
import struct
import tempfile
import unittest
import zlib

HERE = Path(__file__).resolve().parents[1]
spec = importlib.util.spec_from_file_location('slot_boot', HERE / 'slot_boot.py')
slot = importlib.util.module_from_spec(spec)
spec.loader.exec_module(slot)


def valid_misc():
    data = bytearray(slot.MISC_SIZE)
    data[0x800:0x804] = b'_a\0\0'
    data[0x804:0x808] = b'BCAB'
    data[0x808:0x80c] = b'\x01\x02\x00\x00'
    data[0x80c:0x810] = bytes.fromhex('ff7f0000')
    struct.pack_into('<I', data, 0x81c, zlib.crc32(data[0x800:0x81c]) & 0xffffffff)
    return data


class Libc:
    def __init__(self):
        self.calls = []

    def syscall(self, *args):
        self.calls.append(args)
        return 0


class SlotBootTests(unittest.TestCase):
    def test_android_candidate_and_reboot(self):
        with tempfile.TemporaryDirectory() as directory:
            path = Path(directory) / 'misc'
            path.write_bytes(valid_misc())
            libc = Libc()
            self.assertEqual(slot.enter_android(libc, str(path)), 0)
            result = path.read_bytes()
            self.assertEqual(result[0x800:0x804], b'_b\0\0')
            self.assertEqual(result[0x80c:0x810], bytes.fromhex('fe7f7f00'))
            self.assertEqual(struct.unpack_from('<I', result, 0x81c)[0], zlib.crc32(result[0x800:0x81c]) & 0xffffffff)
            self.assertEqual(libc.calls, [(142, slot.MAGIC1, slot.MAGIC2, slot.REBOOT_RESTART, 0)])

    def test_native_candidate(self):
        data = slot._active_candidate(valid_misc(), 0)
        self.assertEqual(data[0x800:0x804], b'_a\0\0')
        self.assertEqual(data[0x80c:0x810], bytes.fromhex('ff7f7e00'))

    def test_bad_crc_is_fail_closed(self):
        data = valid_misc()
        data[0x81c] ^= 1
        with tempfile.TemporaryDirectory() as directory:
            path = Path(directory) / 'misc'
            path.write_bytes(data)
            before = path.read_bytes()
            with self.assertRaises(ValueError):
                slot.enter_android(Libc(), str(path))
            self.assertEqual(path.read_bytes(), before)


class AfterStorageTests(unittest.TestCase):
    def test_misc_is_found_by_name_and_number_only(self):
        import tempfile
        with tempfile.TemporaryDirectory() as folder:
            for name, fields in (('sdc', 'DEVTYPE=disk'), ('sdc1', 'PARTN=1\nPARTNAME=misc'),
                                 ('sdc3', 'PARTN=3\nPARTNAME=para'), ('sda1', 'PARTN=1\nPARTNAME=other')):
                target = Path(folder) / 'devices' / ('sdc' if name.startswith('sdc') else 'sda') / (name if name[-1].isdigit() else '')
                target.mkdir(parents=True, exist_ok=True)
                (target / 'uevent').write_text(fields + '\n')
                link = Path(folder) / 'class' / name
                link.parent.mkdir(exist_ok=True)
                link.symlink_to(target)
            self.assertEqual(slot._find_misc(str(Path(folder) / 'class')), ('/dev/sdc', '/dev/sdc1'))

    def test_no_or_two_misc_partitions_are_refused(self):
        import tempfile
        with tempfile.TemporaryDirectory() as folder:
            with self.assertRaises(ValueError):
                slot._find_misc(folder)


if __name__ == '__main__':
    unittest.main()
