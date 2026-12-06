#!/usr/bin/env python3
"""Host cases for test/e2e_transfers.py against a device that isn't there or answers garbage: no board needed."""
import importlib.util
import os
import subprocess
import sys
import tempfile
import unittest

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
from e2e_fakes import GARBAGE, JSON, ONLINE, PtyLine, Server, WsServer, dead_url  # noqa: E402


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

    def test_transfers_relay_ws_partial(self):
        # The relay against a gateway that answers the WebSocket handshake and
        # then half-answers every envelope (its id only, no status or body):
        # every check must fail with a FAIL line through to the summary.  The
        # firmware upload's first send fails, so upload() returns empty times:
        # before the fix the check's message indexed times[-1] and the run
        # died with an IndexError.  The slot route answers a new value after
        # the first read so the wait for the other slot ends at once instead
        # of running out its 120 s; the resetReason route answers on the
        # healthy HTTP side (the ws line is what half-answers here) so the
        # reason's bounded retry does not wait out its 60 s on the default
        # null.
        slot = [(200, 'application/json', b'"1"'), (200, 'application/json', b'"2"')]
        s = WsServer({'/peers/x/sys/status/state': JSON, '/peers/x/sys/firmware/slot': slot,
                      '/peers/x/sys/status/resetReason': [(200, 'application/json', b'"software"')]})
        with tempfile.TemporaryDirectory(prefix='e2e-transfers-') as tmp:
            image = os.path.join(tmp, 'fw.bin')
            with open(image, 'wb') as f:
                f.write(b'\x00' * 16)
            try:
                rc, out = self.run_script('e2e_transfers.py', '--http', s.url, '--peer', 'x', '--image', image)
            finally:
                s.stop()
        self.assertNotEqual(rc, 0, out)
        self.assertNotIn('Traceback', out)
        self.assertIn('E2E pass=', out)  # it went on to the end
        self.assertIn('FAIL relay: upload 20000 bytes to Files', out)
        self.assertIn('FAIL relay: firmware uploaded', out)

    def test_transfers_serial_pty_partial(self):
        # The serial line against a device that half-answers every envelope
        # (its id only, no status or body), over a pty: every check must fail
        # with a FAIL line through to the summary.  The put-back of
        # restartAfter is read from the HTTP routes, which answer null here:
        # before the fix the check compared None == None and passed although
        # the envelope that was supposed to apply it never was.  Likewise the
        # no-core-dump branch: a dead line answers no bytes too, so only the
        # device's own refusal (status not_found) passes it.  The slot route
        # answers a new value after the first read so the wait for the other
        # slot ends at once instead of running out its 90 s.
        if importlib.util.find_spec('serial') is None:
            self.skipTest('pyserial is not installed')
        line = PtyLine()
        slot = [(200, 'application/json', b'"1"'), (200, 'application/json', b'"2"')]
        s = Server({'/sys/status/state': ONLINE, '/sys/firmware/slot': slot})
        with tempfile.TemporaryDirectory(prefix='e2e-transfers-') as tmp:
            image = os.path.join(tmp, 'fw.bin')
            with open(image, 'wb') as f:
                f.write(b'\x00' * 16)
            try:
                rc, out = self.run_script('e2e_transfers.py', '--http', s.url, '--serial', line.path,
                                          '--image', image)
            finally:
                s.stop()
                line.stop()
        self.assertNotEqual(rc, 0, out)
        self.assertNotIn('Traceback', out)
        self.assertIn('E2E pass=', out)  # it went on to the end
        self.assertIn('FAIL serial: upload 20000 bytes to Files', out)
        self.assertIn('FAIL serial: restartAfter put back', out)
        self.assertIn('FAIL serial: no core dump, refused', out)

    def test_transfers_relay_reason_settles(self):
        # The relay's reset-reason read right after the peer boots: the first
        # read comes back busy (the gateway's route to the peer is still
        # settling; 2026-12-05-2200 failed "restarted by software (None)" on
        # exactly this), the next answers 'software'.  A single read took the
        # None as the answer and failed the check; a bounded retry waits for
        # the reason.  The slot route answers a new value after the first read
        # so the wait for the other slot ends at once instead of running out
        # its 120 s.
        slot = [(200, 'application/json', b'"1"'), (200, 'application/json', b'"2"')]
        reason = [(503, 'application/json', b'{"error": "busy"}'),
                  (200, 'application/json', b'"software"')]
        s = WsServer({'/peers/x/sys/status/state': JSON, '/peers/x/sys/firmware/slot': slot,
                      '/peers/x/sys/status/resetReason': reason})
        with tempfile.TemporaryDirectory(prefix='e2e-transfers-') as tmp:
            image = os.path.join(tmp, 'fw.bin')
            with open(image, 'wb') as f:
                f.write(b'\x00' * 16)
            try:
                rc, out = self.run_script('e2e_transfers.py', '--http', s.url, '--peer', 'x', '--image', image)
            finally:
                s.stop()
        self.assertNotIn('Traceback', out)
        self.assertIn('PASS relay: the peer restarted by software (software)', out)
        self.assertNotIn('FAIL relay: the peer restarted by software', out)

    def test_transfers_relay_ws_garble(self):
        # The relay against a gateway that answers the WebSocket handshake and
        # then garbles: one frame that isn't JSON, then the connection drops.
        # Before the hardening, json.loads on the frame raised ValueError (and
        # the drop, ConnectionError) and stopped the run; now every check fails
        # with a FAIL line through to the summary, each envelope ending in
        # no_reply at once instead of running out its 15 s.  The slot route
        # answers a new value after the first read so the wait for the other
        # slot ends at once instead of running out its 120 s; the resetReason
        # route answers on the healthy HTTP side so the reason's bounded
        # retry does not wait out its 60 s on the default null.
        slot = [(200, 'application/json', b'"1"'), (200, 'application/json', b'"2"')]
        s = WsServer({'/peers/x/sys/status/state': JSON, '/peers/x/sys/firmware/slot': slot,
                      '/peers/x/sys/status/resetReason': [(200, 'application/json', b'"software"')]}, ws='garble')
        with tempfile.TemporaryDirectory(prefix='e2e-transfers-') as tmp:
            image = os.path.join(tmp, 'fw.bin')
            with open(image, 'wb') as f:
                f.write(b'\x00' * 16)
            try:
                rc, out = self.run_script('e2e_transfers.py', '--http', s.url, '--peer', 'x', '--image', image)
            finally:
                s.stop()
        self.assertNotEqual(rc, 0, out)
        self.assertNotIn('Traceback', out)
        self.assertIn('E2E pass=', out)  # it went on to the end
        self.assertIn('FAIL relay: upload 20000 bytes to Files', out)
        self.assertIn('FAIL relay: firmware uploaded', out)

if __name__ == '__main__':
    unittest.main()
