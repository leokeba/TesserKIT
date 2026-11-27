#!/usr/bin/env python3
"""Host cases for test/e2e_dmx.py against a device that isn't there or answers garbage: no board needed."""
import os
import subprocess
import sys
import unittest

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
from e2e_fakes import HTML_PAGE, Server, dead_url  # noqa: E402


class Scripts(unittest.TestCase):
    def run_script(self, *args, timeout=120):
        p = subprocess.run([sys.executable, os.path.join(HERE, args[0])] + list(args[1:]),
                           stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True, timeout=timeout)
        return p.returncode, p.stdout

    def assert_survives(self, rc, out, done=False):
        """Against a broken device the script ends without a traceback, with
        FAIL lines naming what broke; `done` when it must run to its summary."""
        self.assertNotIn('Traceback', out)
        self.assertTrue(any(line.startswith('FAIL ') for line in out.splitlines()), out)
        if done:
            self.assertIn('DONE pass=', out)  # it went on to the end
        self.assertNotEqual(rc, 0, out)

    def test_dmx_dead_address(self):
        rc, out = self.run_script('e2e_dmx.py', dead_url())
        self.assert_survives(rc, out)

    def test_dmx_html_replies(self):
        # A device whose HTTP server answers HTML on every route: the script
        # took the HTML strings for the counters and crashed indexing them.
        s = Server({}, HTML_PAGE)
        try:
            rc, out = self.run_script('e2e_dmx.py', s.url)
        finally:
            s.stop()
        self.assert_survives(rc, out)

    def test_dmx_closed_connections(self):
        s = Server({}, 'close')
        try:
            rc, out = self.run_script('e2e_dmx.py', s.url)
        finally:
            s.stop()
        self.assert_survives(rc, out)

if __name__ == '__main__':
    unittest.main()
