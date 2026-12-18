#!/usr/bin/env python3
"""Host tests with made-up numbers and text only: the phone service's answers to the modem, its call states, the SMS
codec and what reaches the log."""
import importlib.machinery
import importlib.util
import json
import os
import pathlib
import struct
import tempfile
import unittest

here = pathlib.Path(__file__).resolve().parent
loader = importlib.machinery.SourceFileLoader('phone', str(here / 'titan2-modem-phone'))
spec = importlib.util.spec_from_loader('phone', loader)
phone = importlib.util.module_from_spec(spec)
loader.exec_module(phone)

NUMBER = '+70000000001'
SECRET = 'Made up secret text'


def deliver_pdu(sender, submit_tpdu):
    """A received message made from what encode_submit builds, with an empty service centre field."""
    b = bytes.fromhex(submit_tpdu[2:])
    first = b[0]
    digits, kind = b[2], b[3]
    octets = (digits + 1) // 2
    address = b[4:4 + octets]
    at = 4 + octets
    pid, dcs, _, length = b[at:at + 4]
    body = b[at + 4:]
    return bytes([0, (first & 0x40) | 0x04, digits, kind]) + address + bytes([pid, dcs]) + bytes.fromhex('62116001000021') + bytes([length]) + body


def new_sms_record(pdu):
    """As the modem hands over a received SMS: the PDU at offset 8, the TPDU length at offset 2."""
    tpdu = len(pdu) - 1 - pdu[0]
    return bytes([0, 0, tpdu, 0, 0, 0, 0, 0]) + pdu + bytes(264 - 8 - len(pdu))


class Rig(unittest.TestCase):
    def setUp(self):
        self.folder = tempfile.mkdtemp()
        self.addCleanup(self.clean)
        self.sent = []
        self.changes = 0
        self.logged = []
        self.real_log, phone.log = phone.log, self.logged.append
        self.now = 1000.0
        self.inbox = phone.Inbox(self.folder, clock=lambda: self.now)
        self.service = phone.Phone(self.sent.append, self.inbox, self.changed, stack=2, clock=lambda: self.now,
                                    speaker_flag=os.path.join(self.folder, 'speaker'))

    def clean(self):
        phone.log = self.real_log
        for name in os.listdir(self.folder):
            os.unlink(os.path.join(self.folder, name))
        os.rmdir(self.folder)

    def changed(self):
        self.changes += 1

    def last(self):
        item, rest = phone.pop_frame(self.sent[-1])
        self.assertEqual(rest, b'')
        message, stack, transaction, payload = item
        return message, stack, transaction, phone.parse_tlvs(payload)

    def status(self, call, kind, number=b'', cause=0):
        payload = phone.tlv(0x100, phone.u32(call)) + phone.tlv(0x101, phone.u32(1)) + phone.tlv(0x103, phone.u32(145)) + \
            phone.tlv(0x109, phone.u32(kind)) + phone.tlv(0x10a, phone.u32(cause)) + phone.tlv(0x8104, number + b'\0')
        self.service.on_frame(phone.CALL_STATUS_IND, 2, 65535, payload)

    def incoming(self, call=1, sequence=4, number=b'70000000001'):
        payload = phone.tlv(0x100, phone.u32(call)) + phone.tlv(0x102, phone.u32(145)) + phone.tlv(0x103, phone.u32(sequence)) + \
            phone.tlv(0x104, phone.u32(0)) + phone.tlv(0x105, bytes([0])) + phone.tlv(0x8101, number + bytes(180 - len(number)))
        self.service.on_frame(phone.CALL_APPROVE_CMD, 0x12, 8, payload)


