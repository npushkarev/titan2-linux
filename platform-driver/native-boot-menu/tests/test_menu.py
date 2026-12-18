import importlib.util
import os
from pathlib import Path
import socket
import unittest

HERE = Path(__file__).resolve().parents[1]
spec = importlib.util.spec_from_file_location('boot_menu', HERE / 'menu.py')
menu = importlib.util.module_from_spec(spec)
spec.loader.exec_module(menu)


class MenuTests(unittest.TestCase):
    def choose(self, chunks, waits=None):
        chunks = list(chunks)
        waits = [True] * len(chunks) if waits is None else list(waits)
        output = []
        result = menu.run(
            lambda: chunks.pop(0) if chunks else b'',
            lambda seconds: waits.pop(0) if waits else False,
            output.append,
        )
        return result, b''.join(output)

    def test_timeout_defaults_to_native(self):
        result, output = self.choose([], [False])
        self.assertEqual(result, menu.NATIVE)
        self.assertIn(b'default', output)

    def test_eof_defaults_to_native(self):
        self.assertEqual(self.choose([b''])[0], menu.NATIVE)

    def test_enter_selects_native_before_any_later_input(self):
        self.assertEqual(self.choose([b'\n', b'fyes\n'])[0], menu.NATIVE)

    def test_explicit_native(self):
        self.assertEqual(self.choose([b'n'])[0], menu.NATIVE)

    def test_fastboot_requires_the_second_confirmation(self):
        result, _ = self.choose([b'f', b'y', b'e', b's', b'\n'])
        self.assertEqual(result, menu.FASTBOOT)

    def test_missing_or_wrong_confirmation_never_reaches_fastboot(self):
        for raw in (b'f', b'f\n', b'fno\n', b'fYES\n'):
            with self.subTest(raw=raw):
                self.assertEqual(self.choose([raw])[0], menu.NATIVE)

    def test_recovery_is_not_silently_accepted(self):
        result, output = self.choose([b'r', b'f', b'y', b'e', b's', b'\n'])
        self.assertEqual(result, menu.FASTBOOT)
        self.assertIn(b'not admitted', output)

    def test_unknown_input_is_bounded_and_falls_back_to_native(self):
        result, output = self.choose([b'x', b'!'])
        self.assertEqual(result, menu.NATIVE)
        self.assertIn(b'Use n, f+yes or r', output)

    def test_invalid_timeout_is_refused(self):
        for value in (0, -1, 11):
            with self.subTest(value=value):
                with self.assertRaises(ValueError):
                    menu.run(lambda: b'n', lambda _: True, lambda _: None, timeout=value)

    def test_real_bidirectional_serial_socket(self):
        host, device = socket.socketpair()
        try:
            host.sendall(b'fyes\n')
            self.assertEqual(menu.serve(device.fileno()), menu.FASTBOOT)
            host.close()
        finally:
            device.close()

    def test_core_has_no_execution_or_flash_path(self):
        source = (HERE / 'menu.py').read_text()
        for forbidden in ('subprocess', 'systemctl', 'kexec', '/dev/sd', 'dd if=', 'flash'):
            self.assertNotIn(forbidden, source)


if __name__ == '__main__':
    unittest.main()
