import importlib.util
from pathlib import Path
import unittest
from unittest.mock import patch

HERE = Path(__file__).resolve().parents[1]
spec = importlib.util.spec_from_file_location('android_boot', HERE / 'android_boot.py')
android = importlib.util.module_from_spec(spec)
spec.loader.exec_module(android)


class AndroidBootTests(unittest.TestCase):
    def setUp(self):
        self.payload = b'\0' * 56 + b'ARM\x64'
        self.verifier = patch.object(android, '_decode', side_effect=[20, 22, 23])
        self.verifier.start()
        self.addCleanup(self.verifier.stop)
        self.composer = patch.object(android, '_compose', return_value=21)
        self.composer.start()
        self.addCleanup(self.composer.stop)
        self.close_patcher = patch.object(android.os, 'close')
        self.closer = self.close_patcher.start()
        self.addCleanup(self.close_patcher.stop)

    def test_load_then_kexec_once(self):
        calls = []
        class Libc:
            def syscall(self, *args):
                calls.append(args)
                return 0
        self.assertEqual(android.enter_android(Libc()), 0)
        self.assertEqual(calls, [(294, 20, 21, len(android.CMDLINE), android.CMDLINE, 0),
                                 (142, android.MAGIC1, android.MAGIC2, android.REBOOT_KEXEC, 0)])
        self.assertEqual(self.closer.call_count, 4)

    def test_load_failure_never_reaches_reboot(self):
        calls = []
        class Libc:
            def syscall(self, *args):
                calls.append(args)
                return -1
        with self.assertRaises(OSError):
            android.enter_android(Libc())
        self.assertEqual(len(calls), 1)
        self.assertEqual(self.closer.call_count, 4)

    def test_hash_failure_has_no_syscall(self):
        self.verifier.stop()
        with self.assertRaises(ValueError):
            android._verified_bytes('/does/not/exist', 'bad', 100)
        self.closer.stop()


if __name__ == '__main__':
    unittest.main()
