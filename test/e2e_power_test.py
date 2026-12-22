#!/usr/bin/env python3
"""Host cases for test/e2e_power.py against a device that isn't there or answers garbage: no board needed. Also of mqtt_begin/mqtt_end's discovery round trip."""
import contextlib
import io
import os
import subprocess
import sys
import time
import unittest

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
from e2e_fakes import DyingServer, HTML_PAGE, JSON, MqttFake, Server, dead_port, dead_url  # noqa: E402
import e2e_http  # noqa: E402
import e2e_power  # noqa: E402


class Scripts(unittest.TestCase):
    def run_script(self, *args, timeout=120):
        # Host runs sit out wait_for's timeouts against fake devices that
        # never answer: scale them to a tenth; board runs keep the defaults.
        env = os.environ.copy()
        env['E2E_WAIT_SCALE'] = '0.1'
        p = subprocess.run([sys.executable, os.path.join(HERE, args[0])] + list(args[1:]),
                           stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True,
                           timeout=timeout, env=env)
        return p.returncode, p.stdout

    def test_wait_for_scales_with_env(self):
        # wait_for honours E2E_WAIT_SCALE: a never-true check with a 5 s
        # timeout at 0.1 gives up after about half a second, not 5 s.
        old = os.environ.get('E2E_WAIT_SCALE')
        os.environ['E2E_WAIT_SCALE'] = '0.1'
        try:
            start = time.time()
            self.assertIsNone(e2e_power.wait_for(lambda: None, timeout=5.0))
            self.assertLess(time.time() - start, 2.0)
            start = time.time()
            e2e_power.sleep(1.0)
            self.assertLess(time.time() - start, 0.5)
        finally:
            if old is None:
                del os.environ['E2E_WAIT_SCALE']
            else:
                os.environ['E2E_WAIT_SCALE'] = old

    def assert_failed_cleanly(self, rc, out, path):
        self.assertNotEqual(rc, 0, out)
        self.assertNotIn('Traceback', out)
        self.assertTrue(any(line.startswith('FAIL http ') and path in line for line in out.splitlines()), out)

    def assert_clean_failure(self, rc, out):
        """A broken device: non-zero exit, FAIL lines naming what broke, no traceback."""
        self.assertNotEqual(rc, 0, out)
        self.assertNotIn('Traceback', out)
        self.assertTrue(any(line.startswith('FAIL ') for line in out.splitlines()), out)

    def test_power_error_body(self):
        # e2e_power.py died on json.loads of an HTTP error's body.
        s = Server({'/sys/status': JSON, '/sys/log/recent': (502, 'text/html', b'')}, default=(502, None, b'oops'))
        try:
            rc, out = self.run_script('e2e_power.py', s.url, '--only', 'log')
        finally:
            s.stop()
        self.assert_failed_cleanly(rc, out, '/sys/log/level')
        self.assertIn('DONE pass=', out)

    def test_power_log_dropped_missing(self):
        # A device without /sys/log must not pass log_nothing_dropped:
        # (value or 0) == 0 was true when the read failed.
        s = Server({'/sys/status': JSON}, default=(404, 'application/json', b'{"error":"not_found"}'))
        try:
            rc, out = self.run_script('e2e_power.py', s.url, '--only', 'log')
        finally:
            s.stop()
        self.assertNotEqual(rc, 0, out)
        self.assertIn('DONE pass=', out)
        self.assertIn('FAIL log_nothing_dropped', out)
        self.assertNotIn('PASS log_nothing_dropped', out)

    def test_power_sleep_vacuous(self):
        # A device that stops answering after its first probe (and has no
        # /sys/sleep) must not pass sleep_unreachable -- uptime is None for
        # want of a reply, not because the device slept -- nor
        # sleep_long_enough, whose took >= 8 only because the 90 s wait_for
        # timed out after sleep_back failed.
        s = DyingServer()
        try:
            rc, out = self.run_script('e2e_power.py', s.url, '--only', 'sleep')
        finally:
            s.stop()
        self.assertNotEqual(rc, 0, out)
        self.assertIn('DONE pass=', out)  # it went on to the end
        self.assertIn('FAIL sleep_accepted', out)
        self.assertIn('FAIL sleep_unreachable', out)
        self.assertNotIn('PASS sleep_unreachable', out)
        self.assertIn('FAIL sleep_long_enough', out)
        self.assertNotIn('PASS sleep_long_enough', out)
        self.assertNotIn('PASS sleep_back', out)

    def test_power_sleep_never_left(self):
        # A device that keeps answering but has no /sys/sleep never went
        # away: sleep_back must not pass because it "came back" at once.
        s = Server({'/sys/status': JSON}, default=(404, 'application/json', b'{"error":"not_found"}'))
        try:
            rc, out = self.run_script('e2e_power.py', s.url, '--only', 'sleep')
        finally:
            s.stop()
        self.assertNotEqual(rc, 0, out)
        self.assertNotIn('Traceback', out)
        self.assertIn('DONE pass=', out)
        for name in ('sleep_unreachable', 'sleep_back', 'sleep_long_enough'):
            self.assertIn('FAIL ' + name, out)

    # e2e_power.py against a dead device, one that answers HTML on every route,
    # and one that closes every connection: each run must end with FAIL lines,
    # never a traceback (a missing value fails its check and the script goes
    # on to the next one).

    def test_power_dead(self):
        rc, out = self.run_script('e2e_power.py', dead_url())
        self.assert_clean_failure(rc, out)
        self.assertIn('FAIL device answers', out)

    def test_power_html(self):
        # 200 with a non-JSON content type: value() hands the HTML page to the
        # checks as a string; they must fail on it, not crash.
        s = Server(default=(200, 'text/html', b'<html>Internal error</html>'))
        try:
            rc, out = self.run_script('e2e_power.py', s.url)
        finally:
            s.stop()
        self.assert_clean_failure(rc, out)
        self.assertIn('FAIL log_level', out)
        self.assertIn('FAIL sleep_reset_reason', out)  # it went on past test_log
        self.assertIn('DONE pass=', out)

    def test_power_log_html(self):
        # The log part alone, against a device that answers HTML on every
        # route it reads (/sys/status, /sys/log, /sys/log/recent, the ?sub
        # stream, /sys/mqtt, /sys/log/dropped): decode() hands each check a
        # string body, and each check that used one must fail -- not pass,
        # not crash. log_event_shape indexes the first streamed line after a
        # truthiness test on the list of lines.
        s = Server({}, HTML_PAGE)
        try:
            rc, out = self.run_script('e2e_power.py', s.url, '--only', 'log')
        finally:
            s.stop()
        self.assert_clean_failure(rc, out)
        self.assertIn('FAIL log_event_shape', out)  # it failed on the HTML, not passed or crashed
        self.assertNotIn('PASS log_event_shape', out)
        self.assertIn('DONE pass=', out)  # it went on to the end

    def test_power_close(self):
        s = Server(default='close')
        try:
            rc, out = self.run_script('e2e_power.py', s.url)
        finally:
            s.stop()
        self.assert_clean_failure(rc, out)
        self.assertIn('FAIL device answers', out)

    def test_power_discovery_broker_down(self):
        # --broker at an address where nothing listens: the script must not
        # hand it to paho (which would sit in its reconnect loop and fail
        # every MQTT check), but skip the part with a line instead.
        broker = f'127.0.0.1:{dead_port()}'
        s = Server({'/sys/status': JSON})
        try:
            rc, out = self.run_script('e2e_power.py', s.url, '--only', 'discovery', '--broker', broker)
        finally:
            s.stop()
        self.assertEqual(rc, 0, out)
        self.assertNotIn('Traceback', out)
        self.assertIn(f'SKIP mqtt: broker {broker} unreachable (', out)
        self.assertNotIn('FAIL ', out)
        self.assertIn('DONE pass=0 fail=0', out)


