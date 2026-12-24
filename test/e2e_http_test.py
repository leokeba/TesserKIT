#!/usr/bin/env python3
"""Host tests of test/e2e_http.py's own functions, against a device that
isn't there or answers garbage: no board needed. The per-script cases live
in one test/e2e_<script>_test.py module each; the fakes are in
test/e2e_fakes.py.

  python3 test/e2e_http_test.py [-v]
"""
import contextlib
import io
import json
import os
import sys
import time
import unittest

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
import e2e_http  # noqa: E402
from e2e_fakes import EMPTY_ERROR, GARBAGE, JSON, Server, dead_url  # noqa: E402


class Helpers(unittest.TestCase):
    def setUp(self):
        e2e_http.PASS = e2e_http.FAIL = 0
        self.out = io.StringIO()
        self.servers = []

    def tearDown(self):
        for s in self.servers:
            s.stop()

    def server(self, routes=None, default=GARBAGE):
        s = Server(routes, default)
        self.servers.append(s)
        return s

    def call(self, fn, *args, **kw):
        with contextlib.redirect_stdout(self.out):
            return fn(*args, **kw)

    def lines(self):
        return self.out.getvalue().splitlines()

    def assert_one_fail(self, method, path, error):
        lines = self.lines()
        self.assertEqual(len(lines), 1, lines)
        self.assertTrue(lines[0].startswith(f'FAIL http {method} {path}: '), lines[0])
        self.assertIn(error, lines[0])
        self.assertEqual(e2e_http.FAIL, 1)

    def test_dead_address(self):
        d = e2e_http.Device(dead_url())
        self.assertEqual(self.call(d.request, 'POST', '/sys/udp/send', {'path': '/led/on'}), (None, None))
        self.assert_one_fail('POST', '/sys/udp/send', 'ConnectionRefusedError')

    def test_dead_address_set(self):
        d = e2e_http.Device(dead_url())
        self.assertIsNone(self.call(d.set, '/led/on', True))
        self.assert_one_fail('POST', '/led/on', 'ConnectionRefusedError')

    def test_timeout(self):
        s = self.server({'/sys/status': 'hang'})
        d = e2e_http.Device(s.url)
        t = time.time()
        self.assertEqual(self.call(d.request, 'GET', '/sys/status', timeout=0.3), (None, None))
        self.assertLess(time.time() - t, 3)
        self.assert_one_fail('GET', '/sys/status', 'timed out')

    def test_closed_without_reply(self):
        d = e2e_http.Device(self.server({'/led': 'close'}).url)
        self.assertEqual(self.call(d.request, 'PATCH', '/led', {'on': True}), (None, None))
        self.assert_one_fail('PATCH', '/led', 'RemoteDisconnected')

    def test_garbage(self):
        d = e2e_http.Device(self.server().url)
        self.assertEqual(self.call(d.request, 'GET', '/sys/log'), (None, None))
        self.assert_one_fail('GET', '/sys/log', 'not JSON')
        self.assertIn('<html>Internal', self.lines()[0])

    def test_garbage_error(self):
        # e2e_power.py's crash: an HTTP error whose body isn't JSON.
        d = e2e_http.Device(self.server(default=(502, None, b'Bad gateway\n')).url)
        self.assertEqual(self.call(d.request, 'PATCH', '/sys/mqtt', {'enabled': True}), (None, None))
        self.assert_one_fail('PATCH', '/sys/mqtt', 'not JSON')

    def test_empty_error_is_a_status(self):
        d = e2e_http.Device(self.server(default=EMPTY_ERROR).url)
        self.assertEqual(self.call(d.request, 'POST', '/sys/restart'), (500, None))
        self.assertEqual(self.lines(), [])

    def test_json(self):
        s = self.server({'/sys/status': JSON, '/missing': (404, 'application/json', b'{"error":"not_found"}')})
        d = e2e_http.Device(s.url)
        self.assertEqual(self.call(d.request, 'GET', '/sys/status'), (200, {'state': 'online'}))
        self.assertEqual(self.call(d.request, 'GET', '/missing'), (404, {'error': 'not_found'}))
        self.assertEqual(self.call(d.value, '/sys/status'), {'state': 'online'})
        self.assertIsNone(self.call(d.value, '/missing'))
        self.assertEqual(self.lines(), [])
        self.assertEqual(e2e_http.FAIL, 0)

    def test_text_download(self):
        d = e2e_http.Device(self.server({'/sys/log/recent': (200, 'text/plain', b'W (1) x\n')}).url)
        self.assertEqual(self.call(d.request, 'GET', '/sys/log/recent'), (200, 'W (1) x\n'))
        self.assertEqual(self.lines(), [])

    def test_value_is_quiet(self):
        # Polling a device that is asleep or restarting is not a failure.
        for d in (e2e_http.Device(dead_url()), e2e_http.Device(self.server().url)):
            self.assertIsNone(self.call(d.value, '/sys/status/uptime'))
        self.assertEqual(self.lines(), [])
        self.assertEqual(e2e_http.FAIL, 0)

    # One reply lost on the bench's Wi-Fi (hil 2026-12-23-2200: POST
    # /sys/restart and POST /sys/sleep/wakePin timed out, all else passed).

    def test_set_value_rides_out_a_lost_reply(self):
        writes = []
        s = self.server({'/sys/sleep/wakePin': ['hang', JSON]})
        s.on_write = lambda path, method, body: writes.append((method, path, body))
        d = e2e_http.Device(s.url, timeout=0.3)
        self.assertEqual(self.call(d.set_value, '/sys/sleep/wakePin', -1), 200)
        self.assertEqual(writes, [('POST', '/sys/sleep/wakePin', b'-1')] * 2)
        self.assertEqual(e2e_http.FAIL, 0)
        self.assertIn('asked again', self.out.getvalue())  # said, not hidden

    def test_set_value_never_answered_fails_once(self):
        d = e2e_http.Device(self.server({'/led/on': 'hang'}).url, timeout=0.2)
        self.assertIsNone(self.call(d.set_value, '/led/on', True))
        fails = [x for x in self.lines() if x.startswith('FAIL')]
        self.assertEqual(len(fails), 1, fails)
        self.assertIn('FAIL http POST /led/on: TimeoutError', fails[0])

    def test_set_value_does_not_hide_a_device_fault(self):
        # A connection the device closes is an answer about the device, and
        # so is an error status: neither is asked again.
        s = self.server({'/a': ['close', JSON], '/b': [EMPTY_ERROR, JSON]})
        d = e2e_http.Device(s.url)
        self.assertIsNone(self.call(d.set_value, '/a', 1))
        self.assert_one_fail('POST', '/a', 'RemoteDisconnected')
        self.assertEqual(self.call(d.set_value, '/b', 1), 500)

    def restart(self, uptime, reason='software', route='hang'):
        status = json.dumps({'uptime': uptime, 'resetReason': reason}).encode()
        s = self.server({'/sys/restart': route, '/sys/status': (200, 'application/json', status)})
        d = e2e_http.Device(s.url, timeout=1.2)
        return self.call(e2e_http.restart, d, wait=0.3)

    def test_restart_reply_lost(self):
        ok, why = self.restart(uptime=0)
        self.assertTrue(ok, why)
        self.assertEqual(e2e_http.FAIL, 0)
        self.assertIn('no reply', self.out.getvalue())

    def test_restart_that_did_not_happen(self):
        ok, why = self.restart(uptime=500)
        self.assertFalse(ok)
        self.assertIn('uptime 500', str(why))
        self.assert_one_fail('POST', '/sys/restart', 'timed out')

    def test_restart_by_a_crash(self):
        ok, why = self.restart(uptime=0, reason='panic')
        self.assertFalse(ok)
        self.assertIn('panic', str(why))
        self.assertEqual(e2e_http.FAIL, 1)

    def test_restart_answered_or_refused(self):
        self.assertEqual(self.restart(uptime=500, route=JSON), (True, 200))
        self.assertEqual(self.restart(uptime=0, route=EMPTY_ERROR), (False, 500))
        self.assertEqual(self.lines(), [])

    def test_check(self):
        self.assertTrue(self.call(e2e_http.check, 'ok', True))
        self.assertFalse(self.call(e2e_http.check, 'broken', False, 42))
        self.assertEqual(self.lines(), ['PASS ok', 'FAIL broken: 42'])
        self.assertEqual((e2e_http.PASS, e2e_http.FAIL), (1, 1))


