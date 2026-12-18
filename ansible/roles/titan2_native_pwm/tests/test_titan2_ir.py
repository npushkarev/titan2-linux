"""Unit and contract tests for Titan 2 Universal IR Remote (titan2-ir + Main.qml + ir)."""
import importlib.machinery
import importlib.util
import os
from pathlib import Path
import re
import stat
import tempfile
import unittest

REPO = Path(__file__).resolve().parents[4]
APP_SRC = REPO / "ansible" / "roles" / "titan2_native_pwm" / "files" / "titan2-ir"
QML_SRC = REPO / "ansible" / "roles" / "titan2_native_pwm" / "files" / "Main.qml"
IR_SRC = REPO / "platform-driver" / "native-pwm" / "owner" / "ir"


def _load(name, path):
    loader = importlib.machinery.SourceFileLoader(name, str(path))
    spec = importlib.util.spec_from_loader(name, loader)
    mod = importlib.util.module_from_spec(spec)
    loader.exec_module(mod)
    return mod


app = _load("titan2_ir_app", APP_SRC)
ir = _load("titan2_ir_cli", IR_SRC)


class StatePersistenceTests(unittest.TestCase):
    def test_save_and_load_roundtrip_and_permissions(self):
        with tempfile.TemporaryDirectory() as tmp:
            path = os.path.join(tmp, "titan2-ir", "state.json")
            state = app.default_state()
            state["tab"] = 2
            state["tv_brand"] = 5
            state["ac_brand"] = 1
            state["ac_temp"] = 16
            state["ac_swing"] = True
            state["haptic"] = False
            state["custom"] = [
                {"name": "Projector", "protocol": "nec", "code": "0x04, 0x08"},
                {"name": "Strip", "protocol": "raw", "code": "9000 4500 560"},
            ]
            app.save_state(path, state)
            self.assertEqual(stat.S_IMODE(os.stat(os.path.dirname(path)).st_mode), 0o700)
            self.assertEqual(stat.S_IMODE(os.stat(path).st_mode), 0o600)
            self.assertEqual(os.listdir(os.path.dirname(path)), ["state.json"])

            loaded = app.load_state(path)
            self.assertEqual(loaded["tab"], 2)
            self.assertEqual(loaded["tv_brand"], 5)
            self.assertEqual(loaded["ac_brand"], 1)
            self.assertEqual(loaded["ac_temp"], 16)
            self.assertTrue(loaded["ac_swing"])
            self.assertFalse(loaded["haptic"])
            self.assertEqual(loaded["custom"], [
                {"name": "Projector", "protocol": "nec", "code": "0x04 0x08"},
                {"name": "Strip", "protocol": "raw", "code": "9000 4500 560"},
            ])

    def test_sanitize_clamps_and_drops_corrupt_entries(self):
        cleaned = app.sanitize_state({
            "tab": 99,
            "tv_brand": -5,
            "ac_brand": 0,  # coolix min is 17
            "ac_temp": 10,
            "ac_mode": "bad",
            "custom": [
                {"name": "Good", "protocol": "panasonic", "code": "128 0 61"},
                {"name": "", "protocol": "nec", "code": "0x04 0x08"},
                {"name": "BadCode", "protocol": "nec", "code": "0x100 0x08"},
                "not-a-dict",
            ],
        })
        self.assertEqual(cleaned["tab"], 2)
        self.assertEqual(cleaned["tv_brand"], 0)
        self.assertEqual(cleaned["ac_temp"], 17)
        self.assertEqual(cleaned["ac_mode"], 0)
        self.assertEqual(cleaned["custom"], [
            {"name": "Good", "protocol": "panasonic", "code": "128 0 61"},
        ])


