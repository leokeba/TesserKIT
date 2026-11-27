#!/usr/bin/env python3
"""Host cases for test/e2e_transfers.py against a device that isn't there or answers garbage: no board needed."""
import os
import subprocess
import sys
import unittest

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
from e2e_fakes import GARBAGE, JSON, Server, dead_url  # noqa: E402


class Scripts(unittest.TestCase):
    def run_script(self, *args, timeout=120):
        p = subprocess.run([sys.executable, os.path.join(HERE, args[0])] + list(args[1:]),
                           stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True, timeout=timeout)
        return p.returncode, p.stdout

    def test_transfers_http_dead(self):
        # --http only (no serial line on the host): no check runs yet, but the
        # script must still end cleanly against a dead address.
        rc, out = self.run_script('e2e_transfers.py', '--http', dead_url())
        self.assertEqual(rc, 0, out)
        self.assertNotIn('Traceback', out)
        self.assertIn('E2E pass=0 fail=0', out)

    def test_transfers_http_html(self):
        s = Server(default=GARBAGE)
        try:
            rc, out = self.run_script('e2e_transfers.py', '--http', s.url)
        finally:
            s.stop()
        self.assertEqual(rc, 0, out)
        self.assertNotIn('Traceback', out)
        self.assertIn('E2E pass=0 fail=0', out)

    def test_transfers_http_closed(self):
        s = Server(default='close')
        try:
            rc, out = self.run_script('e2e_transfers.py', '--http', s.url)
        finally:
            s.stop()
        self.assertEqual(rc, 0, out)
        self.assertNotIn('Traceback', out)
        self.assertIn('E2E pass=0 fail=0', out)

    def test_transfers_relay_garbled_rest(self):
        # /peers/x/sys/status/state answers so 'peer online' passes; the
        # WebSocket upgrade gets HTML. The relay must fail its checks, not die
        # on the handshake: without the state answer the script stops at
        # 'peer online' and never reaches test_relay, so the plain scenarios
        # above don't cover it.
        s = Server({'/peers/x/sys/status/state': JSON}, default=GARBAGE)
        try:
            rc, out = self.run_script('e2e_transfers.py', '--http', s.url, '--peer', 'x')
        finally:
            s.stop()
        self.assertNotEqual(rc, 0, out)
        self.assertNotIn('Traceback', out)
        self.assertIn('E2E pass=', out)  # it went on to the end
        self.assertIn('FAIL relay: websocket', out)

if __name__ == '__main__':
    unittest.main()
