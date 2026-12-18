"""Offline unit tests for titan2-typec (MT6375 TCPC, USB-PD Sink, ADC, SC8541, ET7480)."""
import importlib.machinery
import importlib.util
import pathlib
import unittest

here = pathlib.Path(__file__).resolve().parent
loader = importlib.machinery.SourceFileLoader('titan2_typec', str(here / 'titan2-typec'))
spec = importlib.util.spec_from_loader('titan2_typec', loader)
t = importlib.util.module_from_spec(spec)
loader.exec_module(t)


class FakeBus:
    """In-memory mock I2C bus enforcing the 16-byte chunk limit."""

    def __init__(self, devices=None):
        self.devices = {addr: dict(regs) for addr, regs in (devices or {}).items()}
        self.writes = []
        self.tx_packets = []
        self.rx_queue = []

    def read(self, addr, reg, count=1):
        assert count <= 32
        dev = self.devices[addr]
        return bytes(dev.get(reg + i, 0) for i in range(count))

    def write(self, addr, reg, data):
        payload = bytes(data)
        self.writes.append((addr, reg, payload))
        dev = self.devices.setdefault(addr, {})
        for i, b in enumerate(payload):
            dev[reg + i] = b
        # Simulate MT6375 ADC oneshot completion
        if addr == t.MT6375_PMU_ADDR and reg == t.ADC_REG_CFG3:
            dev[t.ADC_REG_CFG3] = 0
        # Simulate TCPC ALERT write-1-to-clear
        if addr == t.MT6375_TCPC_ADDR and reg == t.REG_ALERT and len(payload) == 2:
            cur = dev.get(0x10, 0) | (dev.get(0x11, 0) << 8)
            clr = payload[0] | (payload[1] << 8)
            nxt = cur & ~clr
            dev[0x10], dev[0x11] = nxt & 0xff, (nxt >> 8) & 0xff
            # Deliver autonomous follow-up (e.g. PS_RDY after ACCEPT) once cleared
            if (nxt & t.ALERT_RX_STATUS) == 0 and self.rx_queue and self.rx_queue[0][0] == 'after_clear':
                _, hdr, objs = self.rx_queue.pop(0)
                self._deliver(hdr, objs)
        # Simulate TCPC TRANSMIT
        if addr == t.MT6375_TCPC_ADDR and reg == t.REG_TRANSMIT:
            cnt = dev.get(t.REG_TX_BYTE_CNT, 0)
            frame = bytes(dev.get(t.REG_TX_BYTE_CNT + 1 + i, 0) for i in range(cnt))
            self.tx_packets.append(frame)
            if self.rx_queue and self.rx_queue[0][0] == 'on_tx':
                _, hdr, objs = self.rx_queue.pop(0)
                self._deliver(hdr, objs)
            else:
                cur = dev.get(0x10, 0) | (dev.get(0x11, 0) << 8)
                cur |= t.ALERT_TX_FAILED
                dev[0x10], dev[0x11] = cur & 0xff, (cur >> 8) & 0xff

    def _deliver(self, hdr, objs):
        dev = self.devices[t.MT6375_TCPC_ADDR]
        raw = bytearray()
        for o in objs:
            raw.extend(int(o).to_bytes(4, 'little'))
        dev[0x30] = 3 + len(raw)
        dev[0x31] = 0  # SOP
        dev[0x32] = hdr & 0xff
        dev[0x33] = (hdr >> 8) & 0xff
        for i, b in enumerate(raw):
            dev[0x34 + i] = b
        cur = dev.get(0x10, 0) | (dev.get(0x11, 0) << 8)
        cur |= t.ALERT_RX_STATUS | t.ALERT_TX_SUCCESS
        dev[0x10], dev[0x11] = cur & 0xff, (cur >> 8) & 0xff


def mt6375_live_tcpc_regs(cc=0x1c, pwr=0x0c, pctrl=0x68, sys1=0x12):
    return {
        0x00: 0xcf, 0x01: 0x29,  # VID 0x29cf
        0x02: 0x75, 0x03: 0x63,  # PID 0x6375
        0x04: 0x41, 0x05: 0x02,  # DID 0x0241
        0x06: 0x12, 0x07: 0x00,  # Type-C rev 1.2
        0x19: 0x00, 0x1a: 0x0a, 0x1c: pctrl, 0x1d: cc, 0x1e: pwr, 0x1f: 0x80,
        0x89: 0x0a, 0x8f: sys1, 0x90: 0x03, 0xa1: 0x10, 0xbe: 0xab,
    }


