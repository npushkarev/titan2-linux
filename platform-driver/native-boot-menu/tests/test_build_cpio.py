import importlib.util
import json
import os
from pathlib import Path
import tempfile
import unittest

HERE = Path(__file__).resolve().parents[1]
CACHE = HERE.parent / '.cache'
MENU_BIN = Path(os.environ.get('TITAN2_MENU_DISPLAY', str(HERE / 'graphics/menu-display')))
if not MENU_BIN.exists() or not (CACHE / 'native-r52-progress-root-r1').exists():
    raise unittest.SkipTest('local R89 build inputs are absent')
spec = importlib.util.spec_from_file_location('build_cpio', HERE / 'build_cpio.py')
builder = importlib.util.module_from_spec(spec)
spec.loader.exec_module(builder)


class CpioTests(unittest.TestCase):
    def test_exact_delta_and_no_overwrite(self):
        with tempfile.TemporaryDirectory() as folder:
            output = Path(folder) / 'candidate'
            receipt = builder.build(output)
            self.assertEqual(receipt['candidate_members'], 1369 + len(builder.ADDED))
            self.assertTrue(receipt['all_other_member_bodies_and_metadata_equal'])
            self.assertTrue(receipt['all_ten_storage_modules_preserved'])
            self.assertTrue(receipt['fast_early_handoff_integrated'])
            self.assertFalse(receipt['boot_admissible'])
            rows = builder.newc.parse((output / 'initramfs_data.cpio').read_bytes())
            self.assertIn('/r89/selector.py', rows)
            self.assertEqual(rows['/r89/recovery.py'][1], (HERE / 'recovery.py').read_bytes())
            self.assertEqual(rows['/r89/menu-display'][1], MENU_BIN.read_bytes())
            self.assertEqual(rows['/r89/menu.py'][1], (HERE / 'menu.py').read_bytes())
            early = rows['/r89/early.py'][1]
            self.assertEqual(early, (HERE / 'fast_early.py').read_bytes())
            self.assertLess(early.index(b'discover_and_protect_blocks'), early.index(b'import split_disk'))
            self.assertLess(early.index(b'import split_disk'), early.index(b'import slot_boot'))
            compile(early, 'early.py', 'exec')
            self.assertEqual(rows['/r89/split_disk.py'][1], (HERE / 'split_disk.py').read_bytes())
            self.assertEqual(rows['/r89/fs-tools/resize2fs'][1], builder.RESIZE2FS.read_bytes())
            manifest = json.loads(rows['/r89/manifest.json'][1])
            for name in ('early.py', 'filesystem.py', 'storage.py', 'policy.py', 'boot_recovery.py'):
                self.assertEqual(manifest['runtime'][name]['pin'], builder.pin(rows['/r89/' + name][1]))
            self.assertEqual(rows['/r89/storage.py'][1], (builder.R90_SOURCE / 'storage-template.py').read_bytes())
            self.assertTrue(receipt['early_fastboot_identity_cache_integrated'])
            self.assertTrue(receipt['early_readiness_metadata_integrated'])
            init = rows['/init'][1]
            self.assertEqual(init.count(b'/r89/selector.py || {\n'), 1)
            self.assertEqual(init.count(b'exec /usr/bin/python3.12 -I -B /r89/early.py'), 1)
            before = (output / 'initramfs_data.cpio').read_bytes()
            with self.assertRaises(ValueError):
                builder.build(output)
            self.assertEqual((output / 'initramfs_data.cpio').read_bytes(), before)
            self.assertEqual(json.loads((output / 'receipt.json').read_text())['candidate'],
                             receipt['candidate'])


class DualLayoutTests(unittest.TestCase):
    """Run the patched filesystem.py against the phone's saved tables, before and after the split."""
    SAVED = CACHE / 'native-r90-split-r1'

    def load(self, size):
        import sys
        import types
        original = builder.newc.parse(builder.ORIGINAL.read_bytes())['/r89/filesystem.py'][1]
        source = builder.dual_layout(original)
        policy = types.ModuleType('policy')
        def need(ok, why):
            if not ok:
                raise ValueError(why)
        policy.need = need
        policy.digest = builder.pin
        previous = sys.modules.get('policy')
        sys.modules['policy'] = policy
        try:
            module = types.ModuleType('filesystem')
            exec(compile(source, 'filesystem.py', 'exec'), module.__dict__)
        finally:
            if previous is None:
                del sys.modules['policy']
            else:
                sys.modules['policy'] = previous
        module._size = lambda: size
        return module

    def disk(self, split_first):
        spec = importlib.util.spec_from_file_location('test_split_disk', HERE / 'tests/test_split_disk.py')
        helper = importlib.util.module_from_spec(spec)
        spec.loader.exec_module(helper)
        disk = helper.Disk()
        if split_first:
            for offset, raw in helper.split.plan(disk.read):
                disk.write(offset, raw)
        return lambda fd, size, offset: disk.read(offset, size)

    def superblock(self, blocks, inodes):
        import struct
        raw = bytearray(1024)
        struct.pack_into('<II', raw, 0, inodes, blocks)
        struct.pack_into('<I', raw, 24, 2)
        struct.pack_into('<HH', raw, 56, 0xef53, 1)
        struct.pack_into('<III', raw, 92, 44, 66, 123)
        raw[104:120] = bytes.fromhex('9737c5066c774e4d8ef1ef3574f3199f')
        struct.pack_into('<I', raw, 224, 8)
        return bytes(raw)

    @unittest.skipUnless((CACHE / 'native-r90-split-r1/gpt-primary.bin').exists(), 'local-only tables')
    def test_original_layout_is_still_accepted_exactly(self):
        fs = self.load(500111998976)
        gpt = fs.read_gpt(0, self.disk(False))
        self.assertEqual((gpt['partition']['name'], gpt['partition']['bytes']), ('userdata', 500111998976))
        self.assertEqual(fs.superblock(self.superblock(122097656, 30531584), 'test')['blocks'], 122097656)
        with self.assertRaises(ValueError):
            fs.superblock(self.superblock(78643200, 19660800), 'test')
        with self.assertRaises(ValueError):
            fs.read_gpt(0, self.disk(True))

    @unittest.skipUnless((CACHE / 'native-r90-split-r1/gpt-primary.bin').exists(), 'local-only tables')
    def test_split_layout_is_accepted_exactly(self):
        fs = self.load(322122547200)
        gpt = fs.read_gpt(0, self.disk(True))
        self.assertEqual((gpt['partition']['name'], gpt['partition']['bytes']), ('linuxdata', 322122547200))
        self.assertEqual([e['name'] for e in gpt['entries']][74:76], ['linuxdata', 'userdata'])
        self.assertEqual(fs.superblock(self.superblock(78643200, 19660800), 'test')['inodes'], 19660800)
        with self.assertRaises(ValueError):
            fs.superblock(self.superblock(122097656, 30531584), 'test')
        with self.assertRaises(ValueError):
            fs.read_gpt(0, self.disk(False))

    def test_no_other_size_is_accepted(self):
        fs = self.load(322122547200)
        self.assertEqual(sorted(fs.LAYOUTS), [322122547200, 500111998976])
        self.assertEqual(fs.SIZE if False else fs.__getattr__('SIZE'), 322122547200)
        with self.assertRaises(AttributeError):
            fs.__getattr__('OTHER')


if __name__ == '__main__':
    unittest.main()
