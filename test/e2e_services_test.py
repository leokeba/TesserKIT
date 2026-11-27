#!/usr/bin/env python3
"""Host cases for test/e2e_services.py against a device that isn't there or answers garbage: no board needed. Also of mqtt_begin/mqtt_end against a fake /sys/mqtt."""
import contextlib
import io
import os
import socket
import subprocess
import sys
import unittest

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
from e2e_fakes import ArtNetServer, MqttFake, Server, dead_port, dead_url  # noqa: E402
import e2e_http  # noqa: E402


class Scripts(unittest.TestCase):
    def run_script(self, *args, timeout=120):
        p = subprocess.run([sys.executable, os.path.join(HERE, args[0])] + list(args[1:]),
                           stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True, timeout=timeout)
        return p.returncode, p.stdout

    def assert_clean_failure(self, rc, out):
        """A broken device: non-zero exit, FAIL lines naming what broke, no traceback."""
        self.assertNotEqual(rc, 0, out)
        self.assertNotIn('Traceback', out)
        self.assertTrue(any(line.startswith('FAIL ') for line in out.splitlines()), out)

    def skip_if_artnet_port_busy(self):
        # e2e_services.py binds the Art-Net port on every address.
        probe = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
        probe.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
        try:
            probe.bind(('127.0.0.1', 6454))
        except OSError:
            self.skipTest('port 6454 is in use')
        finally:
            probe.close()

    def test_services_artnet_url_with_port(self):
        # A URL with an explicit port: Device.host kept it, and the Art-Net
        # sends died on a gaierror before any check ran.
        probe = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
        probe.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
        try:
            probe.bind(('127.0.0.1', 6454))
        except OSError:
            self.skipTest('port 6454 is in use')
        finally:
            probe.close()
        s = ArtNetServer()
        try:
            rc, out = self.run_script('e2e_services.py', s.url, '--only', 'artnet')
        finally:
            s.stop()
        self.assertEqual(rc, 0, out)
        self.assertNotIn('Traceback', out)
        self.assertIn('DONE pass=8 fail=0', out)

    # e2e_services.py against a dead device, one that answers HTML on every route,
    # and one that closes every connection: each run must end with FAIL lines,
    # never a traceback (a missing value fails its check and the script goes
    # on to the next one).

    def test_services_dead(self):
        self.skip_if_artnet_port_busy()
        rc, out = self.run_script('e2e_services.py', dead_url(), '--only', 'artnet')
        self.assert_clean_failure(rc, out)
        self.assertIn('DONE pass=0 fail=7', out)

    def test_services_html(self):
        self.skip_if_artnet_port_busy()
        s = Server(default=(200, 'text/html', b'<html>Internal error</html>'))
        try:
            rc, out = self.run_script('e2e_services.py', s.url, '--only', 'artnet')
        finally:
            s.stop()
        self.assert_clean_failure(rc, out)
        self.assertIn('DONE pass=0 fail=7', out)

    def test_services_close(self):
        self.skip_if_artnet_port_busy()
        s = Server(default='close')
        try:
            rc, out = self.run_script('e2e_services.py', s.url, '--only', 'artnet')
        finally:
            s.stop()
        self.assert_clean_failure(rc, out)
        self.assertIn('DONE pass=0 fail=7', out)

    def test_services_mqtt_broker_down(self):
        # --broker at an address where nothing listens: the script must not
        # hand it to paho (which would sit in its reconnect loop and fail
        # every MQTT check), but skip the part with a line instead.
        broker = f'127.0.0.1:{dead_port()}'
        s = Server({'/sys/auth/open': (200, 'application/json', b'true')})
        try:
            rc, out = self.run_script('e2e_services.py', s.url, '--only', 'mqtt', '--broker', broker)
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

    def test_already_pointed_at_broker_ends_off(self):
        # An interrupted run left it pointed at the test broker.
        s = self.fake(settings={'uri': self.URI, 'enabled': True, 'prefix': ''})
        self.begin_end(s)
        self.assertFalse(s.settings['enabled'], s.settings)
        self.assertEqual(e2e_http.FAIL, 0, self.lines())

    def test_failed_first_read_ends_off(self):
        # The first read fails: what it was before is unknown, so off.
        s = self.fake(settings={'uri': 'mqtt://elsewhere:1883', 'enabled': True}, read_ok=False)
        self.begin_end(s)
        self.assertFalse(s.settings['enabled'], s.settings)
        self.assertEqual(e2e_http.FAIL, 0, self.lines())

    def test_users_settings_are_put_back(self):
        found = {'uri': 'mqtt://mine.example:1883', 'enabled': True, 'prefix': 'home'}
        s = self.fake(settings=dict(found))
        self.begin_end(s)
        for k, v in found.items():
            self.assertEqual(s.settings.get(k), v, (k, s.settings))
        self.assertEqual(e2e_http.FAIL, 0, self.lines())

    def test_off_stays_off(self):
        # It was off: the run turned it on, so it goes back off.
        found = {'uri': 'mqtt://mine.example:1883', 'enabled': False}
        s = self.fake(settings=dict(found))
        self.begin_end(s)
        for k, v in found.items():
            self.assertEqual(s.settings.get(k), v, (k, s.settings))
        self.assertEqual(e2e_http.FAIL, 0, self.lines())

if __name__ == '__main__':
    unittest.main()
