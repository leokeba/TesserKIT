#!/usr/bin/env python3
"""Host cases for test/e2e_files.py against a device that isn't there or answers garbage: no board needed."""
import json
import os
import subprocess
import sys
import time
import unittest

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
from e2e_fakes import GARBAGE, Server, dead_url  # noqa: E402
import e2e_files  # noqa: E402


class Scripts(unittest.TestCase):
    def run_script(self, *args, timeout=120):
        # Host runs sit out get_tries' gaps against fake devices that
        # never answer: scale them to a tenth; board runs keep the defaults.
        env = os.environ.copy()
        env['E2E_WAIT_SCALE'] = '0.1'
        p = subprocess.run([sys.executable, os.path.join(HERE, args[0])] + list(args[1:]),
                           stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True,
                           timeout=timeout, env=env)
        return p.returncode, p.stdout

    def test_wait_for_scales_with_env(self):
        # e2e_files has no wait_for: its waits are the get_tries gaps and
        # the still-up deadline, both driven by _wait_scale() and sleep().
        # At 0.1, sleep(1.0) takes about a tenth of a second, not one.
        old = os.environ.get('E2E_WAIT_SCALE')
        os.environ['E2E_WAIT_SCALE'] = '0.1'
        try:
            start = time.time()
            e2e_files.sleep(1.0)
            self.assertLess(time.time() - start, 0.5)
            os.environ['E2E_WAIT_SCALE'] = 'not-a-float'
            self.assertEqual(e2e_files._wait_scale(), 1.0)
        finally:
            if old is None:
                del os.environ['E2E_WAIT_SCALE']
            else:
                os.environ['E2E_WAIT_SCALE'] = old

    def assert_files_clean(self, rc, out):
        self.assertNotEqual(rc, 0, out)
        self.assertNotIn('Traceback', out)
        self.assertIn('DONE pass=', out)  # it went on to the end
        self.assertTrue(any(line.startswith('FAIL ') for line in out.splitlines()), out)
        self.assertIn('FAIL max size', out)  # the old crash site now fails a check

    def test_files_dead(self):
        # The script against an address nobody answers: every check fails on a
        # missing body, none crashes, and the run goes on to DONE.
        rc, out = self.run_script('e2e_files.py', dead_url())
        self.assert_files_clean(rc, out)

    def test_files_html(self):
        # A server answering HTML on every route: the bodies aren't JSON.
        s = Server(default=GARBAGE)
        try:
            rc, out = self.run_script('e2e_files.py', s.url)
        finally:
            s.stop()
        self.assert_files_clean(rc, out)

    def test_files_closed(self):
        # A server that closes every connection without a reply.
        s = Server(default='close')
        try:
            rc, out = self.run_script('e2e_files.py', s.url)
        finally:
            s.stop()
        self.assert_files_clean(rc, out)

    def test_files_backup_garbled_rest(self):
        # /sys/backup/save answers with a name but every other route HTML: the
        # stored backup's content is unreadable. The plain scenarios stop at
        # 'save' and never reach these, so only this one covers them.
        # Uptime is not this case's: answer it at once so the 'still up'
        # reads don't spend their retries here.
        s = Server({'/sys/backup/save': (200, 'application/json', b'"2026-11-27.json"'),
                    '/sys/status/uptime': (200, 'application/json', b'12345')}, default=GARBAGE)
        try:
            rc, out = self.run_script('e2e_files.py', s.url)
        finally:
            s.stop()
        self.assertNotEqual(rc, 0, out)
        self.assertNotIn('Traceback', out)
        self.assertIn('DONE pass=', out)  # it went on to the end
        self.assertIn('PASS save, named after the date', out)
        self.assertIn('FAIL download stored', out)
        self.assertNotIn('PASS gone', out)  # a missing listing is not "gone"

    def test_files_mounted_miss_recovers(self):
        # The files check when the /sys/files/mounted read misses: test_files
        # reads it once and takes None -- a bench miss, a dropped reply or a
        # captive portal's error page, which e2e's value() answers None for --
        # as "not mounted", so check('mounted', ...) FAILs the run exactly
        # like e2e_device's coredump check did (2026-12-06-2200).  The fake
        # serves GARBAGE (a 200 with a JSON content type and an HTML body,
        # like the captive portal) first and repeats the last answer, so the
        # first read misses and every read after it answers 'true'.  The
        # bounded retry (get_tries, in the shared test/e2e_http.py) must ride
        # the miss out and the check PASSes.  The copy:
        # test_device_coredump_miss_recovers in test/e2e_device_test.py, the
        # same first-read-misses-then-answers shape.
        s = Server({'/sys/files/mounted': [GARBAGE, (200, 'application/json', b'true')]},
                   default=GARBAGE)
        try:
            rc, out = self.run_script('e2e_files.py', s.url)
        finally:
            s.stop()
        self.assertNotIn('Traceback', out)
        # The bounded retry rides the leading miss out and reads 'true' on the
        # second read: the check PASSes where a single read FAILed the run on
        # the miss (the 2026-12-06-2200 shape, 'FAIL mounted: None'), and no
        # SKIP line is printed -- the value is known.
        self.assertIn('PASS mounted', out)
        self.assertNotIn('FAIL mounted', out)
        self.assertNotIn('SKIP mounted', out)
        self.assertIn('DONE pass=', out)  # it went on to the end

    def test_files_total_miss_recovers(self):
        # The total check when the /sys/files/total read misses: test_files
        # reads it once and takes None -- a bench miss, a dropped reply or a
        # captive portal's error page, which e2e's value() answers None for --
        # as "no capacity", so check('total', ...) FAILs the run exactly like
        # the mounted read did (2026-12-06-2200).  The fake serves GARBAGE (a
        # 200 with a JSON content type and an HTML body, like the captive
        # portal) first and repeats the last answer, so the first read misses
        # and every read after it answers a total.  The bounded retry
        # (get_tries, in the shared test/e2e_http.py) must ride the miss out
        # and the check PASSes.  The copy: test_files_mounted_miss_recovers
        # above, the same first-read-misses-then-answers shape.
        s = Server({'/sys/files/total': [GARBAGE, (200, 'application/json', b'400000')]},
                   default=GARBAGE)
        try:
            rc, out = self.run_script('e2e_files.py', s.url)
        finally:
            s.stop()
        self.assertNotIn('Traceback', out)
        # The bounded retry rides the leading miss out and reads 400000 on
        # the retry: the check PASSes where a single read FAILed the run on
        # the miss (the 2026-12-06-2200 shape, 'FAIL total: None'), and no
        # SKIP line is printed -- the value is known.
        self.assertIn('PASS total', out)
        self.assertNotIn('FAIL total', out)
        self.assertNotIn('SKIP total', out)
        self.assertIn('DONE pass=', out)  # it went on to the end

    def test_files_total_miss_skips(self):
        # The total check when the /sys/files/total read misses every try:
        # the route list serves GARBAGE (a 200 with a JSON content type and
        # an HTML body, like the captive portal of 2026-12-06-2200) and
        # repeats it, so every read of the bounded retry (get_tries, in the
        # shared test/e2e_http.py) answers None.  The value is unknown, not
        # absent: the check SKIPs with a line (hil logs SKIP lines, does not
        # fail the run on them) rather than FAILing 'total' on the miss --
        # before this fix the single read FAILed it.  The copy:
        # test_files_mounted_miss_skips, the same every-read-misses shape.
        s = Server({'/sys/files/total': [GARBAGE]}, default=GARBAGE)
        try:
            rc, out = self.run_script('e2e_files.py', s.url)
        finally:
            s.stop()
        self.assertNotIn('Traceback', out)
        # A read that misses every retry is unknown, not absent: the check
        # SKIPs with a line (hil logs SKIP lines, does not fail the run on
        # them) instead of FAILing 'total' on the miss, and no PASS line is
        # printed -- the value is not known -- and the run goes on to the end.
        self.assertIn('SKIP total: the total read missed', out)
        self.assertNotIn('FAIL total', out)
        self.assertNotIn('PASS total', out)
        self.assertIn('DONE pass=', out)

    def test_files_too_large_miss_recovers(self):
        # The 'too large' check when the /sys/files/used read misses:
        # test_files reads it once and takes None -- a bench miss, a dropped
        # reply or a captive portal's error page, which e2e's value()
        # answers None for -- as "no free room", so check('too large', ...)
        # FAILs the run exactly like the total read did.  The fake serves
        # GARBAGE first and repeats the last answer, so the first used read
        # misses and the retry answers 1000 against a total of 400000: the
        # bounded retry (get_tries, in the shared test/e2e_http.py) must
        # ride the miss out and the huge upload is refused 413, so the
        # check PASSes.  The huge upload's name carries a timestamp, so
        # on_write installs its 413 reply for the exact path as it arrives.
        # The copy: test_files_total_miss_recovers, the same shape.
        s = None

        def on_write(path, method, body):
            if path.endswith('/huge.bin'):
                s.routes[path] = (413, 'application/json', b'{}')

        s = Server({'/sys/files/total': (200, 'application/json', b'400000'),
                    '/sys/files/used': [GARBAGE, (200, 'application/json', b'1000')]},
                   default=GARBAGE, on_write=on_write)
        try:
            rc, out = self.run_script('e2e_files.py', s.url)
        finally:
            s.stop()
        self.assertNotIn('Traceback', out)
        # The bounded retry rides the leading miss out and reads 1000 on
        # the retry: the check PASSes where a single read FAILed the run on
        # the miss (the 2026-12-06-2200 shape, 'FAIL too large: None'), and
        # no SKIP line is printed -- the value is known.
        self.assertIn('PASS too large', out)
        self.assertNotIn('FAIL too large', out)
        self.assertNotIn('SKIP too large', out)
        self.assertIn('DONE pass=', out)  # it went on to the end

    def test_files_too_large_big_partition(self):
        # The 'too large' check on a large files partition (the psram
        # profile's 8 MB table, files partition ~1.9 MB): the fake reports
        # a total of ~1.9 MB and 100 KB used, so free + 1 is ~1.8 MB.
        # The fixed 64 KB filler in test_files (test/e2e_files.py) leaves
        # that refused upload far above the 256 KB the device drains before
        # closing, so the client is still sending when the connection
        # drops (BrokenPipeError on s3-1).  The filler must be sized from
        # total - used, read before it, leaving at most 128 KB free, and
        # written in pieces of at most 256 KB, then deleted.  The huge
        # upload's name carries a timestamp, so on_write records its size
        # as it arrives.  The copy: test_files_too_large_miss_recovers
        # above, the same fake shape.
        huge_sizes = []
        filler_sizes = []
        deleted = []
        state = {'used': 102400}
        s = None

        def on_write(path, method, body):
            if '/filler-' in path:
                filler_sizes.append(len(body))
                # A device's used grows by what a filler write stores.
                state['used'] += len(body)
                s.routes['/sys/files/used'] = (200, 'application/json',
                                                str(state['used']).encode())
            elif path.endswith('/huge.bin'):
                huge_sizes.append(len(body))
                s.routes[path] = (413, 'application/json', b'{}')
            elif path == '/sys/files/delete':
                deleted.append(json.loads(body))

        s = Server({'/sys/files/total': (200, 'application/json', b'1992294'),
                    '/sys/files/used': (200, 'application/json', b'102400')},
                   default=GARBAGE, on_write=on_write)
        try:
            rc, out = self.run_script('e2e_files.py', s.url)
        finally:
            s.stop()
        self.assertNotIn('Traceback', out)
        # The filler is sized from total - used read before it, leaving at
        # most 128 KB free: the refused upload is free + 1 after it, at
        # most 128 KB + 1 (before the fix: ~1.8 MB, past the 256 KB drain).
        self.assertEqual(len(huge_sizes), 1, out)
        self.assertLessEqual(huge_sizes[0], 128 * 1024 + 1, huge_sizes)
        self.assertIn('PASS too large', out)
        self.assertNotIn('FAIL too large', out)
        self.assertNotIn('SKIP too large', out)
        # Filler pieces are at most 256 KB each, and every one is deleted.
        self.assertTrue(filler_sizes, out)
        self.assertTrue(all(size <= 256 * 1024 for size in filler_sizes), filler_sizes)
        self.assertTrue(all(any(d.endswith('/filler-%d.bin' % i) for d in deleted)
                            for i in range(len(filler_sizes))), (filler_sizes, deleted))
        self.assertIn('DONE pass=', out)  # it went on to the end

    def test_files_too_large_miss_skips(self):
        # The 'too large' check when the /sys/files/used read misses every
        # try: the route list serves GARBAGE (a 200 with a JSON content
        # type and an HTML body, like the captive portal of
        # 2026-12-06-2200) and repeats it, so every read of the bounded
        # retry (get_tries, in the shared test/e2e_http.py) answers None.
        # The free room is unknown, not zero: the check SKIPs with a line
        # (hil logs SKIP lines, does not fail the run on them) rather than
        # FAILing 'too large' on the miss -- before this fix the single
        # read FAILed it.  The copy: test_files_total_miss_skips, the same
        # every-read-misses shape.
        s = Server({'/sys/files/total': (200, 'application/json', b'400000'),
                    '/sys/files/used': [GARBAGE]},
                   default=GARBAGE)
        try:
            rc, out = self.run_script('e2e_files.py', s.url)
        finally:
            s.stop()
        self.assertNotIn('Traceback', out)
        # A read that misses every retry is unknown, not absent: the check
        # SKIPs with a line (hil logs SKIP lines, does not fail the run on
        # them) instead of FAILing 'too large' on the miss, and no PASS
        # line is printed -- the value is not known -- and the run goes on
        # to the end.
        self.assertIn('SKIP too large: the used read missed', out)
        self.assertNotIn('FAIL too large', out)
        self.assertNotIn('PASS too large', out)
        self.assertIn('DONE pass=', out)

    def test_files_stored_miss_recovers(self):
        # The 'stored' check when the first /sys/backup/stored read misses:
        # test_backups reads it once and takes None -- a bench miss, a
        # dropped reply or a captive portal's error page, which e2e's
        # value() answers None for -- as "the backup is not stored", so
        # check('stored', ...) FAILs the run exactly like the before-restore
        # read did.  The fake serves GARBAGE first and repeats the last
        # answer, so the first read misses and the retry answers a listing
        # holding the saved name: the bounded retry (get_tries, in the
        # shared test/e2e_http.py) must ride the miss out and the check
        # PASSes.  The copy: test_files_total_miss_recovers, the same
        # first-read-misses-then-answers shape.
        s = Server({'/sys/backup/save': (200, 'application/json', b'"2026-11-27.json"'),
                    # Uptime is not this check's: answer it at once so the
                    # 'still up' reads don't spend their retries here.
                    '/sys/status/uptime': (200, 'application/json', b'12345'),
                    '/sys/backup/stored': [GARBAGE,
                                           (200, 'application/json', b'[{"name": "2026-11-27.json"}]')]},
                   default=GARBAGE)
        try:
            rc, out = self.run_script('e2e_files.py', s.url)
        finally:
            s.stop()
        self.assertNotIn('Traceback', out)
        # The bounded retry rides the leading miss out and reads the listing
        # with the saved name on the retry: the check PASSes where a single
        # read FAILed the run on the miss (the 2026-12-06-2200 shape, 'FAIL
        # stored: None'), and no SKIP line is printed -- the value is known.
        self.assertIn('PASS stored', out)
        self.assertNotIn('FAIL stored:', out)  # ':' keeps 'FAIL stored name' out
        self.assertNotIn('SKIP stored', out)
        self.assertIn('DONE pass=', out)  # it went on to the end

    def test_files_stored_miss_skips(self):
        # The 'stored' check when the /sys/backup/stored read misses every
        # try: the route list serves GARBAGE (a 200 with a JSON content
        # type and an HTML body, like the captive portal of
        # 2026-12-06-2200) and repeats it, so every read of the bounded
        # retry (get_tries, in the shared test/e2e_http.py) answers None.
        # The listing is unknown, not empty: the check SKIPs with a line
        # (hil logs SKIP lines, does not fail the run on them) rather than
        # FAILing 'stored' on the miss -- before this fix the single read
        # FAILed it.  The copy: test_files_total_miss_skips, the same
        # every-read-misses shape.
        # Three GARBAGE answers spend the 'stored' read's three tries; the
        # listing after them answers the later stored reads (before-restore,
        # gone), which are not this check's, so they don't retry too.
        s = Server({'/sys/backup/save': (200, 'application/json', b'"2026-11-27.json"'),
                    '/sys/status/uptime': (200, 'application/json', b'12345'),
                    '/sys/backup/stored': [GARBAGE, GARBAGE, GARBAGE,
                                           (200, 'application/json', b'[{"name": "before-restore"}]')]},
                   default=GARBAGE)
        try:
            rc, out = self.run_script('e2e_files.py', s.url)
        finally:
            s.stop()
        self.assertNotIn('Traceback', out)
        # A read that misses every retry is unknown, not absent: the check
        # SKIPs with a line (hil logs SKIP lines, does not fail the run on
        # them) instead of FAILing 'stored' on the miss, and no PASS line
        # is printed -- the value is not known -- and the run goes on to
        # the end.
        self.assertIn('SKIP stored: the stored listing read missed', out)
        self.assertNotIn('FAIL stored:', out)  # ':' keeps 'FAIL stored name' out
        self.assertNotIn('PASS stored', out)
        self.assertIn('DONE pass=', out)

    def test_files_gone_miss_recovers(self):
        # The 'gone' check when the /sys/backup/stored read after the delete
        # misses: test_backups reads it once and takes None -- a bench
        # miss, a dropped reply or a captive portal's error page, which
        # e2e's value() answers None for -- as "the backup is still
        # stored", so check('gone', ...) FAILs the run exactly like the
        # before-restore read did.  The fake serves the listing in order:
        # the saved name first, 'before-restore' second, then GARBAGE for
        # the first 'gone' read and an empty listing for the retry: the
        # bounded retry (get_tries, in the shared test/e2e_http.py) must
        # ride the miss out and the check PASSes.  The copy:
        # test_files_total_miss_recovers, the same shape.
        s = Server({'/sys/backup/save': (200, 'application/json', b'"2026-11-27.json"'),
                    '/sys/status/uptime': (200, 'application/json', b'12345'),
                    '/sys/backup/stored': [(200, 'application/json', b'[{"name": "2026-11-27.json"}]'),
                                           (200, 'application/json', b'[{"name": "before-restore"}]'),
                                           GARBAGE,
                                           (200, 'application/json', b'[]')]},
                   default=GARBAGE)
        try:
            rc, out = self.run_script('e2e_files.py', s.url)
        finally:
            s.stop()
        self.assertNotIn('Traceback', out)
        # The bounded retry rides the leading miss out and reads the empty
        # listing on the retry: the check PASSes where a single read
        # FAILed the run on the miss (the 2026-12-06-2200 shape, 'FAIL
        # gone: None'), and no SKIP line is printed -- the value is known.
        self.assertIn('PASS gone', out)
        self.assertNotIn('FAIL gone', out)
        self.assertNotIn('SKIP gone', out)
        self.assertIn('DONE pass=', out)  # it went on to the end

    def test_files_gone_miss_skips(self):
        # The 'gone' check when the /sys/backup/stored read after the delete
        # misses every try: the route list serves the listing in order --
        # the saved name first, 'before-restore' second -- then GARBAGE
        # (a 200 with a JSON content type and an HTML body, like the
        # captive portal of 2026-12-06-2200) and repeats it, so every read
        # of the bounded retry (get_tries, in the shared
        # test/e2e_http.py) answers None.  The listing is unknown, not one
        # still holding the backup: the check SKIPs with a line (hil logs
        # SKIP lines, does not fail the run on them) rather than FAILing
        # 'gone' on the miss -- before this fix the single read FAILed it.
        # The copy: test_files_total_miss_skips, the same
        # every-read-misses shape.
        s = Server({'/sys/backup/save': (200, 'application/json', b'"2026-11-27.json"'),
                    '/sys/status/uptime': (200, 'application/json', b'12345'),
                    '/sys/backup/stored': [(200, 'application/json', b'[{"name": "2026-11-27.json"}]'),
                                           (200, 'application/json', b'[{"name": "before-restore"}]'),
                                           GARBAGE]},
                   default=GARBAGE)
        try:
            rc, out = self.run_script('e2e_files.py', s.url)
        finally:
            s.stop()
        self.assertNotIn('Traceback', out)
        # A read that misses every retry is unknown, not absent: the check
        # SKIPs with a line (hil logs SKIP lines, does not fail the run on
        # them) instead of FAILing 'gone' on the miss, and no PASS line is
        # printed -- the value is not known -- and the run goes on to the
        # end.
        self.assertIn('SKIP gone: the stored listing read missed', out)
        self.assertNotIn('FAIL gone', out)
        self.assertNotIn('PASS gone', out)
        self.assertIn('DONE pass=', out)

    def test_files_before_restore_miss_recovers(self):
        # The stored-backup check when the /sys/backup/stored read after the
        # restore misses: test_backups reads it once and takes None -- a bench
        # miss, a dropped reply or a captive portal's error page, which e2e's
        # value() answers None for -- as "no before-restore backup", so
        # check('before-restore kept', ...) FAILs the run exactly like
        # e2e_device's coredump check did (2026-12-06-2200).  The fake serves
        # GARBAGE (a 200 with a JSON content type and an HTML body, like the
        # captive portal) on the read after the restore and repeats the last
        # answer, so that read misses and the reads around it answer: the
        # listing before the restore holds the saved name, the one after the
        # retry holds 'before-restore'.  The bounded retry (get_tries, in the
        # shared test/e2e_http.py) must ride the miss out and the check
        # PASSes.  The copy: test_device_coredump_miss_recovers in
        # test/e2e_device_test.py, the same first-read-misses-then-answers
        # shape.
        s = Server({'/sys/backup/save': (200, 'application/json', b'"2026-11-27.json"'),
                    '/sys/status/uptime': (200, 'application/json', b'12345'),
                    '/sys/backup/stored': [(200, 'application/json', b'[{"name": "2026-11-27.json"}]'),
                                           GARBAGE,
                                           (200, 'application/json', b'[{"name": "before-restore"}]')]},
                   default=GARBAGE)
        try:
            rc, out = self.run_script('e2e_files.py', s.url)
        finally:
            s.stop()
        self.assertNotIn('Traceback', out)
        # The bounded retry rides the miss out and reads the listing with
        # 'before-restore' on the retry: the check PASSes where a single read
        # FAILed the run on the miss (the 2026-12-06-2200 shape, 'FAIL
        # before-restore kept:'), and no SKIP line is printed -- the value is
        # known.
        self.assertIn('PASS before-restore kept', out)
        self.assertNotIn('FAIL before-restore kept', out)
        self.assertNotIn('SKIP before-restore', out)
        self.assertIn('DONE pass=', out)  # it went on to the end

    def test_files_still_up_miss_recovers(self):
        # The 'still up' check when the /sys/status/uptime read misses:
        # test_backups reads it once after the restore and takes None -- a
        # bench miss, a dropped reply or a captive portal's error page, which
        # e2e's value() answers None for -- as "the device restarted", so
        # check('still up', ...) FAILs the run exactly like e2e_device's
        # coredump check did (2026-12-06-2200).  The fake serves GARBAGE (a
        # 200 with a JSON content type and an HTML body, like the captive
        # portal) first and repeats the last answer, so the first read misses
        # and every read after it answers an uptime.  The bounded retry
        # (get_tries, in the shared test/e2e_http.py) must ride the miss out
        # and the check PASSes.  The copy: test_device_coredump_miss_recovers
        # in test/e2e_device_test.py, the same first-read-misses-then-answers
        # shape.
        # The stored listings answer at once: only the uptime reads retry.
        s = Server({'/sys/backup/save': (200, 'application/json', b'"2026-11-27.json"'),
                    '/sys/backup/stored': [(200, 'application/json', b'[{"name": "2026-11-27.json"}]'),
                                           (200, 'application/json', b'[{"name": "before-restore"}]'),
                                           (200, 'application/json', b'[]')],
                    '/sys/status/uptime': [GARBAGE, (200, 'application/json', b'12345')]},
                   default=GARBAGE)
        try:
            rc, out = self.run_script('e2e_files.py', s.url)
        finally:
            s.stop()
        self.assertNotIn('Traceback', out)
        # The bounded retry rides the leading miss out and reads the uptime
        # on the retry: the check PASSes where a single read FAILed the run
        # on the miss (the 2026-12-06-2200 shape, 'FAIL still up: '), and no
        # SKIP line is printed -- the value is known.
        self.assertIn('PASS still up', out)
        self.assertNotIn('FAIL still up', out)
        self.assertNotIn('SKIP still up', out)
        self.assertIn('DONE pass=', out)  # it went on to the end

    def test_files_still_up_restart_fails(self):
        # 'still up' catches a restore that restarted the device: the uptime
        # after it is lower than the one read before. Since reads retry a
        # miss, a device back from a restart answers again, so a check that
        # only asked for an answer would let the restart through.
        # The stored listings answer at once: only the uptime reads matter.
        s = Server({'/sys/backup/save': (200, 'application/json', b'"2026-11-27.json"'),
                    '/sys/backup/stored': [(200, 'application/json', b'[{"name": "2026-11-27.json"}]'),
                                           (200, 'application/json', b'[{"name": "before-restore"}]'),
                                           (200, 'application/json', b'[]')],
                    '/sys/status/uptime': [(200, 'application/json', b'12345'),
                                           (200, 'application/json', b'5')]},
                   default=GARBAGE)
        try:
            rc, out = self.run_script('e2e_files.py', s.url)
        finally:
            s.stop()
        self.assertNotIn('Traceback', out)
        self.assertIn('FAIL still up', out)
        self.assertNotIn('PASS still up', out)
        self.assertIn('DONE pass=', out)

    def test_files_mounted_miss_skips(self):
        # The files check when the /sys/files/mounted read misses every try:
        # the route list serves GARBAGE (a 200 with a JSON content type and
        # an HTML body, like the captive portal of 2026-12-06-2200) and
        # repeats it, so every read of the bounded retry (get_tries, in the
        # shared test/e2e_http.py) answers None.  The value is unknown, not
        # absent: the check SKIPs with a line (hil logs SKIP lines, does not
        # fail the run on them) rather than FAILing 'mounted' on the miss --
        # before 6bf12ab the single read FAILed it.  The copy:
        # test_device_coredump_miss_skips in test/e2e_device_test.py, the
        # same every-read-misses shape.
        s = Server({'/sys/files/mounted': [GARBAGE]}, default=GARBAGE)
        try:
            rc, out = self.run_script('e2e_files.py', s.url)
        finally:
            s.stop()
        self.assertNotIn('Traceback', out)
        # A read that misses every retry is unknown, not absent: the check
        # SKIPs with a line (hil logs SKIP lines, does not fail the run on
        # them) instead of FAILing 'mounted' on the miss (before 6bf12ab the
        # single read did, 'FAIL mounted: None'), and no PASS line is printed
        # -- the value is not known -- and the run goes on to the end.
        self.assertIn('SKIP mounted: the mounted read missed', out)
        self.assertNotIn('FAIL mounted', out)
        self.assertNotIn('PASS mounted', out)
        self.assertIn('DONE pass=', out)

    def test_files_leftover_cleanup_selects_soak_and_gwtest(self):
        # Other cards leave blobs on the shared filesystem: a soak run's
        # /soak/loop.bin (128 KB) and a gateway test's /gwtest.bin (64 KB)
        # took gledopto-c to 245,760/393,216 B used on 2026-12-22, so the
        # 100 KB blob in test_files (test/e2e_files.py:124) was correctly
        # refused 413 by the 64 KB settings reserve (src/tesserkit/files.h:91)
        # and 5 checks failed. The copy: test_files_total_miss_recovers, the
        # same first-read-then-assert shape, but this case is a host case
        # against the pure selection helper in e2e_files.py: a root listing
        # holding soak/gwtest leftovers beside this run's own entries must
        # select only the soak*/gwtest* top-level names, in listing order,
        # for cleanup before the 100 KB upload; a missing listing selects
        # nothing (unknown is not "everything is a leftover").
        import e2e_files  # noqa: PLC2701  (the script under test, next to this file)
        listing = [{'name': 'soak', 'dir': True},
                   {'name': 'gwtest.bin', 'dir': False},
                   {'name': 'keep.bin', 'dir': False},
                   {'name': 'e2e-123', 'dir': True},
                   {'name': 'soak-2', 'dir': False},
                   {'name': 'gwtest-foo', 'dir': False}]
        self.assertEqual(e2e_files.leftover_names(listing),
                         ['soak', 'gwtest.bin', 'soak-2', 'gwtest-foo'])
        self.assertEqual(e2e_files.leftover_names(None), [])
        self.assertEqual(e2e_files.leftover_names([]), [])
        # Glob prefixes: the bare names match, shorter or differently-cased
        # names do not, and malformed entries are skipped, not crashed on.
        self.assertEqual(e2e_files.leftover_names(
            [{'name': 'soak'}, {'name': 'gwtest'}, {'name': 'gwt'},
             {'name': 'Soak'}, {'name': 'soak2'}, {'dir': True}, {'name': 7}]),
            ['soak', 'gwtest', 'soak2'])

    def test_files_clean_leftovers_deletes_only_leftovers(self):
        # clean_leftovers against a fake device: the root listing holds a
        # soak folder, a gwtest file and entries of this run; cleanup must
        # delete only the soak*/gwtest* top-level paths, in listing order,
        # return the names it deleted, and go on past a delete that is
        # refused. A root listing that misses must delete nothing (unknown
        # is not permission to delete). The copy: the host cases above
        # driving e2e_files.py through a fake server, but here a fake dev
        # records the exact delete calls, which a server would not show.
        import contextlib
        import io
        import e2e_files  # noqa: PLC2701  (the script under test, next to this file)

        class FakeDev:
            """Records calls; serves `listing` for list, `delete_status` per path."""
            def __init__(self, listing, list_status=200, delete_status=None):
                self.listing = listing
                self.list_status = list_status
                self.delete_status = delete_status or {}
                self.calls = []

            def call(self, path, body=None):
                self.calls.append((path, body))
                if path == '/sys/files/list':
                    return self.list_status, {'entries': self.listing}
                return self.delete_status.get(body, 200), {}

        dev = FakeDev([{'name': 'soak', 'dir': True},
                       {'name': 'gwtest.bin', 'dir': False},
                       {'name': 'keep.bin', 'dir': False},
                       {'name': 'e2e-1', 'dir': True},
                       {'name': 'soak-2', 'dir': False},
                       {'name': 'gwtest-foo', 'dir': False}],
                      delete_status={'/soak-2': 500})
        out = io.StringIO()
        with contextlib.redirect_stdout(out):
            removed = e2e_files.clean_leftovers(dev)
        self.assertEqual(removed, ['soak', 'gwtest.bin', 'gwtest-foo'])
        self.assertEqual([body for path, body in dev.calls if path == '/sys/files/delete'],
                         ['/soak', '/gwtest.bin', '/soak-2', '/gwtest-foo'])
        self.assertIn('removed /soak', out.getvalue())
        self.assertIn('removed /gwtest.bin', out.getvalue())
        self.assertNotIn('removed /keep.bin', out.getvalue())
        # A root listing that misses: nothing deleted, unknown is not permission.
        dev = FakeDev(None, list_status=404)
        self.assertEqual(e2e_files.clean_leftovers(dev), [])
        self.assertEqual([path for path, _ in dev.calls], ['/sys/files/list'])

    def test_files_blob_size_log_shrunk(self):
        # The first blob in test_files (test/e2e_files.py:204) is sized by
        # first_blob_plan (test/e2e_files.py:167) from the live used/total
        # reads. A fake reporting total 393216 and used 245760 leaves
        # room 81920 beyond the 64 * 1024 settings reserve, less than the
        # fixed 100 * 1024 blob, so the blob shrinks to
        # 81920 - BLOB_HEADROOM (16384) = 65536 bytes. The copy:
        # test_files_total_miss_recovers above, the same Server fake run
        # of the whole script. Next to the `upload ... KB/s` print
        # (test/e2e_files.py:257) the run must also print the blob's size
        # and the room it was sized from, so a shrunk blob is evidenced
        # in the suite log without inferring it from used/total.
        s = Server({'/sys/files/total': (200, 'application/json', b'393216'),
                    '/sys/files/used': (200, 'application/json', b'245760')},
                   default=GARBAGE)
        try:
            rc, out = self.run_script('e2e_files.py', s.url)
        finally:
            s.stop()
        self.assertNotIn('Traceback', out)
        # The upload line evidences the shrink on its own: the shrunken
        # size (65536) and the room it was sized from (81920), not the
        # fixed 100 * 1024 blob a reader would otherwise infer from
        # used/total.
        upload = [line for line in out.splitlines()
                  if line.startswith('     upload ')]
        self.assertTrue(upload, out)
        self.assertIn('65536', upload[0], out)
        self.assertIn('81920', upload[0], out)
        self.assertIn('KB/s', upload[0], out)
        self.assertIn('DONE pass=', out)  # it went on to the end

    def test_files_first_blob_size_shrinks_to_room(self):
        # The first blob in test_files (test/e2e_files.py:171) is a fixed
        # 100 * 1024 bytes. clean_leftovers only removes soak*/gwtest*
        # top-level entries, so other cards' leftovers under other names
        # (300 KB of backups or anything else) can still leave the fixed
        # blob over total - used - 64 * 1024 (kSettingsReserve,
        # src/tesserkit/files.h:91) and get it refused 413. The copy:
        # test_files_clean_leftovers_deletes_only_leftovers above, the
        # same fake-dev shape, but this case drives the sizing helper
        # with a fake dev reporting used/total. A fake dev reporting
        # total 393216 and used 245760 leaves room 81920, less than the
        # fixed 100 KB, so the helper must choose a shrunken size
        # rather than the fixed blob: room minus BLOB_HEADROOM, so the
        # small writes after the blob still have room (sized to the
        # exact room, a 7-byte odd-name upload was refused 413 on
        # gledopto-c).
        import e2e_files  # noqa: PLC2701  (the script under test, next to this file)

        class FakeDev:
            """Answers `value()` for total/used; records calls."""

            def __init__(self, total, used):
                self.total = total
                self.used = used
                self.calls = []

            def value(self, path, timeout=5):
                self.calls.append(path)
                if path == '/sys/files/total':
                    return self.total
                if path == '/sys/files/used':
                    return self.used
                return None

        dev = FakeDev(total=393216, used=245760)
        self.assertEqual(e2e_files.first_blob_size(dev, 393216),
                         81920 - e2e_files.BLOB_HEADROOM)
        self.assertIn('/sys/files/used', dev.calls)  # sized from the live used

    def test_files_first_blob_size_keeps_fixed_when_room(self):
        # The shrink must not fire when the fixed blob fits: with room
        # well above 100 KB the helper keeps FIRST_BLOB_SIZE, and with
        # exactly MIN_BLOB_SIZE (1 KB) of room beyond the reserve it
        # keeps that 1 KB rather than SKIPPING. The copy:
        # test_files_first_blob_size_shrinks_to_room above, the same
        # fake-dev shape, but room on both sides of the fixed size.
        import e2e_files  # noqa: PLC2701  (the script under test, next to this file)

        class FakeDev:
            """Answers `value()` for used; `total` is passed in."""

            def __init__(self, used):
                self.used = used

            def value(self, path, timeout=5):
                return self.used if path == '/sys/files/used' else None

        # Plenty of room (1048576 - 100000 - 65536 = 887040) keeps the
        # fixed 100 KB blob.
        self.assertEqual(e2e_files.first_blob_size(FakeDev(100000), 1048576),
                         e2e_files.FIRST_BLOB_SIZE)
        # Exactly BLOB_HEADROOM + 1 KB of room
        # (393216 - 310272 - 65536 = 17408) leaves MIN_BLOB_SIZE for the
        # blob itself: the minimum that still uploads, not a SKIP.
        self.assertEqual(e2e_files.first_blob_size(FakeDev(310272), 393216),
                         e2e_files.MIN_BLOB_SIZE)

    def test_files_first_blob_size_skips_without_room(self):
        # Below the minimum the helper returns None so test_files SKIPs
        # the blob checks with a line instead of uploading a blob the
        # reserve would refuse. A used/total read that misses is the
        # same unknown, not "no room": also None. The copy:
        # test_files_first_blob_size_shrinks_to_room above, the same
        # fake-dev shape.
        import e2e_files  # noqa: PLC2701  (the script under test, next to this file)

        class FakeDev:
            """Answers `value()` for used (None = the read misses)."""

            def __init__(self, used):
                self.used = used

            def value(self, path, timeout=5):
                return self.used if path == '/sys/files/used' else None

        # 512 bytes of room (393216 - 327168 - 65536) is under the
        # 1 KB minimum: None, not a 512-byte blob.
        self.assertIsNone(e2e_files.first_blob_size(FakeDev(327168), 393216))
        # A missed used read (get_tries exhausts) is unknown, not zero
        # room: None.
        self.assertIsNone(e2e_files.first_blob_size(FakeDev(None), 393216))
        # So is a missing total.
        self.assertIsNone(e2e_files.first_blob_size(FakeDev(0), None))

    def test_files_filler_size_leaves_128k_free(self):
        # The too-large check's filler leaves at most 128 KB free, so a
        # refused body stays below the 256 KB drain: on a ~1.9 MB
        # partition the filler is free - 128 KB, in pieces. The copy:
        # test_files_first_blob_size_shrinks_to_room above, but this case
        # drives filler_size directly, no fake dev needed.
        import e2e_files  # noqa: PLC2701  (the script under test, next to this file)

        self.assertEqual(e2e_files.filler_size(1966080), 1966080 - 128 * 1024)
        self.assertEqual(e2e_files.filler_size(200 * 1024), 72 * 1024)

    def test_files_filler_size_none_when_free_is_small(self):
        # Free at most 128 KB needs no filler: the refused free+1 is
        # drained already. The old 64 KB floor filled 64 KB on a
        # partition with 64 KB of free room beyond the 64 KB reserve,
        # and the filler itself was refused 413 (seen on gledopto-c with
        # leftovers). A missed free read (None) is unknown, not room.
        import e2e_files  # noqa: PLC2701  (the script under test, next to this file)

        self.assertEqual(e2e_files.filler_size(128 * 1024), 0)
        self.assertEqual(e2e_files.filler_size(64 * 1024), 0)
        self.assertEqual(e2e_files.filler_size(0), 0)
        self.assertEqual(e2e_files.filler_size(None), 0)
        self.assertEqual(e2e_files.filler_size(-1), 0)

if __name__ == '__main__':
    unittest.main()
