#!/usr/bin/env python3
"""Host test with made-up data only: the data call's frames and what its answers are read into."""
import importlib.machinery
import importlib.util
import pathlib
import socket
import struct
import unittest

here = pathlib.Path(__file__).resolve().parent
loader = importlib.machinery.SourceFileLoader('data', str(here / 'titan2-modem-data'))
spec = importlib.util.spec_from_loader('data', loader)
data = importlib.util.module_from_spec(spec)
loader.exec_module(data)


class Frames(unittest.TestCase):
    def test_header(self):
        wire = data.frame(0x0201, 2, 7, b'abc')
        self.assertEqual(struct.unpack_from('<I', wire)[0], data.MAGIC)
        self.assertEqual(struct.unpack_from('<I', wire, 4)[0], 0)
        self.assertEqual(wire[8], 2)
        self.assertEqual(wire[9], 0)
        self.assertEqual(struct.unpack_from('<HHH', wire, 10), (0x0201, 7, 3))
        self.assertEqual(wire[16:], b'abc')

    def test_tlvs_are_padded_to_eight_bytes(self):
        block = data.tlv(0x0101, b'abc')
        self.assertEqual(len(block) % 8, 0)
        self.assertEqual(data.parse_tlvs(block + data.tlv(0x8104, bytes(4))), {0x0101: b'abc', 0x8104: bytes(4)})

    def test_a_truncated_tlv_stops_the_parse(self):
        self.assertEqual(data.parse_tlvs(struct.pack('<HH', 1, 100) + b'x'), {})

    def test_stream_pops_whole_frames_only(self):
        wire = b'noise' + data.frame(1, 0, 2, b'x' * 8) + data.frame(3, 0, 4)
        item, rest = data.pop_frame(wire)
        self.assertEqual(item, (1, 2, b'x' * 8))
        item, rest = data.pop_frame(rest)
        self.assertEqual(item, (3, 4, b''))
        self.assertIsNone(data.pop_frame(rest)[0])
        partial = data.frame(1, 0, 2, b'x' * 8)[:-1]
        item, rest = data.pop_frame(partial)
        self.assertIsNone(item)
        self.assertEqual(rest, partial)

    def test_apn_profile_layout(self):
        entry = data.apn_profile('test.apn', data.PDP_IPV4)
        self.assertEqual(len(entry), 284)
        self.assertEqual(entry[12:21], b'test.apn\0')
        self.assertEqual(struct.unpack_from('<II', entry, 244), (0x7ffdffff, 1))
        self.assertEqual((entry[252], entry[253], entry[254], entry[256]), (1, 1, 0, 1))

    def test_data_call_carries_the_apn_twice(self):
        wire = data.data_call_request('test.apn', 2, 5)
        tlvs = data.parse_tlvs(wire[16:])
        self.assertEqual(tlvs[data.ACT_APN], b'test.apn\0')
        self.assertEqual(len(tlvs[data.ACT_URSP]), data.URSP_SIZE)
        self.assertEqual(tlvs[data.ACT_URSP][1], 8)
        self.assertEqual(tlvs[data.ACT_URSP][4:12], b'test.apn')
        self.assertEqual(tlvs[data.ACT_PDP_TYPE], bytes([data.PDP_IPV4]))

    def test_result(self):
        self.assertEqual(data.result_of({0: struct.pack('<I', 21)}), 21)
        self.assertIsNone(data.result_of({0: b''}))
        self.assertIsNone(data.result_of({}))

    def test_addresses_stay_out_of_the_output(self):
        answer = {data.CNF_INTERFACE: struct.pack('<I', 2), data.CNF_ADDRESS: socket.inet_aton('10.1.2.3'),
                  data.CNF_PREFIX: struct.pack('<I', 29), data.CNF_DNS1: socket.inet_aton('10.9.9.9')}
        calls, printed = [], []
        real_run, real_print = data.subprocess.run, print
        class Done:
            returncode = 0
        def record(argv, **_):
            calls.append(argv)
            return Done
        data.subprocess.run = record
        data.print = lambda *a, **_: printed.append(' '.join(str(x) for x in a))
        try:
            self.assertEqual(data.set_up_interface(answer, True), 'ccmni2')
        finally:
            data.subprocess.run = real_run
            del data.print
        self.assertIn(['ip', 'addr', 'add', '10.1.2.3/29', 'dev', 'ccmni2'], calls)
        self.assertIn(['ip', 'route', 'replace', 'default', 'dev', 'ccmni2', 'metric', '700'], calls)
        self.assertIn(['resolvectl', 'dns', 'ccmni2', '10.9.9.9'], calls)
        self.assertNotIn('10.1.2.3', ' '.join(printed))
        self.assertNotIn('10.9.9.9', ' '.join(printed))