class Calls(Rig):
    def test_an_incoming_call_is_allowed_with_the_modems_own_numbers(self):
        self.incoming(call=3, sequence=7)
        message, stack, transaction, tlvs = self.last()
        self.assertEqual((message, stack, transaction), (phone.CALL_APPROVE_RSP, 0x12, 8))
        self.assertEqual(tlvs[0x100], bytes([1]))
        self.assertEqual(tlvs[0x102], phone.u32(3))
        self.assertEqual(tlvs[0x103], phone.u32(7))
        self.assertEqual(self.service.calls[3], {'state': 'incoming', 'number': NUMBER, 'incoming': True})
        self.assertEqual(self.changes, 1)

    def test_a_ringing_call_that_stops_goes_away(self):
        self.incoming()
        for kind in (0, 4, 134, 1):
            self.status(1, kind, b'70000000001')
        self.assertIn(1, self.service.calls)
        self.status(1, 133, cause=16)
        self.assertEqual(self.service.calls, {})

    def test_the_log_keeps_the_real_cause_of_an_ended_call(self):
        self.incoming()
        self.status(1, 1, cause=16)
        self.status(1, 129)
        self.assertIn('call 1 ended, cause 16', self.logged)
        self.incoming()
        self.status(1, 133)
        self.assertIn('call 1 ended, cause 0', self.logged)

    def test_all_calls_ended_clears_everything(self):
        self.incoming(call=1)
        self.incoming(call=2)
        self.status(255, 129)
        self.assertEqual(self.service.calls, {})

    def test_an_answered_call_becomes_active_once(self):
        self.incoming()
        changes = self.changes
        self.status(1, 6)
        self.status(1, 132)
        self.assertEqual(self.service.calls[1]['state'], 'active')
        self.assertEqual(self.changes, changes + 1)

    def test_an_outgoing_call_takes_the_states_in_order(self):
        self.service.ready = True
        done = []
        self.service.dial(NUMBER, lambda: done.append(1), self.fail)
        message, stack, transaction, tlvs = self.last()
        self.assertEqual((message, stack), (phone.DIAL_REQ, 2))
        self.assertEqual(tlvs[0x8100], NUMBER.encode() + b'\0')
        self.assertEqual((tlvs[0x101], tlvs[0x102], tlvs[0x103]), (phone.u32(2), phone.u32(1), phone.u32(5)))
        self.service.on_frame(phone.DIAL_CNF, 2, transaction, phone.tlv(0, phone.u32(0)))
        self.assertEqual(done, [1])
        self.status(1, 130)
        self.assertEqual(self.service.calls[1], {'state': 'dialing', 'number': NUMBER, 'incoming': False})
        self.status(1, 2)
        self.assertEqual(self.service.calls[1]['state'], 'alerting')
        self.status(1, 6)
        self.assertEqual(self.service.calls[1]['state'], 'active')

    def test_a_second_dial_is_refused(self):
        self.incoming()
        why = []
        self.service.dial(NUMBER, self.fail, why.append)
        self.assertEqual(why, ['a call is already up'])

    def test_a_bad_number_is_refused_before_the_modem(self):
        why = []
        for bad in ('', 'AT+CGSN', '+7;ATH', '1' * 41):
            self.service.dial(bad, self.fail, why.append)
        self.assertEqual(len(why), 4)
        self.assertEqual(self.sent, [])

    def test_answer_and_hangup_shapes(self):
        self.incoming(call=2)
        self.service.answer(2, lambda: None, self.fail)
        message, _, _, tlvs = self.last()
        self.assertEqual((message, tlvs), (phone.ANSWER_REQ, {}))
        self.service.hangup(2, lambda: None, self.fail)
        message, _, _, tlvs = self.last()
        self.assertEqual(message, phone.HANGUP_REQ)
        self.assertEqual((tlvs[0x100], tlvs[0x101]), (phone.u32(0), phone.u32(2)))

    def test_a_hangup_refused_for_a_call_already_gone_is_not_a_failure(self):
        self.incoming()
        done = []
        self.service.hangup(1, lambda: done.append(1), self.fail)
        transaction = self.last()[2]
        self.status(1, 133)
        self.service.on_frame(phone.HANGUP_CNF, 2, transaction, phone.tlv(0, phone.u32(2)))
        self.assertEqual(done, [1])

    def test_a_hangup_refused_for_a_live_call_is_a_failure(self):
        self.incoming()
        why = []
        self.service.hangup(1, self.fail, why.append)
        self.service.on_frame(phone.HANGUP_CNF, 2, self.last()[2], phone.tlv(0, phone.u32(2)))
        self.assertEqual(len(why), 1)

    def test_a_hidden_caller_gets_the_number_when_it_comes(self):
        self.incoming(number=b'')
        self.assertEqual(self.service.calls[1]['number'], '')
        self.service.on_frame(phone.CALL_CRSS_IND, 2, 65535, phone.tlv(0x102, phone.u32(145)) + phone.tlv(0x8101, b'70000000001\0'))
        self.assertEqual(self.service.calls[1]['number'], NUMBER)

    def test_a_request_the_modem_ignores_fails(self):
        self.incoming()
        why = []
        self.service.answer(1, self.fail, why.append)
        self.now += phone.REQUEST_SECONDS + 1
        self.service.expire()
        self.assertEqual(why, ['no answer from the modem'])


