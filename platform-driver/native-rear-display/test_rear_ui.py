"""Offline unit tests for titan2-rear-ui renderer, gestures, config, and DRM helpers."""
import importlib.machinery
import importlib.util
import pathlib
import tempfile
import time
import unittest

here = pathlib.Path(__file__).resolve().parent
loader = importlib.machinery.SourceFileLoader('titan2_rear_ui', str(here / 'titan2-rear-ui'))
spec = importlib.util.spec_from_loader('titan2_rear_ui', loader)
u = importlib.util.module_from_spec(spec)
loader.exec_module(u)


class RearUITests(unittest.TestCase):
    def sample_telemetry(self):
        return {
            'capacity': 75,
            'status': 'Charging',
            'current_ma': 1720,
            'voltage_mv': 4080,
            'batt_temp_c': 32.5,
            'cpu_temp_c': 41.0,
            'wlan_ip': '192.0.2.10',
            'torch_on': False,
            'uptime': '2H 15M',
            'gpu_on': False,
            'gpu_idle_pm': True,
            'rtc_time': '20:30:00',
            'profile': 'performance',
            'charger': {
                'usb_present': True,
                'input_limit_ma': 2600,
                'typec': {'rp_ma': 3000, 'orientation': 'cc2'},
                'pd': {'active': False, 'contract': None},
                'adc': {'vbus_mv': 4825.0, 'ibus_ma': 2060.0},
            },
        }

    def test_canvas_respects_pitch_and_pixel_packing(self):
        c = u.Canvas(410, 502, pitch=1664)
        self.assertEqual(len(c.buf), 1664 * 502)
        c.fill_rect(10, 20, 4, 3, (0x12, 0x34, 0x56))
        off = 20 * 1664 + 10 * 4
        self.assertEqual(bytes(c.buf[off:off + 4]), bytes([0x56, 0x34, 0x12, 0xff]))

    def test_all_pages_render_nonzero_pixels_within_bounds(self):
        now = time.struct_time((2026, 12, 15, 22, 55, 0, 1, 349, 0))
        tel = self.sample_telemetry()
        for page in u.PAGES:
            c = u.Canvas(410, 502, pitch=1664)
            u.render_page(c, page, tel, now_struct=now)
            self.assertGreater(sum(1 for b in c.buf if b != 0), 5000, f'page {page} looked blank')

    def test_pattern_page_has_white_border_and_rgb_bars(self):
        c = u.Canvas(410, 502, pitch=1664)
        u.render_page(c, 'pattern', self.sample_telemetry())
        self.assertEqual(bytes(c.buf[0:4]), bytes([0xff, 0xff, 0xff, 0xff]))
        off = 58 * 1664 + 40 * 4
        b, g, r, _ = c.buf[off:off + 4]
        self.assertGreater(r, 200)
        self.assertLess(b, 60)

    def test_pd_contract_renders_on_clock_page(self):
        tel = self.sample_telemetry()
        tel['charger']['pd'] = {'active': True, 'contract': {'voltage_mv': 9000, 'current_ma': 2000}}
        c = u.Canvas(410, 502, pitch=1664)
        u.render_page(c, 'clock', tel, now_struct=time.struct_time((2026, 12, 15, 12, 34, 0, 1, 349, 0)))
        self.assertGreater(sum(1 for b in c.buf if b != 0), 5000)

    def test_tools_page_changes_color_when_torch_on(self):
        tel = self.sample_telemetry()
        c_off = u.Canvas(410, 502, pitch=1664)
        u.render_page(c_off, 'tools', tel)
        tel['torch_on'] = True
        c_on = u.Canvas(410, 502, pitch=1664)
        u.render_page(c_on, 'tools', tel)
        off = (u.TORCH_BTN_Y0 + 10) * 1664 + 60 * 4
        self.assertNotEqual(bytes(c_off.buf[off:off + 4]), bytes(c_on.buf[off:off + 4]))

    def test_touch_tracker_distinguishes_tap_and_swipe(self):
        t = u.TouchTracker()
        # Tap at (200, 350)
        g = t.feed_events([
            (3, 57, 1), (3, 53, 200), (3, 54, 350), (1, 330, 1),
            (3, 53, 210), (3, 54, 360), (3, 57, -1), (1, 330, 0),
        ])
        self.assertEqual(g, [('tap', 210, 360)])
        # Swipe down from y=100 to y=300
        g2 = t.feed_events([
            (1, 330, 1), (3, 53, 200), (3, 54, 100),
            (3, 54, 300), (1, 330, 0),
        ])
        self.assertEqual(g2, [('swipe', 0, 200)])

    def test_config_roundtrip_and_clamping(self):
        with tempfile.TemporaryDirectory() as tmp:
            path = str(pathlib.Path(tmp) / 'rear.json')
            u.save_config({
                'enabled': False, 'notify_wake': False,
                'quiet_enabled': True, 'quiet_start': 99, 'quiet_end': -5,
                'brightness': 999, 'timeout_s': 30, 'page': 'tools',
            }, path)
            cfg = u.load_config(path)
            self.assertEqual(cfg, {
                'enabled': False, 'notify_wake': False,
                'quiet_enabled': True, 'quiet_start': 23, 'quiet_end': 0,
                'brightness': 255, 'timeout_s': 30, 'page': 'tools',
            })

    def test_quiet_hours_and_alert_wake_policy(self):
        cfg = {'enabled': True, 'notify_wake': True, 'quiet_enabled': True, 'quiet_start': 23, 'quiet_end': 7}
        t_23 = time.struct_time((2026, 12, 15, 23, 0, 0, 1, 349, 0))
        t_03 = time.struct_time((2026, 12, 16, 3, 15, 0, 2, 350, 0))
        t_07 = time.struct_time((2026, 12, 16, 7, 0, 0, 2, 350, 0))
        t_14 = time.struct_time((2026, 12, 16, 14, 0, 0, 2, 350, 0))
        self.assertTrue(u.is_quiet_hour(cfg, t_23))
        self.assertTrue(u.is_quiet_hour(cfg, t_03))
        self.assertFalse(u.is_quiet_hour(cfg, t_07))
        self.assertFalse(u.is_quiet_hour(cfg, t_14))

        # Night DND suppresses SMS wake, while incoming calls STILL wake
        self.assertFalse(u.should_wake_for_alert('sms', cfg, t_03))
        self.assertTrue(u.should_wake_for_alert('incoming', cfg, t_03))
        # Outside quiet hours both wake
        self.assertTrue(u.should_wake_for_alert('sms', cfg, t_14))
        self.assertTrue(u.should_wake_for_alert('incoming', cfg, t_14))
        # Daytime window (13..15)
        day_cfg = {**cfg, 'quiet_start': 13, 'quiet_end': 15}
        self.assertTrue(u.is_quiet_hour(day_cfg, t_14))
        self.assertFalse(u.is_quiet_hour(day_cfg, t_03))
        # Disabled quiet mode lets SMS wake at night
        off_cfg = {**cfg, 'quiet_enabled': False}
        self.assertTrue(u.should_wake_for_alert('sms', off_cfg, t_03))
        # Disabled rear display or notify_wake suppresses everything
        self.assertFalse(u.should_wake_for_alert('incoming', {**cfg, 'enabled': False}, t_14))
        self.assertFalse(u.should_wake_for_alert('incoming', {**cfg, 'notify_wake': False}, t_14))

    def test_dnd_badge_and_tools_als_render(self):
        tel = self.sample_telemetry()
        tel['quiet_active'] = True
        tel['quiet_enabled'] = True
        tel['als_lux'] = 320
        now = time.struct_time((2026, 12, 16, 2, 10, 0, 2, 350, 0))
        c_clock = u.Canvas(410, 502, pitch=1664)
        u.render_page(c_clock, 'clock', tel, now_struct=now)
        self.assertGreater(sum(1 for b in c_clock.buf if b != 0), 5000)
        c_tools = u.Canvas(410, 502, pitch=1664)
        u.render_page(c_tools, 'tools', tel, now_struct=now)
        self.assertGreater(sum(1 for b in c_tools.buf if b != 0), 5000)

    def test_power_events_and_quiet_hours_policy(self):
        cfg = {'enabled': True, 'notify_wake': True, 'quiet_enabled': True, 'quiet_start': 23, 'quiet_end': 7}
        t_day = time.struct_time((2026, 12, 16, 14, 0, 0, 2, 350, 0))
        t_night = time.struct_time((2026, 12, 16, 2, 0, 0, 2, 350, 0))

        unplugged = {'capacity': 50, 'status': 'Discharging', 'usb_present': False}
        plugged = {'capacity': 50, 'status': 'Charging', 'usb_present': True}
        self.assertEqual(u.evaluate_power_event(unplugged, plugged), 'charger_plugged')
        self.assertIsNone(u.evaluate_power_event(plugged, plugged))
        self.assertTrue(u.should_wake_for_power_event('charger_plugged', cfg, t_day))
        self.assertFalse(u.should_wake_for_power_event('charger_plugged', cfg, t_night))

        ok_bat = {'capacity': 16, 'status': 'Discharging', 'usb_present': False}
        low_bat = {'capacity': 15, 'status': 'Discharging', 'usb_present': False}
        still_low = {'capacity': 14, 'status': 'Discharging', 'usb_present': False}
        self.assertEqual(u.evaluate_power_event(ok_bat, low_bat), 'low_battery')
        self.assertIsNone(u.evaluate_power_event(low_bat, still_low))
        self.assertTrue(u.should_wake_for_power_event('low_battery', cfg, t_day))
        self.assertFalse(u.should_wake_for_power_event('low_battery', cfg, t_night))

        tel = self.sample_telemetry()
        tel['charge_full_mah'] = 4465
        tel['charge_design_mah'] = 5050
        tel['cycle_count'] = 26
        c_pwr = u.Canvas(410, 502, pitch=1664)
        u.render_page(c_pwr, 'power', tel, now_struct=t_day)
        self.assertGreater(sum(1 for b in c_pwr.buf if b != 0), 5000)

    def test_phone_alert_evaluation_and_incoming_call_banner(self):
        idle = {'call_state': '', 'pending_sms': 0, 'latest_sms_id': ''}
        ringing = {'call_state': 'incoming', 'pending_sms': 0, 'latest_sms_id': ''}
        sms1 = {'call_state': '', 'pending_sms': 1, 'latest_sms_id': 'msg-1'}
        sms2 = {'call_state': '', 'pending_sms': 1, 'latest_sms_id': 'msg-2'}
        self.assertEqual(u.evaluate_phone_alert(idle, ringing), 'incoming')
        self.assertIsNone(u.evaluate_phone_alert(ringing, ringing))
        self.assertEqual(u.evaluate_phone_alert(idle, sms1), 'sms')
        self.assertIsNone(u.evaluate_phone_alert(sms1, sms1))
        self.assertEqual(u.evaluate_phone_alert(sms1, sms2), 'sms')

        tel = self.sample_telemetry()
        tel['call_state'] = 'incoming'
        c = u.Canvas(410, 502, pitch=1664)
        u.render_page(c, 'clock', tel, now_struct=time.struct_time((2026, 12, 15, 12, 34, 0, 1, 349, 0)))
        # Top banner at y=60, x=40 must be bright green (78, 205, 140)
        off = 60 * 1664 + 40 * 4
        b, g, r, _ = c.buf[off:off + 4]
        self.assertEqual((r, g, b), (78, 205, 140))

    def test_touch_sleep_policy_and_sysfs_helper(self):
        cfg = {'enabled': True, 'quiet_enabled': True, 'quiet_start': 23, 'quiet_end': 7}
        t_day = time.struct_time((2026, 12, 16, 14, 0, 0, 2, 350, 0))
        t_night = time.struct_time((2026, 12, 16, 2, 0, 0, 2, 350, 0))

        # Disabled rear display always sleeps touch
        self.assertTrue(u.should_touch_sleep({**cfg, 'enabled': False}, False, t_day))
        self.assertTrue(u.should_touch_sleep({**cfg, 'enabled': False}, True, t_day))
        # Enabled and awake never sleeps touch (even at night, e.g. incoming call)
        self.assertFalse(u.should_touch_sleep(cfg, True, t_day))
        self.assertFalse(u.should_touch_sleep(cfg, True, t_night))
        # Dark during daytime keeps touch awake for tap-to-wake
        self.assertFalse(u.should_touch_sleep(cfg, False, t_day))
        # Dark during Night DND sleeps touch to save power
        self.assertTrue(u.should_touch_sleep(cfg, False, t_night))
        # Night DND disabled keeps touch awake for tap-to-wake at night too
        self.assertFalse(u.should_touch_sleep({**cfg, 'quiet_enabled': False}, False, t_night))

        with tempfile.TemporaryDirectory() as tmp:
            dev_dir = pathlib.Path(tmp) / '2-005a'
            dev_dir.mkdir()
            sleep_file = dev_dir / 'sleep'
            sleep_file.write_text('0\n', encoding='utf-8')
            self.assertTrue(u.set_touch_sleep(True, driver_dir=tmp))
            self.assertEqual(u.read_touch_sleep(driver_dir=tmp), '1')
            self.assertTrue(u.set_touch_sleep(False, driver_dir=tmp))
            self.assertEqual(u.read_touch_sleep(driver_dir=tmp), '0')
            self.assertFalse(u.set_touch_sleep(True, driver_dir=str(pathlib.Path(tmp) / 'missing')))

    def test_power_poll_interval_relaxes_while_dark(self):
        cfg = {'enabled': True, 'notify_wake': True, 'quiet_enabled': True}
        self.assertEqual(u.power_poll_interval(True, cfg), u.ACTIVE_POWER_POLL_S)
        self.assertEqual(u.power_poll_interval(False, cfg), u.DARK_POWER_POLL_S)
        self.assertGreater(u.DARK_POWER_POLL_S, u.ACTIVE_POWER_POLL_S)


if __name__ == '__main__':
    unittest.main()
