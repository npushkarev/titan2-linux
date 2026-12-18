import importlib.util
from pathlib import Path
import sys
import unittest
from unittest.mock import patch

HERE = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(HERE))
spec = importlib.util.spec_from_file_location('recovery', HERE / 'recovery.py')
recovery = importlib.util.module_from_spec(spec)
spec.loader.exec_module(recovery)


class Libc:
    def __init__(self, result=0):
        self.calls = []
        self.result = result

    def syscall(self, *args):
        self.calls.append(args)
        return self.result


class RecoveryTests(unittest.TestCase):
    def test_restart_and_power_off_use_exact_arm64_reboot_commands(self):
        for action, command in ((recovery.REBOOT, 0x01234567), (recovery.POWEROFF, 0x4321FEDC)):
            libc = Libc()
            with patch.object(recovery.os, 'sync') as sync:
                self.assertEqual(recovery.run(action, libc), 0)
            sync.assert_called_once()
            self.assertEqual(libc.calls, [(142, 0xFEE1DEAD, 0x28121969, command, 0)])

    def test_fastboot_uses_the_reviewed_bootloader_request(self):
        libc = Libc()
        self.assertEqual(recovery.run(recovery.FASTBOOT, libc), 0)
        self.assertEqual(libc.calls, [(142, 0xFEE1DEAD, 0x28121969, 0xA1B2C3D4, b'bootloader')])

    def test_failed_request_raises_and_is_not_retried(self):
        libc = Libc(result=-1)
        with patch.object(recovery.os, 'sync'), self.assertRaises(OSError):
            recovery.run(recovery.REBOOT, libc)
        self.assertEqual(len(libc.calls), 1)

    def test_unknown_and_retired_actions_are_refused(self):
        for action in (0, 1, 2, 7, 8, -1, None):
            libc = Libc()
            with self.assertRaises(ValueError):
                recovery.run(action, libc)
            self.assertEqual(libc.calls, [])

    def test_shell_starts_once_then_executes_the_page_choice(self):
        for choice in (recovery.REBOOT, recovery.FASTBOOT, recovery.POWEROFF):
            libc, order = Libc(), []
            with patch.object(recovery.os, 'sync'):
                result = recovery.run(recovery.SHELL, libc,
                                      spawn=lambda: order.append('shell'),
                                      display=lambda choice=choice: order.append('page') or choice,
                                      hold=lambda: self.fail('held'))
            self.assertEqual(result, 0)
            self.assertEqual(order, ['shell', 'page'])
            self.assertEqual(len(libc.calls), 1)

    def test_shell_never_returns_to_linux(self):
        def broken():
            raise OSError('no display')
        for display in (lambda: 0, lambda: 1, lambda: 2, lambda: recovery.SHELL, broken):
            libc = Libc()
            result = recovery.run(recovery.SHELL, libc, spawn=lambda: None,
                                  display=display, hold=lambda: 'held')
            self.assertEqual(result, 'held')
            self.assertEqual(libc.calls, [])

    def test_shell_command_is_the_existing_rescue_getty(self):

        self.assertIn('/r89/rescue.sh', recovery.GETTY)
        self.assertEqual(recovery.GETTY[:4], ('/bin/busybox', 'setsid', '/bin/busybox', 'getty'))
        with patch.object(recovery.os.path, 'exists', return_value=False), \
                patch.object(recovery.os, 'spawnv') as spawnv:
            self.assertIsNone(recovery._spawn_shell())
        spawnv.assert_not_called()

    def test_split_is_only_a_request_file_and_never_a_recovery_action(self):
        import tempfile
        with self.assertRaises(ValueError):
            recovery.run(recovery.SPLIT, Libc())
        self.assertNotIn(recovery.SPLIT, recovery.ACTIONS)
        with tempfile.TemporaryDirectory() as folder:
            path = folder + '/request'
            recovery.request_split(path)
            self.assertEqual(Path(path).read_bytes(), b'')
            with self.assertRaises(FileExistsError):
                recovery.request_split(path)

    def test_module_has_no_storage_or_slot_path(self):
        source = (HERE / 'recovery.py').read_text()
        for word in ('/dev/sd', 'pwrite', 'mount(', 'kexec', 'mkfs', 'import slot_boot'):
            self.assertNotIn(word, source)


if __name__ == '__main__':
    unittest.main()
