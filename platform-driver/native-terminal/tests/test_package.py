import pathlib
import subprocess
import unittest


ROOT = pathlib.Path(__file__).resolve().parents[1]


class TerminalPackageTests(unittest.TestCase):
    def test_static_manager_stays_cpp_owned(self):
        patch = (ROOT / "patches/0006-Keep-ColorSchemeManager-Cpp-owned.patch").read_text()
        self.assertIn("QQmlEngine::setObjectOwnership(manager, QQmlEngine::CppOwnership)", patch)
        self.assertNotIn("loadCustomizedTheme", patch)
        self.assertNotIn("loadCustomColorScheme", patch)
        source = (ROOT / "tests/singleton-test.cpp").read_text()
        self.assertIn("generation < 3", source)
        self.assertIn("ColorSchemeManager.findColorScheme", source)
        self.assertIn('object->property("scheme").isNull()', source)

    def test_build_is_pinned_and_tests_the_packaged_library(self):
        source_revision = "2627fe03d4c41afa04128b91adbaba09ff3371ec"
        builder = (ROOT / "build-package.sh").read_text()
        subprocess.run(["bash", "-n", str(ROOT / "build-package.sh")], check=True)
        self.assertIn(source_revision, builder)
        self.assertIn("git -C \"$source_dir\" status --porcelain", builder)
        self.assertIn('QML2_IMPORT_PATH="$stage"', builder)
        self.assertIn("0006-Keep-ColorSchemeManager-Cpp-owned.patch", builder)
        self.assertIn('git -C "$source_dir" archive', builder)
        self.assertIn('tar -xf /source.tar', builder)
        self.assertNotIn('cp -a /src/.', builder)
        self.assertIn('test "$(dpkg-parsechangelog -S Version)" = "$TITAN2_PACKAGE_VERSION"', builder)
        image = (ROOT / "Dockerfile").read_text()
        self.assertIn("ubuntu@sha256:19cad59657037cffa0ac9a48107019b768900ff1071140965827513ac866bd5e", image)
        self.assertIn("apt-get build-dep -y --no-install-recommends qmltermwidget", image)

    def test_install_checks_device_package_and_real_lifecycle(self):
        playbook = (ROOT.parent.parent / "ansible/playbooks/native-terminal.yml").read_text()
        self.assertIn("native_identity_command", playbook)
        self.assertIn("native_expected_serial is match('^TITAN2[0-9A-Za-z]+$')", playbook)
        self.assertIn("ansible_user == 'root'", playbook)
        self.assertIn("titan2-terminal-singleton-test", playbook)
        self.assertIn("dpkg --audit", playbook)
        self.assertIn("QT_QPA_PLATFORM=offscreen", playbook)
        self.assertIn("--reinstall", playbook)
        self.assertIn("dpkg-deb --fsys-tarfile", playbook)
        self.assertIn("sha256sum /usr/lib/aarch64-linux-gnu/qt5/qml/QMLTermWidget/libqmltermwidget.so", playbook)
        self.assertIn("ansible.builtin.tempfile:", playbook)
        self.assertIn("prefix: titan2-terminal-update.", playbook)
        self.assertIn("native_terminal_stage_directory.path", playbook)
        self.assertNotIn("native_terminal_stage: /var/tmp/titan2-terminal-update\n", playbook)


if __name__ == "__main__":
    unittest.main()
