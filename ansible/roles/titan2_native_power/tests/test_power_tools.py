#!/usr/bin/env python3
"""Host unit tests for titan2-status, titan2-hw-ctl, titan2-torch, and titan2-power-profile."""
import builtins
import importlib.machinery
import importlib.util
import io
import json
import os
import pathlib
import stat
import subprocess
import sys
import tempfile
import types
import unittest
from unittest import mock

FILES_DIR = pathlib.Path(__file__).resolve().parent.parent / 'files'


def load_script(name, filename):
    loader = importlib.machinery.SourceFileLoader(name, str(FILES_DIR / filename))
    spec = importlib.util.spec_from_loader(name, loader)
    mod = importlib.util.module_from_spec(spec)
    loader.exec_module(mod)
    return mod


status_mod = load_script('titan2_status', 'titan2-status')
hwctl_mod = load_script('titan2_hw_ctl', 'titan2-hw-ctl')
torch_mod = load_script('titan2_torch', 'titan2-torch')


class Titan2StatusTests(unittest.TestCase):
    def test_never_reads_scp_raw_and_never_leaks_cellular_identifiers(self):
        fake_imei = '359999001122334'
        fake_imsi = '250020000123456'
        fake_iccid = '89701020000123456789'
        opened_paths = []
        real_open = builtins.open

        with tempfile.TemporaryDirectory() as tmp:
            root = pathlib.Path(tmp)
            # Fake IIO device with both name and *_raw files (raw must NEVER be opened)
            iio_dev = root / 'iio:device0'
            iio_dev.mkdir()
            (iio_dev / 'name').write_text('titan2-als\n', encoding='utf-8')
            (iio_dev / 'in_illuminance_raw').write_text('999\n', encoding='utf-8')
            (iio_dev / 'in_accel_x_raw').write_text('123\n', encoding='utf-8')

            def fake_glob(pattern):
                if pattern == '/sys/bus/iio/devices/iio:device*/name':
                    return [str(iio_dev / 'name')]
                if 'titan2-touch' in pattern:
                    return [str(root / 'ft_sleep')]
                if 'titan2-trackpad' in pattern:
                    return [str(root / 'tp_sleep')]
                if 'titan2-keyboard' in pattern:
                    return [str(root / 'kb_sleep')]
                if 'titan2-rear-touch' in pattern:
                    return [str(root / 'rt_sleep')]
                return []

            (root / 'ft_sleep').write_text('1\n', encoding='utf-8')
            (root / 'tp_sleep').write_text('1\n', encoding='utf-8')
            (root / 'kb_sleep').write_text('1\n', encoding='utf-8')
            (root / 'rt_sleep').write_text('0\n', encoding='utf-8')

            def tracking_open(path, *args, **kwargs):
                pstr = os.fspath(path)
                opened_paths.append(pstr)
                return real_open(path, *args, **kwargs)

            # Fake dbus module that exposes sensitive properties which titan2-status must ignore
            class FakeObj:
                def __init__(self, path):
                    self.path = path

            class FakeIface:
                def __init__(self, _obj, iface):
                    self.iface = iface

                def GetModems(self):
                    return [('/ril_0', {
                        'Interfaces': ['org.ofono.SimManager', 'org.ofono.NetworkRegistration'],
                        'Serial': fake_imei,
                    })]

                def GetProperties(self):
                    if self.iface == 'org.ofono.SimManager':
                        return {
                            'Present': True,
                            'SubscriberIdentity': fake_imsi,
                            'CardIdentifier': fake_iccid,
                            'SubscriberNumbers': ['+70000000099'],
                        }
                    if self.iface == 'org.ofono.NetworkRegistration':
                        return {
                            'Status': 'registered',
                            'Name': 'TestNet',
                            'Technology': 'lte',
                            'Strength': 82,
                        }
                    return {}

            class FakeBus:
                def get_object(self, _svc, path):
                    return FakeObj(path)

            fake_dbus = types.SimpleNamespace(SystemBus=FakeBus, Interface=FakeIface)

            def fake_exists(path):
                if path == '/run/titan2-rear-touch.inhibited':
                    return True
                return False

            def fake_run(*argv, timeout=3):
                if argv[:2] == ('ip', '-4'):
                    return 0, 'ccmni1 UP 192.0.2.5/32'
                if argv[:2] == ('systemctl', 'is-active'):
                    return 0, 'active'
                if argv[:2] == ('systemctl', '--failed'):
                    return 0, ''
                if argv and argv[0] == '/usr/local/sbin/titan2-power-profile':
                    return 0, 'balanced'
                return 1, ''

            with mock.patch.object(builtins, 'open', side_effect=tracking_open), \
                 mock.patch.object(status_mod.glob, 'glob', side_effect=fake_glob), \
                 mock.patch.object(status_mod.os.path, 'exists', side_effect=fake_exists), \
                 mock.patch.object(status_mod, '_run', side_effect=fake_run), \
                 mock.patch.dict(sys.modules, {'dbus': fake_dbus}):
                data = status_mod.collect_status()

        # Verify zero *_raw files were ever touched
        self.assertFalse(any(p.endswith('_raw') for p in opened_paths), f'touched raw IIO: {opened_paths}')
        # Verify input sleep + inhibited reporting
        self.assertEqual(data['input'], {
            'front_touch': 'sleep',
            'trackpad': 'sleep',
            'keyboard': 'sleep',
            'rear_touch': 'awake',
            'rear_touch_inhibited': True,
        })
        human = status_mod.format_human(data)
        serialized = json.dumps(data, sort_keys=True)
        self.assertIn(
            'Input:    front_touch=sleep | trackpad=sleep | keyboard=sleep | rear_touch=awake(inhibited)',
            human,
        )
        self.assertIn('Cellular: SIM=ready | registered | TestNet lte 82% | data=ccmni1', human)
        for secret in (fake_imei, fake_imsi, fake_iccid, '+70000000099'):
            self.assertNotIn(secret, human)
            self.assertNotIn(secret, serialized)


