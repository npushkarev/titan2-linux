#!/usr/bin/env python3
"""Host test with made-up data only: what the modem's AT answers become on the bus."""
import importlib.machinery
import importlib.util
import pathlib
import tempfile
import unittest

here = pathlib.Path(__file__).resolve().parent
loader = importlib.machinery.SourceFileLoader('ofono', str(here / 'titan2-modem-ofono'))
spec = importlib.util.spec_from_loader('ofono', loader)
ofono = importlib.util.module_from_spec(spec)
loader.exec_module(ofono)

ON_NETWORK = {
    'AT+CPIN?': [b'+CPIN: READY', b'OK'],
    'AT+CREG?': [b'+CREG: 0,1', b'OK'],
    'AT+CEREG?': [b'+CEREG: 0,1', b'OK'],
    'AT+COPS?': [b'+COPS: 0,0,"Some Operator",6', b'OK'],
    'AT+CSQ': [b'+CSQ: 14, 99', b'OK'],
    'AT+CGATT?': [b'+CGATT: 1', b'OK'],
    'AT+ECSQ': [b'+ECSQ: 22,42,-361,1,1,-35,-396,4096,42,7', b'OK'],
}


class Answers(unittest.TestCase):
    def test_operator_name_comes_from_the_provider_list(self):
        with tempfile.NamedTemporaryFile('w', delete=False, suffix='.xml') as f:
            f.write('<serviceproviders><country code="xx"><provider><name>Made Up</name><gsm>'
                    '<network-id mcc="001" mnc="01"/></gsm></provider></country></serviceproviders>')
        self.assertEqual(ofono.operator_name('00101', f.name), 'Made Up')
        self.assertEqual(ofono.operator_name('00199', f.name), '00199')
        self.assertEqual(ofono.operator_name('Already A Name', f.name), 'Already A Name')
        self.assertEqual(ofono.operator_name('00101', '/no/such/file'), '00101')
        self.assertEqual(ofono.operator_name('25002', '/no/such/file'), 'МегаФон')

    def test_a_phone_on_the_network(self):
        state = ofono.read_state(ON_NETWORK, True)
        self.assertEqual(state[ofono.SIM], {'Present': True, 'PinRequired': 'none'})
        self.assertEqual(state[ofono.NETREG], {'Status': 'registered', 'Name': 'Some Operator', 'Technology': 'hspa', 'Strength': 45})
        self.assertEqual(state[ofono.CONNMAN], {'Attached': True, 'Bearer': 'hspa'})
        self.assertEqual(state[ofono.CONTEXT], {'Active': True})

    def test_no_network_shows_no_name_and_no_bars(self):
        answers = dict(ON_NETWORK)
        answers['AT+CREG?'] = [b'+CREG: 0,2', b'OK']
        answers['AT+CEREG?'] = [b'+CEREG: 0,0', b'OK']
        answers['AT+COPS?'] = [b'+COPS: 0', b'OK']
        answers['AT+CGATT?'] = [b'+CGATT: 0', b'OK']
        state = ofono.read_state(answers)
        self.assertEqual(state[ofono.NETREG], {'Status': 'searching', 'Name': '', 'Technology': '', 'Strength': 0})
        self.assertEqual(state[ofono.CONNMAN], {'Attached': False, 'Bearer': 'none'})

    def test_any_registered_domain_counts(self):
        answers = dict(ON_NETWORK)
        answers['AT+CREG?'] = [b'+CREG: 0,0', b'OK']
        self.assertEqual(ofono.read_state(answers)[ofono.NETREG]['Status'], 'registered')
        answers['AT+CEREG?'] = [b'+CEREG: 0,5', b'OK']
        self.assertEqual(ofono.read_state(answers)[ofono.NETREG]['Status'], 'roaming')

    def test_sim_states(self):
        self.assertEqual(ofono.sim_state([b'+CPIN: READY']), (True, 'none'))
        self.assertEqual(ofono.sim_state([b'+CPIN: SIM PIN']), (True, 'pin'))
        self.assertEqual(ofono.sim_state([b'+CPIN: SIM PUK']), (True, 'puk'))
        self.assertEqual(ofono.sim_state([b'+CME ERROR: 10']), (False, 'none'))
        self.assertEqual(ofono.sim_state([]), (False, 'none'))

    def test_long_registration_form(self):
        self.assertEqual(ofono.registration([b'+CREG: 2,1,"1234","5678",7'], rb'\+CREG'), 'registered')
        self.assertEqual(ofono.registration([b'+CME ERROR: 3'], rb'\+CREG'), 'unknown')

    def test_operator_forms(self):
        self.assertEqual(ofono.operator([b'+COPS: 0,2,"00101",7']), ('00101', 7))
        self.assertEqual(ofono.operator([b'+COPS: 0,0,"Name"']), ('Name', None))
        self.assertEqual(ofono.operator([b'+COPS: 0']), ('', None))

    def test_signal(self):
        self.assertEqual(ofono.signal_from_csq([b'+CSQ: 31, 99']), 100)
        self.assertEqual(ofono.signal_from_csq([b'+CSQ: 0, 99']), 0)
        self.assertIsNone(ofono.signal_from_csq([b'+CSQ: 99, 99']))
        self.assertIsNone(ofono.signal_from_csq([b'ERROR']))

    def test_signal_on_lte_comes_from_rsrp(self):
        answers = dict(ON_NETWORK)
        answers['AT+CSQ'] = [b'+CSQ: 99, 99', b'OK']
        answers['AT+COPS?'] = [b'+COPS: 0,0,"Some Operator",7', b'OK']
        state = ofono.read_state(answers)
        self.assertEqual(state[ofono.NETREG]['Technology'], 'lte')
        self.assertEqual(state[ofono.NETREG]['Strength'], (-396 // 4 + 130) * 100 // 50)

    def test_placeholder_values_of_ecsq_are_skipped(self):
        self.assertIsNone(ofono.signal_from_ecsq([b'+ECSQ: 255,255,1,1,1,32767,32767,32768,32767,0,32767,32767,32767',
                                                  b'+ECSQ: 0,-512,1,1,1,1,1,256,1,1']))

    def test_data_is_up_only_with_a_default_route_over_a_modem_interface(self):
        with tempfile.NamedTemporaryFile('w', delete=False) as f:
            f.write('Iface Destination Gateway\nusb0 0000FEA9 00000000\nccmni1 00000000 00000000\n')
        self.assertTrue(ofono.data_is_up(f.name))
        with tempfile.NamedTemporaryFile('w', delete=False) as f:
            f.write('Iface Destination Gateway\nusb0 00000000 00000000\nccmni1 0000000A 00000000\n')
        self.assertFalse(ofono.data_is_up(f.name))
        self.assertFalse(ofono.data_is_up('/no/such/file'))

    def test_only_status_commands_are_sent(self):
        for command in ofono.STATUS_COMMANDS:
            for identity in ('CGSN', 'GSN', 'CIMI', 'CCID', 'CNUM', 'CRSM', 'EGMR', 'ESLOTSINFO'):
                self.assertNotIn(identity, command)

    def test_adaptive_dark_poll_cadence(self):
        with tempfile.TemporaryDirectory() as tmp:
            panel = pathlib.Path(tmp) / 'panel'
            self.assertTrue(ofono.screen_is_on(str(panel)))  # missing defaults to on
            panel.write_text('on\n', encoding='utf-8')
            self.assertTrue(ofono.screen_is_on(str(panel)))
            self.assertEqual(ofono.next_poll_seconds(True), ofono.POLL_SECONDS)
            panel.write_text('display-off\n', encoding='utf-8')
            self.assertFalse(ofono.screen_is_on(str(panel)))
            self.assertEqual(ofono.next_poll_seconds(False), ofono.POLL_DARK_SECONDS)


if __name__ == '__main__':
    unittest.main()
