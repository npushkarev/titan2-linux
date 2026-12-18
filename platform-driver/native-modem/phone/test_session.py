#!/usr/bin/env python3
"""Host tests with made-up numbers and text only: what the session shows for calls and messages, and what it keeps."""
import importlib.machinery
import importlib.util
import os
import pathlib
import stat
import tempfile
import unittest

here = pathlib.Path(__file__).resolve().parent
loader = importlib.machinery.SourceFileLoader('titan2_phone', str(here / 'titan2-phone'))
spec = importlib.util.spec_from_loader('titan2_phone', loader)
app = importlib.util.module_from_spec(spec)
loader.exec_module(app)

NUMBER = '+70000000001'


class FakePhone:
    def __init__(self):
        self.calls, self.messages, self.done = [], [], []
        self.fail = None

    def Calls(self):
        if self.fail:
            raise self.fail
        return self.calls

    def Messages(self):
        if self.fail:
            raise self.fail
        return self.messages

    def Acknowledge(self, name):
        self.done.append(('ack', name))
        self.messages = [m for m in self.messages if m[0] != name]

    def Answer(self, call):
        self.done.append(('answer', call))

    def Hangup(self, call):
        self.done.append(('hangup', call))


class FakeNotifications:
    def __init__(self):
        self.shown, self.closed = [], []
        self.fail = None

    def Notify(self, app_name, replaces, icon, summary, body, actions, hints, timeout):
        if self.fail:
            raise self.fail
        self.shown.append({'replaces': replaces, 'summary': summary, 'body': body, 'actions': actions, 'hints': hints, 'id': len(self.shown) + 1})
        return len(self.shown)

    def CloseNotification(self, note):
        self.closed.append(note)


class FakeProcess:
    def __init__(self):
        self.code, self.stopped = None, False

    def poll(self):
        return self.code

    def terminate(self):
        self.stopped = True
        self.code = -15


class Rig(unittest.TestCase):
    def setUp(self):
        self.now = 1000.0
        self.phone, self.notes = FakePhone(), FakeNotifications()
        self.opened = []
        self.real_log, app.log = app.log, lambda text: None
        self.addCleanup(setattr, app, 'log', self.real_log)
        self.store = app.Store(':memory:', clock=lambda: self.now)
        self.buzzes = []
        self.played, self.sound_files, self.play_error = [], True, None
        self.session = app.Session(self.phone, self.notes, self.store, self.opened.append, clock=lambda: self.now, vibrate=self.buzzes.append,
                                   play=self.play, exists=lambda path: self.sound_files)

    def play(self, path):
        if self.play_error:
            raise self.play_error
        process = FakeProcess()
        self.played.append((path, process))
        return process

    def calls(self, *rows):
        self.phone.calls = list(rows)
        self.session.refresh()