class Speaker(Rig):
    def test_the_flag_follows_the_button_during_a_call(self):
        self.status(1, 6, b'70000000001')
        self.assertFalse(self.service.speaker)
        changes = self.changes
        self.assertTrue(self.service.set_speaker(True))
        self.assertTrue(self.service.speaker)
        self.assertTrue(os.path.exists(self.service.speaker_flag))
        self.assertEqual(self.changes, changes + 1)
        self.assertFalse(self.service.set_speaker(True))        # nothing changed, nobody is told
        self.assertEqual(self.changes, changes + 1)
        self.assertTrue(self.service.set_speaker(False))
        self.assertFalse(os.path.exists(self.service.speaker_flag))

    def test_there_is_no_speaker_without_a_call(self):
        self.assertFalse(self.service.set_speaker(True))
        self.assertFalse(self.service.speaker)

    def test_the_last_call_ending_clears_it(self):
        self.status(1, 6, b'70000000001')
        self.status(2, 6, b'70000000002')
        self.service.set_speaker(True)
        self.status(1, 133)
        self.assertTrue(self.service.speaker)
        self.status(2, 133)
        self.assertFalse(self.service.speaker)

    def test_a_flag_left_by_a_crash_is_cleared_at_start(self):
        open(os.path.join(self.folder, 'speaker'), 'w').close()
        again = phone.Phone(self.sent.append, self.inbox, self.changed, speaker_flag=os.path.join(self.folder, 'speaker'))
        self.assertFalse(again.speaker)


class Handshake(Rig):
    def test_each_step_waits_for_the_one_before(self):
        self.service.start()
        kinds = []
        while not self.service.ready:
            message, stack, transaction, _ = self.last()
            kinds.append((message, stack))
            self.service.on_frame(self.service.pending[transaction][0], stack, transaction, phone.tlv(0, phone.u32(0)))
            self.assertLess(len(kinds), 40)
        self.assertEqual(kinds[:2], [(phone.TEST_REQ, 0xff), (phone.OPEN_REQ, 0xff)])
        self.assertIn((phone.REGISTER_IND_REQ, 1), kinds)
        self.assertIn((phone.REGISTER_IND_REQ, 2), kinds)
        self.assertEqual([k for k in kinds if k[0] == phone.REGISTER_CMD_REQ], [(phone.REGISTER_CMD_REQ, 0xff)] * 3)

    def test_a_refused_registration_is_not_ready(self):
        self.service.start()
        for _ in range(40):
            if not self.service.pending:
                break
            message, stack, transaction, _ = self.last()
            result = 1 if message == phone.REGISTER_CMD_REQ else 0
            self.service.on_frame(self.service.pending[transaction][0], stack, transaction, phone.tlv(0, phone.u32(result)))
        self.assertFalse(self.service.ready)


