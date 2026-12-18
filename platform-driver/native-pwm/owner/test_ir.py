"""ir command: frame encoding and the order of the transmitter calls; no device."""
import importlib.machinery
import importlib.util
from pathlib import Path
import struct
import unittest
from unittest import mock

SOURCE = Path(__file__).resolve().parent / "ir"
loader = importlib.machinery.SourceFileLoader("titan2_ir", str(SOURCE))
ir = importlib.util.module_from_spec(importlib.util.spec_from_loader("titan2_ir", loader))
loader.exec_module(ir)


class Frames(unittest.TestCase):
    def test_nec_lg_power(self):
        pulses = ir.frame(["nec", "0x04", "0x08"])
        self.assertEqual(len(pulses), 2 + 64 + 1)
        self.assertEqual(pulses[:2], [9000, 4500])
        # address 0x04 LSB first: bit 2 set
        self.assertEqual(pulses[2 + 2 * 2 + 1], 1690)
        self.assertEqual(pulses[2 + 1], 560)
        self.assertEqual(ir.frame(["tv-lg", "power"]), pulses)

    def test_necext_hisense_uses_00_bf(self):
        pulses = ir.frame(["tv-hisense", "power"])
        self.assertEqual(pulses, ir.frame(["necext", "0x00", "0xBF", "0x0D"]))
        # First byte 0x00 (all 0s), second byte 0xBF (bit 6 is 0, others 1).
        byte0_spaces = [pulses[2 + 2 * i + 1] for i in range(8)]
        self.assertEqual(byte0_spaces, [560] * 8)
        byte1_spaces = [pulses[18 + 2 * i + 1] for i in range(8)]
        self.assertEqual(byte1_spaces, [1690, 1690, 1690, 1690, 1690, 1690, 560, 1690])

    def test_samsung_repeats_the_address(self):
        pulses = ir.frame(["tv-samsung", "power"])
        self.assertEqual(pulses[:2], [4500, 4500])
        self.assertEqual(pulses[2:18], pulses[18:34])

    def test_sony_sirc12_frame(self):
        pulses = ir.frame(["tv-sony", "power"])
        self.assertEqual(pulses[0], 2400)
        self.assertEqual(len(pulses), 1 + 24)
        self.assertEqual(ir.frame(["sony", "0x01", "0x15"]), pulses)

    def test_rc5_manchester_and_toggle(self):
        p0 = ir.frame(["tv-philips", "power"], toggle=0)
        p1 = ir.frame(["tv-philips", "power"], toggle=1)
        self.assertNotEqual(p0, p1)
        for p in (p0, p1):
            self.assertEqual(len(p) % 2, 1)
            self.assertTrue(all(v in (889, 1778) for v in p))
        # Explicit RC5 toggle argument matches --toggle flag.
        self.assertEqual(ir.frame(["rc5", "0x00", "0x0C", "1"]), p1)
        # RC5X command >= 64 clears S2 bit, producing a merged 1778 us leading mark.
        p_up = ir.frame(["tv-philips", "up"], toggle=0)
        self.assertEqual(p_up[0], 1778)
        self.assertEqual(len(p_up) % 2, 1)
        self.assertEqual(ir.default_carrier("tv-philips"), 36000)

    def test_panasonic_kaseikyo_frame(self):
        pulses = ir.frame(["tv-panasonic", "power"])
        self.assertEqual(pulses, ir.frame(["panasonic", "128", "0", "61"]))
        # 2 header + 48 bits * 2 + 1 trailing mark = 99 pulses
        self.assertEqual(len(pulses), 99)
        self.assertEqual(pulses[:2], [3456, 1728])
        self.assertEqual(pulses[-1], 432)
        self.assertEqual(ir.default_carrier("tv-panasonic"), 36700)

    def test_toshiba_nec_preset(self):
        self.assertEqual(ir.frame(["tv-toshiba", "power"]), ir.frame(["nec", "0x40", "0x12"]))

    def test_all_tv_presets_have_core_buttons_and_valid_frames(self):
        core = ("power", "mute", "input", "menu", "vol+", "vol-", "ch+", "ch-",
                "up", "down", "left", "right", "ok", "back", "home", "exit",
                "0", "1", "2", "3", "4", "5", "6", "7", "8", "9")
        for brand in ir.BUTTONS:
            for btn in core:
                pulses = ir.frame([brand, btn])
                self.assertEqual(len(pulses) % 2, 1, f"{brand} {btn}")
                self.assertLessEqual(len(pulses), ir.MAX_PULSES)
                self.assertLessEqual(sum(pulses), ir.MAX_TOTAL_US)

    def test_coolix_ac_words_and_dual_packet_encoding(self):
        # Verified against IRremoteESP8266 kCoolixDefaultState (Auto, 25C, FanAuto0) = 0xB21FC8.
        self.assertEqual(ir.coolix_word("auto", 25, "auto"), 0xB21FC8)
        # Cool 22C Med -> mode=0b00, fan=0b010, temp=22 (idx 5 -> 0x7).
        self.assertEqual(ir.coolix_word("cool", 22, "med"), 0xB25F70)
        # Fan-only mode uses mode=0b01 and temp=0xE.
        self.assertEqual(ir.coolix_word("fan", 22, "max"), 0xB23FE4)

        pulses = ir.frame(["coolix-ac", "off"])
        # Dual packet: 99 + 1 (5244 us gap) + 99 = 199 pulses, identical halves.
        self.assertEqual(len(pulses), 199)
        self.assertEqual(pulses[99], 5244)
        self.assertEqual(pulses[:99], pulses[100:])
        self.assertEqual(pulses[:2], [4692, 4416])
        self.assertEqual(ir.frame(["coolix-ac", "on", "cool", "22", "auto"])[99], 5244)

    def test_gree_ac_state_checksum_and_framing(self):
        # Power Off, Auto, 25C, Fan Auto matches IRGreeAC::stateReset() + checksum.
        b = ir.gree_bytes(False, "auto", 25, "auto")
        self.assertEqual(b[:7], [0x00, 0x09, 0x20, 0x50, 0x00, 0x20, 0x00])
        # Checksum: (10 + (0+9+0+0) + (0+2+0)) & 0xF = 21 & 0xF = 5 -> b[7] = 0x50.
        self.assertEqual(b[7], 0x50)

        pulses = ir.frame(["gree-ac", "on", "cool", "22", "max", "swing", "turbo"])
        # 2 header + 64 b1 + 6 footer + 2 gap + 64 b2 + 1 trailing = 139 pulses.
        self.assertEqual(len(pulses), 139)
        self.assertEqual(pulses[:2], [9000, 4500])
        self.assertEqual(pulses[72:74], [620, 19980])
        self.assertEqual(pulses[-1], 620)
        self.assertEqual(len(ir.frame(["gree-ac", "off"])), 139)

    def test_bad_input(self):
        bad = (
            ["nec", "0x100", "1"],
            ["necext", "0x00", "0xBF"],
            ["rc5", "0x20", "0x0C"],
            ["rc5", "0x00", "0x0C", "2"],
            ["coolix-ac", "on", "cool", "15", "auto"],
            ["coolix-ac", "bogus"],
            ["gree-ac", "on", "cool", "31", "auto"],
            ["gree-ac", "on", "cool", "22", "auto", "unknown"],
            ["raw", "100", "200"],
            ["tv-lg", "fly"],
            ["foo"],
            [],
        )
        for args in bad:
            with self.assertRaises(ValueError, msg=repr(args)):
                ir.frame(args)

    def test_duty_cycle_before_the_frame_and_carriers(self):
        calls = []
        carriers = []
        def fake_ioctl(fd, req, arg):
            calls.append(req)
            if req == ir.SET_SEND_CARRIER:
                carriers.append(struct.unpack("I", arg)[0])

        with mock.patch.object(ir.os, "open", return_value=7), mock.patch.object(ir.os, "close"), \
                mock.patch.object(ir.fcntl, "ioctl", side_effect=fake_ioctl), \
                mock.patch.object(ir.os, "write", side_effect=lambda fd, data: calls.append(len(data))), \
                mock.patch.object(ir.time, "sleep"):
            self.assertEqual(ir.main(["--repeat", "2", "raw", "9000", "4500", "560"]), 0)
            self.assertEqual(ir.main(["--toggle", "1", "tv-philips", "power"]), 0)
            self.assertEqual(ir.main(["tv-panasonic", "power"]), 0)
            self.assertEqual(ir.main(["--repeat", "1", "tv-sony", "power"]), 0)
        self.assertEqual(calls[:4], [ir.SET_SEND_DUTY_CYCLE, ir.SET_SEND_CARRIER, 12, 12])
        self.assertEqual(carriers, [38000, 36000, 36700, 40000])


if __name__ == "__main__":
    unittest.main()
