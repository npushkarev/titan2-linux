#!/usr/bin/env python3
"""The titan2,titan2+,ru keymap compiled by libxkbcommon, the library Mir uses, and typed key by key: latched Shift
and alt, Fn+Space to Russian and back, the Russian letters and the seven of them on alt. Skips where libxkbcommon or the XKB data
is missing."""
import ctypes
import ctypes.util
import os
import pathlib
import shutil
import tempfile
import unittest

HERE = pathlib.Path(__file__).resolve().parent
SYMBOLS = HERE / 'xkb-symbols-titan2'
# evdev codes, as the keyboard module sends them; XKB keycodes are these plus 8.
KEY = {'esc': 1, 'shift': 42, 'alt': 100, 'fn': 56, 'space': 57, 'enter': 28,
       'q': 16, 'w': 17, 'e': 18, 'r': 19, 't': 20, 'y': 21, 'u': 22, 'i': 23, 'o': 24, 'p': 25,
       'a': 30, 's': 31, 'd': 32, 'f': 33, 'g': 34, 'h': 35, 'j': 36, 'k': 37, 'l': 38,
       'z': 44, 'x': 45, 'c': 46, 'v': 47, 'b': 48, 'n': 49, 'm': 50}


class RuleNames(ctypes.Structure):
    _fields_ = [('rules', ctypes.c_char_p), ('model', ctypes.c_char_p), ('layout', ctypes.c_char_p),
                ('variant', ctypes.c_char_p), ('options', ctypes.c_char_p)]


def load():
    name = ctypes.util.find_library('xkbcommon')
    if not name or not os.path.isdir('/usr/share/X11/xkb/rules'):
        raise unittest.SkipTest('no libxkbcommon or XKB data')
    lib = ctypes.CDLL(name)
    lib.xkb_context_new.restype = ctypes.c_void_p
    lib.xkb_context_new.argtypes = [ctypes.c_int]
    lib.xkb_context_include_path_append.argtypes = [ctypes.c_void_p, ctypes.c_char_p]
    lib.xkb_context_include_path_append_default.argtypes = [ctypes.c_void_p]
    lib.xkb_keymap_new_from_names.restype = ctypes.c_void_p
    lib.xkb_keymap_new_from_names.argtypes = [ctypes.c_void_p, ctypes.POINTER(RuleNames), ctypes.c_int]
    lib.xkb_state_new.restype = ctypes.c_void_p
    lib.xkb_state_new.argtypes = [ctypes.c_void_p]
    lib.xkb_state_update_key.argtypes = [ctypes.c_void_p, ctypes.c_uint32, ctypes.c_int]
    lib.xkb_state_key_get_utf8.argtypes = [ctypes.c_void_p, ctypes.c_uint32, ctypes.c_char_p, ctypes.c_size_t]
    return lib


class Keyboard:
    """A state that keys go through as Mir puts them: each key's text is read before its press updates the state."""

    def __init__(self, lib, keymap):
        self.lib = lib
        self.state = lib.xkb_state_new(keymap)

    def press(self, *names):
        """Holds the keys in order and releases them in reverse; returns the text of the last one."""
        text = ''
        for n in names:
            buf = ctypes.create_string_buffer(16)
            self.lib.xkb_state_key_get_utf8(self.state, KEY[n] + 8, buf, 16)
            text = buf.value.decode()
            self.lib.xkb_state_update_key(self.state, KEY[n] + 8, 1)
        for n in reversed(names):
            self.lib.xkb_state_update_key(self.state, KEY[n] + 8, 0)
        return text

    def type(self, *steps):
        """Each step is a key name or a tuple of keys held together; the texts joined."""
        return ''.join(self.press(*(s if isinstance(s, tuple) else (s,))) for s in steps)


class Titan2Layout(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.lib = load()
        cls.dir = tempfile.mkdtemp()
        os.mkdir(os.path.join(cls.dir, 'symbols'))
        shutil.copy(SYMBOLS, os.path.join(cls.dir, 'symbols', 'titan2'))
        ctx = cls.lib.xkb_context_new(1)  # XKB_CONTEXT_NO_DEFAULT_INCLUDES
        cls.lib.xkb_context_include_path_append(ctx, cls.dir.encode())
        cls.lib.xkb_context_include_path_append_default(ctx)
        # The keymap Lomiri sets from the account's one source, xkb "titan2,titan2+,ru": layouts, then variants.
        names = RuleNames(b'evdev', b'pc105', b'titan2,titan2', b',ru', b'')
        cls.keymaps = {'titan2,titan2+,ru': cls.lib.xkb_keymap_new_from_names(ctx, ctypes.byref(names), 0)}

    @classmethod
    def tearDownClass(cls):
        shutil.rmtree(cls.dir, ignore_errors=True)

    def keyboard(self, russian=False):
        keymap = self.keymaps['titan2,titan2+,ru']
        self.assertTrue(keymap, 'the keymap did not compile')
        kb = Keyboard(self.lib, keymap)
        if russian:
            kb.press('fn', 'space')
        return kb

    def test_letters_and_held_shift(self):
        self.assertEqual(self.keyboard().type('h', 'i', ('shift', 'q'), 'w', 'space'), 'hiQw ')

    def test_a_shift_tap_gives_one_capital(self):
        self.assertEqual(self.keyboard().type('shift', 'q', 'w'), 'Qw')

    def test_a_shift_double_tap_holds_capitals_until_the_next_tap(self):
        self.assertEqual(self.keyboard().type('shift', 'shift', 'q', 'w', 'shift', 'e'), 'QWe')

    def test_alt_still_reaches_the_printed_symbols(self):
        self.assertEqual(self.keyboard().type(('alt', 'w'), 'alt', 'q', 'q', ('alt', 'b'), ('alt', 'm')), '10q.?')

    def test_fn_space_switches_to_russian_and_back(self):
        self.assertEqual(self.keyboard().type(('fn', 'space'), 'g', 'h', 'b', 'd', 't', 'n', ('fn', 'space'), 'h', 'i'),
                         'привет' + 'hi')

    def test_russian_letters_where_jcuken_has_them(self):
        self.assertEqual(self.keyboard(russian=True).type('g', 'h', 'b', 'd', 't', 'n', 'space'), 'привет ')

    def test_shift_and_alt_latch_in_russian_too(self):
        self.assertEqual(self.keyboard(russian=True).type('shift', 'g', 'h', 'alt', 'q', 'alt', 'g'), 'Пр0б')

    def test_the_seven_russian_letters_on_alt(self):
        kb = self.keyboard(russian=True)
        self.assertEqual(kb.type(*[('alt', k) for k in 'gitpokl']), 'бжёхъэю')
        self.assertEqual(kb.type('shift', ('alt', 't'), ('shift', 'alt', 'g')), 'ЁБ')

    def test_digits_and_punctuation_stay_put_in_russian(self):
        self.assertEqual(self.keyboard(russian=True).type(*[('alt', k) for k in 'qwersdfxcvbnmzuyjah']),
                         '0123456789.,?!-)+@#')


if __name__ == '__main__':
    unittest.main()