class Sms(Rig):
    def receive(self, pdu, transaction=10):
        self.service.on_frame(phone.SMS_NEW_CMD, 0x12, transaction, phone.tlv(0x100, bytes([3])) + phone.tlv(0x103, bytes([1])) +
                              phone.tlv(0x8104, new_sms_record(pdu)))

    def test_a_message_is_on_disk_before_the_network_hears(self):
        order = []
        real_write = self.service.write

        def write(data):
            order.append(len(self.inbox.pending()))
            real_write(data)
        self.service.write = write
        self.receive(deliver_pdu(NUMBER, phone.encode_submit(NUMBER, SECRET)[0][0]))
        self.assertEqual(order, [1])
        message, stack, transaction, tlvs = self.last()
        self.assertEqual((message, stack, transaction, tlvs[0x100]), (phone.SMS_NEW_RSP, 0x12, 10, bytes([0])))
        (name, fields), = self.inbox.pending()
        self.assertEqual((fields['sender'], fields['text']), (NUMBER, SECRET))
        self.assertEqual(self.changes, 1)
        self.inbox.acknowledge(name)
        self.assertEqual(self.inbox.pending(), [])

    def test_the_parts_of_a_long_message_wait_for_each_other(self):
        text = 'Привет, это длинное сообщение ' * 8
        parts = phone.encode_submit(NUMBER, text, reference=9)
        self.assertGreater(len(parts), 1)
        for index, (pdu, _) in enumerate(reversed(parts)):
            self.assertEqual(self.inbox.pending(), [])
            self.receive(deliver_pdu(NUMBER, pdu), 10 + index)
        (_, fields), = self.inbox.pending()
        self.assertEqual(fields['text'], text)
        self.assertEqual(self.changes, 1)

    def test_a_long_message_with_a_lost_part_shows_after_a_day(self):
        parts = phone.encode_submit(NUMBER, 'x' * 300, reference=9)
        self.receive(deliver_pdu(NUMBER, parts[0][0]))
        self.assertEqual(self.inbox.pending(), [])
        self.now += phone.PART_HOURS * 3600 + 1
        (_, fields), = self.inbox.pending()
        self.assertEqual(fields['text'], 'x' * 153)

    def test_what_cannot_be_read_is_still_acknowledged(self):
        for record in (b'', b'\0' * 9, bytes([0, 0, 200]) + bytes(20)):
            self.service.on_frame(phone.SMS_NEW_CMD, 0x12, 11, phone.tlv(0x8104, record))
            self.assertEqual(self.last()[3][0x100], bytes([0]))
        self.assertEqual(self.inbox.pending(), [])

    def test_a_binary_message_is_acknowledged_and_dropped(self):
        pdu = bytes([0, 0x04, 0x0b, 0x91]) + bytes.fromhex('0700000000F1') + bytes([0, 0x04]) + bytes.fromhex('62116001000021') + bytes([3, 1, 2, 3])
        self.receive(pdu)
        self.assertEqual(self.last()[3][0x100], bytes([0]))
        self.assertEqual(self.inbox.pending(), [])

    def test_a_full_disk_refuses_the_message_so_the_network_keeps_it(self):
        def fail(_):
            raise OSError(28, 'No space left on device')
        self.inbox.add = fail
        self.receive(deliver_pdu(NUMBER, phone.encode_submit(NUMBER, SECRET)[0][0]))
        tlvs = self.last()[3]
        self.assertEqual((tlvs[0x100], tlvs[0x101]), (bytes([1]), bytes([phone.SMS_MEMORY_FULL])))

    def test_sending_goes_part_by_part(self):
        done = []
        self.service.send_message(NUMBER, 'a' * 200, lambda: done.append(1), self.fail)
        message, stack, transaction, tlvs = self.last()
        self.assertEqual((message, stack), (phone.SMS_SEND_REQ, 2))
        self.assertEqual(tlvs[0x100], bytes([0]))
        self.assertEqual(tlvs[0x104], bytes([1]))
        self.assertEqual(tlvs[0x8101][0], 0)
        self.assertEqual(tlvs[0x102][0], len(tlvs[0x8101]) - 1)
        self.assertEqual(len(self.sent), 1)
        self.service.on_frame(phone.SMS_SEND_CNF, 2, transaction, phone.tlv(0, phone.u32(0)))
        self.assertEqual(len(self.sent), 2)
        self.assertEqual(done, [])
        message, stack, transaction, tlvs = self.last()
        self.assertNotIn(0x104, tlvs)
        self.service.on_frame(phone.SMS_SEND_CNF, 2, transaction, phone.tlv(0, phone.u32(0)))
        self.assertEqual(done, [1])

    def test_a_refused_part_stops_the_rest(self):
        why = []
        self.service.send_message(NUMBER, 'a' * 200, self.fail, why.append)
        transaction = self.last()[2]
        self.service.on_frame(phone.SMS_SEND_CNF, 2, transaction, phone.tlv(0, phone.u32(5)))
        self.assertEqual(len(self.sent), 1)
        self.assertEqual(len(why), 1)

    def test_a_delivery_report_is_acknowledged(self):
        self.service.on_frame(phone.SMS_REPORT_CMD, 0x12, 12, phone.tlv(0x8104, bytes(32)))
        message, stack, transaction, tlvs = self.last()
        self.assertEqual((message, stack, transaction, tlvs[0x100]), (phone.SMS_REPORT_RSP, 0x12, 12, bytes([0])))


