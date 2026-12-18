#!/usr/bin/env python3
"""Host tests: what the screen tool makes of a frame and of a touch, with made-up pixels."""
import importlib.machinery
import importlib.util
import os
import pathlib
import struct
import tempfile
import unittest
import zlib

here = pathlib.Path(__file__).resolve().parent
loader = importlib.machinery.SourceFileLoader('screen', str(here / 'titan2-screen'))
spec = importlib.util.spec_from_loader('screen', loader)
screen = importlib.util.module_from_spec(spec)
loader.exec_module(screen)


class Frames(unittest.TestCase):
    def test_both_byte_orders_with_padding(self):
        pixels = bytes([1, 2, 3, 255, 4, 5, 6, 255, 9, 9, 9, 9,
                        7, 8, 9, 255, 10, 11, 12, 255, 9, 9, 9, 9])
        self.assertEqual(bytes(screen.to_rgb(pixels, 2, 2, 12, 'XR24')), bytes([3, 2, 1, 6, 5, 4, 9, 8, 7, 12, 11, 10]))
        self.assertEqual(bytes(screen.to_rgb(pixels, 2, 2, 12, 'XB24')), bytes([1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12]))

    def test_another_format_is_refused(self):
        with self.assertRaises(SystemExit):
            screen.to_rgb(b'\0' * 16, 2, 2, 8, 'NV12')

    def test_a_picture_is_a_real_png_with_the_same_pixels(self):
        rgb = bytes(range(18))
        data = screen.png_bytes(3, 2, rgb)
        self.assertEqual(data[:8], b'\x89PNG\r\n\x1a\n')
        self.assertEqual(struct.unpack('>II', data[16:24]), (3, 2))
        at = data.index(b'IDAT')
        length = struct.unpack('>I', data[at - 4:at])[0]
        raw = zlib.decompress(data[at + 4:at + 4 + length])
        self.assertEqual(raw, b'\0' + rgb[:9] + b'\0' + rgb[9:])


class Input(unittest.TestCase):
    def test_a_pixel_becomes_panel_units(self):
        self.assertEqual(screen.scale(0, 3238), 0)
        self.assertEqual(screen.scale(1439, 3238), 3238)
        self.assertEqual(screen.scale(720, 3238), 1620)
        self.assertEqual(screen.scale(5000, 3238), 3238)
        self.assertEqual(screen.scale(-5, 3238), 0)

    def test_events_end_with_a_report_and_have_the_kernels_size(self):
        data = screen.frame_of((screen.EV_KEY, 28, 1))
        self.assertEqual(len(data), 48)
        self.assertEqual(struct.unpack('@qqHHi', data[24:]), (0, 0, 0, 0, 0))

    def test_no_key_table_entry_can_reach_the_kernels_sysrq(self):
        self.assertNotIn(screen.KEY_SYSRQ, [code for _, code in screen.KEYS.values()])
        with self.assertRaises(SystemExit):
            screen.press('SYSRQ')

    def test_the_letter_table_follows_the_standard_rows(self):
        self.assertEqual((screen.LETTERS['q'], screen.LETTERS['a'], screen.LETTERS['z'], screen.LETTERS['m']), (16, 30, 44, 50))

    def test_only_keys_from_the_titan2_matrix_are_injected(self):
        codes = {code for device, code in screen.KEYS.values() if device == screen.KEYBOARD_DEVICE}
        self.assertTrue({2, 12, 15, 39, 43, 51, 53, 104, 109}.isdisjoint(codes))
        self.assertEqual(screen.KEYS['RALT'], (screen.KEYBOARD_DEVICE, 100))
        self.assertEqual(screen.ALIASES['TAB'], ('CTRL', 'I'))
        for char in '0123456789':
            self.assertIn(char, screen.ALIASES)

    def test_chords_and_text_use_only_keyboard_events(self):
        writes = []
        screen.device_named = lambda name: 7
        screen.os.write = lambda fd, data: writes.append(struct.unpack('@HHi', data[16:24]))
        screen.os.close = lambda fd: None
        sleeps = []
        screen.time.sleep = lambda seconds: sleeps.append(seconds)
        screen.chord('CTRL', 'Q', milliseconds=0)
        self.assertEqual(writes, [(1, 29, 1), (1, 16, 1), (1, 16, 0), (1, 29, 0)])
        writes.clear()
        screen.chord('TAB', milliseconds=0)
        self.assertEqual(writes, [(1, 29, 1), (1, 23, 1), (1, 23, 0), (1, 29, 0)])
        writes.clear()
        screen.type_text('aA1', milliseconds=80)
        self.assertEqual(writes, [(1, 30, 1), (1, 30, 0), (1, 42, 1), (1, 30, 1),
                                  (1, 30, 0), (1, 42, 0), (1, 100, 1), (1, 17, 1),
                                  (1, 17, 0), (1, 100, 0)])
        self.assertEqual([seconds for seconds in sleeps if seconds > 0.03], [0.08] * 3)
        writes.clear()
        screen.chord('CTRL', 'SHIFT', 'T', milliseconds=0)
        self.assertEqual(writes, [(1, 29, 1), (1, 42, 1), (1, 20, 1),
                                  (1, 20, 0), (1, 42, 0), (1, 29, 0)])
        writes.clear()
        screen.type_text('>')
        self.assertEqual(writes, [(1, 42, 1), (1, 52, 1), (1, 52, 0), (1, 42, 0)])
        with self.assertRaises(SystemExit):
            screen.press('PAGEUP')
        with self.assertRaises(SystemExit):
            screen.type_text('$')


class Guard(unittest.TestCase):
    def test_another_phone_is_refused(self):
        with tempfile.TemporaryDirectory() as folder:
            path = os.path.join(folder, 'serial')
            with open(path, 'wb') as f:
                f.write(b'SOMETHINGELSE\0')
            with self.assertRaises(SystemExit):
                screen.check_serial(path)
            with open(path, 'wb') as f:
                f.write(b'TITAN20000000001\0')
            screen.check_serial(path)


if __name__ == '__main__':
    unittest.main()