class Titan2HwCtlTests(unittest.TestCase):
    def test_kbd_backlight_clamps_and_persists_atomically(self):
        with tempfile.TemporaryDirectory() as tmp:
            led = os.path.join(tmp, 'kbd_led')
            state = os.path.join(tmp, 'state', 'kbd-brightness')
            with mock.patch.object(hwctl_mod, 'KBD_LED', led), \
                 mock.patch.object(hwctl_mod, 'KBD_STATE', state):
                self.assertEqual(hwctl_mod.main(['kbd-backlight', '999']), 0)
                self.assertEqual(pathlib.Path(led).read_text(encoding='utf-8'), '255\n')
                self.assertEqual(pathlib.Path(state).read_text(encoding='utf-8'), '255\n')
                self.assertEqual(hwctl_mod.main(['kbd-backlight', '-10']), 0)
                self.assertEqual(pathlib.Path(led).read_text(encoding='utf-8'), '0\n')
                self.assertEqual(pathlib.Path(state).read_text(encoding='utf-8'), '0\n')

    def test_vibrate_and_gpu_idle_bounds(self):
        with tempfile.TemporaryDirectory() as tmp:
            vib = pathlib.Path(tmp) / 'vib'
            vib.mkdir()
            gpu = os.path.join(tmp, 'idle_power_off')
            with mock.patch.object(hwctl_mod, 'VIB_DIR', str(vib)), \
                 mock.patch.object(hwctl_mod, 'GPU_IDLE', gpu):
                self.assertEqual(hwctl_mod.main(['vibrate', '5']), 0)
                self.assertEqual((vib / 'duration').read_text(encoding='utf-8'), '20\n')
                self.assertEqual((vib / 'activate').read_text(encoding='utf-8'), '1\n')
                self.assertEqual(hwctl_mod.main(['vibrate', '9000']), 0)
                self.assertEqual((vib / 'duration').read_text(encoding='utf-8'), '1000\n')
                self.assertEqual(hwctl_mod.main(['gpu-idle', '1']), 0)
                self.assertEqual(pathlib.Path(gpu).read_text(encoding='utf-8'), 'Y\n')
                self.assertEqual(hwctl_mod.main(['gpu-idle', '0']), 0)
                self.assertEqual(pathlib.Path(gpu).read_text(encoding='utf-8'), 'N\n')
                self.assertEqual(hwctl_mod.main(['gpu-idle', '2']), 2)

    def test_headset_skips_alsa_when_typec_fails(self):
        calls = []

        def fake_run(argv, **_kwargs):
            calls.append(argv)
            if argv[0] == hwctl_mod.TYPEC_BIN:
                return types.SimpleNamespace(returncode=1)
            return types.SimpleNamespace(returncode=0)

        with mock.patch.object(hwctl_mod.subprocess, 'run', side_effect=fake_run), \
             mock.patch.object(hwctl_mod.os.path, 'exists', return_value=True):
            self.assertEqual(hwctl_mod.main(['headset', 'audio']), 1)
        self.assertEqual(calls, [[hwctl_mod.TYPEC_BIN, 'headset', 'audio']])

    def test_headset_applies_alsa_on_success(self):
        calls = []

        def fake_run(argv, **_kwargs):
            calls.append(argv)
            return types.SimpleNamespace(returncode=0)

        with mock.patch.object(hwctl_mod.subprocess, 'run', side_effect=fake_run), \
             mock.patch.object(hwctl_mod.os.path, 'exists', return_value=True):
            self.assertEqual(hwctl_mod.main(['headset', 'headset']), 0)
        self.assertEqual(calls[0], [hwctl_mod.TYPEC_BIN, 'headset', 'audio'])
        self.assertEqual(len(calls), 1 + len(hwctl_mod.ALSA_HEADPHONE_ON))

    def test_side_key_get_set_and_actions(self):
        with tempfile.TemporaryDirectory() as tmp:
            sk = os.path.join(tmp, 'side-key')
            with mock.patch.object(hwctl_mod, 'SIDE_KEY_STATE', sk), \
                 mock.patch.object(hwctl_mod, 'pulse_haptic') as haptic:
                # Default is torch
                self.assertEqual(hwctl_mod.read_side_key_action(), 'torch')
                self.assertEqual(hwctl_mod.main(['side-key', 'set', 'invalid']), 2)
                self.assertEqual(hwctl_mod.main(['side-key', 'set', 'rear']), 0)
                self.assertEqual(hwctl_mod.read_side_key_action(), 'rear')

                # Rear awake -> sleep
                calls = []

                def fake_run(argv, **_kwargs):
                    calls.append(argv)
                    if argv == [hwctl_mod.REAR_BIN, 'ctl', 'status']:
                        return types.SimpleNamespace(returncode=0, stdout=b'{"awake": true}')
                    return types.SimpleNamespace(returncode=0, stdout=b'')

                with mock.patch.object(hwctl_mod.subprocess, 'run', side_effect=fake_run):
                    self.assertEqual(hwctl_mod.main(['side-key-action', 'short']), 0)
                haptic.assert_called_once_with(45)
                self.assertEqual(calls[-1], [hwctl_mod.REAR_BIN, 'ctl', 'sleep'])

                # None action skips haptic and subprocess
                haptic.reset_mock()
                self.assertEqual(hwctl_mod.main(['side-key', 'set', 'none']), 0)
                with mock.patch.object(hwctl_mod.subprocess, 'run') as sub:
                    self.assertEqual(hwctl_mod.main(['side-key-action', 'short']), 0)
                haptic.assert_not_called()
                sub.assert_not_called()

    def test_rear_set_clamps_and_rejects_unknown_commands(self):
        calls = []

        def fake_run(argv, **_kwargs):
            calls.append(argv)
            return types.SimpleNamespace(returncode=0)

        with mock.patch.object(hwctl_mod.subprocess, 'run', side_effect=fake_run):
            self.assertEqual(hwctl_mod.main(['rear-set', '1', '5', '999', 'bogus']), 0)
            self.assertEqual(calls[-1], [
                hwctl_mod.REAR_BIN, 'ctl', 'set',
                '--enabled', '1', '--brightness', '20', '--timeout', '300', '--page', 'clock',
            ])
            self.assertEqual(hwctl_mod.main(['autobrightness', '1']), 0)
            self.assertEqual(calls[-1][-1], 'true')
            self.assertEqual(hwctl_mod.main([]), 2)
            self.assertEqual(hwctl_mod.main(['unknown-cmd']), 2)