class Ussd(Rig):
    def test_the_answer_comes_in_the_confirmation(self):
        got = []
        self.service.ussd('*100#', got.append, self.fail)
        message, _, transaction, tlvs = self.last()
        self.assertEqual(message, phone.USSD_REQ)
        self.assertEqual((tlvs[0x101], tlvs[0x102], tlvs[0x8103]), (phone.u32(0x44), bytes([5]), b'*100#\0'))
        text = 'Баланс: 1 руб'.encode()
        self.service.on_frame(phone.USSD_CNF, 2, transaction, phone.tlv(0, phone.u32(0)) + phone.tlv(0x100, bytes([0])) + phone.tlv(0x8104, text + b'\0'))
        self.assertEqual(got, ['Баланс: 1 руб'])
        self.assertEqual(len(self.sent), 1)

    def test_a_menu_that_wants_a_reply_is_closed(self):
        got = []
        self.service.ussd('*100#', got.append, self.fail)
        transaction = self.last()[2]
        self.service.on_frame(phone.USSD_CNF, 2, transaction, phone.tlv(0, phone.u32(0)) + phone.tlv(0x100, bytes([1])) + phone.tlv(0x8104, b'menu\0'))
        self.assertEqual(self.last()[0], phone.USSD_CANCEL_REQ)
        self.assertEqual(got, ['menu'])

    def test_only_a_code_goes_out(self):
        why = []
        for bad in ('', 'AT+CGSN', '*100#;', '*' * 65):
            self.service.ussd(bad, self.fail, why.append)
        self.assertEqual(self.sent, [])
        self.assertEqual(len(why), 4)

    def test_a_network_message_waits_with_the_sms(self):
        self.service.on_frame(phone.USSD_IND, 2, 65535, phone.tlv(0x100, bytes([0])) + phone.tlv(0x104, 'От оператора'.encode() + b'\0'))
        (_, fields), = self.inbox.pending()
        self.assertEqual((fields['sender'], fields['text']), ('USSD', 'От оператора'))


