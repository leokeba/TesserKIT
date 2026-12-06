#!/usr/bin/env python3
"""Host cases for test/e2e_device.py against a device that isn't there or answers garbage: no board needed."""
import os
import subprocess
import sys
import unittest

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
from e2e_fakes import GARBAGE, ONLINE, Server, dead_url  # noqa: E402


class Scripts(unittest.TestCase):
    def run_script(self, *args, timeout=120):
        p = subprocess.run([sys.executable, os.path.join(HERE, args[0])] + list(args[1:]),
                           stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True, timeout=timeout)
        return p.returncode, p.stdout

    def test_device_ported_url(self):
        # A URL with an explicit port: Device.host kept it, so the WebSocket
        # dialed (host, 80) and wifi_status compared 'ip' against 'host:port'.
        routes = {
            '/sys/status/state': (200, 'application/json', b'"online"'),
            '/sys/network/wifi/status': (200, 'application/json', b'{"connected": true, "ip": "127.0.0.1"}'),
            '/sys/network/wifi/networks': (200, 'application/json', b'[]'),
        }
        s = Server(routes)
        try:
            rc, out = self.run_script('e2e_device.py', s.url, '--only', 'test_websocket,test_scan')
        finally:
            s.stop()
        self.assertNotIn('Traceback', out)
        self.assertIn('PASS wifi_status', out)  # st['ip'] == d.host, without the port
        self.assertIn('DONE pass=', out)  # it went on to the end

    def assert_no_traceback_done(self, rc, out):
        self.assertNotEqual(rc, 0, out)
        self.assertNotIn('Traceback', out)
        self.assertIn('DONE pass=', out)  # it went on to the end
        self.assertTrue(any(line.startswith('FAIL ') for line in out.splitlines()), out)

    def test_device_html(self):
        # Online, then HTML on every other route: the bodies aren't JSON. (A
        # device that never comes online stops the script at its first check.)
        s = Server({'/sys/status/state': ONLINE}, default=GARBAGE)
        try:
            rc, out = self.run_script('e2e_device.py', s.url, '--only',
                                      'test_status,test_scan,test_backup,test_bad_image,test_timers')
        finally:
            s.stop()
        self.assert_no_traceback_done(rc, out)

    def test_device_closed(self):
        # Online, then every other connection closed without a reply.
        s = Server({'/sys/status/state': ONLINE}, default='close')
        try:
            rc, out = self.run_script('e2e_device.py', s.url, '--only',
                                      'test_status,test_scan,test_backup,test_bad_image,test_timers')
        finally:
            s.stop()
        self.assert_no_traceback_done(rc, out)

    def test_device_no_args(self):
        # No URL: the usage block and a non-zero exit, as bench, hil,
        # e2e_secure and e2e_udp do -- not an IndexError from Device(args[0]).
        rc, out = self.run_script('e2e_device.py')
        self.assertNotEqual(rc, 0, out)
        self.assertNotIn('Traceback', out)
        self.assertIn('Usage:', out)

    def assert_valueless_usage(self, rc, out):
        # A flag given without its value: the usage block, a non-zero exit,
        # no traceback, and no connection opened (the guard fires before
        # Device is built, so dead_url() is never dialled; a script that got
        # that far would print 'FAIL device online' instead).
        self.assertNotEqual(rc, 0, out)
        self.assertNotIn('Traceback', out)
        self.assertIn('Usage:', out)
        self.assertNotIn('device online', out)

    def test_device_valueless_image(self):
        # --image last, with no value: the usage block and a non-zero exit,
        # not an IndexError from args[args.index('--image') + 1].
        rc, out = self.run_script('e2e_device.py', dead_url(), '--image')
        self.assert_valueless_usage(rc, out)

    def test_device_valueless_other_flags(self):
        # The same guard for --crash-image, --only and --app: each one last
        # prints the usage and exits non-zero without dialling the URL.
        for flag in ('--crash-image', '--only', '--app'):
            with self.subTest(flag=flag):
                rc, out = self.run_script('e2e_device.py', dead_url(), flag)
                self.assert_valueless_usage(rc, out)

if __name__ == '__main__':
    unittest.main()