class Titan2TorchTests(unittest.TestCase):
    def test_running_checks_pid_and_cmdline(self):
        with tempfile.TemporaryDirectory() as tmp:
            pid_file = os.path.join(tmp, 'torch.pid')
            pathlib.Path(pid_file).write_text('12345\n', encoding='utf-8')
            real_open = builtins.open

            def fake_open(path, *args, **kwargs):
                if os.fspath(path) == '/proc/12345/cmdline':
                    return io.BytesIO(b'/usr/bin/python3\x00/usr/local/sbin/titan2-torch\x00on\x00')
                return real_open(path, *args, **kwargs)

            with mock.patch.object(torch_mod, 'PID', pid_file), \
                 mock.patch.object(builtins, 'open', side_effect=fake_open):
                self.assertEqual(torch_mod.running(), 12345)

            def other_proc(path, *args, **kwargs):
                if os.fspath(path) == '/proc/12345/cmdline':
                    return io.BytesIO(b'/usr/bin/sleep\x0010\x00')
                return real_open(path, *args, **kwargs)

            with mock.patch.object(torch_mod, 'PID', pid_file), \
                 mock.patch.object(builtins, 'open', side_effect=other_proc):
                self.assertIsNone(torch_mod.running())

    def test_hold_closes_all_fds_and_unlinks_pid_on_chip_id_mismatch(self):
        closed_fds = []
        device_closed = []
        gpio_low_calls = []

        class FakeDev:
            def close(self):
                device_closed.append(True)

        def fake_ioctl(fd, req, arg):
            if fd == 100 and req == torch_mod.gpio_ioctl(0x07, torch_mod.ctypes.sizeof(torch_mod.Req)):
                arg.fd = 101
                return 0
            if fd == 101 and req == torch_mod.gpio_ioctl(0x0F, torch_mod.ctypes.sizeof(torch_mod.Vals)):
                gpio_low_calls.append((arg.bits, arg.mask))
                return 0
            # I2C_RDWR: leave DEVICE_ID = 0x00 (mismatch != 0x3a)
            return 0

        with tempfile.TemporaryDirectory() as tmp:
            pid_file = os.path.join(tmp, 'torch.pid')
            pathlib.Path(pid_file).write_text('999\n', encoding='utf-8')
            with mock.patch.object(torch_mod, 'PID', pid_file), \
                 mock.patch.object(torch_mod.os, 'open', return_value=100), \
                 mock.patch.object(torch_mod.os, 'close', side_effect=closed_fds.append), \
                 mock.patch.object(torch_mod.fcntl, 'ioctl', side_effect=fake_ioctl), \
                 mock.patch.object(torch_mod.glob, 'glob', return_value=['/sys/bus/platform/devices/11e01000.i2c/i2c-14']), \
                 mock.patch.object(builtins, 'open', return_value=FakeDev()), \
                 mock.patch.object(torch_mod.time, 'sleep'), \
                 mock.patch.object(torch_mod.signal, 'signal'):
                with self.assertRaises(OSError):
                    torch_mod.hold()

            self.assertEqual(gpio_low_calls, [(0, 1)])
            self.assertEqual(device_closed, [True])
            self.assertEqual(closed_fds, [101, 100])
            self.assertFalse(os.path.exists(pid_file))

    def test_status_and_off_commands(self):
        buf = io.StringIO()
        with mock.patch.object(torch_mod, 'running', return_value=None), \
             mock.patch.object(sys, 'stdout', buf):
            self.assertEqual(torch_mod.main(['status']), 0)
        self.assertEqual(buf.getvalue().strip(), 'off')

        seq = iter([4321, None])
        buf = io.StringIO()
        with mock.patch.object(torch_mod, 'running', side_effect=lambda: next(seq)), \
             mock.patch.object(torch_mod.os, 'kill') as killer, \
             mock.patch.object(sys, 'stdout', buf):
            self.assertEqual(torch_mod.main(['off']), 0)
        killer.assert_called_once_with(4321, torch_mod.signal.SIGTERM)
        self.assertEqual(buf.getvalue().strip(), 'off')


