import gzip
import importlib.util
import os
from pathlib import Path
import struct
import tempfile
import unittest

HERE = Path(__file__).resolve().parents[1]
CACHE = HERE.parent / '.cache'
if not (CACHE / 'native-r52-progress-root-r1/r89-boot-candidate-root-r1/boot_candidate.img').exists():
    raise unittest.SkipTest('local R89 build inputs are absent')
spec = importlib.util.spec_from_file_location('build_boot_image', HERE / 'build_boot_image.py')
builder = importlib.util.module_from_spec(spec)
spec.loader.exec_module(builder)


class BootImageTests(unittest.TestCase):
    def test_wrapper_layout_and_no_overwrite(self):
        with tempfile.TemporaryDirectory() as folder:
            root = Path(folder)
            out = root / 'out'
            image_path = out / 'arch/arm64/boot/Image'
            image_path.parent.mkdir(parents=True)
            (out / 'r77-generated').mkdir()
            (out / 'usr').mkdir()
            cpio = b'070701fake-cpio-for-layout'
            packed = gzip.compress(cpio, compresslevel=9, mtime=0)
            (out / 'r77-generated/initramfs.cpio').write_bytes(cpio)
            (out / 'usr/initramfs_inc_data').write_bytes(packed)
            image = bytearray(8192)
            image[56:60] = b'ARM\x64'
            image[1024:1024 + len(packed)] = packed
            image_path.write_bytes(image)
            elf_path = out / 'vmlinux'
            elf_path.write_bytes(b'\x7fELF' + bytes(1024) + packed)
            output = root / 'candidate'
            receipt = builder.build(image_path, elf_path, output)
            boot = (output / 'boot_candidate.img').read_bytes()
            original = builder.ORIGINAL_BOOT.read_bytes()
            self.assertEqual(len(boot), 64 * 1024**2)
            self.assertEqual(boot[:8] + boot[12:4096], original[:8] + original[12:4096])
            zipped = (output / 'Image.gz').read_bytes()
            self.assertEqual(struct.unpack_from('<I', boot, 8)[0], len(zipped))
            self.assertEqual(gzip.decompress(zipped), bytes(image))
            end = 4096 + ((len(zipped) + 4095) // 4096) * 4096
            self.assertFalse(any(boot[end:]))
            self.assertEqual((output / 'boot-body.img').read_bytes(), boot[:end])
            self.assertFalse(receipt['boot_admissible'])
            before = boot[:]
            with self.assertRaises(ValueError):
                builder.build(image_path, elf_path, output)
            self.assertEqual((output / 'boot_candidate.img').read_bytes(), before)


if __name__ == '__main__':
    unittest.main()
