#!/usr/bin/env python3
"""Host cases for test/e2e_github.py against a device that isn't there or answers garbage: no board needed."""
import os
import socket
import subprocess
import sys
import tempfile
import unittest

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
from e2e_fakes import GARBAGE, Server, dead_url  # noqa: E402


class Scripts(unittest.TestCase):
    def run_script(self, *args, timeout=120):
        p = subprocess.run([sys.executable, os.path.join(HERE, args[0])] + list(args[1:]),
                           stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True, timeout=timeout)
        return p.returncode, p.stdout

    def test_github_ported_url(self):
        # A URL with an explicit port: Device.host kept it, and local_ip()
        # died on a gaierror before any check ran.
        probe = socket.socket()
        try:
            probe.bind(('127.0.0.1', 8765))
        except OSError:
            self.skipTest('port 8765 is in use')
        finally:
            probe.close()
        routes = {
            '/sys/firmware': (200, 'application/json', b'{"version": "9.9.8", "github": {"repo": "leokeba/TesserKIT"}}'),
            '/sys/firmware/github': (200, 'application/json', b'{"status": "available", "latest": "v9.9.9"}'),
            '/sys/firmware/state': (200, 'application/json', b'"failed"'),
            '/sys/firmware/version': (200, 'application/json', b'"9.9.9"'),
        }
        s = Server(routes)
        with tempfile.TemporaryDirectory(prefix='e2e-github-') as tmp:
            image = os.path.join(tmp, 'fw.bin')
            with open(image, 'wb') as f:
                f.write(b'\x00' * 16)
            try:
                rc, out = self.run_script('e2e_github.py', s.url, '--image', image)
            finally:
                s.stop()
        self.assertNotIn('Traceback', out)
        self.assertIn('PASS release offered', out)  # it got past local_ip(dev.host)
        self.assertIn('passed,', out)  # it went on to the end

    def assert_github_clean(self, rc, out):
        self.assertNotEqual(rc, 0, out)
        self.assertNotIn('Traceback', out)
        self.assertIn(' failed', out)  # the summary line "N passed, M failed"
        self.assertTrue(any(line.startswith('FAIL ') for line in out.splitlines()), out)

    def test_github_check_only_dead(self):
        rc, out = self.run_script('e2e_github.py', dead_url(), '--check-only')
        self.assert_github_clean(rc, out)
        self.assertIn('FAIL firmware has a release feed', out)

    def test_github_check_only_html(self):
        s = Server(default=GARBAGE)
        try:
            rc, out = self.run_script('e2e_github.py', s.url, '--check-only')
        finally:
            s.stop()
        self.assert_github_clean(rc, out)
        self.assertIn('FAIL firmware has a release feed', out)

    def test_github_check_only_closed(self):
        s = Server(default='close')
        try:
            rc, out = self.run_script('e2e_github.py', s.url, '--check-only')
        finally:
            s.stop()
        self.assert_github_clean(rc, out)
        self.assertIn('FAIL firmware has a release feed', out)

    def test_github_check_only_garbled_rest(self):
        # /sys/firmware answers with a feed but every other route with HTML:
        # the check's reply and /sys/firmware/github are unreadable. Without a
        # feed answer the script stops at the first check and never reaches
        # these, so the plain scenarios above don't cover them.
        s = Server({'/sys/firmware': (200, 'application/json', b'{"version": "1.0", "github": {"repo": "x/y"}}')},
                   default=GARBAGE)
        try:
            rc, out = self.run_script('e2e_github.py', s.url, '--check-only')
        finally:
            s.stop()
        self.assert_github_clean(rc, out)
        self.assertIn('FAIL http POST /sys/firmware/github/check', out)
        self.assertIn('FAIL check answers', out)

    def test_github_install_garbled_github(self):
        # The --image path against a device that answers the check POST (200 +
        # the tag) but garbles /sys/firmware/github: value() gives None for
        # the garbled body, and the script indexed g['status'] and g['latest']
        # on it.  It must fail its own checks ('release offered', 'up to date
        # afterwards') and go on to the summary, no Traceback.  state answers
        # "failed" and version the new one so the two waits (120 s, 60 s) end
        # at once instead of running out their timeouts.
        probe = socket.socket()
        try:
            probe.bind(('127.0.0.1', 8765))
        except OSError:
            self.skipTest('port 8765 is in use')
        finally:
            probe.close()
        routes = {
            '/sys/firmware': (200, 'application/json', b'{"version": "9.9.8", "github": {"repo": "x/y"}}'),
            '/sys/firmware/github/check': (200, 'application/json', b'"v9.9.9"'),
            '/sys/firmware/github': GARBAGE,
            '/sys/firmware/state': (200, 'application/json', b'"failed"'),
            '/sys/firmware/version': (200, 'application/json', b'"9.9.9"'),
        }
        s = Server(routes)
        with tempfile.TemporaryDirectory(prefix='e2e-github-') as tmp:
            image = os.path.join(tmp, 'fw.bin')
            with open(image, 'wb') as f:
                f.write(b'\x00' * 16)
            try:
                rc, out = self.run_script('e2e_github.py', s.url, '--image', image)
            finally:
                s.stop()
        self.assert_github_clean(rc, out)
        self.assertIn('PASS check finds the release', out)  # it answered the check POST
        self.assertIn('FAIL release offered', out)
        self.assertIn('FAIL up to date afterwards', out)

if __name__ == '__main__':
    unittest.main()
