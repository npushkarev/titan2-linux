import importlib.machinery
import importlib.util
import pathlib
import unittest
import unittest.mock

here = pathlib.Path(__file__).resolve().parent
loader = importlib.machinery.SourceFileLoader('chargerd', str(here / 'titan2-chargerd'))
spec = importlib.util.spec_from_loader('chargerd', loader)
c = importlib.util.module_from_spec(spec)
loader.exec_module(c)

# The reading taken on the phone right after boot on 2026-11-19, on a computer's port.
BOOT = {0x00: 0x72, 0x20: 0x33, 0x22: 0x12, 0x23: 0x06, 0x25: 0x2d, 0x26: 0x0a, 0x28: 0x20, 0x34: 0x04, 0x51: 0x0d, 0xe0: 0xc1}


class Fake:
    def __init__(self, regs):
        self.regs, self.writes = dict(regs), []

    def snapshot(self):
        return dict(self.regs)

    def write(self, register, value):
        if register not in c.WRITE:
            raise ValueError
        self.writes.append((register, value))
        self.regs[register] = value


class ChargerTests(unittest.TestCase):
    def test_the_boot_reading_decodes_to_what_the_phone_showed(self):
        self.assertEqual(c.describe(BOOT), {
            'usb_present': True, 'port': 'SDP', 'state': 'fast charge', 'charge_enable': 1,
            'input_limit_ma': 500, 'charge_current_ma': 500, 'charge_voltage_mv': 4350, 'terminates': False})

    def test_codes_round_trip_and_refuse_values_outside_the_chip(self):
        self.assertEqual((c.aicr_code(500), c.ichg_code(500), c.cv_code(4350)), (0x12, 0x0a, 0x2d))
        self.assertEqual((c.aicr_code(1200), c.ichg_code(1200), c.cv_code(4450)), (46, 24, 55))
        for call, value in ((c.aicr_code, 3250), (c.aicr_code, 510), (c.ichg_code, 2650), (c.ichg_code, 250),
                            (c.cv_code, 4460), (c.cv_code, 4455)):
            with self.assertRaises(ValueError):
                call(value)

    def test_a_computer_port_gets_stock_limits_and_termination(self):
        chip = Fake(BOOT)
        with unittest.mock.patch.object(c, 'battery_temperature_dc', return_value=270):
            info, changed = c.step(chip)
        self.assertTrue(changed)
        self.assertEqual(sorted(chip.writes), [(0x22, 46), (0x25, 55), (0x26, 24), (0x28, 0x22)])
        self.assertEqual((info['input_limit_ma'], info['charge_current_ma'], info['charge_voltage_mv']), (1200, 1200, 4450))
        chip.writes.clear()
        with unittest.mock.patch.object(c, 'battery_temperature_dc', return_value=270):
            self.assertFalse(c.step(chip)[1])
        self.assertEqual(chip.writes, [])

    def test_upper_bits_of_each_register_are_kept(self):
        regs = dict(BOOT)
        regs[0x22] |= 0x80
        regs[0x26] |= 0xc0
        regs[0x25] |= 0x80
        wanted = c.plan(regs, 270)
        self.assertEqual((wanted[0x22] & 0x80, wanted[0x26] & 0xc0, wanted[0x25] & 0x80), (0x80, 0xc0, 0x80))

    def test_port_types(self):
        for port, limits in ((13, (1200, 1200)), (14, (1500, 1500)), (15, (2000, 2000)), (12, (1200, 1200))):
            regs = dict(BOOT)
            regs[0x51] = port
            wanted = c.plan(regs, 250)
            self.assertEqual((wanted[0x22] & 0x7f, wanted[0x26] & 0x3f), (c.aicr_code(limits[0]), c.ichg_code(limits[1])))

    def test_heat_cold_unknown_temperature_and_no_cable_fall_back_to_boot_limits(self):
        for temperature in (460, 600, 10, -50, None):
            wanted = c.plan(BOOT, temperature)
            self.assertEqual((wanted[0x22] & 0x7f, wanted[0x26] & 0x3f), (0x12, 0x0a))
        regs = dict(BOOT)
        regs[0xe0] = 0xc0
        wanted = c.plan(regs, 250)
        self.assertEqual((wanted[0x22] & 0x7f, wanted[0x26] & 0x3f), (0x12, 0x0a))

    def test_nothing_but_the_limits_and_termination_can_be_written(self):
        self.assertEqual(set(c.WRITE), {0x22, 0x25, 0x26, 0x28})
        self.assertEqual(c.plan(BOOT, 250)[0x28] ^ BOOT[0x28], 0x02)
        self.assertNotIn(0x20, c.WRITE)
        self.assertTrue(max(v[1] for v in c.LIMITS.values()) <= 2600 and c.CV_MV <= 4450)

    def test_typec_rp_and_pd_contracts_raise_limits_safely(self):
        # Type-C 1.5A raises SDP 1200 -> 1500
        wanted15 = c.plan(BOOT, 270, typec_rp_ma=1500)
        self.assertEqual((wanted15[0x22] & 0x7f, wanted15[0x26] & 0x3f), (c.aicr_code(1500), c.ichg_code(1500)))
        # Type-C 3.0A raises up to stock max 2600 mA
        wanted30 = c.plan(BOOT, 270, typec_rp_ma=3000)
        self.assertEqual((wanted30[0x22] & 0x7f, wanted30[0x26] & 0x3f), (c.aicr_code(2600), c.ichg_code(2600)))
        # USB-PD 9V/2A (18W) sets AICR=2000 mA, ICHG=2600 mA
        wanted_pd = c.plan(BOOT, 270, typec_rp_ma=3000, pd_contract={'voltage_mv': 9000, 'current_ma': 2000})
        self.assertEqual((wanted_pd[0x22] & 0x7f, wanted_pd[0x26] & 0x3f), (c.aicr_code(2000), c.ichg_code(2600)))
        # Warm battery (43 C) steps fast charge down to 1500 mA
        wanted_warm = c.plan(BOOT, 430, typec_rp_ma=3000, pd_contract={'voltage_mv': 9000, 'current_ma': 2000})
        self.assertEqual((wanted_warm[0x22] & 0x7f, wanted_warm[0x26] & 0x3f), (c.aicr_code(1500), c.ichg_code(1500)))
        # Over-temp (46 C) falls back to BOOT 500 mA even with PD contract
        wanted_hot = c.plan(BOOT, 460, typec_rp_ma=3000, pd_contract={'voltage_mv': 9000, 'current_ma': 2000})
        self.assertEqual((wanted_hot[0x22] & 0x7f, wanted_hot[0x26] & 0x3f), (c.aicr_code(500), c.ichg_code(500)))

    def test_sync_headset_mux_switches_et7480_and_alsa(self):
        modes = []
        alsa_calls = []

        class FakeBus:
            def __init__(self, _path):
                pass

            def close(self):
                pass

        class FakeTypeC:
            I2C6_BUS = '/fake'
            I2CBus = FakeBus

            @staticmethod
            def set_et7480_mode(_bus, mode, tcpc_state=None):
                modes.append((mode, tcpc_state))

        def fake_run(argv, **_kw):
            alsa_calls.append(argv)

        with unittest.mock.patch.object(c.os.path, 'exists', return_value=True), \
                unittest.mock.patch.object(c.subprocess, 'run', side_effect=fake_run):
            # Plug in analog audio headset (no VBUS)
            st_audio = {'accessory': 'analog_audio', 'vbus_present': False}
            self.assertTrue(c._sync_headset_mux(FakeTypeC, st_audio, False))
            # Unchanged poll is a no-op
            self.assertTrue(c._sync_headset_mux(FakeTypeC, st_audio, True))
            # Unplug -> back to USB + speaker ALSA
            st_none = {'accessory': None, 'vbus_present': False}
            self.assertFalse(c._sync_headset_mux(FakeTypeC, st_none, True))

        self.assertEqual([m for m, _ in modes], ['audio', 'usb'])
        self.assertEqual(alsa_calls, [
            [c.HW_CTL_BIN, 'headset-alsa', 'audio'],
            [c.HW_CTL_BIN, 'headset-alsa', 'usb'],
        ])

    def test_adaptive_adc_sampling_and_screen_detection(self):
        import tempfile

        self.assertTrue(c.should_sample_adc(100.0, None, False, False))
        self.assertTrue(c.should_sample_adc(105.0, 100.0, True, False))
        self.assertTrue(c.should_sample_adc(105.0, 100.0, False, True))
        self.assertFalse(c.should_sample_adc(110.0, 100.0, False, False))
        self.assertTrue(c.should_sample_adc(130.0, 100.0, False, False))

        with tempfile.TemporaryDirectory() as tmp:
            front = pathlib.Path(tmp) / 'front'
            rear = pathlib.Path(tmp) / 'rear'
            front.write_text('display-off\n', encoding='utf-8')
            rear.write_text('sleeping\n', encoding='utf-8')
            self.assertFalse(c.any_screen_on(str(front), str(rear)))
            rear.write_text('on\n', encoding='utf-8')
            self.assertTrue(c.any_screen_on(str(front), str(rear)))
            rear.write_text('sleeping\n', encoding='utf-8')
            front.write_text('on\n', encoding='utf-8')
            self.assertTrue(c.any_screen_on(str(front), str(rear)))

    def test_dark_loop_period_and_snapshot_skips_dev_info(self):
        self.assertNotIn(c.DEV_INFO, c.SNAPSHOT_READ)
        self.assertEqual(c.loop_period_s(True, False, False, 300), c.PERIOD_S)
        self.assertEqual(c.loop_period_s(False, True, False, 300), c.PERIOD_S)
        self.assertEqual(c.loop_period_s(False, False, True, 300), c.PERIOD_S)
        self.assertEqual(c.loop_period_s(False, False, False, None), c.PERIOD_S)
        self.assertEqual(c.loop_period_s(False, False, False, 410), c.PERIOD_S)
        self.assertEqual(c.loop_period_s(False, False, False, 40), c.PERIOD_S)
        self.assertEqual(c.loop_period_s(False, False, False, 300), c.DARK_PERIOD_S)
        self.assertEqual(c.loop_period_s(False, False, False, 300, kernel_irq=True), c.KERNEL_DARK_PERIOD_S)

        chip = Fake(BOOT)
        with unittest.mock.patch.object(c, 'battery_temperature_dc', side_effect=AssertionError('should not re-read')):
            info, changed = c.step(chip, temperature_dc=270)
        self.assertTrue(changed)
        self.assertEqual(info['input_limit_ma'], 1200)

    def test_kernel_chip_sysfs_adapter(self):
        import tempfile

        with tempfile.TemporaryDirectory() as tmp:
            dev = pathlib.Path(tmp) / '16-0034'
            dev.mkdir()
            (dev / 'status_summary').write_text(
                'usb_present=1 port=DCP state=fast charge charge_enable=1 '
                'input_limit_ma=2000 charge_current_ma=2600 charge_voltage_mv=4450 '
                'terminates=1 irq=99 irqs=3 last_irq=00000001\n',
                encoding='utf-8',
            )
            (dev / 'adc').write_text(
                'vbus_mv=9010 vsys_mv=4320 vbat_mv=4290 ibus_ma=1950 ibat_ma=2550 temp_jc_c=34\n',
                encoding='utf-8',
            )
            (dev / 'typec_rp_ma').write_text('0\n', encoding='utf-8')
            (dev / 'pd_contract').write_text('0 0\n', encoding='utf-8')

            kc = c.KernelChip.find(str(pathlib.Path(tmp) / '*-0034'))
            self.assertIsNotNone(kc)
            info, changed = kc.apply_limits(typec_rp_ma=3000, pd_contract={'voltage_mv': 9000, 'current_ma': 2000})
            self.assertTrue(changed)
            self.assertEqual((dev / 'typec_rp_ma').read_text(encoding='utf-8').strip(), '3000')
            self.assertEqual((dev / 'pd_contract').read_text(encoding='utf-8').strip(), '9000 2000')
            self.assertEqual(info['state'], 'fast charge')
            self.assertEqual(info['driver'], 'kernel')
            self.assertEqual(info['irq'], 99)
            self.assertEqual(info['irqs'], 3)
            # Second identical apply does not rewrite sysfs.
            _, changed2 = kc.apply_limits(typec_rp_ma=3000, pd_contract={'voltage_mv': 9000, 'current_ma': 2000})
            self.assertFalse(changed2)
            adc = kc.read_adc()
            self.assertEqual(adc['vbus_mv'], 9010.0)
            self.assertEqual(adc['temp_jc_c'], 34.0)


if __name__ == '__main__':
    import unittest.mock
    unittest.main()
