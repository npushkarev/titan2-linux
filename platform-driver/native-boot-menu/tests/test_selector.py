import importlib.util
from pathlib import Path
import socket
import sys
import unittest
from unittest.mock import patch

HERE = Path(__file__).resolve().parents[1]
sys.path.insert(0, str(HERE))
spec = importlib.util.spec_from_file_location('selector', HERE / 'selector.py')
selector = importlib.util.module_from_spec(spec)
spec.loader.exec_module(selector)


selector.SERIAL_NOTE = '/dev/null'


class SelectorTests(unittest.TestCase):
    def select(self, raw, native, libc=None):
        host, device = socket.socketpair()
        try:
            host.sendall(raw)
            host.shutdown(socket.SHUT_WR)
            result = selector.enter(device.fileno(), native, libc)
            host.close()
            return result
        finally:
            device.close()

    def test_enter_executes_native_once_without_reboot(self):
        calls = []
        self.assertEqual(self.select(b'\n', lambda: calls.append('native') or 'started'), 'started')
        self.assertEqual(calls, ['native'])

    def test_timeout_never_reboots(self):
        calls = []
        self.assertEqual(self.select(b'', lambda: calls.append('native') or 'started'), 'started')
        self.assertEqual(calls, ['native'])

    def test_fastboot_does_not_start_native(self):
        calls = []
        class Libc:
            def syscall(self, *args):
                calls.append(args)
                return 0
        self.assertEqual(self.select(b'fyes\n', lambda: 'must-not-start', Libc()), 0)
        self.assertEqual(len(calls), 1)

    def test_missing_confirmation_does_not_reboot(self):
        calls = []
        class Libc:
            def syscall(self, *args):
                calls.append(args)
                return 0
        self.assertEqual(self.select(b'f\n', lambda: 'native', Libc()), 'native')
        self.assertEqual(calls, [])

    def test_recovery_is_not_confused_with_fastboot(self):
        calls = []
        class Libc:
            def syscall(self, *args):
                calls.append(args)
                return 0
        result = self.select(b'r\n', lambda: calls.append('native') or 'started', Libc())
        self.assertEqual(result, 'started')
        self.assertEqual(calls, ['native'])
    def test_main_checks_identity_and_falls_through_to_native(self):
        host, device = socket.socketpair()
        try:
            host.sendall(b'')
            host.shutdown(socket.SHUT_WR)
            result = selector.main(
                fd=device.fileno(),
                native=lambda: 'native',
                release=selector.EXPECTED_RELEASE,
                serial_reader=lambda: b'TITAN20000000001\0',
            )
            self.assertEqual(result, 'native')
            host.close()
        finally:
            device.close()

    def test_main_rejects_wrong_release_and_serial_before_menu(self):
        for release, serial in ((b'wrong', b'TITAN20000000001\0'),
                                (selector.EXPECTED_RELEASE, b'wrong\0')):
            with self.subTest(release=release, serial=serial):
                with self.assertRaises(RuntimeError):
                    selector.main(fd=0, native=lambda: 'must-not-start', release=release,
                                  serial_reader=lambda: serial)

    def test_main_fastboot_uses_the_libc_boundary_once(self):
        host, device = socket.socketpair()
        calls = []
        class Libc:
            def syscall(self, *args):
                calls.append(args)
                return 0
        try:
            host.sendall(b'fyes\n')
            result = selector.main(fd=device.fileno(), native=lambda: 'must-not-start', libc=Libc(),
                                   release=selector.EXPECTED_RELEASE,
                                   serial_reader=lambda: b'TITAN20000000001\0')
            self.assertEqual(result, 0)
            self.assertEqual(len(calls), 1)
            host.close()
        finally:
            device.close()
    def test_graphics_native_does_not_open_serial(self):
        result = selector.main(native=lambda: 'native', release=selector.EXPECTED_RELEASE,
                               serial_reader=lambda: b'TITAN20000000001\0',
                               graphics=lambda: 0)
        self.assertEqual(result, 'native')

    def test_graphics_recovery_actions_never_start_native(self):
        for action in selector.recovery.ACTIONS:
            with patch.object(selector.recovery, 'run', return_value='done') as run:
                result = selector.main(native=lambda: self.fail('native started'), libc='libc',
                                       release=selector.EXPECTED_RELEASE,
                                       serial_reader=lambda: b'TITAN20000000001\0',
                                       graphics=lambda action=action: action)
            self.assertEqual(result, 'done')
            run.assert_called_once_with(action, 'libc')

    def test_graphics_split_leaves_a_request_then_starts_native(self):
        order = []
        with patch.object(selector.recovery, 'request_split', side_effect=lambda: order.append('request')), \
                patch.object(selector.recovery, 'run') as run:
            result = selector.main(native=lambda: order.append('native') or 'native', libc='libc',
                                   release=selector.EXPECTED_RELEASE,
                                   serial_reader=lambda: b'TITAN20000000001\0',
                                   graphics=lambda: selector.recovery.SPLIT)
        self.assertEqual(result, 'native')
        self.assertEqual(order, ['request', 'native'])
        run.assert_not_called()

    class Menu:
        def __init__(self, exits_after=None, status=0):
            self.polls, self.exits_after, self.status, self.terminated = 0, exits_after, status, False

        def poll(self):
            self.polls += 1
            if self.terminated:
                return 1
            if self.exits_after is not None and self.polls > self.exits_after:
                return self.status
            return None

        def terminate(self):
            self.terminated = True

        def wait(self):
            return 1

    def serial(self, raw):
        import os
        read_end, write_end = os.pipe()
        os.write(write_end, raw)
        os.close(write_end)
        return read_end

    def test_touch_choice_is_returned_when_serial_is_silent_or_absent(self):
        def missing():
            raise OSError('no port')
        for opener in (missing, lambda: self.serial(b'')):
            menu = self.Menu(exits_after=3, status=5)
            self.assertEqual(selector.touch_or_serial(lambda: menu, opener, sleep=lambda s: None), 5)
            self.assertFalse(menu.terminated)

    def test_only_the_exact_serial_command_selects_the_split(self):
        menu = self.Menu()
        result = selector.touch_or_serial(lambda: menu, lambda: self.serial(b'AT\r\nATI\r' + selector.SPLIT_COMMAND + b'\nAT\r\x7e\x00'),
                                          sleep=lambda s: None)
        self.assertEqual(result, selector.recovery.SPLIT)
        self.assertTrue(menu.terminated)
        for noise in (b'AT\r\n' * 50, b'titan2-split-disk-ye', b'titan2-split-AT\rdisk-yes', b'titan2-split-disk-no\n', b'split\n', b'yes\n'):
            menu = self.Menu(exits_after=4, status=0)
            self.assertEqual(selector.touch_or_serial(lambda: menu, lambda noise=noise: self.serial(noise),
                                                      sleep=lambda s: None), 0)
            self.assertFalse(menu.terminated)

    def test_the_android_serial_command_selects_android_only(self):
        menu = self.Menu()
        result = selector.touch_or_serial(lambda: menu, lambda: self.serial(b'AT\r' + selector.ANDROID_COMMAND + b'\n'),
                                          sleep=lambda s: None)
        self.assertEqual(result, selector.recovery.ANDROID)
        self.assertTrue(menu.terminated)
        for noise in (b'titan2-android-ye', b'android\n', b'titan2-android-no\n'):
            menu = self.Menu(exits_after=4, status=0)
            self.assertEqual(selector.touch_or_serial(lambda: menu, lambda noise=noise: self.serial(noise),
                                                      sleep=lambda s: None), 0)

    def test_graphics_android_leaves_a_request_then_starts_native(self):
        order = []
        with patch.object(selector.recovery, 'request_android', side_effect=lambda: order.append('request')), \
                patch.object(selector.recovery, 'run') as run:
            result = selector.main(native=lambda: order.append('native') or 'native', libc='libc',
                                   release=selector.EXPECTED_RELEASE,
                                   serial_reader=lambda: b'TITAN20000000001\0',
                                   graphics=lambda: selector.recovery.ANDROID)
        self.assertEqual(result, 'native')
        self.assertEqual(order, ['request', 'native'])
        run.assert_not_called()
        self.assertFalse(hasattr(selector, 'slot_boot'))


if __name__ == '__main__':
    unittest.main()
