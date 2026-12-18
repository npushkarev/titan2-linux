#!/usr/bin/env python3
"""Host tests of titan2-nfc against a scripted controller: framing, the HAL's start sequence, credits, tag reading
and what reaches the output."""
import ctypes
import importlib.machinery
import importlib.util
import pathlib
import unittest

here = pathlib.Path(__file__).resolve().parent
loader = importlib.machinery.SourceFileLoader('nfc', str(here / 'titan2-nfc'))
nfc = importlib.util.module_from_spec(importlib.util.spec_from_loader('nfc', loader))
loader.exec_module(nfc)

H = bytes.fromhex
RESET_NTF_POWER = H('600010' '01' '01' '20' '02' '0b' '04041304000000aabbccdd')
RESET_NTF_CMD = H('600010' '02' '01' '20' '02' '0b' '04041304000000aabbccdd')
TRACE = H('6f0203aabbcc')
CREDIT = H('600603' '01' '0001')
INIT_RSP = H('400105' '00' '1a7e0600')


def data(payload, more=False):
    return bytes([0x10 if more else 0x00, 0x00, len(payload)]) + payload


def activated(interface, protocol, technology, params, credits=1):
    body = bytes([1, interface, protocol, technology, 0xff, credits, len(params)]) + params + bytes([technology, 0, 0, 0])
    return bytes([0x61, 0x05, len(body)]) + body


NFC_A_PARAMS = H('4400' '07' '04a1b2c3d4e5f6' '01' '00')
URI_RECORD = H('d1010c5504') + b'example.org'
T2T_AREA = H('0310') + URI_RECORD + H('fe') + bytes(9)


def started_script():
    return {
        nfc.CORE_RESET: [H('40000100'), RESET_NTF_CMD, TRACE],
        nfc.CORE_INIT: [INIT_RSP, H('600603' '01' '0101')],
        nfc.NFC_MODE_ON: [H('4f020100'), RESET_NTF_CMD],
        nfc.DISCOVER_MAP: [H('41000100')],
        nfc.DEACTIVATE: [H('41060100'), H('610602' '0000')],
        nfc.NFC_MODE_OFF: [H('4f020100')],
    }


class FakeController:
    """The controller's side of the bus: each packet written queues its scripted answers."""

    def __init__(self, script):
        self.script = script
        self.stream = bytearray()
        self.sent = []

    def read(self, n):
        out = bytes(self.stream[:n])
        del self.stream[:n]
        return out

    def write(self, packet):
        self.sent.append(bytes(packet))
        for answer in self.script.get(bytes(packet), []):
            self.stream += answer

    def wait_irq(self, seconds):
        return bool(self.stream)

    def power_on(self):
        self.stream += RESET_NTF_POWER + TRACE


def session(extra):
    script = started_script()
    script.update(extra)
    fake = FakeController(script)
    link = nfc.Link(fake.read, fake.write, fake.wait_irq)
    ntf = nfc.start(link, fake.power_on)
    return fake, link, ntf


class Layout(unittest.TestCase):
    def test_the_uapi_v2_structures_have_the_kernel_sizes(self):
        self.assertEqual(ctypes.sizeof(nfc.LineConfig), 272)
        self.assertEqual(ctypes.sizeof(nfc.LineRequest), 592)
        self.assertEqual(nfc.GPIO_V2_GET_LINE, 0xc250b407)
        self.assertEqual(nfc.GPIO_V2_LINE_SET_VALUES, 0xc010b40f)
        self.assertEqual(nfc.GPIO_V2_LINE_GET_VALUES, 0xc010b40e)
        self.assertEqual(nfc.GPIO_GET_CHIPINFO, 0x8044b401)


