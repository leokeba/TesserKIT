#!/usr/bin/env python3
"""Host cases for test/e2e_files.py against a device that isn't there or answers garbage: no board needed."""
import os
import subprocess
import sys
import unittest

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
from e2e_fakes import GARBAGE, Server, dead_url  # noqa: E402


class Scripts(unittest.TestCase):
    def run_script(self, *args, timeout=120):
        p = subprocess.run([sys.executable, os.path.join(HERE, args[0])] + list(args[1:]),
                           stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True, timeout=timeout)
        return p.returncode, p.stdout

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
        s = Server({'/sys/backup/save': (200, 'application/json', b'"2026-11-27.json"')}, default=GARBAGE)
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

if __name__ == '__main__':
    unittest.main()