class Failures(unittest.TestCase):
    ANSWER = {data.CNF_INTERFACE: struct.pack('<I', 2), data.CNF_ADDRESS: socket.inet_aton('10.1.2.3'),
              data.CNF_PREFIX: struct.pack('<I', 29), data.CNF_DNS1: socket.inet_aton('10.9.9.9')}

    def stub(self, fail_on):
        class Done:
            returncode = 0
        class Failed:
            returncode = 2
        calls = []
        def run(argv, **_):
            calls.append(argv)
            return Failed if fail_on and fail_on in argv else Done
        real = data.subprocess.run
        data.subprocess.run = run
        self.addCleanup(setattr, data.subprocess, 'run', real)
        return calls

    def test_a_failed_command_does_not_show_its_address(self):
        for word, secret in (('add', '10.1.2.3'), ('dns', '10.9.9.9')):
            self.stub(word)
            real_print = getattr(data, 'print', None)
            data.print = lambda *a, **_: None
            try:
                with self.assertRaises(SystemExit) as caught:
                    data.set_up_interface(self.ANSWER, True)
            finally:
                del data.print
            self.assertNotIn(secret, str(caught.exception))

    def test_a_modem_that_stops_answering_still_gets_cleaned_up(self):
        calls = self.stub(None)
        class DeadPort:
            def __init__(self, _):
                self.steps = iter([{}, {}, {}, {}, {**Failures.ANSWER, data.CNF_CALL_ID: bytes([1])}])
            def exchange(self, *_):
                try:
                    return next(self.steps)
                except StopIteration:
                    raise TimeoutError('no answer')
        saved = data.Port, data.modem_settings, data.time.sleep, data.CHECK_SECONDS
        data.Port, data.modem_settings, data.time.sleep, data.CHECK_SECONDS = DeadPort, lambda *_: (2, 'x'), lambda _: None, 0
        data.print = lambda *a, **_: None
        try:
            with self.assertRaises(TimeoutError):
                data.run_call([], [])
        finally:
            data.Port, data.modem_settings, data.time.sleep, data.CHECK_SECONDS = saved
            del data.print
        self.assertIn(['ip', 'addr', 'flush', 'dev', 'ccmni2'], calls[-3:])
        self.assertIn(['ip', 'link', 'set', 'ccmni2', 'down'], calls[-3:])
        self.assertIn(['resolvectl', 'revert', 'ccmni2'], calls[-3:])

    def test_a_stop_while_waiting_starts_nothing(self):
        calls = self.stub(None)
        saved = data.modem_settings
        data.modem_settings = lambda *_: (0, '')
        try:
            data.run_call([], [1])
        finally:
            data.modem_settings = saved
        self.assertEqual(calls, [])

    def test_next_sleep_targets_check_or_deadline(self):
        self.assertAlmostEqual(data.next_sleep_seconds(100.0, 100.0, 100.0, 0, check_seconds=20), 20.0)
        self.assertAlmostEqual(data.next_sleep_seconds(112.5, 100.0, 100.0, 0, check_seconds=20), 7.5)
        self.assertAlmostEqual(data.next_sleep_seconds(100.0, 100.0, 100.0, 5, check_seconds=20), 5.0)
        self.assertAlmostEqual(data.next_sleep_seconds(130.0, 100.0, 100.0, 0, check_seconds=20), 0.0)


if __name__ == '__main__':
    unittest.main()
