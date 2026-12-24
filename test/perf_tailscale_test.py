#!/usr/bin/env python3
"""Host cases for test/perf_tailscale.py's per-leg dropped counts: no board.

  python3 test/perf_tailscale_test.py [-v]
"""
import contextlib
import io
import os
import sys
import unittest
from unittest import mock

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
import perf_tailscale  # noqa: E402


class PerLegDropped(unittest.TestCase):
    def test_per_leg_dropped_delta(self):
        # Copied from the per-leg loop in test/perf_tailscale.py:150-162.
        # Scenario: three rounds of four legs (raw/file x LAN/tunnel), each
        # leg measuring 110 KB/s (raw) or 100 KB/s (file), while
        # /sys/tailscale/status queueDropped rises from 10 before the run
        # to 12 after the first leg, stays 12, then rises to 15, 17, 17,
        # 20, 20, 22, 22, 25, 25, 28 and 28 after the last leg (the final
        # 28 is the whole-run after read). Every round line must carry the
        # delta since the previous queueDropped sample, e.g.
        # 'raw tunnel 110 KB/s (+2 dropped)'.
        dropped = mock.Mock(side_effect=[10, 12, 12, 15, 17, 17, 20, 20,
                                         22, 22, 25, 25, 28, 28])
        with mock.patch.object(perf_tailscale, 'request',
                               return_value=(200, b'')), \
             mock.patch.object(perf_tailscale, 'status_snapshot',
                               return_value=(1000, 900, None)), \
             mock.patch.object(perf_tailscale, 'queue_dropped', dropped), \
             mock.patch.object(perf_tailscale, 'raw_rate', return_value=110), \
             mock.patch.object(perf_tailscale, 'file_rate', return_value=100), \
             mock.patch.object(perf_tailscale, 'ping', return_value=None):
            out = io.StringIO()
            with contextlib.redirect_stdout(out):
                rc = perf_tailscale.main(['http://lan', 'http://tunnel',
                                          '--rounds', '3', '--seconds', '1'])
        self.assertEqual(rc, 0)
        lines = out.getvalue().splitlines()
        self.assertIn('before: queueDropped=10 heap/minHeap/psram=(1000, 900, None)',
                      lines)
        self.assertIn('after: queueDropped=28 (delta 18) '
                      'heap/minHeap/psram=(1000, 900, None)', lines)
        # 1 before + 12 legs + 1 after, tunnel first on every read.
        self.assertEqual(dropped.call_count, 14)
        for call in dropped.call_args_list:
            self.assertEqual(call.args, (['http://tunnel', 'http://lan'],))
        # Each leg's delta against the previous sample (before=10, then
        # 12, 12, 15, ...): zeros included, so a leg with no drops is
        # still attributed rather than left silent.
        expected = ['(+2 dropped)', '(+0 dropped)', '(+3 dropped)',
                    '(+2 dropped)', '(+0 dropped)', '(+3 dropped)',
                    '(+0 dropped)', '(+2 dropped)', '(+0 dropped)',
                    '(+3 dropped)', '(+0 dropped)', '(+3 dropped)']
        deltas = []
        for line in lines:
            if line.startswith('round '):
                for entry in line.partition(': ')[2].split('  '):
                    self.assertIn('dropped)', entry, entry)
                    deltas.append(entry[entry.index('(+'):])
        self.assertEqual(deltas, expected)
        # The rates themselves are unchanged by the dropped suffix.
        self.assertIn('raw LAN 110 KB/s (+2 dropped)',
                      lines[1].partition(': ')[2])
        self.assertIn('file tunnel 100 KB/s (+2 dropped)',
                      lines[1].partition(': ')[2])


    def test_per_leg_dropped_failed_and_unreadable(self):
        # Copied from the per-leg loop in test/perf_tailscale.py:150-162.
        # Scenario: the first leg (raw LAN) raises, the second leg's
        # queueDropped read answers nothing (None), and the third leg
        # brings the counter from 11 to 14. The failed leg still carries
        # its (+1 dropped) delta, the unreadable leg shows (? dropped),
        # and the third leg's delta spans from the last successful
        # sample (11), not from zero or from the failed read.
        calls = []

        def raw_rate(host, seconds):
            calls.append(host)
            if len(calls) == 1:
                raise RuntimeError('boom')
            return 110

        with mock.patch.object(perf_tailscale, 'request',
                               return_value=(200, b'')), \
             mock.patch.object(perf_tailscale, 'status_snapshot',
                               return_value=(1000, 900, None)), \
             mock.patch.object(perf_tailscale, 'queue_dropped',
                               side_effect=[10, 11, None, 14, 14, 14, 14, 14,
                                            14, 14, 14, 14, 14, 14]), \
             mock.patch.object(perf_tailscale, 'raw_rate', raw_rate), \
             mock.patch.object(perf_tailscale, 'file_rate', return_value=100), \
             mock.patch.object(perf_tailscale, 'ping', return_value=None):
            out = io.StringIO()
            with contextlib.redirect_stdout(out):
                rc = perf_tailscale.main(['http://lan', 'http://tunnel',
                                          '--rounds', '3', '--seconds', '1'])
        self.assertEqual(rc, 0)
        round1 = out.getvalue().splitlines()[1].partition(': ')[2]
        self.assertIn("raw LAN FAILED RuntimeError('boom') (+1 dropped)", round1)
        self.assertIn('raw tunnel 110 KB/s (? dropped)', round1)
        self.assertIn('file LAN 100 KB/s (+3 dropped)', round1)
        # The failed leg still counted a rate-free entry, the run went on
        # through all rounds, and the whole-run delta is from before=10.
        self.assertEqual(len(calls), 6)  # 2 raw legs a round, first raised
        self.assertIn('after: queueDropped=14 (delta 4)',
                      out.getvalue())


if __name__ == '__main__':
    unittest.main()
