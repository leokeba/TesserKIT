#!/usr/bin/env python3
"""Host cases for test/e2e_ethernet.py against a device that isn't there or answers garbage: no board needed."""
import json
import os
import subprocess
import sys
import time
import unittest

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
from e2e_fakes import GarblingServer, GARBAGE, HTML_PAGE, ONLINE, Server, dead_url  # noqa: E402
import e2e_ethernet  # noqa: E402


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
            self.assertIsNone(e2e_ethernet.wait_for('never true', lambda: None, timeout=5.0))
            self.assertLess(time.time() - start, 2.0)
            start = time.time()
            e2e_ethernet.sleep(1.0)
            self.assertLess(time.time() - start, 0.5)
            os.environ['E2E_WAIT_SCALE'] = 'not-a-float'
            self.assertEqual(e2e_ethernet._wait_scale(), 1.0)
        finally:
            if old is None:
                del os.environ['E2E_WAIT_SCALE']
            else:
                os.environ['E2E_WAIT_SCALE'] = old

    def assert_survives(self, rc, out, done=False):
        """Against a broken device the script ends without a traceback, with
        FAIL lines naming what broke; `done` when it must run to its summary."""
        self.assertNotIn('Traceback', out)
        self.assertTrue(any(line.startswith('FAIL ') for line in out.splitlines()), out)
        if done:
            self.assertIn('DONE pass=', out)  # it went on to the end
        self.assertNotEqual(rc, 0, out)

    def test_ethernet_dead_address(self):
        rc, out = self.run_script('e2e_ethernet.py', dead_url())
        self.assert_survives(rc, out)

    def test_ethernet_link_local(self):
        # --link-local against a device on a cable without DHCP, Wi-Fi beside
        # it: the mode ran to its summary, then died on names it never
        # imported (PASS, FAIL).
        # The uptime is 0, not 1: with E2E_WAIT_SCALE the post-restart
        # sleep is a tenth as long, so a constant 1 would exceed the
        # elapsed time the 'restarted' check compares it against.
        eth = json.dumps({'link': True, 'connected': True, 'ip': '169.254.7.9', 'state': 'link-local',
                          'speed': 100, 'mac': '04:b2:47:84:92:6b'}).encode()
        s = Server({'/sys/network/ethernet/status': (200, 'application/json', eth),
                    '/sys/network/wifi/status': (200, 'application/json', b'{"connected": true, "ip": "127.0.0.1"}'),
                    '/sys/auth/open': (200, 'application/json', b'true'),
                    '/sys/status/state': ONLINE,
                    '/sys/status/heap': (200, 'application/json', b'60000'),
                    '/sys/status/minHeap': (200, 'application/json', b'50000'),
                    '/sys/network/host': (200, 'application/json', b'"tesserkit-9268"'),
                    '/sys/network/mdns': (200, 'application/json', b'false'),
                    '/sys/status/uptime': (200, 'application/json', b'0'),
                    '/sys/time': (200, 'application/json', b'{"synced": true, "source": "sntp"}')})
        try:
            rc, out = self.run_script('e2e_ethernet.py', '--link-local', s.url)
        finally:
            s.stop()
        self.assertNotIn('Traceback', out)
        self.assertIn(' passed, 0 failed', out)
        self.assertEqual(rc, 0, out)

    def test_ethernet_online_miss_recovers(self):
        # The DHCP-mode 'online' check reads /sys/status/state once and takes a
        # None for absence: a bench miss on the first read -- GARBAGE, a 200
        # with a JSON content type and an HTML body, like the captive portal --
        # FAILed the run exactly like e2e_device's coredump check did
        # (2026-12-06-2200; 65c46bc and debaa70 fixed the same reads there).
        # The bounded retry (get_tries, e2e_http.py) rides the leading miss
        # out and the check PASSes; a read still None after the tries SKIPs
        # with a line (hil logs SKIP lines, does not fail the run on them).
        # The copy: test_ethernet_link_local above, run in the default mode
        # where the device is a bare Device (no OverWifi retry); the same
        # single-read comparison is at e2e_ethernet.py's :147 and :294 too.
        eth = json.dumps({'link': True, 'connected': True, 'ip': '127.0.0.1',
                          'state': 'dhcp', 'speed': 100, 'mac': '04:b2:47:84:92:6b'}).encode()
        s = Server({'/sys/network/ethernet/status': (200, 'application/json', eth),
                    '/sys/network/wifi/status': (200, 'application/json', b'{"connected": false}'),
                    '/sys/auth/open': (200, 'application/json', b'true'),
                    '/sys/status/state': [GARBAGE, ONLINE],
                    '/sys/status/heap': (200, 'application/json', b'60000'),
                    '/sys/status/minHeap': (200, 'application/json', b'50000'),
                    '/sys/network/host': (200, 'application/json', b'"tesserkit-9268"'),
                    '/sys/network/mdns': (200, 'application/json', b'false'),
                    '/sys/status/uptime': (200, 'application/json', b'1')})
        try:
            rc, out = self.run_script('e2e_ethernet.py', s.url)
        finally:
            s.stop()
        self.assertNotIn('Traceback', out)
        # The bounded retry rides the leading miss out and reads ONLINE:
        # 'online' PASSes where the single read printed 'FAIL online: None'
        # and took the miss for absence. No SKIP line either: the value is
        # known, so the run reaches its summary without a failure.
        self.assertIn('PASS online', out)
        self.assertNotIn('FAIL online', out)
        self.assertNotIn('SKIP online', out)
        self.assertIn(' passed, 0 failed', out)
        self.assertEqual(rc, 0, out)

    def test_ethernet_online_miss_skips(self):
        # The SKIP half of test_ethernet_online_miss_recovers: a bench miss
        # that survives the bounded retry is unknown, not absent. The fake
        # serves GARBAGE on every read of /sys/status/state, so the read is
        # still None after the tries: 'online' must SKIP with a line (hil logs
        # SKIP lines, does not fail the run on them) and the run must reach
        # its summary without a failure, where the single read before the fix
        # printed 'FAIL online' and failed the run on the miss. The copy: the
        # miss-skips case in test/e2e_device_test.py, the same shape.
        eth = json.dumps({'link': True, 'connected': True, 'ip': '127.0.0.1',
                          'state': 'dhcp', 'speed': 100, 'mac': '04:b2:47:84:92:6b'}).encode()
        s = Server({'/sys/network/ethernet/status': (200, 'application/json', eth),
                    '/sys/network/wifi/status': (200, 'application/json', b'{"connected": false}'),
                    '/sys/auth/open': (200, 'application/json', b'true'),
                    '/sys/status/state': [GARBAGE]})
        try:
            rc, out = self.run_script('e2e_ethernet.py', s.url)
        finally:
            s.stop()
        self.assertNotIn('Traceback', out)
        # The read missed every try: unknown, not absent. 'online' SKIPs with
        # a line, neither PASSes nor FAILs, and the run reaches its summary
        # without a failure -- a SKIP does not fail the run.
        self.assertIn('SKIP online', out)
        self.assertNotIn('FAIL online', out)
        self.assertNotIn('PASS online', out)
        self.assertIn(' passed, 0 failed', out)
        self.assertEqual(rc, 0, out)

    def test_ethernet_link_local_garbled(self):
        # The device's HTTP server starts failing mid-run: HTML on the wifi
        # status and (after its first two reads) on everything the peer
        # answers. The garbled reads must fail their checks, not crash the
        # script: it still runs to its summary.
        eth = json.dumps({'link': True, 'connected': True, 'ip': '169.254.7.9', 'state': 'link-local',
                          'speed': 100, 'mac': '04:b2:47:84:92:6b'}).encode()
        primary = Server({'/sys/network/ethernet/status': (200, 'application/json', eth),
                          '/sys/network/wifi/status': HTML_PAGE,
                          '/led': HTML_PAGE,
                          '/sys/auth/open': (200, 'application/json', b'true'),
                          '/sys/status/state': ONLINE,
                          '/sys/status/heap': (200, 'application/json', b'60000'),
                          '/sys/status/minHeap': (200, 'application/json', b'50000'),
                          '/sys/network/host': (200, 'application/json', b'"tesserkit-9268"'),
                          '/sys/network/mdns': (200, 'application/json', b'false'),
                          '/sys/status/uptime': (200, 'application/json', b'1'),
                          '/sys/time': (200, 'application/json', b'{"synced": true, "source": "sntp"}')})
        # warm=2: the peer answers its auth and ethernet status once, then
        # garbles, so the cable checks read it after it started failing.
        peer = GarblingServer({'/sys/auth/open': (200, 'application/json', b'true'),
                               '/sys/network/ethernet/status': (200, 'application/json', eth),
                               '/sys/network/host': (200, 'application/json', b'"tesserkit-9268"')}, warm=2)
        try:
            rc, out = self.run_script('e2e_ethernet.py', '--link-local', primary.url, '--peer', peer.url)
        finally:
            primary.stop()
            peer.stop()
        self.assertNotIn('Traceback', out)
        self.assertIn('FAIL station_beside', out)  # the HTML wifi status
        self.assertRegex(out, r'\d+ passed, [1-9]\d* failed')  # the summary, with failures
        self.assertNotEqual(rc, 0, out)

    def test_ethernet_link_local_ported_url(self):
        # A URL with an explicit port: d.host keeps the address without it, so
        # station_beside compares the wifi's ip against the bare host. The
        # state is garbled on purpose: that check fails and the run still
        # reaches its summary.
        eth = json.dumps({'link': True, 'connected': True, 'ip': '169.254.7.9', 'state': 'link-local',
                          'speed': 100, 'mac': '04:b2:47:84:92:6b'}).encode()
        s = Server({'/sys/network/ethernet/status': (200, 'application/json', eth),
                    '/sys/network/wifi/status': (200, 'application/json', b'{"connected": true, "ip": "127.0.0.1"}'),
                    '/sys/auth/open': (200, 'application/json', b'true'),
                    '/sys/status/state': HTML_PAGE,
                    '/sys/status/heap': (200, 'application/json', b'60000'),
                    '/sys/status/minHeap': (200, 'application/json', b'50000'),
                    '/sys/network/host': (200, 'application/json', b'"tesserkit-9268"'),
                    '/sys/network/mdns': (200, 'application/json', b'false'),
                    '/sys/status/uptime': (200, 'application/json', b'1'),
                    '/sys/time': (200, 'application/json', b'{"synced": true, "source": "sntp"}')})
        try:
            rc, out = self.run_script('e2e_ethernet.py', '--link-local', s.url)
        finally:
            s.stop()
        self.assertIn('PASS station_beside', out)  # the ip against the host, no port
        self.assertIn('FAIL online', out)  # the garbled state
        self.assertRegex(out, r'\d+ passed, [1-9]\d* failed')
        self.assertNotEqual(rc, 0, out)

    def test_ethernet_html_replies(self):
        s = Server({}, HTML_PAGE)
        try:
            rc, out = self.run_script('e2e_ethernet.py', s.url)
        finally:
            s.stop()
        self.assert_survives(rc, out)

    def test_ethernet_closed_connections(self):
        s = Server({}, 'close')
        try:
            rc, out = self.run_script('e2e_ethernet.py', s.url)
        finally:
            s.stop()
        self.assert_survives(rc, out)

if __name__ == '__main__':
    unittest.main()
