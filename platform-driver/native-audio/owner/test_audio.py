#!/usr/bin/env python3
"""Host tests: the frames for the modem, the ALSA structures and when speech goes on and off."""
import importlib.machinery
import importlib.util
import pathlib
import struct
import tempfile
import unittest
from unittest import mock

here = pathlib.Path(__file__).resolve().parent
loader = importlib.machinery.SourceFileLoader('audio', str(here / 'titan2-modem-audio'))
spec = importlib.util.spec_from_loader('audio', loader)
audio = importlib.util.module_from_spec(spec)
loader.exec_module(audio)


class Frames(unittest.TestCase):
    def test_a_mailbox_is_what_stock_writes(self):
        self.assertEqual(audio.mailbox(0x2f21), struct.pack('<IHHII', 0xffffffff, 0, 0x2f21, 5, 0))
        self.assertEqual(struct.unpack_from('<H', audio.mailbox(0x2f00, -10), 4)[0], 0xfff6)

    def test_speech_on_is_150_bytes_with_its_header(self):
        data = audio.payload(audio.SPEECH_ON, audio.PAYLOAD_INFO, audio.speech_info())
        self.assertEqual(len(data), 150)
        self.assertEqual(struct.unpack('<IIIHHHHH', data[:22]), (0, 134, 5, 134, 0x2f20, 0xa2a2, 0x19, 128))

    def test_no_scp_and_no_blob_are_asked_for(self):
        info = audio.speech_info()
        self.assertEqual((info[0], info[2], info[3], info[5], info[84]), (0, 3, 0, 0, 1))

    def test_both_shapes_from_the_modem_give_their_id(self):
        self.assertEqual(audio.message_id(audio.mailbox(0xaf20)), 0xaf20)
        modem = struct.pack('<IIIHHHHHHH', 0, 58, 4, 0, 0xafa0, 0x1234, 0x1a, 32, 0, 0) + bytes(32)
        self.assertEqual(audio.message_id(modem), 0xafa0)
        self.assertIsNone(audio.message_id(b'short'))


