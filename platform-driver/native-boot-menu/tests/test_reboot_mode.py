import importlib.util
from pathlib import Path
import unittest

HERE = Path(__file__).resolve().parents[1]
spec = importlib.util.spec_from_file_location('reboot_mode', HERE / 'reboot_mode.py')
mode = importlib.util.module_from_spec(spec)
spec.loader.exec_module(mode)


class RebootModeTests(unittest.TestCase):
    def test_exact_arm64_fastboot_syscall(self):
        calls = []
        class Libc:
            def syscall(self, *args):
                calls.append(args)
                return 0
        self.assertEqual(mode.enter_fastboot(Libc()), 0)
        self.assertEqual(calls, [(142, 0xFEE1DEAD, 0x28121969, 0xA1B2C3D4, b'bootloader')])

    def test_error_is_not_a_success(self):
        class Libc:
            def syscall(self, *args):
                return -1
        with self.assertRaises(OSError):
            mode.enter_fastboot(Libc())


if __name__ == '__main__':
    unittest.main()