class Clock(Rig):
    def setUp(self):
        super().setUp()
        self.set_to = []
        self.wall = 1000.0
        self.service.wall_clock = lambda: self.wall
        self.service.set_wall_clock = self.set_to.append
        self.service.ready = True

    def network_says(self, fields, valid=1):
        self.service.check_clock()
        transaction = self.last()[2]
        self.assertEqual(self.last()[0], phone.NITZ_REQ)
        self.service.on_frame(phone.NITZ_CNF, 2, transaction, phone.tlv(0, phone.u32(0)) + phone.tlv(0x100, struct.pack('<8i', *fields, 180, 0)) + phone.tlv(0x101, bytes([valid])))

    def test_an_old_clock_is_set_from_the_network_in_utc(self):
        self.network_says((2026, 11, 6, 11, 45, 35))
        self.assertEqual(self.set_to, [1793965535])

    def test_a_clock_that_is_right_stays(self):
        self.wall = 1793965533.0
        self.network_says((2026, 11, 6, 11, 45, 35))
        self.assertEqual(self.set_to, [])

    def test_nonsense_or_no_time_changes_nothing(self):
        for fields, valid in (((2026, 11, 6, 11, 45, 35), 0), ((1970, 1, 1, 0, 0, 0), 1), ((2026, 13, 6, 11, 45, 35), 1)):
            self.network_says(fields, valid)
        self.assertEqual(self.set_to, [])
        self.assertEqual(self.service.next_clock_check, 0)

    def test_the_next_check_waits_after_a_good_answer(self):
        self.network_says((2026, 11, 6, 11, 45, 35))
        count = len(self.sent)
        self.service.check_clock()
        self.assertEqual(len(self.sent), count)
        self.now += phone.CLOCK_RECHECK_SECONDS + 1
        self.service.check_clock()
        self.assertEqual(len(self.sent), count + 1)

    def test_nothing_is_asked_before_the_channel_is_ready(self):
        self.service.ready = False
        self.service.check_clock()
        self.assertEqual(self.sent, [])


class Log(Rig):
    def test_no_number_or_text_reaches_the_log(self):
        self.incoming()
        self.status(1, 6, b'70000000001')
        self.status(1, 133, b'70000000001', cause=16)
        pdu = deliver_pdu(NUMBER, phone.encode_submit(NUMBER, SECRET)[0][0])
        self.service.on_frame(phone.SMS_NEW_CMD, 0x12, 10, phone.tlv(0x8104, new_sms_record(pdu)))
        self.service.on_frame(phone.USSD_IND, 2, 65535, phone.tlv(0x104, SECRET.encode() + b'\0'))
        self.service.send_message(NUMBER, SECRET, lambda: None, self.fail)
        self.service.on_frame(phone.SMS_SEND_CNF, 2, self.last()[2], phone.tlv(0, phone.u32(0)))
        text = '\n'.join(self.logged)
        self.assertTrue(self.logged)
        for secret in ('70000000001', NUMBER, SECRET):
            self.assertNotIn(secret, text)