class CustomParserAndArgvTests(unittest.TestCase):
    def test_all_custom_protocols_build_valid_ir_frames(self):
        samples = (
            ("nec", "0x04 0x08"),
            ("necext", "0x00, 0xBF, 0x0D"),
            ("samsung", "7; 2"),
            ("sony", "0x01 0x15"),
            ("rc5", "0 12"),
            ("panasonic", "128 0 61"),
            ("raw", "9000 4500 560 560 560"),
        )
        for proto, code in samples:
            argv = app.build_custom_argv("/usr/local/bin/ir", proto, code, rc5_toggle=1)
            # Strip binary and optional --toggle flag, feed directly into ir.frame().
            cli_args = argv[1:]
            tog = 0
            if cli_args[:1] == ["--toggle"]:
                tog = int(cli_args[1])
                cli_args = cli_args[2:]
            pulses = ir.frame(cli_args, toggle=tog)
            self.assertEqual(len(pulses) % 2, 1, f"{proto} {code}")

    def test_custom_parser_rejects_invalid_inputs(self):
        bad = (
            ("unknown", "0x04 0x08"),
            ("nec", ""),
            ("nec", "0x04"),
            ("nec", "0x100 0x08"),
            ("necext", "0x00 0xBF"),
            ("sony", "32 10"),
            ("rc5", "0 128"),
            ("panasonic", "128 0"),
            ("raw", "9000 4500"),
            ("raw", "0 500 500"),
            ("raw", " ".join(["50000"] * 41)),  # > 2s total
        )
        for proto, code in bad:
            with self.assertRaises(ValueError, msg=f"{proto} {code}"):
                app.parse_custom_code(proto, code)

    def test_tv_argv_and_rc5_toggle(self):
        self.assertEqual(
            app.build_tv_argv("/usr/local/bin/ir", "tv-lg", "power", rc5_toggle=1),
            ["/usr/local/bin/ir", "tv-lg", "power"],
        )
        self.assertEqual(
            app.build_tv_argv("/usr/local/bin/ir", "tv-philips", "vol+", rc5_toggle=0),
            ["/usr/local/bin/ir", "--toggle", "0", "tv-philips", "vol+"],
        )
        self.assertEqual(
            app.build_tv_argv("/usr/local/bin/ir", "tv-philips", "vol+", rc5_toggle=1),
            ["/usr/local/bin/ir", "--toggle", "1", "tv-philips", "vol+"],
        )

    def test_ac_argv_produces_valid_ir_frames(self):
        for action in ("on", "off", "swing", "turbo", "led", "sleep"):
            argv = app.build_ac_argv("/usr/local/bin/ir", "coolix-ac", action, "cool", 16, "auto")
            pulses = ir.frame(argv[1:])
            self.assertEqual(len(pulses), 199)
            if action == "on":
                self.assertIn("17", argv)  # clamped from 16 -> 17 for Coolix

        for action, swing, turbo in (("on", False, False), ("on", True, True), ("off", False, False)):
            argv = app.build_ac_argv(
                "/usr/local/bin/ir", "gree-ac", action, "heat", 16, "max", swing=swing, turbo=turbo,
            )
            pulses = ir.frame(argv[1:])
            self.assertEqual(len(pulses), 139)


class QmlContractTests(unittest.TestCase):
    def test_qml_tv_buttons_exist_in_ir_presets(self):
        qml = QML_SRC.read_text(encoding="utf-8")
        # Collect all literal button names passed to sendButton / beginHold / clickHoldButton.
        btns = set(re.findall(r'(?:sendButton|beginHold|clickHoldButton)\("([^"]+)"\)', qml))
        self.assertTrue({"power", "mute", "input", "menu", "vol+", "vol-", "ch+", "ch-",
                         "up", "down", "left", "right", "ok", "back", "home", "exit", "0"}.issubset(btns))
        media = {"play", "pause", "stop"}
        for brand_id, _ in app.TV_BRANDS:
            self.assertIn(brand_id, ir.BUTTONS)
            for btn in btns:
                if btn in media and brand_id not in app.TV_MEDIA_BRANDS:
                    continue
                self.assertIn(btn, ir.BUTTONS[brand_id], f"{brand_id} missing {btn}")

    def test_qml_irctl_members_exist_in_bridge(self):
        qml = QML_SRC.read_text(encoding="utf-8")
        src = APP_SRC.read_text(encoding="utf-8")
        members = set(re.findall(r'\birctl\.([A-Za-z_][A-Za-z0-9_]*)', qml))
        self.assertTrue(members)
        for member in members:
            self.assertRegex(src, rf'\bdef {re.escape(member)}\b', f"Bridge missing {member}")


if __name__ == "__main__":
    unittest.main()
