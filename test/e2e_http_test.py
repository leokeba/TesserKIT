#!/usr/bin/env python3
"""Host tests of test/e2e_http.py's own functions, against a device that
isn't there or answers garbage: no board needed. The per-script cases live
in one test/e2e_<script>_test.py module each; the fakes are in
test/e2e_fakes.py.

  python3 test/e2e_http_test.py [-v]
"""
import contextlib
import io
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

    def test_check(self):
        self.assertTrue(self.call(e2e_http.check, 'ok', True))
        self.assertFalse(self.call(e2e_http.check, 'broken', False, 42))
        self.assertEqual(self.lines(), ['PASS ok', 'FAIL broken: 42'])
        self.assertEqual((e2e_http.PASS, e2e_http.FAIL), (1, 1))

if __name__ == '__main__':
    unittest.main()