class Calls(Rig):
    def test_only_a_ringing_call_buzzes(self):
        self.session.ring()
        self.assertEqual(self.buzzes, [])
        self.calls((1, 'incoming', NUMBER, True))
        self.session.ring()
        self.assertEqual(self.buzzes, [app.RING_BUZZ_MS])
        self.calls((1, 'active', NUMBER, True))
        self.session.ring()
        self.assertEqual(len(self.buzzes), 1)

    def test_the_ringtone_plays_while_the_call_is_incoming_and_stops_at_once(self):
        self.calls((1, 'incoming', NUMBER, True))
        self.assertEqual([path for path, _ in self.played], [app.RINGTONE])
        self.session.ring()
        self.assertEqual(len(self.played), 1)           # still playing: not started twice
        self.calls((1, 'active', NUMBER, True))
        self.assertTrue(self.played[0][1].stopped)
        self.session.ring()
        self.assertEqual(len(self.played), 1)

    def test_the_ringtone_loops_when_it_has_played_out(self):
        self.calls((1, 'incoming', NUMBER, True))
        self.played[0][1].code = 0
        self.session.ring()
        self.assertEqual(len(self.played), 2)

    def test_a_call_that_ends_unanswered_stops_the_ringtone(self):
        self.calls((1, 'incoming', NUMBER, True))
        self.calls()
        self.assertTrue(self.played[0][1].stopped)

    def test_a_missing_or_failing_player_leaves_the_buzz_alone(self):
        self.play_error = FileNotFoundError('pw-play')
        self.calls((1, 'incoming', NUMBER, True))
        self.session.ring()
        self.session.ring()
        self.assertEqual(self.buzzes, [app.RING_BUZZ_MS] * 2)
        self.assertEqual(self.played, [])
        self.play_error = None
        self.calls()
        self.calls((2, 'incoming', NUMBER, True))       # the next call tries again
        self.assertEqual(len(self.played), 1)
        self.played[0][1].code = 1                      # it dies: no retry for this call, the buzz goes on
        self.session.ring()
        self.session.ring()
        self.assertEqual(len(self.played), 1)
        self.assertEqual(self.buzzes[-1], app.RING_BUZZ_MS)

    def test_an_incoming_call_asks_on_the_screen(self):
        self.calls((1, 'incoming', NUMBER, True))
        note = self.notes.shown[-1]
        self.assertEqual(note['body'], NUMBER)
        self.assertEqual(note['actions'], ['answer', 'Ответить', 'reject', 'Отклонить'])
        self.assertEqual(note['hints']['x-lomiri-snap-decisions'], 'true')

    def test_the_same_state_is_not_shown_twice(self):
        self.calls((1, 'incoming', NUMBER, True))
        self.calls((1, 'incoming', NUMBER, True))
        self.assertEqual(len(self.notes.shown), 1)

    def test_a_hidden_number_says_so(self):
        self.calls((1, 'incoming', '', True))
        self.assertEqual(self.notes.shown[-1]['body'], app.HIDDEN_NUMBER)

    def test_a_number_that_comes_later_replaces_the_text(self):
        self.calls((1, 'incoming', '', True))
        self.calls((1, 'incoming', NUMBER, True))
        self.assertEqual(self.notes.shown[-1]['replaces'], 1)
        self.assertEqual(self.notes.shown[-1]['body'], NUMBER)

    def test_answer_goes_to_the_modem_and_the_call_can_be_ended(self):
        self.calls((1, 'incoming', NUMBER, True))
        self.session.on_action(1, 'answer')
        self.assertIn(('answer', 1), self.phone.done)
        self.calls((1, 'active', NUMBER, True))
        note = self.notes.shown[-1]
        self.assertEqual(note['actions'], ['open', 'Телефон', 'hangup', 'Завершить'])
        self.session.on_action(note['id'], 'hangup')
        self.assertIn(('hangup', 1), self.phone.done)

    def test_a_pressed_decision_stays_away_until_the_call_changes(self):
        self.calls((1, 'incoming', NUMBER, True))
        count = len(self.notes.shown)
        self.session.on_action(1, 'answer')
        self.assertEqual(len(self.notes.shown), count)
        self.calls((1, 'active', NUMBER, True))
        self.assertEqual(len(self.notes.shown), count + 1)
        self.assertEqual(self.notes.shown[-1]['replaces'], 0)

    def test_a_refused_answer_asks_again(self):
        self.calls((1, 'incoming', NUMBER, True))
        def refuse(_):
            raise RuntimeError('refused')
        self.phone.Answer = refuse
        self.session.on_action(1, 'answer')
        self.assertEqual(self.notes.shown[-1]['actions'], ['answer', 'Ответить', 'reject', 'Отклонить'])
        self.assertEqual(len(self.notes.shown), 2)

    def test_the_phone_button_opens_the_app(self):
        self.calls((1, 'active', NUMBER, True))
        self.session.on_action(self.notes.shown[-1]['id'], 'open')
        self.assertEqual(self.opened, [app.PHONE_APP])

    def test_a_hangup_from_the_app_is_not_a_missed_call(self):
        self.calls((1, 'incoming', NUMBER, True))
        self.session.on_hanging_up(1)
        self.calls()
        self.assertEqual(self.store.calls()[0]['kind'], 'rejected')
        self.assertEqual(len(self.notes.shown), 1)

    def test_a_notification_that_cannot_be_replaced_is_shown_anew(self):
        self.calls((1, 'incoming', '', True))
        real = self.notes.Notify
        def picky(app_name, replaces, *rest):
            if replaces:
                raise RuntimeError('it is gone')
            return real(app_name, replaces, *rest)
        self.notes.Notify = picky
        self.calls((1, 'incoming', NUMBER, True))
        self.assertEqual((self.notes.shown[-1]['body'], self.notes.shown[-1]['replaces']), (NUMBER, 0))

    def test_an_unanswered_call_is_missed_and_kept(self):
        self.calls((1, 'incoming', NUMBER, True))
        self.calls()
        self.assertEqual(self.notes.closed, [1])
        self.assertEqual(self.notes.shown[-1]['summary'], 'Пропущенный вызов')
        self.assertEqual(self.store.calls()[0]['kind'], 'missed')
        self.assertEqual(self.store.calls()[0]['remote'], NUMBER)

    def test_a_rejected_call_is_not_called_missed(self):
        self.calls((1, 'incoming', NUMBER, True))
        self.session.on_action(1, 'reject')
        self.assertIn(('hangup', 1), self.phone.done)
        count = len(self.notes.shown)
        self.calls()
        self.assertEqual(self.store.calls()[0]['kind'], 'rejected')
        self.assertEqual(len(self.notes.shown), count)

    def test_a_finished_call_keeps_its_length(self):
        self.calls((1, 'incoming', NUMBER, True))
        self.calls((1, 'active', NUMBER, True))
        self.now += 75
        self.calls()
        row = self.store.calls()[0]
        self.assertEqual((row['kind'], row['seconds']), ('in', 75))

    def test_an_outgoing_call_with_no_answer(self):
        self.calls((1, 'dialing', NUMBER, False))
        self.assertEqual(self.notes.shown[-1]['actions'], ['open', 'Телефон', 'hangup', 'Завершить'])
        self.calls((1, 'alerting', NUMBER, False))
        self.calls()
        self.assertEqual(self.store.calls()[0]['kind'], 'out-none')

    def test_no_shell_does_not_lose_the_call_list(self):
        self.notes.fail = RuntimeError('no shell')
        self.calls((1, 'incoming', NUMBER, True))
        self.calls()
        self.assertEqual(self.store.calls()[0]['kind'], 'missed')

    def test_the_service_going_away_changes_nothing(self):
        self.calls((1, 'incoming', NUMBER, True))
        self.phone.fail = RuntimeError('gone')
        self.session.refresh()
        self.assertEqual(self.store.calls(), [])
        self.assertIn(1, self.session.calls)

    def test_ring_timer_only_armed_when_ringing_or_reaping_short_sounds(self):
        self.assertFalse(self.session.needs_ring_timer())
        self.calls((1, 'incoming', NUMBER, True))
        self.assertTrue(self.session.needs_ring_timer())
        self.calls((1, 'active', NUMBER, True))
        self.assertFalse(self.session.needs_ring_timer())
        self.calls()
        self.assertFalse(self.session.needs_ring_timer())