class Alsa(unittest.TestCase):
    def test_hw_params_fix_the_stock_setup(self):
        data = audio.hw_params()
        self.assertEqual(len(data), audio.HW_PARAMS_SIZE)
        self.assertEqual(data[4 + audio.ACCESS_RW_INTERLEAVED // 8], 1 << audio.ACCESS_RW_INTERLEAVED)
        self.assertEqual(data[4 + 32], 1 << audio.FORMAT_S16_LE)
        for interval, value in ((audio.RATE, 48000), (audio.CHANNELS, 2), (audio.PERIOD_SIZE, 1024), (audio.PERIODS, 2), (audio.SAMPLE_BITS, 16)):
            self.assertEqual(struct.unpack_from('<III', data, audio.INTERVALS_AT + interval * 12), (value, value, 4))

    def test_the_sizes_match_the_kernels_ioctl_numbers(self):
        self.assertEqual((audio.PCM_HW_PARAMS >> 16) & 0x3fff, audio.HW_PARAMS_SIZE)
        self.assertEqual((audio.PCM_SW_PARAMS >> 16) & 0x3fff, audio.SW_PARAMS_SIZE)

    def test_sw_params_never_stop_the_stream(self):
        data = audio.sw_params(1 << 40)
        avail, _, start, stop, _, _, boundary = struct.unpack_from('<7Q', data, 16)
        self.assertEqual((avail, start, stop, boundary), (1024, 1 << 40, 1 << 40, 1 << 40))


class Following(unittest.TestCase):
    def setUp(self):
        self.written, self.mixers, self.opened, self.started, self.closed = [], [], [], [], []
        self.ack = True
        self.real_log, audio.log = audio.log, lambda text: None
        self.addCleanup(setattr, audio, 'log', self.real_log)
        self.speech = audio.Speech(self.written.append, lambda wanted: self.ack, self.set_mixers, self.open_stream, self.started.append, self.closed.append)

    def set_mixers(self, controls):
        self.mixers.append(controls)
        return True

    def open_stream(self, path):
        self.opened.append(path)
        return len(self.opened) + 100

    def ids(self):
        return [audio.message_id(data) for data in self.written]

    def test_a_ringing_call_has_no_sound_until_it_is_answered(self):
        self.speech.follow(['incoming'])
        self.assertFalse(self.speech.up)
        self.assertEqual(self.written, [])
        self.speech.follow(['active'])
        self.assertTrue(self.speech.up)
        self.speech.follow([])
        self.assertFalse(self.speech.up)

    def test_an_outgoing_call_has_sound_from_the_start(self):
        self.speech.follow(['dialing'])
        self.assertTrue(self.speech.up)

    def test_the_order_is_route_streams_then_the_modem(self):
        self.speech.follow(['active'])
        self.assertEqual(self.mixers, [audio.ROUTE_ON])
        self.assertEqual(self.opened, [audio.HOSTLESS_CAPTURE, audio.HOSTLESS_PLAYBACK])
        self.assertEqual(self.started, [102, 101])         # stock starts playback first
        self.assertEqual(self.ids(), [audio.SPEECH_ON, audio.SET_DOWNLINK_GAIN, audio.SET_UPLINK_GAIN])

    def test_on_the_speaker_the_echo_reference_opens_first_and_the_modem_is_told(self):
        self.speech.speaker_wanted = lambda: True
        self.speech.follow(['active'])
        self.assertEqual(self.mixers, [audio.SPEAKER_ROUTE_ON])
        self.assertEqual(self.opened, [audio.ECHO_PLAYBACK, audio.ECHO_CAPTURE, audio.HOSTLESS_CAPTURE, audio.HOSTLESS_PLAYBACK])
        self.assertEqual(self.started, [101, 102, 104, 103])
        self.assertEqual(self.written[0][22:150], audio.speech_info(True))
        self.assertEqual((struct.unpack_from('<H', self.written[0], 32)[0], self.written[0][38]), (3, 22))
        self.speech.follow([])
        self.assertEqual(self.closed, [101, 102, 103, 104])
        self.assertEqual(self.mixers[-2:], [audio.SPEAKER_ROUTE_OFF, audio.MEDIA_ROUTE])

    def test_the_button_in_the_middle_of_a_call_switches_the_route(self):
        wanted = [False]
        self.speech.speaker_wanted = lambda: wanted[0]
        self.speech.follow(['active'])
        self.written.clear()
        self.speech.follow(['active'])
        self.assertEqual(self.written, [])              # nothing changed, nothing is done
        wanted[0] = True
        self.speech.follow(['active'])
        self.assertEqual(self.ids(), [audio.SPEECH_OFF, audio.SPEECH_ON, audio.SET_DOWNLINK_GAIN, audio.SET_UPLINK_GAIN])
        self.assertEqual(self.mixers, [audio.ROUTE_ON, audio.ROUTE_OFF, audio.SPEAKER_ROUTE_ON])
        self.assertTrue(self.speech.speaker)
        wanted[0] = False
        self.speech.follow(['active'])
        self.assertEqual(self.mixers[-2:], [audio.SPEAKER_ROUTE_OFF, audio.ROUTE_ON])
        self.assertFalse(self.speech.speaker)
        self.assertNotIn(audio.MEDIA_ROUTE, self.mixers)  # the media route waits for the call to end

    def test_the_media_route_is_set_again_after_every_call(self):
        self.speech.follow(['active'])
        self.speech.follow([])
        self.assertEqual(self.mixers[-2:], [audio.ROUTE_OFF, audio.MEDIA_ROUTE])
        self.speech.apply_media()
        self.assertEqual(self.mixers[-1], audio.MEDIA_ROUTE)

    def test_the_earpiece_call_mutes_the_amp(self):
        self.assertIn(('SPK1 FSAMP DAC_Port Switch', '0'), audio.ROUTE_ON)
        self.assertIn(('I2SOUT4_CH1 DL0_CH1', '1'), audio.MEDIA_ROUTE)
        self.assertIn(('UL0_CH1 ADDA_UL_CH1', '1'), audio.MEDIA_ROUTE)
        self.assertIn(('PGA_L_Mux', 'AIN0'), audio.MEDIA_ROUTE)

    def test_going_off_tells_the_modem_first(self):
        self.speech.follow(['active'])
        self.written.clear()
        self.speech.follow([])
        self.assertEqual(self.ids(), [audio.SPEECH_OFF])
        self.assertEqual(self.closed, [101, 102])
        self.assertEqual(self.mixers[-2:], [audio.ROUTE_OFF, audio.MEDIA_ROUTE])

    def test_nothing_repeats_while_the_call_lasts(self):
        self.speech.follow(['dialing'])
        count = len(self.written)
        self.speech.follow(['alerting'])
        self.speech.follow(['active'])
        self.assertEqual(len(self.written), count)

    def test_a_failed_open_tells_the_modem_nothing_and_can_try_again(self):
        def fail(path):
            raise OSError(22, 'Invalid argument')
        self.speech.open_stream = fail
        self.speech.follow(['active'])
        self.assertFalse(self.speech.up)
        self.assertEqual(self.written, [])
        self.assertEqual(self.mixers[-2:], [audio.ROUTE_OFF, audio.MEDIA_ROUTE])
        self.speech.open_stream = self.open_stream
        self.speech.follow(['active'])
        self.assertTrue(self.speech.up)

    def test_the_modems_own_messages_get_their_answers(self):
        for sent, answer in ((0xafa0, 0x2fa0), (0xaf78, 0x2f78), (0xaf90, 0x2f90)):
            self.written.clear()
            self.speech.on_message(audio.mailbox(sent))
            self.assertEqual(self.ids(), [answer])

    def test_a_missing_ack_does_not_stop_the_call(self):
        self.ack = False
        self.speech.follow(['active'])
        self.assertTrue(self.speech.up)
        self.speech.follow([])
        self.assertFalse(self.speech.up)


class Mixers(unittest.TestCase):
    def test_a_batch_is_one_amixer_with_quoted_names(self):
        calls = []

        class Done:
            returncode = 0
            stderr = ''

        def run(argv, **kw):
            calls.append((argv, kw['input']))
            return Done
        self.assertTrue(audio.set_mixers((('RCV Mux', 'Open'), ('PGA1 Volume', '3')), run))
        self.assertEqual(calls[0][0], ['amixer', '-q', '-c0', '-s'])
        self.assertEqual(calls[0][1], "cset name='RCV Mux' 'Open'\ncset name='PGA1 Volume' '3'\n")

    def test_the_earpiece_route_touches_the_amp_only_to_mute_it(self):
        for name, value in audio.ROUTE_ON + audio.ROUTE_OFF:
            if 'SPK' in name:
                self.assertEqual((name, value), ('SPK1 FSAMP DAC_Port Switch', '0'))
            self.assertNotIn('I2SOUT', name)


class Ready(unittest.TestCase):
    def check(self, content):
        with tempfile.NamedTemporaryFile('w') as f:
            f.write(content)
            f.flush()
            with mock.patch.object(audio, 'READY_STATE', f.name):
                return audio.modem_ready()

    def test_only_the_ready_state_counts(self):
        self.assertTrue(self.check('md1:4\n'))
        self.assertFalse(self.check('md1:2\n'))
        self.assertFalse(self.check(''))

    def test_no_state_file_is_not_ready(self):
        with mock.patch.object(audio, 'READY_STATE', '/nonexistent/boot'):
            self.assertFalse(audio.modem_ready())

    def test_watchdog_relaxes_while_idle_and_tightens_during_call(self):
        self.assertEqual(audio.watchdog_seconds(False), audio.IDLE_WATCHDOG_SECONDS)
        self.assertEqual(audio.watchdog_seconds(True), audio.CALL_WATCHDOG_SECONDS)
        self.assertGreater(audio.IDLE_WATCHDOG_SECONDS, audio.CALL_WATCHDOG_SECONDS)

    def test_shared_memory_closes_fd_when_ioctl_fails(self):
        with mock.patch.object(audio.os, 'open', return_value=77), \
             mock.patch.object(audio.fcntl, 'ioctl', side_effect=OSError(22, 'bad ioctl')), \
             mock.patch.object(audio.os, 'close') as closed:
            with self.assertRaises(OSError):
                audio.SharedMemory('/dev/null')
        closed.assert_called_once_with(77)


if __name__ == '__main__':
    unittest.main()