class MqttCleanup(unittest.TestCase):
    """mqtt_begin/mqtt_end against a fake device: the test broker only runs
    during the check, so a run must leave MQTT off unless it found settings
    that point somewhere else."""

    URI = 'mqtt://127.0.0.1:1883'
    OURS = (URI,)
    # The log endpoints test_log reads and streams, as fixed replies: the
    # stream answers one event line and closes (MqttFake closes every reply).
    LOG_ROUTES = {
        '/sys/log': (200, 'application/json', b'{"level": "info"}'),
        '/sys/log/recent': (200, 'text/plain', b'I (1) boot\nI (2) ready\n'),
        '/sys/log/level': (200, 'application/json', b'"error"'),
        '/sys/log/dropped': (200, 'application/json', b'0'),
        # Stream() requests exactly this path with query.
        '/sys/log?sub&changes=false&snapshot=false&interval=60000':
            (200, 'application/json', b'{"op": "event", "body": "E (mqtt) connect failed"}\n'),
    }

    def setUp(self):
        e2e_http.PASS = e2e_http.FAIL = 0
        self.out = io.StringIO()
        self.fakes = []

    def tearDown(self):
        for s in self.fakes:
            s.stop()

    def fake(self, **kw):
        s = MqttFake(**kw)
        self.fakes.append(s)
        return s

    def begin_end(self, s, extra=None, name='mqtt'):
        dev = e2e_http.Device(s.url)
        with contextlib.redirect_stdout(self.out):
            token = e2e_http.mqtt_begin(dev, self.URI, ours=self.OURS, extra=extra, name=name)
            e2e_http.mqtt_end(dev, token, name=name)

    def lines(self):
        return self.out.getvalue().splitlines()

    def test_discovery_home_assistant_round_trip(self):
        # e2e_power's discovery: homeAssistant on during the check, back after.
        found = {'uri': 'mqtt://mine.example:1883', 'enabled': True, 'prefix': '', 'homeAssistant': False}
        s = self.fake(settings=dict(found))
        dev = e2e_http.Device(s.url)
        with contextlib.redirect_stdout(self.out):
            token = e2e_http.mqtt_begin(dev, self.URI, ours=self.OURS,
                                        extra={'homeAssistant': True}, name='discovery')
            self.assertTrue(s.settings['homeAssistant'], s.settings)
            e2e_http.mqtt_end(dev, token, name='discovery')
        for k, v in found.items():
            self.assertEqual(s.settings.get(k), v, (k, s.settings))
        self.assertEqual(e2e_http.FAIL, 0, self.lines())

    def test_log_mqtt_left_off_when_ours(self):
        # An interrupted run of test_log left the device enabled pointing at
        # its broker (mqtt://nowhere.invalid:1883; prefix '' is what
        # mqtt_begin leaves); test_log must end with MQTT off, not put that
        # state back, and the found prefix and homeAssistant come back
        # unchanged.
        found = {'uri': 'mqtt://nowhere.invalid:1883', 'enabled': True, 'prefix': '', 'homeAssistant': True}
        s = self.fake(settings=dict(found), routes=self.LOG_ROUTES)
        dev = e2e_http.Device(s.url)
        with contextlib.redirect_stdout(self.out):
            e2e_power.test_log(dev)
        self.assertFalse(s.settings.get('enabled'), s.settings)
        for k in ('prefix', 'homeAssistant'):
            self.assertEqual(s.settings.get(k), found[k], (k, s.settings))
        self.assertEqual(e2e_http.FAIL, 0, self.lines())

    def test_log_mqtt_settings_restored(self):
        # A device pointed somewhere else keeps its settings through
        # test_log: uri, enabled, prefix and homeAssistant all come back.
        found = {'uri': 'mqtt://mine.example:1883', 'enabled': True, 'prefix': 'my/prefix', 'homeAssistant': True}
        s = self.fake(settings=dict(found), routes=self.LOG_ROUTES)
        dev = e2e_http.Device(s.url)
        with contextlib.redirect_stdout(self.out):
            e2e_power.test_log(dev)
        for k, v in found.items():
            self.assertEqual(s.settings.get(k), v, (k, s.settings))
        self.assertEqual(e2e_http.FAIL, 0, self.lines())

if __name__ == '__main__':
    unittest.main()
