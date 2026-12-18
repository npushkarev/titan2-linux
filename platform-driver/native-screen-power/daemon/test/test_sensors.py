#!/usr/bin/python3
# SPDX-License-Identifier: GPL-2.0-only
"""Host D-Bus + ASan/UBSan tests for screen-powerd ALS auto-brightness and call proximity blanking."""
import os
import re
import signal
import struct
import subprocess
import sys
import tempfile
import threading
import time
import unittest

import dbus
import dbus.mainloop.glib
import dbus.service
from gi.repository import GLib

HERE = os.path.dirname(os.path.abspath(__file__))
DAEMON_DIR = os.path.dirname(HERE)
SRC = os.path.join(DAEMON_DIR, 'screen-powerd.c')
INC = os.path.join(DAEMON_DIR, 'include')

SCREEN = ('com.canonical.Unity.Screen', '/com/canonical/Unity/Screen', 'com.canonical.Unity.Screen')
REPOWERD = ('com.lomiri.Repowerd', '/com/lomiri/Repowerd', 'com.lomiri.Repowerd')


def _write(path, text):
    os.makedirs(os.path.dirname(path), exist_ok=True)
    with open(path, 'w', encoding='utf-8') as f:
        f.write(text)


def _read(path):
    with open(path, encoding='utf-8') as f:
        return f.read().strip()


def _wait_until(pred, timeout=4.0, step=0.05):
    end = time.monotonic() + timeout
    while time.monotonic() < end:
        if pred():
            return True
        time.sleep(step)
    return bool(pred())


class FakePhone(dbus.service.Object):
    def __init__(self, bus):
        self.bus_name = dbus.service.BusName('org.titan2.Phone', bus=bus)
        super().__init__(self.bus_name, '/org/titan2/Phone')
        self.calls = []
        self.speaker = False

    @dbus.service.method('org.titan2.Phone', out_signature='a(ussb)')
    def Calls(self):
        return dbus.Array(
            [(dbus.UInt32(cid), dbus.String(st), dbus.String(''), dbus.Boolean(inc))
             for cid, st, inc in self.calls],
            signature='(ussb)',
        )

    @dbus.service.method('org.titan2.Phone', out_signature='b')
    def Speaker(self):
        return dbus.Boolean(self.speaker)

    @dbus.service.signal('org.titan2.Phone')
    def Changed(self):
        pass