class TypeCTests(unittest.TestCase):
    def test_decode_cc_status_live_3a_cc2(self):
        info = t.decode_cc_status(0x1c, 0x0c, 0x10)
        self.assertEqual(info['role'], 'sink')
        self.assertEqual((info['cc1'], info['cc2']), ('open', 'snk_3_0a'))
        self.assertEqual(info['orientation'], 'cc2')
        self.assertEqual(info['rp_ma'], 3000)
        self.assertTrue(info['vbus_present'])
        self.assertTrue(info['cable_typec'])

    def test_decode_cc_status_1_5a_cc1_and_audio_accessory(self):
        cc1_15 = t.decode_cc_status(0x12, 0x0c)
        self.assertEqual((cc1_15['orientation'], cc1_15['rp_ma']), ('cc1', 1500))
        audio = t.decode_cc_status(0x05, 0x08)  # ConnectResult=0, CC1=Ra(1), CC2=Ra(1)
        self.assertEqual((audio['orientation'], audio['accessory'], audio['rp_ma']), ('audio_accessory', 'analog_audio', 0))

    def test_pdo_decode_and_selection(self):
        pdo_5v3a = (1 << 26) | ((5000 // 50) << 10) | (3000 // 10)
        pdo_9v2a = ((9000 // 50) << 10) | (2000 // 10)
        pdo_12v2a = ((12000 // 50) << 10) | (2000 // 10)
        pdo_pps = (3 << 30) | ((11000 // 100) << 17) | ((3300 // 100) << 8) | (3000 // 50)
        pdos = [t.decode_pdo(p) for p in (pdo_5v3a, pdo_9v2a, pdo_12v2a, pdo_pps)]
        self.assertEqual(pdos[0]['voltage_mv'], 5000)
        self.assertEqual(pdos[1]['voltage_mv'], 9000)
        self.assertEqual(pdos[3]['type'], 'pps')
        # Cap at 9000 mV chooses 9V/2A (18W) over 5V/3A (15W) and skips 12V
        chosen = t.choose_fixed_pdo(pdos, max_mv=9000)
        self.assertEqual((chosen['object_position'], chosen['voltage_mv'], chosen['current_ma']), (2, 9000, 2000))
        # Cap at 5000 mV chooses 5V/3A
        chosen5 = t.choose_fixed_pdo(pdos, max_mv=5000)
        self.assertEqual((chosen5['object_position'], chosen5['voltage_mv'], chosen5['current_ma']), (1, 5000, 3000))

    def test_rdo_preserves_usb_comms_and_no_suspend(self):
        rdo = t.build_fixed_rdo(2, 2000, 2000)
        self.assertEqual((rdo >> 28) & 7, 2)
        self.assertTrue(rdo & (1 << 26))  # USB Comms Capable
        self.assertTrue(rdo & (1 << 24))  # No USB Suspend
        self.assertEqual(((rdo >> 10) & 0x3ff) * 10, 2000)
        self.assertEqual((rdo & 0x3ff) * 10, 2000)

    def test_init_tcpc_lowpower_clears_bleed_and_wakes_phy(self):
        bus = FakeBus({t.MT6375_TCPC_ADDR: mt6375_live_tcpc_regs()})
        info = t.init_tcpc_lowpower(bus)
        self.assertFalse(info['bleed_discharge_en'])
        self.assertTrue(info['autoidle_en'])
        self.assertTrue(info['shipping_off'])
        self.assertEqual(bus.devices[t.MT6375_TCPC_ADDR][t.REG_ROLE_CTRL], 0x0a)  # untouched

    def test_pd_sink_negotiation_full_handshake(self):
        bus = FakeBus({t.MT6375_TCPC_ADDR: mt6375_live_tcpc_regs()})
        pdo_5v3a = ((5000 // 50) << 10) | (3000 // 10)
        pdo_9v2a = ((9000 // 50) << 10) | (2000 // 10)
        bus.rx_queue = [
            ('on_tx', t.pd_header(t.PD_DATA_SOURCE_CAP, msg_id=0, num_obj=2, power_role=1, data_role=1), (pdo_5v3a, pdo_9v2a)),
            ('on_tx', t.pd_header(t.PD_CTRL_ACCEPT, msg_id=1, num_obj=0, power_role=1, data_role=1), ()),
            ('after_clear', t.pd_header(t.PD_CTRL_PS_RDY, msg_id=2, num_obj=0, power_role=1, data_role=1), ()),
        ]
        now = [0.0]
        def fake_clock():
            now[0] += 0.01
            return now[0]
        res = t.negotiate_pd_sink(bus, max_mv=9000, clock=fake_clock, sleep_fn=lambda _: None)
        self.assertTrue(res['pd_active'])
        self.assertEqual(res['reason'], 'negotiated')
        self.assertEqual(res['contract']['voltage_mv'], 9000)
        self.assertEqual(res['contract']['current_ma'], 2000)
        self.assertEqual(len(bus.tx_packets), 2)  # Get_Source_Cap + Request
        self.assertEqual(bus.devices[t.MT6375_TCPC_ADDR][t.REG_RX_DETECT], 0x00)

    def test_pd_sink_graceful_non_pd_partner(self):
        bus = FakeBus({t.MT6375_TCPC_ADDR: mt6375_live_tcpc_regs()})
        res = t.negotiate_pd_sink(bus, sleep_fn=lambda _: None)
        self.assertFalse(res['pd_active'])
        self.assertEqual(res['reason'], 'no_pd_partner')

    def test_mt6375_adc_scaling_matches_live_readings(self):
        pmu = {0x00: 0x72, 0xa4: 0xc0}
        # Populate CHGVIN=772 (4825 mV), VBAT=3207 (4008.8 mV), IBUS=452 (1130 mA), TEMPJC=96 (40 C)
        for cid, raw in ((1, 772), (3, 3216), (4, 3207), (5, 452), (6, 391), (8, 96), (11, 193), (12, 0), (13, 681)):
            addr = t.ADC_REG_CH1RPTH + (cid - 1) * 2
            pmu[addr] = (raw >> 8) & 0xff
            pmu[addr + 1] = raw & 0xff
        bus = FakeBus({t.MT6375_PMU_ADDR: pmu})
        adc = t.read_mt6375_adc(bus, sleep_fn=lambda _: None)
        self.assertEqual(adc['vbus_mv'], 4825.0)
        self.assertEqual(adc['vbat_mv'], 4008.8)
        self.assertEqual(adc['ibus_ma'], 1130.0)
        self.assertEqual(adc['temp_jc_c'], 40.0)
        self.assertEqual(adc['cc2_mv'], 1702.5)
        self.assertEqual(len(bus.writes), len(t.ADC_CHANNELS))

        # Selective subset converts only requested channels
        bus.writes.clear()
        subset = t.read_mt6375_adc(bus, sleep_fn=lambda _: None, names=('vbus_mv', 'vbat_mv'))
        self.assertEqual(subset, {'vbus_mv': 4825.0, 'vbat_mv': 4008.8})
        self.assertEqual(len(bus.writes), 2)

    def test_sc8541_read_only_status(self):
        bus = FakeBus({t.SC8541_ADDR: {0x36: 0x66, 0x0e: 0x03, 0x15: 0x00, 0x00: 0x22, 0x04: 0x3a, 0x0c: 0x04}})
        info = t.read_sc8541(bus)
        self.assertEqual(info['chip'], 'SC8541')
        self.assertFalse(info['charge_pump_enabled'])
        self.assertEqual(bus.writes, [])

    def test_et7480_refuses_cutting_active_usb_and_allows_ra_ra_audio(self):
        et_regs = {0x00: 0x59, 0x04: 0x98, 0x05: 0x18, 0x06: 0x05, 0x07: 0x00, 0x17: 0x01}
        bus = FakeBus({t.ET7480_ADDR: et_regs})
        self.assertEqual(t.read_et7480(bus)['mode'], 'usb')
        # Active USB VBUS must block switching to audio without --force
        with self.assertRaises(ValueError):
            t.set_et7480_mode(bus, 'audio', tcpc_state={'vbus_present': True, 'accessory': None})
        # Auto mode with Ra/Ra audio accessory and no VBUS switches cleanly
        t.set_et7480_mode(bus, 'auto', tcpc_state={'vbus_present': False, 'accessory': 'analog_audio'})
        self.assertEqual(bus.devices[t.ET7480_ADDR][t.ET_REG_SW_SEL], 0x00)
        self.assertEqual(bus.devices[t.ET7480_ADDR][t.ET_REG_SW_EN], 0x9f)
        # Auto mode when cable detaches restores USB
        t.set_et7480_mode(bus, 'auto', tcpc_state={'vbus_present': False, 'accessory': None})
        self.assertEqual(bus.devices[t.ET7480_ADDR][t.ET_REG_SW_SEL], 0x18)
        self.assertEqual(bus.devices[t.ET7480_ADDR][t.ET_REG_SW_EN], 0x98)


if __name__ == '__main__':
    unittest.main()