class Codec(unittest.TestCase):
    def test_the_alphabet_has_every_place(self):
        self.assertEqual(len(phone.GSM7_BASIC), 128)

    def test_a_known_message_decodes(self):
        message = phone.decode_deliver('07917283010010F5040BC87238880900F10000993092516195800AE8329BFD4697D9EC37')
        self.assertEqual(message['sender'], '27838890001')
        self.assertEqual(message['text'], 'hellohello')
        self.assertEqual(message['sent'], '2099-03-29T15:16:59+02:00')

    def test_round_trips(self):
        for text in ('hello', ' '.join(['word'] * 50), 'Привет ' * 30, '€[x]' * 50, '😀' * 40, 'a' * 160, 'a' * 161, 'Ж' * 70, 'Ж' * 71, '@'):
            parts = [phone.decode_deliver(deliver_pdu(NUMBER, pdu).hex()) for pdu, _ in phone.encode_submit(NUMBER, text, reference=7)]
            self.assertEqual(''.join(p['text'] for p in parts), text)
            self.assertEqual(parts[0]['sender'], NUMBER)
            if len(parts) > 1:
                self.assertEqual([p['part'] for p in parts], [(7, len(parts), i + 1) for i in range(len(parts))])

    def test_a_part_never_passes_the_limit(self):
        for text, limit in (('a' * 1000, 140), ('€' * 300, 140), ('Ж' * 500, 140), ('😀' * 300, 140)):
            for pdu, length in phone.encode_submit(NUMBER, text):
                self.assertEqual(length, len(bytes.fromhex(pdu)) - 1)
                self.assertLessEqual(bytes.fromhex(pdu)[-(length - 0):][0] and len(bytes.fromhex(pdu)) - 1 - 13 - 1, limit)

    def test_a_bad_address_or_empty_text_is_refused(self):
        for number, text in (('abc', 'x'), ('', 'x'), (NUMBER, '')):
            with self.assertRaises(ValueError):
                phone.encode_submit(number, text)

    def test_a_sender_by_name_decodes(self):
        name = phone.pack_septets(phone.gsm7_septets('MegaFon'))
        semi = (len('MegaFon') * 7 + 3) // 4
        pdu = bytes([0, 0x04, semi, 0xd0]) + name + bytes([0, 0]) + bytes.fromhex('62116001000021') + bytes([1]) + phone.pack_septets(phone.gsm7_septets('x'))
        self.assertEqual(phone.decode_deliver(pdu.hex())['sender'], 'MegaFon')

    def test_a_short_message_raises_value_error(self):
        for bad in ('', '00', '0004', 'zz'):
            with self.assertRaises(ValueError):
                phone.decode_deliver(bad)


class Inbox(unittest.TestCase):
    def test_files_are_for_root_only_and_parts_survive_a_restart(self):
        with tempfile.TemporaryDirectory() as folder:
            inbox = phone.Inbox(os.path.join(folder, 'sms'))
            self.assertEqual(os.stat(inbox.folder).st_mode & 0o777, 0o700)
            inbox.add({'sender': NUMBER, 'sent': '', 'text': 'a', 'part': (1, 2, 1)})
            again = phone.Inbox(inbox.folder)
            self.assertTrue(again.add({'sender': NUMBER, 'sent': '', 'text': 'b', 'part': (1, 2, 2)}))
            (name, fields), = again.pending()
            self.assertEqual(fields['text'], 'ab')
            self.assertEqual(os.stat(os.path.join(inbox.folder, name + '.json')).st_mode & 0o777, 0o600)

    def test_only_a_message_name_can_be_removed(self):
        with tempfile.TemporaryDirectory() as folder:
            inbox = phone.Inbox(os.path.join(folder, 'sms'))
            keep = os.path.join(folder, 'keep.json')
            open(keep, 'w').close()
            inbox.acknowledge('../keep')
            self.assertTrue(os.path.exists(keep))

    def test_on_pending_callback_arms_only_when_requests_queued(self):
        armed = []
        now = [100.0]
        with tempfile.TemporaryDirectory() as folder:
            p = phone.Phone(
                lambda _data: None,
                phone.Inbox(os.path.join(folder, 'sms')),
                lambda: None,
                1,
                clock=lambda: now[0],
                speaker_flag=os.path.join(folder, 'spk'),
                on_pending=lambda: armed.append(1),
            )
            self.assertEqual(armed, [])
            self.assertFalse(p.pending)
            answers = []
            p.request(phone.TEST_REQ, b'', phone.TEST_CNF, answers.append, seconds=2)
            self.assertEqual(len(armed), 1)
            self.assertTrue(p.pending)
            now[0] = 103.0
            p.expire()
            self.assertFalse(p.pending)
            self.assertEqual(answers, [None])


if __name__ == '__main__':
    unittest.main()