class Messages(Rig):
    def incoming(self, name='1', text='Привет', sender=NUMBER):
        self.phone.messages = [(name, {'sender': sender, 'sent': '2026-11-06T10:00:00+03:00', 'text': text})]
        self.session.refresh()

    def test_a_new_message_plays_one_short_sound_if_the_file_exists(self):
        self.incoming()
        self.assertEqual([path for path, _ in self.played], [app.MESSAGE_SOUND])
        self.assertTrue(self.session.needs_ring_timer())
        self.played[0][1].code = 0
        self.session.ring()
        self.assertFalse(self.session.needs_ring_timer())
        self.incoming()                                 # the same message again is not new
        self.assertEqual(len(self.played), 1)
        self.sound_files = False
        self.incoming('2', 'Ещё')
        self.assertEqual(len(self.played), 1)

    def test_a_missing_player_does_not_lose_the_message(self):
        self.play_error = FileNotFoundError('pw-play')
        self.incoming()
        self.assertEqual(self.buzzes, [app.MESSAGE_BUZZ_MS])
        self.assertEqual(len(self.store.threads()), 1)

    def test_a_message_is_kept_then_taken_then_shown(self):
        self.incoming()
        self.assertEqual(self.buzzes, [app.MESSAGE_BUZZ_MS])
        self.assertEqual(self.store.threads()[0]['body'], 'Привет')
        self.assertEqual(self.phone.done, [('ack', '1')])
        self.assertEqual(self.notes.shown[-1]['summary'], NUMBER)
        self.assertEqual(self.notes.shown[-1]['body'], 'Привет')
        self.assertEqual(self.store.threads()[0]['unread'], 1)

    def test_the_second_delivery_of_one_message_is_not_shown_again(self):
        self.incoming()
        self.incoming()
        self.assertEqual(len(self.store.thread(NUMBER)), 1)
        self.assertEqual(len(self.notes.shown), 1)
        self.assertEqual(self.phone.done, [('ack', '1'), ('ack', '1')])

    def test_no_shell_keeps_the_message(self):
        self.notes.fail = RuntimeError('no shell')
        self.incoming()
        self.assertEqual(len(self.store.thread(NUMBER)), 1)

    def test_a_tap_opens_the_messages_app(self):
        self.incoming()
        self.session.on_action(self.notes.shown[-1]['id'], 'default')
        self.assertEqual(self.opened, [app.MESSAGES_APP])

    def test_the_network_time_is_used_when_it_makes_sense(self):
        self.incoming()
        self.assertGreater(self.store.thread(NUMBER)[0]['time'], 1700000000)
        self.incoming('2')
        self.phone.messages = [('3', {'sender': NUMBER, 'sent': '', 'text': 'x'})]
        self.session.refresh()
        self.assertEqual(self.store.thread(NUMBER)[0]['time'], 1000.0)


