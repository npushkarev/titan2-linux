import pathlib
import subprocess
import tempfile
import unittest


ROOT = pathlib.Path(__file__).resolve().parent


class DebugCollectorTests(unittest.TestCase):
    def test_full_capture_is_private_and_excludes_input_contents(self):
        source = (ROOT / "collect-debug.sh").read_text()
        subprocess.run(["bash", "-n", str(ROOT / "collect-debug.sh")], check=True)
        self.assertIn("umask 077", source)
        self.assertIn("TITAN2*)", source)
        self.assertIn('mktemp -d "$base/capture.XXXXXX"', source)
        self.assertIn("journalctl -b --no-pager -o short-precise", source)
        self.assertIn("weston-debug timeline", source)
        self.assertIn("dma_buf/bufinfo", source)
        self.assertIn('diagnostic capture must run as root', source)
        self.assertIn('diagnostic directory must be root-owned', source)
        self.assertIn('stat -c %u -- "$base"', source)
        for forbidden in ("/dev/input", "evtest", "xauth", "show-environment", "/fd", "passwd"):
            self.assertNotIn(forbidden, source)

    def test_capture_is_installed_and_fetched_only_when_requested(self):
        playbook = (ROOT.parent.parent / "ansible/playbooks/native-screen-tool.yml").read_text()
        self.assertIn("collect-debug.sh", playbook)
        self.assertGreaterEqual(playbook.count("native_screen_debug_capture is defined"), 3)
        self.assertIn("mode: '0600'", playbook)
        self.assertIn("Create the protected diagnostic capture directory", playbook)
        self.assertIn("Fetch the diagnostic package outside Git with private permissions", playbook)
        self.assertIn("flat: true\n        mode: '0600'", playbook)
        self.assertIn("native_screen_terminal_debug | default(false) | bool", playbook)
        self.assertIn("/usr/bin/gdb", playbook)
        self.assertIn("native_screen_debug_input_method | default('maliit')", playbook)
        self.assertIn("native_screen_debug_launcher_override", playbook)
        self.assertIn("native_screen_debug_arguments", playbook)
        self.assertIn("native_screen_wayland_display | default('wayland-0')", playbook)
        self.assertIn("native_screen_app_id | default('lomiri-terminal-app')", playbook)
        self.assertIn("PAMName=login", playbook)
        self.assertIn("native_screen_debug_user | default(true) | bool", playbook)
        self.assertIn("StandardOutput=journal", playbook)
        self.assertIn("native_screen_debug_manager", playbook)
        self.assertIn("'--unit=' + (native_screen_debug_unit", playbook)
        self.assertIn("'QT_IM_MODULE=' + (native_screen_debug_input_method", playbook)
        self.assertNotIn('"--unit={{', playbook)

    def test_journal_survives_reboots_without_unbounded_growth(self):
        config = (ROOT / "full-logging.conf").read_text()
        for setting in ("Storage=persistent", "ReadKMsg=yes", "MaxLevelStore=debug",
                        "RateLimitIntervalSec=0", "SystemMaxUse=256M", "MaxRetentionSec=14day"):
            self.assertIn(setting, config)
        playbook = (ROOT.parent.parent / "ansible/playbooks/native-screen-tool.yml").read_text()
        self.assertIn("journalctl, --flush", playbook)
        self.assertIn("journalctl --verify", playbook)
        self.assertIn("native_screen_journal_rotate | default(true) | bool", playbook)
        self.assertIn("native_screen_journal_quarantine | default(false) | bool", playbook)
        self.assertIn("select('search', '@')", playbook)
        self.assertIn("journal-corruption", playbook)
        self.assertNotIn("rm -f /var/log/journal", playbook)
        source = (ROOT / "collect-debug.sh").read_text()
        self.assertIn("journalctl -b -1", source)
        self.assertIn("kernel-warnings.log", source)

    def test_terminal_stress_uses_private_result_files(self):
        source = (ROOT / "terminal-test.sh").read_text()
        subprocess.run(["bash", "-n", str(ROOT / "terminal-test.sh")], check=True)
        for check in ("seq 1 100000", "long_text", "sha256sum", "tab-completion",
                      "CTRL+SHIFT+T", "tab switching by touch", "CTRL+SHIFT+W",
                      "flip-bench.py keys 96", "weston-debug timeline", "type exit"):
            self.assertIn(check, source)
        self.assertIn("setInactivityTimeouts ii 3600 3550", source)
        self.assertIn("setInactivityTimeouts ii 60 45", source)
        self.assertIn("loginctl unlock-session", source)
        self.assertIn('cat "$keyboard_input/inhibited"', source)
        self.assertNotIn("app_log_start", source)
        self.assertIn("sha256sum $results/long-output.out > $results/long-output-hash.hash", source)
        self.assertIn("started_iso=$(date '+%Y-%m-%d %H:%M:%S')", source)
        self.assertIn("journal_log=$results/journal-since-start.log", source)
        self.assertIn("could not read the new journal", source)
        self.assertIn("could not search the new journal", source)
        self.assertIn('install -d -m 0700', source)
        for forbidden in ("/dev/input", "evtest", "xauth", "show-environment"):
            self.assertNotIn(forbidden, source)
        playbook = (ROOT.parent.parent / "ansible/playbooks/native-screen-tool.yml").read_text()
        self.assertIn("native_screen_terminal_test | default(false) | bool", playbook)
        self.assertIn("Require a direct terminal when starting it and testing it together", playbook)
        self.assertIn("native_screen_debug_launcher | length == 0", playbook)

    def test_stop_only_lomiri_must_really_release_the_display(self):
        root = ROOT.parent.parent
        script = (root / "ansible/roles/titan2_native_lomiri/files/start-lomiri").read_text()
        tasks = (root / "ansible/roles/titan2_native_lomiri/tasks/main.yml").read_text()
        self.assertIn("Lomiri or Weston is still running after the stop request", script)
        self.assertIn("! pgrep -x weston", script)
        self.assertIn("systemctl show -p ActiveState --value", script)
        self.assertIn("session_unit_stopped titan2-lomiri-session.service", script)
        stop_block = script.split('if [ "${TITAN2_STOP_ONLY:-0}" = 1 ]; then', 1)[1].split("\n\n# The drop-ins", 1)[0]
        self.assertIn("exit 1", stop_block)
        self.assertEqual(tasks.count("when: not (native_lomiri_stop | default(false) | bool)"), 4)

    def test_display_cma_outlives_userspace_drm_references(self):
        root = ROOT.parent.parent
        source = (root / "platform-driver/native-lk-display/titan2-lk-kms.c").read_text()
        self.assertIn("drmm_add_action_or_reset(drm, release_display_cma, dev)", source)
        self.assertNotIn("devm_add_action_or_reset(dev, release_display_cma, dev)", source)
        self.assertIn("static void release_display_cma(struct drm_device *drm, void *data)", source)
        alloc = source.index("lk = devm_drm_dev_alloc")
        bind = source.index("ret = select_display_cma(dev, drm)")
        register = source.index("ret = drm_dev_register")
        self.assertLess(alloc, bind)
        self.assertLess(bind, register)
        screen_power = (root / "ansible/roles/titan2_native_session/files/titan2-native-screen-power.service").read_text()
        self.assertIn("Wants=titan2-native-pwm.service", screen_power)
        self.assertIn("After=titan2-native-bringup.service titan2-native-pwm.service", screen_power)

    def test_terminal_status_helper_preserves_real_exit_codes(self):
        source = (ROOT / "terminal-test.sh").read_text()
        self.assertIn("titan2_terminal_status $results/$label.status", source)
        self.assertIn("titan2_terminal_status $results/tab-completion.status", source)
        self.assertNotIn("printf 0 > $results/$label.status", source)
        self.assertNotIn("printf 0 > $results/tab-completion.status", source)
        self.assertIn("the terminal status helper did not load", source)
        marker = "cat > \"$helper\" <<'EOF'\n"
        helper = source.split(marker, 1)[1].split("\nEOF\n", 1)[0].replace("@NONCE@", "testnonce") + "\n"
        with tempfile.TemporaryDirectory() as folder:
            helper_path = pathlib.Path(folder) / "helper"
            helper_path.write_text(helper)
            script = (
                'source "$1"; '
                '( set -e; false; printf unexpected > "$2/unexpected" ); '
                'titan2_terminal_status "$2/false" || :; '
                '( set -e; exit 37 ); titan2_terminal_status "$2/code" || :; '
                '( set -e; true ); titan2_terminal_status "$2/true"'
            )
            subprocess.run(["bash", "-c", script, "_", str(helper_path), folder], check=True)
            self.assertEqual((pathlib.Path(folder) / "false").read_text(), "1 testnonce\n")
            self.assertEqual((pathlib.Path(folder) / "code").read_text(), "37 testnonce\n")
            self.assertEqual((pathlib.Path(folder) / "true").read_text(), "0 testnonce\n")
            self.assertFalse((pathlib.Path(folder) / "unexpected").exists())
        self.assertIn('if ! mkdir -m 0700 -- "$results"; then', source)
        self.assertIn('return "$valid"', source)

    def test_terminal_arguments_cannot_inject_shell_or_options(self):
        script = ROOT / "terminal-test.sh"
        valid = "/var/tmp/titan2-terminal-acceptance-host-test"
        cases = [
            ("-bad", valid),
            ("unit", "/tmp/titan2-terminal-acceptance-host-test"),
            ("unit", valid + " space"),
            ("unit", valid + "line\nbreak"),
            ("unit", valid + ";false"),
            ("unit", valid + "/child"),
            ("unit", valid + "..bad"),
        ]
        for unit, results in cases:
            with self.subTest(unit=unit, results=results):
                completed = subprocess.run(["bash", str(script), unit, results], capture_output=True)
                self.assertEqual(completed.returncode, 2)
                self.assertIn(b"invalid", completed.stderr)


if __name__ == "__main__":
    unittest.main()