class ScreenPowerSensorsTest(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.tmp = tempfile.TemporaryDirectory(prefix='screen-power-sensors-')
        cls.bin = os.path.join(cls.tmp.name, 'screen-powerd-asan')
        libsystemd = '/usr/lib/x86_64-linux-gnu/libsystemd.so.0'
        if not os.path.exists(libsystemd):
            libsystemd = '/usr/lib/aarch64-linux-gnu/libsystemd.so.0'
        cmd = [
            'gcc', '-O1', '-g', '-fsanitize=address,undefined', '-fno-sanitize-recover=all',
            '-std=gnu11', '-Wall', '-Wextra', '-Werror', f'-I{INC}',
            '-o', cls.bin, SRC, libsystemd,
        ]
        subprocess.run(cmd, check=True)

    @classmethod
    def tearDownClass(cls):
        cls.tmp.cleanup()

    def setUp(self):
        self.work = tempfile.TemporaryDirectory(prefix='screen-power-run-')
        self.root = os.path.join(self.work.name, 'root')
        self.bus_sock = os.path.join(self.work.name, 'system_bus')
        self.bus_addr = f'unix:path={self.bus_sock}'
        self.bus_conf = os.path.join(self.work.name, 'bus.conf')
        _write(self.bus_conf, f"""<!DOCTYPE busconfig PUBLIC "-//freedesktop//DTD D-BUS Bus Configuration 1.0//EN"
 "http://www.freedesktop.org/standards/dbus/1.0/busconfig.dtd">
<busconfig>
  <type>system</type>
  <listen>{self.bus_addr}</listen>
  <auth>EXTERNAL</auth>
  <policy context="default">
    <allow user="*"/>
    <allow own="*"/>
    <allow send_type="method_call"/>
    <allow send_type="signal"/>
    <allow send_requested_reply="true" send_type="method_return"/>
    <allow send_requested_reply="true" send_type="error"/>
    <allow receive_type="method_call"/>
    <allow receive_type="method_return"/>
    <allow receive_type="error"/>
    <allow receive_type="signal"/>
  </policy>
</busconfig>
""")
        self.env = os.environ.copy()
        self.env['DBUS_SYSTEM_BUS_ADDRESS'] = self.bus_addr
        self.env['TITAN2_SCREEN_ROOT'] = self.root

        # Minimal fake sysfs & input root
        _write(f'{self.root}/sys/class/backlight/titan2-front/panel', 'on')
        _write(f'{self.root}/sys/class/backlight/titan2-front/brightness', '128')
        _write(f'{self.root}/sys/class/backlight/titan2-front/max_brightness', '255')
        _write(f'{self.root}/sys/class/leds/titan2::kbd_backlight/brightness', '0')
        os.makedirs(f'{self.root}/dev/input', exist_ok=True)
        os.makedirs(f'{self.root}/run', exist_ok=True)
        self._fifos = []
        self._make_input(0, 'titan2-power-key')
        self._make_input(1, 'Synaptics s3706')

        self.bus_proc = subprocess.Popen(
            ['dbus-daemon', '--nofork', '--nopidfile', f'--config-file={self.bus_conf}'],
            env=self.env,
        )
        self.assertTrue(_wait_until(lambda: os.path.exists(self.bus_sock), timeout=3.0))
        self.daemon = None
        self.daemon_stderr = []
        self.phone_loop = None
        self.phone_thread = None
        self.phone_bus = None
        self.phone = None

    def tearDown(self):
        self._stop_daemon()
        self._stop_phone()
        for f in self._fifos:
            try:
                os.close(f)
            except OSError:
                pass
        if self.bus_proc.poll() is None:
            self.bus_proc.terminate()
            self.bus_proc.wait(timeout=3)
        self.work.cleanup()

    def _make_input(self, num, name):
        fifo = f'{self.root}/dev/input/event{num}'
        os.mkfifo(fifo)
        _write(f'{self.root}/sys/class/input/event{num}/device/name', name + '\n')
        _write(f'{self.root}/sys/class/input/event{num}/device/inhibited', '0')
        fd = os.open(fifo, os.O_RDWR | os.O_NONBLOCK)
        self._fifos.append(fd)
        return fd

    def _send_key(self, fd, code, value):
        ev = struct.pack('@llHHi', 0, 0, 1, code, value)
        os.write(fd, ev)

    def _start_daemon(self, *extra_args):
        self.daemon = subprocess.Popen(
            [self.bin, *extra_args],
            env=self.env,
            stdout=subprocess.PIPE,
            stderr=subprocess.PIPE,
            text=True,
        )
        self.assertTrue(_wait_until(
            lambda: 'com.canonical.Unity.Screen' in self._dbus_send(
                'org.freedesktop.DBus', '/org/freedesktop/DBus', 'org.freedesktop.DBus', 'ListNames'
            ),
            timeout=3.0,
        ))

    def _stop_daemon(self):
        if self.daemon is not None:
            if self.daemon.poll() is None:
                self.daemon.terminate()
                try:
                    _, err = self.daemon.communicate(timeout=3)
                except subprocess.TimeoutExpired:
                    self.daemon.kill()
                    _, err = self.daemon.communicate(timeout=3)
            else:
                _, err = self.daemon.communicate(timeout=3)
            self.daemon_stderr.append(err)
            # Fail loudly if ASan or UBSan reported anything
            self.assertNotIn('ERROR: AddressSanitizer', err, err)
            self.assertNotIn('runtime error:', err, err)
            self.daemon = None

    def _start_phone(self):
        dbus.mainloop.glib.DBusGMainLoop(set_as_default=True)
        self.phone_bus = dbus.bus.BusConnection(self.bus_addr)
        self.phone = FakePhone(self.phone_bus)
        self.phone_loop = GLib.MainLoop()
        self.phone_thread = threading.Thread(target=self.phone_loop.run, daemon=True)
        self.phone_thread.start()

    def _stop_phone(self):
        if self.phone_loop is not None:
            self.phone_loop.quit()
            if self.phone_thread is not None:
                self.phone_thread.join(timeout=2)
            self.phone_loop = None
            self.phone_thread = None
        if self.phone is not None:
            self.phone.remove_from_connection()
            self.phone = None
        if self.phone_bus is not None:
            self.phone_bus.close()
            self.phone_bus = None

    def _dbus_send(self, dest, path, iface, member, *args):
        res = subprocess.run(
            ['dbus-send', '--system', '--print-reply', f'--dest={dest}', path, f'{iface}.{member}', *args],
            env=self.env, capture_output=True, text=True, timeout=5,
        )
        return res.stdout + res.stderr

    def _panel(self):
        return _read(f'{self.root}/sys/class/backlight/titan2-front/panel')

    def _brightness(self):
        return int(_read(f'{self.root}/sys/class/backlight/titan2-front/brightness'))

    def _inhibited(self, num=1):
        return _read(f'{self.root}/sys/class/input/event{num}/device/inhibited')

    def _set_als(self, lux):
        _write(f'{self.root}/sys/bus/iio/devices/iio:device0/name', 'titan2-als\n')
        _write(f'{self.root}/sys/bus/iio/devices/iio:device0/in_illuminance_raw', f'{lux}\n')

    def _set_prox(self, raw, nearlevel=50):
        _write(f'{self.root}/sys/bus/iio/devices/iio:device1/name', 'titan2-proximity\n')
        _write(f'{self.root}/sys/bus/iio/devices/iio:device1/in_proximity_nearlevel', f'{nearlevel}\n')
        _write(f'{self.root}/sys/bus/iio/devices/iio:device1/in_proximity_raw', f'{raw}\n')

    def test_autobrightness_discovery_curve_and_persistence(self):
        self._start_daemon('--key-proven')
        out = self._dbus_send(*REPOWERD, 'getBrightnessParams')
        self.assertIn('boolean false', out, out)

        # Dynamically add titan2-als IIO device (simulates late sensor service load)
        self._set_als(400)
        out = self._dbus_send(*REPOWERD, 'getBrightnessParams')
        self.assertIn('boolean true', out, out)

        # Enable autobrightness -> immediate adjustment to 400 lux => 168
        self._dbus_send(*SCREEN, 'userAutobrightnessEnable', 'boolean:true')
        self.assertEqual(self._brightness(), 168)
        self.assertEqual(_read(f'{self.root}/var/lib/titan2-native/autobrightness'), '1')

        # Change lux to dark room (5 lux => 38); wait for next 2.5 s poll tick
        self._set_als(5)
        self.assertTrue(_wait_until(lambda: self._brightness() == 38, timeout=3.8),
                        f'brightness was {self._brightness()}')

        # Small lux change within hysteresis (6 lux => ~40, delta < 12) must not flicker
        self._set_als(6)
        time.sleep(2.7)
        self.assertEqual(self._brightness(), 38)

        # Disable autobrightness -> persists 0 and ignores further ALS changes
        self._dbus_send(*SCREEN, 'userAutobrightnessEnable', 'boolean:false')
        self.assertEqual(_read(f'{self.root}/var/lib/titan2-native/autobrightness'), '0')
        self._set_als(10000)
        time.sleep(2.7)
        self.assertEqual(self._brightness(), 38)

    def test_call_proximity_blanking_and_safety(self):
        self._set_prox(100, nearlevel=50)
        self._start_phone()
        self._start_daemon('--key-proven')

        # Idle (no call): proximity near must NOT blank the screen
        time.sleep(0.5)
        self.assertEqual(self._panel(), 'on')

        # Incoming ringing call: user needs screen to answer -> must NOT blank
        self.phone.calls = [(1, 'incoming', True)]
        self.phone.Changed()
        time.sleep(0.5)
        self.assertEqual(self._panel(), 'on')

        # Active call with speaker off: proximity near MUST blank screen and inhibit touch
        self.phone.calls = [(1, 'active', True)]
        self.phone.speaker = False
        self.phone.Changed()
        self.assertTrue(_wait_until(lambda: self._panel() == 'off', timeout=1.5))
        self.assertEqual(self._inhibited(1), '1')

        # Move away from ear (raw=0 < 50): screen MUST unblank immediately
        self._set_prox(0, nearlevel=50)
        self.assertTrue(_wait_until(lambda: self._panel() == 'on', timeout=1.5))
        self.assertEqual(self._inhibited(1), '0')

        # Put back near ear -> blanks again, then toggle Speaker ON -> MUST unblank
        self._set_prox(100, nearlevel=50)
        self.assertTrue(_wait_until(lambda: self._panel() == 'off', timeout=1.5))
        self.phone.speaker = True
        self.phone.Changed()
        self.assertTrue(_wait_until(lambda: self._panel() == 'on', timeout=1.5))

        # Speaker off again -> blanks, then call hangs up -> MUST unblank
        self.phone.speaker = False
        self.phone.Changed()
        self.assertTrue(_wait_until(lambda: self._panel() == 'off', timeout=1.5))
        self.phone.calls = []
        self.phone.Changed()
        self.assertTrue(_wait_until(lambda: self._panel() == 'on', timeout=1.5))

        # Active call blanks again, then phone daemon crashes/exits bus -> MUST unblank
        self.phone.calls = [(2, 'dialing', False)]
        self.phone.Changed()
        self.assertTrue(_wait_until(lambda: self._panel() == 'off', timeout=1.5))
        self._stop_phone()
        self.assertTrue(_wait_until(lambda: self._panel() == 'on', timeout=1.5))

    def test_proximity_never_blanks_without_proven_power_key(self):
        self._set_prox(100, nearlevel=50)
        self._start_phone()
        self._start_daemon()  # NO --key-proven
        self.phone.calls = [(1, 'active', True)]
        self.phone.Changed()
        time.sleep(0.6)
        self.assertEqual(self._panel(), 'on')

    def test_smart_keyboard_backlight_and_side_key(self):
        # Saved keyboard level 90 and mock hw-ctl script under test root
        _write(f'{self.root}/var/lib/titan2-native/kbd-brightness', '90\n')
        log_file = os.path.join(self.work.name, 'side-key.log')
        ctl_path = f'{self.root}/usr/local/sbin/titan2-hw-ctl'
        _write(ctl_path, f'#!/bin/sh\necho "$@" >> "{log_file}"\n')
        os.chmod(ctl_path, 0o755)
        side_fd = self._make_input(2, 'gpio_key-func')
        self._set_als(400)

        self._start_daemon('--key-proven')
        kbd = lambda: _read(f'{self.root}/sys/class/leds/titan2::kbd_backlight/brightness')
        # Startup restores saved level 90 instead of forcing 255
        self.assertEqual(kbd(), '90')
        # Side key is not inhibited
        self.assertEqual(self._inhibited(2), '0')

        # Auto-brightness in daylight (400 lux >= 120) turns keyboard backlight off (0)
        self._dbus_send(*SCREEN, 'userAutobrightnessEnable', 'boolean:true')
        self.assertEqual(kbd(), '0')
        # Dark room (10 lux <= 60) turns keyboard backlight back on at saved level 90
        self._set_als(10)
        self.assertTrue(_wait_until(lambda: kbd() == '90', timeout=3.8), f'kbd was {kbd()}')
        # Back to bright (300 lux) -> 0, then disable autobrightness -> restores 90 immediately
        self._set_als(300)
        self.assertTrue(_wait_until(lambda: kbd() == '0', timeout=3.8), f'kbd was {kbd()}')
        self._dbus_send(*SCREEN, 'userAutobrightnessEnable', 'boolean:false')
        self.assertEqual(kbd(), '90')

        # Short side-key press while screen ON invokes side-key-action short
        self._send_key(side_fd, 250, 1)
        time.sleep(0.08)
        self._send_key(side_fd, 250, 0)
        self.assertTrue(_wait_until(
            lambda: os.path.exists(log_file) and 'side-key-action short' in _read(log_file),
            timeout=1.5,
        ))

        # Turn screen off via power key (fifo 0)
        self._send_key(self._fifos[0], 116, 1)
        self._send_key(self._fifos[0], 116, 0)
        self.assertTrue(_wait_until(lambda: self._panel() == 'off', timeout=1.5))
        self.assertEqual(self._inhibited(2), '0')

        # Short press while screen OFF is ignored (pocket safety)
        before_lines = _read(log_file).splitlines()
        self._send_key(side_fd, 250, 1)
        time.sleep(0.08)
        self._send_key(side_fd, 250, 0)
        time.sleep(0.3)
        self.assertEqual(_read(log_file).splitlines(), before_lines)

        # Long press (>= 600 ms) while screen OFF invokes side-key-action long
        self._send_key(side_fd, 250, 1)
        self.assertTrue(_wait_until(
            lambda: 'side-key-action long' in _read(log_file),
            timeout=1.5,
        ))
        self._send_key(side_fd, 250, 0)

    def test_input_sleep_on_screen_off_and_wake(self):
        touch_sleep = f'{self.root}/sys/bus/i2c/drivers/titan2-touch/0-0067/sleep'
        pad_sleep = f'{self.root}/sys/bus/i2c/drivers/titan2-trackpad/2-0020/sleep'
        kbd_sleep = f'{self.root}/sys/bus/i2c/drivers/titan2-keyboard/14-0058/sleep'
        # Simulate controllers left asleep and rear touch left inhibited before daemon startup
        _write(touch_sleep, '1\n')
        _write(pad_sleep, '1\n')
        _write(kbd_sleep, '1\n')
        self._make_input(3, 'titan2-rear-touch')
        _write(f'{self.root}/sys/class/input/event3/device/inhibited', '1')
        self._set_prox(0, nearlevel=50)
        self._start_phone()
        self._start_daemon('--key-proven')

        # Startup wakes all front controllers and releases rear touch
        self.assertEqual(_read(touch_sleep), '0')
        self.assertEqual(_read(pad_sleep), '0')
        self.assertEqual(_read(kbd_sleep), '0')
        self.assertEqual(self._inhibited(3), '0')

        # Power key turns screen off -> all front controllers enter sleep, rear touch stays free
        self._send_key(self._fifos[0], 116, 1)
        self._send_key(self._fifos[0], 116, 0)
        self.assertTrue(_wait_until(lambda: self._panel() == 'off', timeout=1.5))
        self.assertEqual(_read(touch_sleep), '1')
        self.assertEqual(_read(pad_sleep), '1')
        self.assertEqual(_read(kbd_sleep), '1')
        self.assertEqual(self._inhibited(3), '0')

        # Power key press wakes screen -> all front controllers wake
        self._send_key(self._fifos[0], 116, 1)
        self._send_key(self._fifos[0], 116, 0)
        self.assertTrue(_wait_until(lambda: self._panel() == 'on', timeout=1.5))
        self.assertEqual(_read(touch_sleep), '0')
        self.assertEqual(_read(pad_sleep), '0')
        self.assertEqual(_read(kbd_sleep), '0')

        # Active call proximity blanking also sleeps and wakes all front controllers
        self.phone.calls = [(1, 'active', True)]
        self.phone.speaker = False
        self.phone.Changed()
        self._set_prox(100, nearlevel=50)
        self.assertTrue(_wait_until(lambda: self._panel() == 'off', timeout=1.5))
        self.assertEqual(_read(touch_sleep), '1')
        self.assertEqual(_read(pad_sleep), '1')
        self.assertEqual(_read(kbd_sleep), '1')

        self._set_prox(0, nearlevel=50)
        self.assertTrue(_wait_until(lambda: self._panel() == 'on', timeout=1.5))
        self.assertEqual(_read(touch_sleep), '0')
        self.assertEqual(_read(pad_sleep), '0')
        self.assertEqual(_read(kbd_sleep), '0')


if __name__ == '__main__':
    unittest.main()