class WaitEvent(unittest.TestCase):
    """wait_event: a wait driven by the device's change events (a streamed
    subscription, TesserAPI DESIGN §10.2) with the polling fallback, so a
    late answer costs one event round trip instead of riding out a wall-clock
    bound of polling reads that can stall on a loaded machine."""

    OFF = (200, 'application/json', b'"off"')
    ON = (200, 'application/json', b'"on"')

    def setUp(self):
        self.out = io.StringIO()
        self.servers = []

    def tearDown(self):
        for s in self.servers:
            s.stop()

    def server(self, routes=None, streams=None):
        s = Server(routes, GARBAGE, streams=streams)
        self.servers.append(s)
        return s

    def wait(self, dev, path, pred, timeout, gap=1.0):
        with contextlib.redirect_stdout(self.out):
            return e2e_http.wait_event(dev, path, pred, timeout, 'the test', gap)

    def test_already_true_needs_no_stream(self):
        s = self.server({'/lamp': self.ON})
        dev = e2e_http.Device(s.url)
        self.assertTrue(self.wait(dev, '/lamp', lambda: dev.value('/lamp') == 'on', 30))
        self.assertEqual(s.stream_hits, [])  # the answer was there: no subscription

    def test_waits_on_the_change_stream(self):
        # The answer arrives as a change line while the wait could still ride
        # out its 30 s bound: the wait returns at the line, one event round
        # trip in. The route answers 'off' then 'on', and the stream writes
        # its line only after the first read, so the line's pred() read is
        # the one that sees 'on'.
        def lamp_stream(server, h):
            time.sleep(0.2)
            h.chunk(json.dumps({'op': 'change', 'path': '/lamp', 'body': 'on'}).encode() + b'\n')

        s = self.server({'/lamp': [self.OFF, self.ON]}, streams={'/lamp': lamp_stream})
        dev = e2e_http.Device(s.url)
        t0 = time.time()
        self.assertTrue(self.wait(dev, '/lamp', lambda: dev.value('/lamp') == 'on', 30))
        self.assertLess(time.time() - t0, 5)  # the event, not the bound
        self.assertEqual(s.stream_hits, ['/lamp'])

    def test_polls_when_the_stream_is_refused(self):
        # Older firmware, or a subscription the device refuses: the ?sub GET
        # answers a JSON error, and the wait goes on by polling pred() every
        # gap -- what these waits did before.
        s = self.server({'/lamp': [self.OFF, self.ON]})
        dev = e2e_http.Device(s.url)
        t0 = time.time()
        self.assertTrue(self.wait(dev, '/lamp', lambda: dev.value('/lamp') == 'on', 10, gap=0.1))
        self.assertLess(time.time() - t0, 5)
        self.assertEqual(s.stream_hits, ['/lamp'])  # tried, refused, then polled

    def test_falls_back_when_the_stream_dies(self):
        # The stream opens, says one thing and ends: the wait goes on by
        # polling for what is left of its bound.
        def dying(server, h):
            h.chunk(json.dumps({'op': 'event', 'path': '/lamp', 'body': 1}).encode() + b'\n')

        s = self.server({'/lamp': [self.OFF, self.OFF, self.ON]}, streams={'/lamp': dying})
        dev = e2e_http.Device(s.url)
        t0 = time.time()
        self.assertTrue(self.wait(dev, '/lamp', lambda: dev.value('/lamp') == 'on', 10, gap=0.1))
        self.assertLess(time.time() - t0, 5)

    def test_a_silent_stream_bounds_the_wait(self):
        # A stream that stays up but says nothing ends the wait at its bound:
        # the bound is the bound, as before.
        def silent(server, h):
            time.sleep(5)  # the client is gone by then: the write fails, ignored

        s = self.server(streams={'/lamp': silent})
        dev = e2e_http.Device(s.url)
        t0 = time.time()
        self.assertFalse(self.wait(dev, '/lamp', lambda: dev.value('/lamp') == 'on', 0.5))
        self.assertLess(time.time() - t0, 3)


if __name__ == '__main__':
    unittest.main()