class Framing(unittest.TestCase):
    def feed(self, stream, sizes=None):
        stream = bytearray(stream)

        def read(n):
            if sizes is not None:
                sizes.append(n)
            out = bytes(stream[:n])
            del stream[:n]
            return out
        return read

    def test_idle_bytes_before_the_header_are_dropped_and_kept_inside_a_packet(self):
        self.assertEqual(nfc.read_packet(self.feed(H('7e7e40000100')), lambda s: True, 1), H('40000100'))
        self.assertEqual(nfc.read_packet(self.feed(H('6000037e7e7e')), lambda s: True, 1), H('6000037e7e7e'))

    def test_a_long_payload_is_read_in_pieces_the_bus_accepts(self):
        sizes = []
        packet = H('600028') + bytes(range(40))
        self.assertEqual(nfc.read_packet(self.feed(packet, sizes), lambda s: True, 1), packet)
        self.assertEqual(sizes, [3, 16, 16, 8])

    def test_a_low_irq_reads_nothing_and_idle_or_short_input_is_an_error(self):
        self.assertIsNone(nfc.read_packet(lambda n: self.fail('read'), lambda s: False, 1))
        with self.assertRaises(nfc.NfcError):
            nfc.read_packet(lambda n: bytes([0x7e]) * n, lambda s: True, 1)
        with self.assertRaises(nfc.NfcError):
            nfc.read_packet(self.feed(H('40000300')), lambda s: True, 1)

    def test_idle_bytes_while_the_controller_restarts_are_waited_out(self):
        stream = bytearray(bytes([0x7e]) * 15 + H('60000101'))

        def read(n):
            out = bytes(stream[:n])
            del stream[:n]
            return out
        link = nfc.Link(read, None, lambda s: bool(stream))
        self.assertEqual(link.receive(1), H('60000101'))
        always_idle = nfc.Link(lambda n: bytes([0x7e]) * n, None, lambda s: True)
        self.assertIsNone(always_idle.receive(0.05))

    def test_a_packet_longer_than_one_bus_message_is_refused(self):
        link = nfc.Link(None, lambda p: self.fail('written'), None)
        with self.assertRaises(nfc.NfcError):
            link.send(bytes(17))


class Start(unittest.TestCase):
    def test_the_hal_sequence_and_the_version_it_reports(self):
        fake, link, ntf = session({})
        self.assertEqual(fake.sent, [nfc.CORE_RESET, nfc.CORE_INIT, nfc.NFC_MODE_ON, nfc.CORE_INIT])
        self.assertEqual(nfc.controller_info(ntf), 'NCI 2.0, manufacturer 02, hardware 04, firmware 13.04.00.00')
        self.assertEqual(link.pending, [])

    def test_core_init_follows_when_the_mode_switch_brings_no_reset(self):
        fake, link, ntf = session({nfc.NFC_MODE_ON: [H('4f020100')]})
        self.assertEqual(fake.sent[-2:], [nfc.NFC_MODE_ON, nfc.CORE_INIT])
        self.assertEqual(nfc.kind(ntf), nfc.CORE_RESET_NTF)

    def test_a_refused_command_stops_the_start(self):
        fake = FakeController({nfc.CORE_RESET: [H('40000103')]})
        link = nfc.Link(fake.read, fake.write, fake.wait_irq)
        with self.assertRaisesRegex(nfc.NfcError, 'CORE_RESET refused, status 03'):
            nfc.start(link, fake.power_on)

    def test_stop_switches_nfc_mode_off(self):
        fake, link, ntf = session({})
        nfc.stop(link)
        self.assertEqual(fake.sent[-1], nfc.NFC_MODE_OFF)


