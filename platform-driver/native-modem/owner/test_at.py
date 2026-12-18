#!/usr/bin/env python3
"""Host test with made-up data only: what the AT tool may print and send."""
import importlib.machinery
import importlib.util
import pathlib
import unittest

here = pathlib.Path(__file__).resolve().parent
loader = importlib.machinery.SourceFileLoader('at', str(here / 'titan2-modem-at'))
spec = importlib.util.spec_from_loader('at', loader)
at = importlib.util.module_from_spec(spec)
loader.exec_module(at)


class Printing(unittest.TestCase):
    def test_allowed_answers_show(self):
        self.assertEqual(at.printable(b'+CPIN: READY\r'), '+CPIN: READY')
        self.assertEqual(at.printable(b'+CSQ: 14, 99'), '+CSQ: 14, 99')
        self.assertEqual(at.printable(b'+COPS: 0,2,"00101",6'), '+COPS: 0,2,"00101",6')
        self.assertEqual(at.printable(b'OK'), 'OK')
        self.assertEqual(at.printable(b'RING'), 'RING')
        self.assertIsNone(at.printable(b'  '))

    def test_a_line_without_a_prefix_never_shows(self):
        for line in (b'355000000000000', b'0791000000000000F0040B910000', b'Your code is 000000',
                     b'Code 000000000000: do not share', b'+CUSTOM TEXT WITH MANY MANY WORDS IN IT: 1', b'Hello: world'):
            self.assertEqual(at.printable(line), '<line dropped>', line)

    def test_other_prefixes_show_without_a_value(self):
        self.assertEqual(at.printable(b'+CMT: "+000000000000",,"26/01/01"'), '+CMT: <dropped>')
        self.assertEqual(at.printable(b'+CLIP: "+000000000000",145'), '+CLIP: <dropped>')
        self.assertEqual(at.printable(b'+CGSN: 355000000000000'), '+CGSN: <dropped>')

    def test_a_long_number_in_an_allowed_answer_is_masked(self):
        self.assertNotIn('355000000000000', at.printable(b'+COPS: 0,2,"355000000000000",6'))

    def test_an_assigned_address_does_not_show(self):
        for line in (b'+CGDCONT: 1,"IP","internet","10.1.2.3",0,0', b'+CGDCONT: 1,"IPV6","internet","fe80::1",0,0'):
            shown = at.printable(line)
            self.assertNotIn('10.1.2.3', shown)
            self.assertNotIn('fe80', shown)
            self.assertIn('internet', shown)

    def test_a_cell_location_does_not_show(self):
        shown = at.printable(b'+CEREG: 2,1,"7D0A","01A2B3C",7')
        self.assertEqual(shown, '+CEREG: 2,1')

    def test_no_identity_command_can_be_sent(self):
        for command in at.ALLOWED:
            for identity in ('CGSN', 'GSN', 'CIMI', 'CCID', 'ICCID', 'CNUM', 'CRSM', 'EGMR', 'ESLOTSINFO', 'EIMEI', 'CMGR', 'CMGL', 'CUSD'):
                self.assertNotIn(identity, command)
        for command in ('AT+CREG=2', 'AT+CEREG=2'):
            self.assertNotIn(command, at.ALLOWED)


if __name__ == '__main__':
    unittest.main()
