#!/usr/bin/env python3
"""Host tests: what the NVRAM pusher refuses and writes, and how the bridge cuts and carries frames."""
import importlib.machinery
import importlib.util
import os
import pathlib
import socket
import tempfile
import threading
import unittest
from unittest import mock

here = pathlib.Path(__file__).resolve().parent


def load(name, path):
    loader = importlib.machinery.SourceFileLoader(name, str(here / path))
    module = importlib.util.module_from_spec(importlib.util.spec_from_loader(name, loader))
    loader.exec_module(module)
    return module


nvram = load('nvram', 'titan2-wifi-nvram')
bridge = load('bridge', 'titan2-bt-bridge')


def read_only(flag=True):
    return mock.patch.object(nvram.os, 'statvfs', return_value=mock.Mock(f_flag=os.ST_RDONLY if flag else 0))


class Nvram(unittest.TestCase):
    def tree(self, size):
        d = tempfile.TemporaryDirectory()
        self.addCleanup(d.cleanup)
        p = pathlib.Path(d.name) / nvram.RECORD
        p.parent.mkdir(parents=True)
        p.write_bytes(bytes(range(256)) * (size // 256) + b'\x07' * (size % 256))
        return d.name

    def test_a_writable_source_is_refused_before_it_is_opened(self):
        with read_only(False), mock.patch.object(nvram.os, 'open') as opened:
            with self.assertRaises(nvram.Refused):
                nvram.read_record('/x')
        opened.assert_not_called()

    def test_whole_blocks_pass_and_two_checksum_bytes_are_dropped(self):
        with read_only():
            self.assertEqual(len(nvram.read_record(self.tree(6144))), 6144)
            self.assertEqual(len(nvram.read_record(self.tree(6146))), 6144)

    def test_other_sizes_are_refused(self):
        with read_only():
            for size in (0, 2, 6145, 8448):
                with self.assertRaises(nvram.Refused):
                    nvram.read_record(self.tree(size))

    def test_the_source_is_opened_read_only(self):
        with read_only(), mock.patch.object(nvram.os, 'open', wraps=os.open) as opened:
            nvram.read_record(self.tree(256))
        self.assertEqual(opened.call_args[0][1] & (os.O_WRONLY | os.O_RDWR), 0)

    def test_one_write_with_the_prefix(self):
        with tempfile.NamedTemporaryFile() as device:
            with mock.patch.object(nvram.os, 'write', wraps=os.write) as written:
                nvram.push(b'\x11' * 256, device.name)
            self.assertEqual(written.call_count, 1)
            self.assertEqual(device.read(), b'WR-BUF:NVRAM' + b'\x11' * 256)

    def test_nothing_from_the_record_is_printed(self):
        d = self.tree(256)
        with read_only(), mock.patch('builtins.print') as printed:
            self.assertEqual(nvram.main(['--check', d]), 0)
        text = ' '.join(str(a) for call in printed.call_args_list for a in call[0])
        self.assertEqual(text, 'size 256, address set')

    def test_a_refusal_prints_no_data(self):
        with read_only(False), mock.patch('sys.stderr'):
            self.assertEqual(nvram.main(['/x']), 1)


class Frames(unittest.TestCase):
    def test_each_type_has_its_length(self):
        self.assertEqual(bridge.frame_length(bytes.fromhex('040e04')), 7)
        self.assertEqual(bridge.frame_length(bytes.fromhex('0200200100')), 6)
        self.assertEqual(bridge.frame_length(bytes.fromhex('03002002')), 6)
        self.assertEqual(bridge.frame_length(bytes.fromhex('0500200200')), 7)

    def test_the_iso_length_has_14_bits(self):
        self.assertEqual(bridge.frame_length(bytes.fromhex('05002002c0')), 7)

    def test_an_incomplete_header_waits(self):
        for head in ('04', '040e', '0200', '02002001', '030020', '05002001'):
            self.assertIsNone(bridge.frame_length(bytes.fromhex(head)))

    def test_a_stream_is_cut_into_frames_and_the_rest_stays(self):
        event = bytes.fromhex('040e0401030c00')
        acl = bytes.fromhex('020020020001') + b'\x02'
        stream = bytearray(event + acl[:-1] + b'\xaa' + event[:3])
        frames = bridge.split_frames(stream)
        self.assertEqual(frames, [event, acl[:-1] + b'\xaa'])
        self.assertEqual(bytes(stream), event[:3])
        stream += event[3:]
        self.assertEqual(bridge.split_frames(stream), [event])
        self.assertEqual(stream, bytearray())

    def test_a_lost_boundary_is_an_error_and_not_a_guess(self):
        with self.assertRaises(bridge.BridgeError):
            bridge.split_frames(bytearray(b'\x99\x00\x00'))


class Bridge(unittest.TestCase):
    def pairs(self):
        stp, stp_far = socket.socketpair(socket.AF_UNIX, socket.SOCK_STREAM)
        vhci, vhci_far = socket.socketpair(socket.AF_UNIX, socket.SOCK_DGRAM)  # one read, one frame, as VHCI gives
        for s in (stp, stp_far, vhci, vhci_far):
            self.addCleanup(s.close)
        return stp, stp_far, vhci, vhci_far

    def test_create_uses_the_handshake(self):
        _, _, vhci, far = self.pairs()
        far.send(b'\xff\x00\x02\x00')
        self.assertEqual(bridge.create_controller(vhci.fileno()), 2)
        self.assertEqual(far.recv(16), b'\xff\x00')

    def test_a_wrong_reply_stops_it(self):
        _, _, vhci, far = self.pairs()
        far.send(b'\xff\x01\x02\x00')
        with self.assertRaises(bridge.BridgeError):
            bridge.create_controller(vhci.fileno())

    def run_pump(self, stp, vhci):
        errors = []

        def run():
            try:
                bridge.pump(stp.fileno(), vhci.fileno())
            except bridge.BridgeError as e:
                errors.append(str(e))
        thread = threading.Thread(target=run)
        thread.start()
        return thread, errors

    def test_frames_cross_whole_in_both_directions_and_a_hardware_error_stops_it(self):
        stp, stp_far, vhci, vhci_far = self.pairs()
        thread, errors = self.run_pump(stp, vhci)
        vhci_far.send(bytes.fromhex('01030c00'))
        self.assertEqual(stp_far.recv(16), bytes.fromhex('01030c00'))
        # Split across reads on one side, and two frames in one read: VHCI still gets them one by one.
        stp_far.send(bytes.fromhex('040e04'))
        stp_far.send(bytes.fromhex('01030c00040e0401'))
        self.assertEqual(vhci_far.recv(64), bytes.fromhex('040e0401030c00'))
        stp_far.send(bytes.fromhex('030c00'))
        self.assertEqual(vhci_far.recv(64), bytes.fromhex('040e0401030c00'))
        stp_far.send(bytes.fromhex('04100100'))
        thread.join(5)
        self.assertFalse(thread.is_alive())
        self.assertEqual(errors, ['the controller reported a hardware error'])

    def test_the_driver_going_away_stops_it(self):
        stp, stp_far, vhci, _ = self.pairs()
        thread, errors = self.run_pump(stp, vhci)
        stp_far.close()
        thread.join(5)
        self.assertFalse(thread.is_alive())
        self.assertEqual(len(errors), 1)

    def test_the_test_mode_reports_versions_and_no_address(self):
        stp, far = socket.socketpair()
        self.addCleanup(stp.close)
        self.addCleanup(far.close)
        far.send(bytes.fromhex('040e0401030c00') + bytes.fromhex('040e0c01011000' '0b1234' '0b' '4600' 'abcd'))
        with mock.patch('builtins.print') as printed:
            self.assertEqual(bridge.test(stp.fileno()), 0)
        self.assertEqual(far.recv(16), bytes.fromhex('01030c00' '01011000'))
        lines = [call[0][0] for call in printed.call_args_list]
        self.assertEqual(lines[1], 'Read Local Version: status 00, HCI 11, LMP 11, manufacturer 70')



def bridge_read_only(flag=True):
    return mock.patch.object(bridge.os, 'statvfs', return_value=mock.Mock(f_flag=os.ST_RDONLY if flag else 0))


class Address(unittest.TestCase):
    ADDRESS = bytes.fromhex('112233445566')
    COMPLETE_SET = bytes.fromhex('040e04011afc00')
    COMPLETE_RESET = bytes.fromhex('040e0401030c00')

    def record(self, data):
        root = tempfile.TemporaryDirectory()
        self.addCleanup(root.cleanup)
        path = pathlib.Path(root.name, 'APCFG', 'APRDEB')
        path.mkdir(parents=True)
        (path / 'BT_Addr').write_bytes(data)
        return root.name

    def test_a_writable_source_is_refused_before_it_is_opened(self):
        root = self.record(self.ADDRESS + bytes(10))
        with bridge_read_only(False), mock.patch.object(bridge.os, 'open') as opened:
            with self.assertRaises(bridge.BridgeError):
                bridge.read_address(root)
        opened.assert_not_called()

    def test_the_first_six_bytes_are_the_address_and_an_empty_record_has_none(self):
        with bridge_read_only():
            self.assertEqual(bridge.read_address(self.record(self.ADDRESS + b'rest')), self.ADDRESS)
            self.assertIsNone(bridge.read_address(self.record(bytes(16))))
            self.assertIsNone(bridge.read_address(self.record(b'\xff' * 16)))

    def exchange(self, read_back):
        stp, far = socket.socketpair()
        self.addCleanup(stp.close)
        self.addCleanup(far.close)
        far.send(self.COMPLETE_SET + self.COMPLETE_RESET + bytes.fromhex('040e0a01091000') + read_back)
        word = bridge.set_address(stp.fileno(), self.ADDRESS, bytearray())
        sent = far.recv(64)
        return word, sent

    def test_the_address_goes_reversed_and_is_checked_after_a_reset(self):
        word, sent = self.exchange(self.ADDRESS[::-1])
        self.assertEqual(word, 'set and kept across a reset')
        self.assertEqual(sent, bytes.fromhex('011afc06') + self.ADDRESS[::-1] + bytes.fromhex('01030c00' '01091000'))

    def test_what_is_reported_never_holds_the_address(self):
        word, _ = self.exchange(bytes(6))
        self.assertEqual(word, 'set, but lost by a reset')
        for form in (self.ADDRESS.hex(), self.ADDRESS[::-1].hex(), ':'.join('%02x' % b for b in self.ADDRESS)):
            self.assertNotIn(form, word.lower())

    def test_giving_the_address_prints_no_address(self):
        stp, far = socket.socketpair()
        self.addCleanup(stp.close)
        self.addCleanup(far.close)
        far.send(self.COMPLETE_RESET + self.COMPLETE_SET + self.COMPLETE_RESET + bytes.fromhex('040e0a01091000') +
                 self.ADDRESS[::-1])
        with bridge_read_only(), mock.patch('builtins.print') as printed:
            stream = bridge.give_address(stp.fileno(), self.record(self.ADDRESS))
        self.assertEqual(stream, bytearray())
        text = ' '.join(str(c) for c in printed.call_args_list).lower()
        self.assertIn('kept across a reset', text)
        for form in (self.ADDRESS.hex(), self.ADDRESS[::-1].hex(), '11:22:33', '66:55:44'):
            self.assertNotIn(form, text)



class Mend(unittest.TestCase):
    def extended_features(self, page, byte0):
        return bytes.fromhex('040e0e01041000') + bytes([page, 2, byte0]) + bytes(7)

    def test_synchronization_train_is_cleared_on_page_2_only(self):
        self.assertEqual(bridge.mend(self.extended_features(2, 0x0f)), self.extended_features(2, 0x0b))
        self.assertEqual(bridge.mend(self.extended_features(1, 0x0f)), self.extended_features(1, 0x0f))

    def test_other_frames_pass_untouched(self):
        for frame in (bytes.fromhex('040e0401030c00'), bytes.fromhex('04100100'), bytes.fromhex('0201200400aabbccdd')):
            self.assertEqual(bridge.mend(frame), frame)
        failed = bytearray(self.extended_features(2, 0x0f))
        failed[6] = 0x01
        self.assertEqual(bridge.mend(bytes(failed)), bytes(failed))

    def test_write_all_loops_until_complete(self):
        chunks = []

        def fake_write(_fd, buf):
            take = min(2, len(buf))
            chunks.append(bytes(buf[:take]))
            return take

        with mock.patch.object(bridge.os, 'write', side_effect=fake_write):
            bridge.write_all(99, b'abcdefg')
        self.assertEqual(chunks, [b'ab', b'cd', b'ef', b'g'])


class WifiSsh(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        path = here.parents[2] / 'ansible/roles/titan2_native_connectivity/files/wifi-ssh'
        loader = importlib.machinery.SourceFileLoader('wifi_ssh', str(path))
        spec = importlib.util.spec_from_loader('wifi_ssh', loader)
        mod = importlib.util.module_from_spec(spec)
        loader.exec_module(mod)
        cls.mod = mod

    def test_parse_global_ipv4_and_monitor_events(self):
        out = (
            '2: usb0    inet 169.254.62.208/16 scope link usb0\\ valid_lft forever\n'
            '3: wlan0    inet 198.51.100.42/24 brd 198.51.100.255 scope global dynamic wlan0\\ valid_lft 3600sec\n'
        )
        self.assertEqual(self.mod.parse_global_ipv4(out), '198.51.100.42')
        self.assertIsNone(self.mod.parse_global_ipv4('2: usb0 inet 169.254.62.208/16 scope link usb0\n'))
        self.assertTrue(self.mod.is_wlan_global_addr_event(
            '3: wlan0    inet 198.51.100.42/24 scope global dynamic wlan0\n'))
        self.assertFalse(self.mod.is_wlan_global_addr_event(
            'Deleted 3: wlan0    inet 198.51.100.42/24 scope global dynamic wlan0\n'))
        self.assertFalse(self.mod.is_wlan_global_addr_event(
            '4: ccmni1    inet 10.240.42.170/30 scope global ccmni1\n'))

    def test_render_sshd_config_binds_wifi_and_drops_forwarding(self):
        src = (
            'ListenAddress 169.254.62.208:2222\n'
            'PidFile /run/native-fs-ssh-r3/sshd.pid\n'
            'PermitListen 127.0.0.1:8080\n'
            'AllowTcpForwarding yes\n'
            'PasswordAuthentication no\n'
        )
        rendered = self.mod.render_sshd_config(src, '198.51.100.42')
        self.assertIn('ListenAddress 198.51.100.42:2222\n', rendered)
        self.assertIn('PidFile /run/titan2-wifi-ssh/sshd.pid\n', rendered)
        self.assertIn('AllowTcpForwarding no\n', rendered)
        self.assertNotIn('PermitListen', rendered)
        with self.assertRaises(ValueError):
            self.mod.render_sshd_config('PidFile /tmp/x\n', '198.51.100.42')


if __name__ == '__main__':
    unittest.main()