class Store(unittest.TestCase):
    def test_the_file_is_for_this_user_only(self):
        with tempfile.TemporaryDirectory() as folder:
            path = os.path.join(folder, 'new', 'phone.sqlite')
            app.Store(path)
            self.assertEqual(stat.S_IMODE(os.stat(path).st_mode), 0o600)
            self.assertEqual(stat.S_IMODE(os.stat(os.path.dirname(path)).st_mode), 0o700)

    def test_threads_show_the_newest_message_and_unread_count(self):
        now = [100.0]
        store = app.Store(':memory:', clock=lambda: now[0])
        store.add_incoming('1', NUMBER, 'one', '')
        now[0] = 200.0
        store.add_incoming('2', NUMBER, 'two', '')
        now[0] = 300.0
        store.add_outgoing('+70000000002', 'other')
        threads = store.threads()
        self.assertEqual([t['remote'] for t in threads], ['+70000000002', NUMBER])
        self.assertEqual((threads[1]['body'], threads[1]['unread']), ('two', 2))
        store.mark_read(NUMBER)
        self.assertEqual(store.threads()[1]['unread'], 0)

    def test_rows_for_the_page(self):
        store = app.Store(':memory:', clock=lambda: 1000.0)
        message = store.add_outgoing(NUMBER, 'one\ntwo')
        store.set_state(message, 'failed')
        store.add_call(NUMBER, 'in', 75)
        self.assertEqual(app.message_rows(store, NUMBER, 1000.0)[0]['state'], 'failed')
        self.assertIn('не отправлено', app.message_rows(store, NUMBER, 1000.0)[0]['info'])
        self.assertEqual(app.thread_rows(store, 1000.0)[0]['preview'], 'Вы: one two')
        self.assertIn('1:15', app.call_rows(store, 1000.0)[0]['kindText'])


if __name__ == '__main__':
    unittest.main()


class SpeakerButton(unittest.TestCase):
    """The page and the bridge are not run here: only that they agree with each other and with the phone service."""

    def test_the_call_card_has_the_button_for_calls_that_are_not_incoming(self):
        qml = (here / 'Main.qml').read_text()
        self.assertIn('visible: modelData.state !== "incoming"', qml)
        self.assertIn('phone.speaker ? "У уха" : "Динамик"', qml)
        self.assertIn('phone.setSpeaker(!phone.speaker)', qml)

    def test_the_bridge_asks_the_service(self):
        source = (here / 'titan2-phone').read_text()
        self.assertIn('service.SetSpeaker(on,', source)
        self.assertIn('service.Speaker(reply_handler', source)