class Poll(unittest.TestCase):
    def run_poll(self, extra, **kw):
        fake, link, ntf = session(extra)
        lines = []
        rc = nfc.poll(link, 1, kw.get('uid', False), kw.get('summary', False), out=lines.append)
        return rc, lines, fake

    def test_a_type_2_tag_and_its_uri(self):
        rc, lines, fake = self.run_poll({
            nfc.DISCOVER: [H('41030100'), activated(0x01, 0x02, 0x00, NFC_A_PARAMS)],
            data(H('3003')): [data(H('e1101200') + T2T_AREA[:12] + H('00')), CREDIT],
            data(H('3007')): [data(T2T_AREA[12:28] + H('00')), CREDIT],
        })
        self.assertEqual(rc, 0)
        self.assertEqual(lines, ['polling for 1 s', 'tag: NFC-A, T2T through the frame interface, SAK 00, UID 7 bytes',
                                 'record: URI https://example.org'])
        self.assertEqual(fake.sent[-1], nfc.DEACTIVATE)

    def test_the_uid_only_on_request_and_summary_hides_content(self):
        rc, lines, fake = self.run_poll({
            nfc.DISCOVER: [H('41030100'), activated(0x01, 0x02, 0x00, NFC_A_PARAMS)],
            data(H('3003')): [data(H('e1101200') + T2T_AREA[:12] + H('00')), CREDIT],
            data(H('3007')): [data(T2T_AREA[12:28] + H('00')), CREDIT],
        }, uid=True, summary=True)
        self.assertIn('UID 04:a1:b2:c3:d4:e5:f6', lines[1])
        self.assertEqual(lines[2], 'record: URI, 12 bytes')

    def test_a_second_frame_waits_for_the_credit(self):
        fake, link, ntf = session({
            nfc.DISCOVER: [H('41030100'), activated(0x01, 0x02, 0x00, NFC_A_PARAMS)],
            data(H('3003')): [data(H('e1101200') + T2T_AREA[:12] + H('00'))],  # the credit never comes back
        })
        with self.assertRaisesRegex(nfc.NfcError, 'no credit'):
            nfc.poll(link, 1, False, False, out=lambda s: None)
        self.assertNotIn(data(H('3007')), fake.sent)
        self.assertEqual(fake.sent[-1], nfc.DEACTIVATE)

    def test_a_payment_card_gets_one_select_and_nothing_more(self):
        rc, lines, fake = self.run_poll({
            nfc.DISCOVER: [H('41030100'), activated(0x02, 0x04, 0x00, H('0400' '04' '08a1b2c3' '01' '20'))],
            data(H('00a4040007d276000085010100')): [data(H('6a82')), CREDIT],
        })
        self.assertEqual(lines[-1], 'no NDEF')
        self.assertEqual([p for p in fake.sent if p[0] == 0x00], [data(H('00a4040007d276000085010100'))])

    def test_a_type_4_tag_with_a_segmented_answer(self):
        message = H('d1010c5504') + b'example.org'
        cc = H('000f' '20' '003b' '0034' '04' '06' 'e104' '0800' '00' '00')
        rc, lines, fake = self.run_poll({
            nfc.DISCOVER: [H('41030100'), activated(0x02, 0x04, 0x00, H('0400' '04' '08a1b2c3' '01' '20'))],
            data(H('00a4040007d276000085010100')): [data(H('9000')), CREDIT],
            data(H('00a4000c02e103')): [data(H('9000')), CREDIT],
            data(H('00b000000f')): [data(cc + H('9000')), CREDIT],
            data(H('00a4000c02e104')): [data(H('9000')), CREDIT],
            data(H('00b0000002')): [data(H('0010') + H('9000')), CREDIT],
            data(H('00b0000210')): [data(message[:8], more=True), data(message[8:] + H('9000')), CREDIT],
        })
        self.assertEqual(lines[-1], 'record: URI https://example.org')
        self.assertEqual(lines[1], 'tag: NFC-A, ISO-DEP through the ISO-DEP interface, SAK 20, UID 4 bytes')

    def test_no_tag(self):
        rc, lines, fake = self.run_poll({nfc.DISCOVER: [H('41030100')]})
        self.assertEqual((rc, lines), (1, ['polling for 1 s', 'no tag']))
        self.assertEqual(fake.sent[-1], nfc.DEACTIVATE)

    def test_a_tag_that_leaves_is_an_error_and_discovery_still_stops(self):
        fake, link, ntf = session({
            nfc.DISCOVER: [H('41030100'), activated(0x01, 0x02, 0x00, NFC_A_PARAMS)],
            data(H('3003')): [H('600802' 'b200')],
        })
        with self.assertRaisesRegex(nfc.NfcError, 'left or failed, status b2'):
            nfc.poll(link, 1, False, False, out=lambda s: None)
        self.assertEqual(fake.sent[-1], nfc.DEACTIVATE)


class Records(unittest.TestCase):
    def test_text_media_and_escapes(self):
        text = H('d1010854') + H('02') + b'en' + b'hello'
        wifi = H('d21703') + b'application/vnd.wfa.wsc' + b'pwd'
        evil = H('d1010755') + H('00') + b'\x1b[31m!'
        message = bytes([text[0] & ~0x40]) + text[1:] + bytes([wifi[0] & ~0xc0]) + wifi[1:] + bytes([evil[0] & ~0x80]) + evil[1:]
        got = [nfc.describe_record(t, ty, p, False) for t, ty, p in nfc.ndef_records(message)]
        self.assertEqual(got, ['text (en) hello', 'media type application/vnd.wfa.wsc, 3 bytes', 'URI \\x1b[31m!'])

    def test_a_cut_record_is_an_error(self):
        with self.assertRaises(nfc.NfcError):
            list(nfc.ndef_records(H('d1010c5504') + b'exa'))

    def test_t2t_tlvs(self):
        self.assertEqual(nfc.t2t_tlv_ndef(H('0103a00c34' '0300' 'fe')), b'')
        self.assertIsNone(nfc.t2t_tlv_ndef(H('0310d101')))
        self.assertEqual(nfc.t2t_tlv_ndef(H('00' 'fe')), b'')


class Activation(unittest.TestCase):
    def test_nfc_v_and_nfc_b_uids(self):
        v = nfc.activation(activated(0x01, 0x06, 0x06, H('00' '00' '0102030405060708')))
        self.assertEqual(v['uid'], H('0807060504030201'))
        b = nfc.activation(activated(0x02, 0x04, 0x01, H('0b' 'a1b2c3d4' '00000000' '000000')))
        self.assertEqual(b['uid'], H('a1b2c3d4'))


if __name__ == '__main__':
    unittest.main()