class Titan2PowerProfileTests(unittest.TestCase):
    def test_syntax_and_profile_transitions(self):
        script = FILES_DIR / 'titan2-power-profile'
        chk = subprocess.run(['sh', '-n', str(script)], check=False)
        self.assertEqual(chk.returncode, 0)

        with tempfile.TemporaryDirectory() as tmp:
            tmp_path = pathlib.Path(tmp)
            env_file = tmp_path / 'thermald.env'
            copy_script = tmp_path / 'titan2-power-profile'
            copy_script.write_text(
                script.read_text(encoding='utf-8').replace(
                    'ENV=/etc/titan2-native/thermald.env',
                    f'ENV={env_file}',
                ),
                encoding='utf-8',
            )
            copy_script.chmod(0o755)
            stub_bin = tmp_path / 'bin'
            stub_bin.mkdir()
            log_file = tmp_path / 'systemctl.log'
            systemctl = stub_bin / 'systemctl'
            systemctl.write_text(
                f'#!/bin/sh\necho "$*" >> "{log_file}"\nexit 0\n',
                encoding='utf-8',
            )
            systemctl.chmod(stat.S_IRWXU)
            env = {**os.environ, 'PATH': f"{stub_bin}:{os.environ.get('PATH', '')}"}

            # Default get when env file missing
            r = subprocess.run([str(copy_script), 'get'], capture_output=True, text=True, env=env, check=False)
            self.assertEqual((r.returncode, r.stdout.strip()), (0, 'performance'))

            # Invalid profile rejected with exit 2
            bad = subprocess.run([str(copy_script), 'set', 'turbo'], capture_output=True, text=True, env=env, check=False)
            self.assertEqual(bad.returncode, 2)
            self.assertFalse(env_file.exists())

            # All three valid profiles set exact A78 ceiling and restart thermald
            for name, khz in (('eco', '1400000'), ('balanced', '2000000'), ('performance', '2500000')):
                res = subprocess.run([str(copy_script), 'set', name], capture_output=True, text=True, env=env, check=False)
                self.assertEqual((res.returncode, res.stdout.strip()), (0, name))
                self.assertEqual(env_file.read_text(encoding='utf-8'), f'TITAN2_PROFILE={name}\nTITAN2_A78_MAX={khz}\n')
                got = subprocess.run([str(copy_script), 'get'], capture_output=True, text=True, env=env, check=False)
                self.assertEqual((got.returncode, got.stdout.strip()), (0, name))

            self.assertIn('restart titan2-thermald.service', log_file.read_text(encoding='utf-8'))


if __name__ == '__main__':
    unittest.main()
