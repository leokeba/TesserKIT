#!/usr/bin/env python3
"""Host cases for test/e2e_device.py against a device that isn't there or answers garbage: no board needed."""
import os
import subprocess
import sys
import time
import unittest

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
from e2e_fakes import GARBAGE, ONLINE, Server, dead_url  # noqa: E402
import e2e_device  # noqa: E402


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
            self.assertIsNone(e2e_device.wait_for(lambda: None, timeout=5.0))
            self.assertLess(time.time() - start, 2.0)
            start = time.time()
            e2e_device.sleep(1.0)
            self.assertLess(time.time() - start, 0.5)
            os.environ['E2E_WAIT_SCALE'] = 'not-a-float'
            self.assertEqual(e2e_device._wait_scale(), 1.0)
        finally:
            if old is None:
                del os.environ['E2E_WAIT_SCALE']
            else:
                os.environ['E2E_WAIT_SCALE'] = old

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

    def test_device_coredump_miss_skips(self):
        # The core-dump check when the coredumpPresent read misses: a bench
        # miss -- a dropped reply, a captive portal's error page -- answers
        # None, and e2e_device.py read it once and took the None for absence,
        # so 'coredump_present_known' FAILed the run exactly like the
        # transfers suite's line 7 did (2026-12-06-2200).  The route list
        # serves GARBAGE (a 200 with a JSON content type and an HTML body)
        # and repeats its last answer, so every read misses: the value is
        # unknown, not absent.  The bounded retry (get_tries, in the shared
        # test/e2e_http.py) rides the miss out, and a read still None SKIPs
        # the check with a line (hil logs SKIP lines, does not fail the run on
        # them) rather than FAILing it.  The copy:
        # test_transfers_serial_coredump_miss_skips in
        # test/e2e_transfers_test.py, the same miss shape for the same read.
        s = Server({'/sys/status/state': ONLINE,
                    '/sys/coredumpPresent': [GARBAGE]})
        try:
            rc, out = self.run_script('e2e_device.py', s.url, '--only', 'test_coredump')
        finally:
            s.stop()
        self.assertNotIn('Traceback', out)
        # A read that misses every retry is unknown, not absent: the check
        # SKIPs with a line (hil logs SKIP lines, does not fail the run on
        # them) instead of FAILing 'coredump_present_known' on the miss.
        self.assertIn('SKIP coredump: the coredumpPresent read missed', out)
        self.assertNotIn('FAIL coredump_present_known', out)
        self.assertIn('DONE pass=', out)  # it went on to the end
        self.assertEqual(rc, 0, out)  # a SKIP does not fail the run

    def test_device_coredump_miss_recovers(self):
        # The leading read misses and the reads after it answer: the route
        # list serves GARBAGE (a 200 with a JSON content type and an HTML
        # body, like the captive portal the 2026-12-06-2200 bench answered)
        # first and repeats the last answer, so the first read misses and
        # every read after it answers 'true'.  Before the fix the single
        # leading read took the miss for absence and 'coredump_present_known'
        # FAILed the run on it; the bounded retry must ride the miss out and
        # the check PASSes.  The copy: the reason-settles case in
        # test/e2e_transfers_test.py, the same first-read-misses-then-answers
        # shape.
        s = Server({'/sys/status/state': ONLINE,
                    '/sys/coredumpPresent': [GARBAGE, (200, 'application/json', b'true')]})
        try:
            rc, out = self.run_script('e2e_device.py', s.url, '--only', 'test_coredump')
        finally:
            s.stop()
        self.assertNotIn('Traceback', out)
        # The bounded retry rides the leading miss out and reads the stored
        # value: the check PASSes where a single read FAILed the run on the
        # miss (the 2026-12-06-2200 shape), and no SKIP line is printed --
        # the value is known.
        self.assertIn('PASS coredump_present_known', out)
        self.assertNotIn('FAIL coredump_present_known', out)
        self.assertNotIn('SKIP coredump', out)
        self.assertEqual(rc, 0, out)

    def test_device_timer_time_miss_recovers(self):
        # The timer checks when the /sys/time/now read misses: test_timers
        # reads it once and takes None -- a bench miss, a dropped reply or a
        # captive portal's error page, which e2e's value() answers None for
        # -- for "no local time to aim at": check('timer_set') FAILs the run
        # and the test returns, skipping timer_bad_path and timer_ran
        # (2026-12-17 run 3: 57 checks instead of 59; runs 1/2/4 passed).
        # The fake serves GARBAGE (a 200 with a JSON content type and an
        # HTML body, like the captive portal of 2026-12-06-2200) twice, then
        # an ISO string, and repeats the last: the bounded retry (three
        # reads, 2 s apart, get_tries) must ride the two misses out and the
        # checks PASS.  /sys/timers answers the set with 200 and the bad
        # path with 404, /sys/timers/e2e/last is 'ok' at once (no 75 s
        # wait), /led/on is false then true (target True, the final read
        # agrees).  The copy: test_device_coredump_miss_recovers above, the
        # same first-read-misses-then-answers shape.
        s = Server({'/sys/status/state': ONLINE,
                    '/sys/time/now': [GARBAGE, GARBAGE,
                                      (200, 'application/json', b'"2026-12-18T12:00:00+01:00"')],
                    '/sys/timers': [(200, 'application/json', b'null'),
                                    (404, 'application/json', b'{"error": "not_found"}')],
                    '/sys/timers/e2e/last': (200, 'application/json', b'"ok"'),
                    '/led/on': [(200, 'application/json', b'false'),
                                (200, 'application/json', b'true')]})
        try:
            rc, out = self.run_script('e2e_device.py', s.url, '--only', 'test_timers')
        finally:
            s.stop()
        self.assertNotIn('Traceback', out)
        # The bounded retry rides the two leading misses out and reads the
        # ISO string on the third: 'timer_set' PASSes where a single read
        # FAILed the run on the miss (the 2026-12-17 run 3 shape), and the
        # checks it used to skip run too: the fake answers the set with 200,
        # the bad path with 404, and the timer's last run and the target
        # agree.  The copy: test_device_coredump_miss_recovers above.
        self.assertIn('PASS timer_set', out)
        self.assertNotIn('FAIL timer_set', out)
        self.assertIn('PASS timer_bad_path', out)
        self.assertIn('PASS timer_ran', out)
        self.assertEqual(rc, 0, out)

    def test_device_timer_reread_miss_fails(self):
        # The timer re-read when /sys/time/now is too close to the minute:
        # the leading read answers an ISO string with sec > 50, so
        # test_timers sleeps (61 - sec) seconds and re-reads, but that
        # re-read misses every try.  The fake serves the ISO string
        # "2026-12-18T12:00:55+01:00" first (sleep 61 - 55 = 6 s), then
        # GARBAGE three times, so get_tries' three re-reads all miss and
        # the value is None.  The copy:
        # test_device_timer_time_miss_recovers above, the same
        # /sys/time/now miss shape, one read later.
        s = Server({'/sys/status/state': ONLINE,
                    '/sys/time/now': [(200, 'application/json', b'"2026-12-18T12:00:55+01:00"'),
                                      GARBAGE, GARBAGE, GARBAGE]})
        try:
            rc, out = self.run_script('e2e_device.py', s.url, '--only', 'test_timers')
        finally:
            s.stop()
        self.assertNotIn('Traceback', out)
        # The re-read missed every try, so the value is unknown: the
        # check FAILs with what it saw, as the leading read does, and
        # the test returns -- no timer is set yet, so timer_set is the
        # check that fails -- and the script goes on to its DONE line.
        self.assertIn('FAIL timer_set', out)
        self.assertNotIn('PASS timer_set', out)
        self.assertIn('DONE pass=', out)
        self.assertNotEqual(rc, 0, out)

    def test_device_persistence_miss_skips(self):
        # The persistence checks when the reads after the restart miss: the
        # fake restarts (the uptime sequence drops, so wait_restart sees the
        # reboot) and then /led/brightness and /sys/status/resetReason miss
        # every read -- the resetReason route answers GARBAGE (a 200 with a
        # JSON content type and an HTML body) and repeats it, and the
        # brightness route is the Server's default null, which is also None.
        # e2e_device.py read both once and took the None for absence, so
        # 'persisted_value' and 'reset_reason' FAILed the run on a bench
        # miss (the 2026-12-06-2200 shape).  The bounded retry must ride the
        # miss out, and a read still None SKIPs the check with a line (hil
        # logs SKIP lines, does not fail the run on them).  The copy:
        # test_device_coredump_miss_skips above, the same miss shape.
        s = Server({'/sys/status/state': ONLINE,
                    '/sys/status/uptime': [(200, 'application/json', b'100'),
                                           (200, 'application/json', b'5')],
                    '/sys/time/tz': (200, 'application/json', b'"EST5EDT"'),
                    '/sys/status/resetReason': [GARBAGE]})
        try:
            rc, out = self.run_script('e2e_device.py', s.url, '--only', 'test_persistence')
        finally:
            s.stop()
        self.assertNotIn('Traceback', out)
        # A read that misses every retry is unknown, not absent: both checks
        # SKIP with a line (hil logs SKIP lines, does not fail the run on
        # them) instead of FAILing on the miss.  persisted_setting answers
        # 'EST5EDT', so the run reaches the reads and proves the restart
        # simulation works.
        self.assertIn('SKIP persisted_value', out)
        self.assertIn('SKIP reset_reason', out)
        self.assertNotIn('FAIL persisted_value', out)
        self.assertNotIn('FAIL reset_reason', out)
        self.assertIn('PASS persisted_setting', out)
        self.assertIn('DONE pass=', out)  # it went on to the end
        self.assertEqual(rc, 0, out)  # SKIPs do not fail the run

    def test_device_persistence_old_tz_miss_skips_restore(self):
        # The leading /sys/time/tz read in test_persistence misses every
        # try: the route list serves GARBAGE three times (get_tries makes
        # three reads) and the '(200, "EST5EDT")' answer fourth, repeating
        # the last, and routes resolve for every method, so the POST
        # storing 'EST5EDT' and the persisted_setting read get the good
        # answer once the leading reads are done.
        # test_persistence read the old value once and took the miss for
        # None, then restored it with an unchecked set_value, POSTing a
        # null body and losing the device's tz setting for good.  The
        # bounded retry (get_tries) must ride the miss out, and a read
        # still None must skip the restore with a line rather than write
        # null.  The copy: test_device_persistence_miss_skips above, the
        # same uptime 100-then-5 restart shape.  on_write captures every
        # /sys/time/tz write, so the test can count them.
        writes = []

        def capture(path, method, body):
            if path == '/sys/time/tz':
                writes.append(body)

        s = Server({'/sys/status/state': ONLINE,
                    '/sys/status/uptime': [(200, 'application/json', b'100'),
                                           (200, 'application/json', b'5')],
                    '/sys/time/tz': [GARBAGE, GARBAGE, GARBAGE,
                                     (200, 'application/json', b'"EST5EDT"')],
                    '/sys/status/resetReason': [GARBAGE]},
                   on_write=capture)
        try:
            rc, out = self.run_script('e2e_device.py', s.url, '--only', 'test_persistence')
        finally:
            s.stop()
        self.assertNotIn('Traceback', out)
        # The restore must be skipped with a line and only one /sys/time/tz
        # write captured -- the 'EST5EDT' set -- never a null-body restore
        # of the missed old value.  The run itself is otherwise clean: the
        # set and the persisted_setting read answer 'EST5EDT'.
        self.assertIn('SKIP restore_tz', out)
        self.assertEqual(writes, [b'"EST5EDT"'], writes)
        self.assertIn('PASS set_setting', out)
        self.assertIn('PASS persisted_setting', out)
        self.assertNotIn('FAIL ', out)
        self.assertIn('DONE pass=', out)  # it went on to the end
        self.assertEqual(rc, 0, out)

    def test_device_persistence_old_tz_miss_recovers(self):
        # The leading /sys/time/tz read misses once and the bounded retry
        # recovers it: the route list serves GARBAGE first and the
        # '(200, "EST5EDT")' answer second, repeating the last, and routes
        # resolve for every method, so the first lookup (the leading GET)
        # misses, the POST storing 'EST5EDT' and the persisted_setting
        # read get the second answer, and the restore writes the recovered
        # old value back -- never a null body, never a SKIP line.  The
        # copy: test_device_persistence_miss_recovers below, the same
        # first-read-misses-then-answers shape.  on_write captures every
        # /sys/time/tz write, so the test can count them.
        writes = []

        def capture(path, method, body):
            if path == '/sys/time/tz':
                writes.append(body)

        s = Server({'/sys/status/state': ONLINE,
                    '/sys/status/uptime': [(200, 'application/json', b'100'),
                                           (200, 'application/json', b'5')],
                    '/sys/time/tz': [GARBAGE, (200, 'application/json', b'"EST5EDT"')],
                    '/sys/status/resetReason': [GARBAGE]},
                   on_write=capture)
        try:
            rc, out = self.run_script('e2e_device.py', s.url, '--only', 'test_persistence')
        finally:
            s.stop()
        self.assertNotIn('Traceback', out)
        # The bounded retry recovers the old value, so the restore writes
        # it back: two /sys/time/tz writes, both 'EST5EDT', and no SKIP
        # restore_tz line -- the single leading read took the miss for
        # None and restored a null body instead.
        self.assertEqual(writes, [b'"EST5EDT"', b'"EST5EDT"'], writes)
        self.assertNotIn('SKIP restore_tz', out)
        self.assertIn('PASS set_setting', out)
        self.assertIn('PASS persisted_setting', out)
        self.assertNotIn('FAIL ', out)
        self.assertIn('DONE pass=', out)  # it went on to the end
        self.assertEqual(rc, 0, out)

    def test_device_persistence_miss_recovers(self):
        # The leading read of each persistence check misses and the reads
        # after it answer: the route list serves GARBAGE first and repeats
        # the last answer, so a single leading read FAILed the run on the
        # miss (the 2026-12-06-2200 shape) while the bounded retry recovers.
        # The script's brightness level is random, so the fake echoes the
        # write back: on_write captures the POST body and the brightness
        # route answers it after two misses.  The copy: the reason-settles
        # case in test/e2e_transfers_test.py, the same
        # first-read-misses-then-answers shape.
        class Routes(dict):
            """The script's random brightness level, echoed back: the POST
            that stores it answers the default 200, the first two GETs miss
            (GARBAGE, like the captive portal the 2026-12-06-2200 bench
            answered), the third answers the write on_write captured.  The
            handler looks a route up for every method, so the first
            brightness lookup -- the POST, which the script makes before it
            reads -- must not miss.  Every other route passes through."""

            def __init__(self, routes, writes):
                super().__init__(routes)
                self.writes = writes
                self.reads = 0

            def get(self, path, default=None):
                if path == '/led/brightness':
                    self.reads += 1
                    if self.reads == 1:  # the POST that stores the level
                        return super().get(path, default)
                    if self.reads <= 3:  # the first two GETs miss
                        return GARBAGE
                    return (200, 'application/json', self.writes.get(path, b'null'))
                return super().get(path, default)

        writes = {}
        s = Server({'/sys/status/state': ONLINE,
                    '/sys/status/uptime': [(200, 'application/json', b'100'),
                                           (200, 'application/json', b'5')],
                    '/sys/time/tz': (200, 'application/json', b'"EST5EDT"'),
                    '/sys/status/resetReason': [GARBAGE, (200, 'application/json', b'"software"')]},
                   on_write=lambda path, command, body: writes.setdefault(path, body))
        s.routes = Routes(s.routes, writes)
        try:
            rc, out = self.run_script('e2e_device.py', s.url, '--only', 'test_persistence')
        finally:
            s.stop()
        self.assertNotIn('Traceback', out)
        # The bounded retry rides the leading misses out and reads the stored
        # level and reason: both checks PASS where a single read FAILed the
        # run on the miss, and no SKIP line is printed -- the values are
        # known.  A wrong echo would FAIL the script's own comparison and
        # show in the exit status.
        self.assertIn('PASS persisted_value', out)
        self.assertIn('PASS reset_reason', out)
        self.assertNotIn('SKIP persisted_value', out)
        self.assertNotIn('SKIP reset_reason', out)
        self.assertIn('DONE pass=', out)  # it went on to the end
        self.assertEqual(rc, 0, out)

    def test_device_persistence_setting_miss_recovers(self):
        # The persisted_setting read in test_persistence misses twice and
        # the bounded retry recovers it: the handler looks a route up for
        # every method, so the tz route's first two accesses -- the
        # leading old_tz GET and the POST storing 'EST5EDT' -- must answer,
        # while the check's first two GETs miss (GARBAGE, like the captive
        # portal the 2026-12-06-2200 bench answered) and its third answers
        # '"EST5EDT"'.  The copy: test_device_persistence_miss_recovers
        # above, the same first-read-misses-then-answers shape for the
        # persisted_value and reset_reason reads, applied here to the
        # persisted_setting read (which since b5839ce reads through
        # get_tries).  The other routes answer as in that case.
        class Routes(dict):
            def __init__(self, routes):
                super().__init__(routes)
                self.accesses = 0

            def get(self, path, default=None):
                if path == '/sys/time/tz':
                    self.accesses += 1
                    if self.accesses <= 2:  # leading old_tz GET, then the POST
                        return super().get(path, default)
                    if self.accesses <= 4:  # the check's first two GETs miss
                        return GARBAGE
                    return (200, 'application/json', b'"EST5EDT"')
                return super().get(path, default)

        s = Server({'/sys/status/state': ONLINE,
                    '/sys/status/uptime': [(200, 'application/json', b'100'),
                                           (200, 'application/json', b'5')],
                    '/sys/time/tz': (200, 'application/json', b'"EST5EDT"'),
                    '/sys/status/resetReason': [GARBAGE, (200, 'application/json', b'"software"')]})
        s.routes = Routes(s.routes)
        try:
            rc, out = self.run_script('e2e_device.py', s.url, '--only', 'test_persistence')
        finally:
            s.stop()
        self.assertNotIn('Traceback', out)
        # The bounded retry rides the check's two misses out and reads the
        # stored tz: 'persisted_setting' PASSes where a single read FAILed
        # the run on the first miss, and no SKIP line is printed -- the
        # value is known.  The restore writes the recovered old value back,
        # so the run is otherwise clean.
        self.assertIn('PASS persisted_setting', out)
        self.assertNotIn('SKIP persisted_setting', out)
        self.assertNotIn('FAIL ', out)
        self.assertIn('DONE pass=', out)  # it went on to the end
        self.assertEqual(rc, 0, out)

    def test_device_set_setting_lost_reply(self):
        # Scenario: the /sys/time/tz write in test_persistence loses its
        # reply -- the first POST to the route hangs (no answer), the write
        # after it answers 200. The route list is keyed on access order
        # (the handler looks a route up for every method): the first lookup
        # is the leading GET for the old value, the second is the POST
        # that stores 'EST5EDT', and every lookup after it answers 200.
        # Before the fix, d.set() takes the lost reply for a failed write
        # and 'set_setting' FAILs the run; the fix sends the value again
        # (d.set_value), so the check PASSes and the script prints
        # 'asked again'. The copy: test_device_persistence_miss_recovers
        # above, whose Routes subclass keys one route on access order.
        class Routes(dict):
            def __init__(self, routes):
                super().__init__(routes)
                self.tz_accesses = 0

            def get(self, path, default=None):
                if path == '/sys/time/tz':
                    self.tz_accesses += 1
                    if self.tz_accesses == 2:  # the POST that stores the value
                        return 'hang'
                return super().get(path, default)

        s = Server({'/sys/status/state': ONLINE,
                    '/sys/status/uptime': [(200, 'application/json', b'100'),
                                           (200, 'application/json', b'5')],
                    '/sys/time/tz': (200, 'application/json', b'"EST5EDT"'),
                    '/sys/status/resetReason': [GARBAGE, (200, 'application/json', b'"software"')]})
        s.routes = Routes(s.routes)
        try:
            rc, out = self.run_script('e2e_device.py', s.url, '--only', 'test_persistence')
        finally:
            s.stop()
        self.assertNotIn('Traceback', out)
        # The lost reply is asked again and the write lands on the retry:
        # 'set_setting' PASSes where d.set() FAILed the run on the hang,
        # and the retry is said, not hidden.
        self.assertIn('PASS set_setting', out)
        self.assertNotIn('FAIL set_setting', out)
        self.assertIn('asked again', out)
        self.assertIn('DONE pass=', out)  # it went on to the end
        self.assertEqual(rc, 0, out)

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
