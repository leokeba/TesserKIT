#!/usr/bin/env python3
"""Host cases for test/e2e_udp.py against a device that isn't there or answers garbage: no board needed."""
import os
import socket
import subprocess
import sys
import time
import unittest

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
from e2e_fakes import HTML_PAGE, Server, UdpFake, dead_url  # noqa: E402
import e2e_udp  # noqa: E402


def loopback_aliases():
    """Whether 127.0.0.2 and .3 can be bound: Linux routes all of 127/8,
    macOS only 127.0.0.1 unless aliases are added."""
    for ip in ('127.0.0.2', '127.0.0.3'):
        s = socket.socket()
        try:
            s.bind((ip, 0))
        except OSError:
            return False
        finally:
            s.close()
    return True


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
            self.assertIsNone(e2e_udp.wait_for(lambda: None, timeout=5.0))
            self.assertLess(time.time() - start, 2.0)
        finally:
            if old is None:
                del os.environ['E2E_WAIT_SCALE']
            else:
                os.environ['E2E_WAIT_SCALE'] = old

    def assert_failed_cleanly(self, rc, out, path):
        self.assertNotEqual(rc, 0, out)
        self.assertNotIn('Traceback', out)
        self.assertTrue(any(line.startswith('FAIL http ') and path in line for line in out.splitlines()), out)

    def assert_survives(self, rc, out, done=False):
        """Against a broken device the script ends without a traceback, with
        FAIL lines naming what broke; `done` when it must run to its summary."""
        self.assertNotIn('Traceback', out)
        self.assertTrue(any(line.startswith('FAIL ') for line in out.splitlines()), out)
        if done:
            self.assertIn('DONE pass=', out)  # it went on to the end
        self.assertNotEqual(rc, 0, out)

    def test_udp_gateway_restarting(self):
        # The first device answers its status reads, then stops answering
        # writes (it is restarting): its sends time out.
        routes = {
            '/sys/network/host': (200, 'application/json', b'"a"'),
            '/sys/udp/status': (200, 'application/json',
                                b'{"running": true, "failed": 0, "calls": 0, "callsFull": 0, "callsPeak": 0}'),
            '/peers?depth=1': (200, 'application/json', b'{"a": {}, "b": {}}'),
            '/peers/b/sys/status/state': (200, 'application/json', b'"online"'),
        }
        a = Server(routes, default='close')
        b = Server(dict(routes, **{'/sys/network/host': (200, 'application/json', b'"b"')}), default='close')
        try:
            rc, out = self.run_script('e2e_udp.py', a.url, b.url, timeout=300)
        finally:
            a.stop()
            b.stop()
        self.assert_failed_cleanly(rc, out, '/sys/udp/send')
        self.assertIn('DONE pass=', out)  # it went on to the end

    @unittest.skipUnless(loopback_aliases(), 'needs 127.0.0.2 and .3 (Linux; macOS needs loopback aliases)')
    def test_udp_flaky_led_read(self):
        # A single failed /led read must not fail a check whose own detail
        # shows the condition held (soak 2026-11-29, run 18: FAIL
        # broadcast_not_self with {'on': False}). One closed reply on a's
        # first /led GET lands exactly on that check's condition read.
        fakes = []
        for ip, name in (('127.0.0.1', 'a'), ('127.0.0.2', 'b'), ('127.0.0.3', 'c')):
            fakes.append(UdpFake(ip, name))
        for f in fakes:
            f.peers = [o for o in fakes if o is not f]
        fakes[0].flaky_led = 1
        try:
            rc, out = self.run_script('e2e_udp.py', *(f.url for f in fakes), timeout=300)
        finally:
            for f in fakes:
                f.stop()
        self.assertEqual(rc, 0, out)
        self.assertNotIn('FAIL ', out)

    @unittest.skipUnless(loopback_aliases(), 'needs 127.0.0.2 and .3 (Linux; macOS needs loopback aliases)')
    def test_udp_status_call_table(self):
        # Copy of test_udp_flaky_led_read's three-fake run, for the
        # udp_status_call_table_<label> checks in e2e_udp.py: each fake
        # answers /sys/udp/status, and the script must pass against all
        # three once the call-table fields are checked for real.
        fakes = []
        for ip, name in (('127.0.0.1', 'a'), ('127.0.0.2', 'b'), ('127.0.0.3', 'c')):
            fakes.append(UdpFake(ip, name))
        for f in fakes:
            f.peers = [o for o in fakes if o is not f]
        try:
            rc, out = self.run_script('e2e_udp.py', *(f.url for f in fakes), timeout=300)
        finally:
            for f in fakes:
                f.stop()
        self.assertEqual(rc, 0, out)
        self.assertNotIn('FAIL ', out)

    @unittest.skipUnless(loopback_aliases(), 'needs 127.0.0.2 and .3 (Linux; macOS needs loopback aliases)')
    def test_udp_status_dropped_and_requests(self):
        # Scenario: a headerless raw datagram to the first device must move
        # /sys/udp/status/dropped without moving received, and a framed
        # request (through the script's UdpClient) must move requests by
        # one. The fakes serve UDP on 8484 like a board would.
        fakes = []
        for ip, name in (('127.0.0.1', 'a'), ('127.0.0.2', 'b'), ('127.0.0.3', 'c')):
            fakes.append(UdpFake(ip, name))
        for f in fakes:
            f.peers = [o for o in fakes if o is not f]
        try:
            rc, out = self.run_script('e2e_udp.py', *(f.url for f in fakes), timeout=300)
        finally:
            for f in fakes:
                f.stop()
        self.assertEqual(rc, 0, out)
        self.assertNotIn('FAIL ', out)
        for name in ('udp_status_counters_a', 'udp_status_headerless_dropped_a',
                     'udp_status_framed_reply_a', 'udp_status_framed_requests_a'):
            self.assertIn(f'PASS {name}', out)

    @unittest.skipUnless(loopback_aliases(), 'needs 127.0.0.2 and .3 (Linux; macOS needs loopback aliases)')
    def test_udp_status_dropped_missing_field(self):
        # Scenario: the first device's /sys/udp/status missing `dropped`
        # (firmware without 680cef4/32835b5): the script must fail
        # udp_status_counters_a and go on to the end, proving the new
        # checks read the fields rather than passing vacuously.
        fakes = []
        for ip, name in (('127.0.0.1', 'a'), ('127.0.0.2', 'b'), ('127.0.0.3', 'c')):
            fakes.append(UdpFake(ip, name))
        for f in fakes:
            f.peers = [o for o in fakes if o is not f]
        fakes[0].drop_status_field = 'dropped'
        try:
            rc, out = self.run_script('e2e_udp.py', *(f.url for f in fakes), timeout=300)
        finally:
            for f in fakes:
                f.stop()
        self.assertNotEqual(rc, 0, out)
        self.assertNotIn('Traceback', out)
        self.assertTrue(any(line.startswith('FAIL udp_status_counters_a') for line in out.splitlines()), out)
        self.assertIn('DONE pass=', out)  # it went on to the end

    @unittest.skipUnless(loopback_aliases(), 'needs 127.0.0.2 and .3 (Linux; macOS needs loopback aliases)')
    def test_udp_status_call_table_missing_field(self):
        # Copy of test_udp_status_call_table, with one device's
        # /sys/udp/status missing a call-table field (callsPeak, as if its
        # registration were removed): the script must fail
        # udp_status_call_table_<label> for that device only, and go on to
        # the end.
        fakes = []
        for ip, name in (('127.0.0.1', 'a'), ('127.0.0.2', 'b'), ('127.0.0.3', 'c')):
            fakes.append(UdpFake(ip, name))
        for f in fakes:
            f.peers = [o for o in fakes if o is not f]
        fakes[1].drop_status_field = 'callsPeak'
        try:
            rc, out = self.run_script('e2e_udp.py', *(f.url for f in fakes), timeout=300)
        finally:
            for f in fakes:
                f.stop()
        self.assertNotEqual(rc, 0, out)
        self.assertNotIn('Traceback', out)
        self.assertTrue(any(line.startswith('FAIL udp_status_call_table_b') for line in out.splitlines()), out)
        self.assertIn('DONE pass=', out)  # it went on to the end

    @unittest.skipUnless(loopback_aliases(), 'needs 127.0.0.2 and .3 (Linux; macOS needs loopback aliases)')
    def test_udp_empty_host_reply(self):
        # Soak 2026-11-29-2018, run 17: tesserkit-ce48's /sys/network/host
        # answered an empty body once, while the broadcast traffic ran. The
        # script's `host or hostname` took "" (a board's /sys/network/hostname
        # answers "" by default), named the board "", and recorded its two
        # broadcasts under an empty sender. A board's hostname in use is never
        # empty (device.h: hostname() ends in the label made one with the MAC's
        # end), so an empty answer is a failed read, not a state: it must be
        # retried like read_led retries a failed /led read (f4e8808).
        # a answers an empty /sys/network/host body once, then its real name;
        # /sys/network/hostname is "" (the real-board default), so the empty
        # reply is what names a board: the script must still name every board
        # and run to its summary.
        fakes = []
        for ip, name in (('127.0.0.1', 'a'), ('127.0.0.2', 'b'), ('127.0.0.3', 'c')):
            fakes.append(UdpFake(ip, name))
        for f in fakes:
            f.peers = [o for o in fakes if o is not f]
        fakes[0].empty_host = 1
        try:
            rc, out = self.run_script('e2e_udp.py', *(f.url for f in fakes), timeout=300)
        finally:
            for f in fakes:
                f.stop()
        self.assertEqual(fakes[0].empty_host, 0, out)  # the empty reply landed
        self.assertEqual(rc, 0, out)
        self.assertNotIn('FAIL ', out)
        self.assertIn('DONE pass=', out)  # it went on to the end
        # No check under an empty board name: run 17 recorded `running_` and
        # `broadcast_sent__True`; all three names are here.
        run = sorted(l for l in out.splitlines() if l.startswith('PASS running_'))
        self.assertEqual(run, ['PASS running_a', 'PASS running_b', 'PASS running_c'], out)

    @unittest.skipUnless(loopback_aliases(), 'needs 127.0.0.2 and .3 (Linux; macOS needs loopback aliases)')
    def test_udp_host_reply_stays_empty(self):
        # 2026-12-14 run: gledopto-d's /sys/network/host reply stayed empty
        # for the whole window, so read_name's retries gave up and the board
        # was named ""/None. The peers, read_through_peers and nothing_failed
        # checks build their assertions from every other board's name, so the
        # other boards' peers checks demanded a peer named "" — unpassable, 3
        # of the run's 5 udp failures (peers_test1, peers_tesserkit-bde4,
        # read_through_peers_None_test1). Unlike test_udp_empty_host_reply
        # (the empty body once, then the real name: the retry wins), here the
        # empty reply never ends: a stays nameless while b and c keep their
        # real names. Every check the run can still do must pass: b's and c's
        # peers checks on the named boards alone, no check named with "" or
        # None, and the run reaches its summary.
        # a's /sys/network/host answers an empty body for the whole window
        # (the persistent empty-host flag); /sys/network/hostname is "" (the
        # real-board default), so the empty reply is what names a board.
        fakes = []
        for ip, name in (('127.0.0.1', 'a'), ('127.0.0.2', 'b'), ('127.0.0.3', 'c')):
            fakes.append(UdpFake(ip, name))
        for f in fakes:
            f.peers = [o for o in fakes if o is not f]
        fakes[0].empty_host_forever = True
        try:
            rc, out = self.run_script('e2e_udp.py', *(f.url for f in fakes), timeout=300)
        finally:
            for f in fakes:
                f.stop()
        self.assertEqual(rc, 0, out)
        self.assertNotIn('FAIL ', out)
        self.assertIn('DONE pass=', out)  # it went on to the end
        # Every board's peers check runs and passes under a non-empty name:
        # b's and c's demand only the named boards, and a — nameless and
        # first in the run — is named by the URL's host (no peers_, no
        # read_through_peers_None_...).
        peers = sorted(l for l in out.splitlines() if l.startswith('PASS peers_'))
        self.assertEqual(peers, ['PASS peers_127.0.0.1', 'PASS peers_b', 'PASS peers_c'], out)
        reads = sorted(l for l in out.splitlines() if l.startswith('PASS read_through_peers_'))
        self.assertEqual(reads, ['PASS read_through_peers_127.0.0.1_b',
                                 'PASS read_through_peers_127.0.0.1_c'], out)

    @unittest.skipUnless(loopback_aliases(), 'needs 127.0.0.2 and .3 (Linux; macOS needs loopback aliases)')
    def test_udp_host_reply_stays_empty_middle_board(self):
        # The same stays-empty board not first in the run: the unicast target
        # (devs[1]) is the nameless one, so read_through_peers has no hostname
        # to build its path from (skipped with a note naming the board by the
        # URL's host, instead of a /peers//... request or a 10 s wait), and
        # the first and last boards' peers checks demand only the named ones.
        fakes = []
        for ip, name in (('127.0.0.1', 'a'), ('127.0.0.2', 'b'), ('127.0.0.3', 'c')):
            fakes.append(UdpFake(ip, name))
        for f in fakes:
            f.peers = [o for o in fakes if o is not f]
        fakes[1].empty_host_forever = True
        try:
            rc, out = self.run_script('e2e_udp.py', *(f.url for f in fakes), timeout=300)
        finally:
            for f in fakes:
                f.stop()
        self.assertEqual(rc, 0, out)
        self.assertNotIn('FAIL ', out)
        self.assertIn('DONE pass=', out)  # it went on to the end
        # b's own peers check runs under the URL's host as its name; a's and
        # c's demand only the named boards (no peers_ with an empty name).
        peers = sorted(l for l in out.splitlines() if l.startswith('PASS peers_'))
        self.assertEqual(peers, ['PASS peers_127.0.0.2', 'PASS peers_a', 'PASS peers_c'], out)
        # b's name-keyed read is skipped with a note; a's read of c still runs.
        self.assertIn('read_through_peers_a_127.0.0.2: skipped', out)
        reads = sorted(l for l in out.splitlines() if l.startswith('PASS read_through_peers_'))
        self.assertEqual(reads, ['PASS read_through_peers_a_c'], out)

    @unittest.skipUnless(loopback_aliases(), 'needs 127.0.0.2 and .3 (Linux; macOS needs loopback aliases)')
    def test_udp_transient_dead_status(self):
        # Soak 2026-11-29-2018, run 14: at its start tesserkit-ce48 was dead
        # to /sys/udp/status: the script's one start read got no reply, the
        # device "could not take part", and the run ended with 0 broadcast
        # checks. The board answered the next run: one dropped read is a
        # transient, not a device that is down. A device whose name read
        # answered is up, so its status read is waited for a few seconds
        # before the run gives up on it; a device whose name didn't answer
        # is down and still exits at once (2026-11-27's stop, kept).
        # b closes its first /sys/udp/status GET without a reply; the run
        # must still do every broadcast check.
        fakes = []
        for ip, name in (('127.0.0.1', 'a'), ('127.0.0.2', 'b'), ('127.0.0.3', 'c')):
            fakes.append(UdpFake(ip, name))
        for f in fakes:
            f.peers = [o for o in fakes if o is not f]
        fakes[1].dead_status = 1
        try:
            rc, out = self.run_script('e2e_udp.py', *(f.url for f in fakes), timeout=300)
        finally:
            for f in fakes:
                f.stop()
        self.assertEqual(fakes[1].dead_status, 0, out)  # the dropped read landed
        self.assertEqual(rc, 0, out)
        self.assertNotIn('FAIL ', out)
        self.assertIn('DONE pass=', out)  # it went on to the end
        # Run 14 ended with 0 broadcast checks; every one is here (three
        # devices, on and off), each under a non-empty board name.
        sent = [l for l in out.splitlines() if l.startswith('PASS broadcast_sent_')]
        self.assertEqual(len(sent), 6, out)

    @unittest.skipUnless(loopback_aliases(), 'needs 127.0.0.2 and .3 (Linux; macOS needs loopback aliases)')
    def test_udp_transient_dead_end_status(self):
        # The same transient as test_udp_transient_dead_status (soak
        # 2026-11-29-2018 run 14) at the end of the run: b closes exactly one
        # /sys/udp/status GET, the one after its first /sys/udp/send — the
        # script's mid-run broadcasts come first, the end-of-run reads of
        # nothing_failed_ (e2e_udp.py:166-169) come last. One dropped read
        # there makes _dict(st).get('failed') None and false-FAILs
        # nothing_failed_b even when the counter never moved: the end-of-run
        # read must wait like the start read does (e2e_udp.py:95-101), so the
        # run still ends with every check passing.
        fakes = []
        for ip, name in (('127.0.0.1', 'a'), ('127.0.0.2', 'b'), ('127.0.0.3', 'c')):
            fakes.append(UdpFake(ip, name))
        for f in fakes:
            f.peers = [o for o in fakes if o is not f]
        fakes[1].dead_end_status = 1
        try:
            rc, out = self.run_script('e2e_udp.py', *(f.url for f in fakes), timeout=300)
        finally:
            for f in fakes:
                f.stop()
        self.assertEqual(fakes[1].dead_end_status, 0, out)  # the dropped read landed
        self.assertEqual(rc, 0, out)
        self.assertNotIn('FAIL ', out)
        self.assertIn('DONE pass=', out)  # it went on to the end

    @unittest.skipUnless(loopback_aliases(), 'needs 127.0.0.2 and .3 (Linux; macOS needs loopback aliases)')
    def test_udp_lost_led_preset(self):
        # b's LED is already on (stale from a previous iteration) and its
        # pre-set to off answers 200 but doesn't apply: the broadcast then
        # reaches every peer, so broadcast_applied passes even though b was
        # never set. Without checking each pre-set, that loss is silent;
        # the script must report the failed one as a FAIL line.
        fakes = []
        for ip, name in (('127.0.0.1', 'a'), ('127.0.0.2', 'b'), ('127.0.0.3', 'c')):
            fakes.append(UdpFake(ip, name))
        for f in fakes:
            f.peers = [o for o in fakes if o is not f]
        with fakes[1].lock:
            fakes[1].on = True  # stale from a previous iteration
        fakes[1].lost_led_sets = 1
        try:
            rc, out = self.run_script('e2e_udp.py', *(f.url for f in fakes), timeout=300)
        finally:
            for f in fakes:
                f.stop()
        self.assertNotIn('Traceback', out)
        self.assertTrue(any(line.startswith('FAIL preset_b') for line in out.splitlines()), out)
        self.assertNotEqual(rc, 0, out)

    # e2e_udp needs two devices: the same broken one twice.

    def test_udp_dead_address(self):
        d = dead_url()
        rc, out = self.run_script('e2e_udp.py', d, d, timeout=300)
        self.assert_survives(rc, out, done=True)

    def test_udp_html_replies(self):
        # A device whose HTTP server answers HTML on every route: the script
        # crashed indexing the HTML string as a dict (st['running']).
        s = Server({}, HTML_PAGE)
        try:
            rc, out = self.run_script('e2e_udp.py', s.url, s.url, timeout=300)
        finally:
            s.stop()
        self.assert_survives(rc, out, done=True)

    def test_udp_closed_connections(self):
        s = Server({}, 'close')
        try:
            rc, out = self.run_script('e2e_udp.py', s.url, s.url, timeout=300)
        finally:
            s.stop()
        self.assert_survives(rc, out, done=True)

if __name__ == '__main__':
    unittest.main()
