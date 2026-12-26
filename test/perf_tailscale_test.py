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
        # Copied from the per-leg loop in test/perf_tailscale.py:180-200.
        # Scenario: three rounds of six legs (raw/file/PUT x LAN/tunnel),
        # each leg measuring 110 KB/s (raw), 100 KB/s (file) or 40 KB/s
        # (PUT), while /sys/tailscale/status queueDropped rises from 10
        # before the run in +2/+0/+3 steps after each leg, to 40 after
        # the last leg and 40 again for the whole-run after read. Every
        # round line must carry the delta since the previous
        # queueDropped sample, e.g. 'raw tunnel 110 KB/s (+2 dropped)'.
        dropped = mock.Mock(side_effect=[10, 12, 12, 15, 17, 17, 20, 22,
                                         22, 25, 27, 27, 30, 32, 32, 35,
                                         37, 37, 40, 40])
        with mock.patch.object(perf_tailscale, 'request',
                               return_value=(200, b'')), \
             mock.patch.object(perf_tailscale, 'status_snapshot',
                               return_value=(1000, 900, None)), \
             mock.patch.object(perf_tailscale, 'queue_dropped', dropped), \
             mock.patch.object(perf_tailscale, 'raw_rate', return_value=110), \
             mock.patch.object(perf_tailscale, 'file_rate', return_value=100), \
             mock.patch.object(perf_tailscale, 'put_rate', return_value=40), \
             mock.patch.object(perf_tailscale, 'ping', return_value=None):
            out = io.StringIO()
            with contextlib.redirect_stdout(out):
                rc = perf_tailscale.main(['http://lan', 'http://tunnel',
                                          '--rounds', '3', '--seconds', '1'])
        self.assertEqual(rc, 0)
        lines = out.getvalue().splitlines()
        self.assertIn('before: queueDropped=10 heap/minHeap/psram=(1000, 900, None)',
                      lines)
        self.assertIn('after: queueDropped=40 (delta 30) '
                      'heap/minHeap/psram=(1000, 900, None)', lines)
        # 1 before + 18 legs + 1 after, tunnel first on every read.
        self.assertEqual(dropped.call_count, 20)
        for call in dropped.call_args_list:
            self.assertEqual(call.args, (['http://tunnel', 'http://lan'],))
        # Each leg's delta against the previous sample (before=10, then
        # 12, 12, 15, ...): zeros included, so a leg with no drops is
        # still attributed rather than left silent.
        expected = ['(+2 dropped)', '(+0 dropped)', '(+3 dropped)'] * 6
        deltas = []
        for line in lines:
            if line.startswith('round '):
                for entry in line.partition(': ')[2].split('  '):
                    self.assertIn('dropped)', entry, entry)
                    deltas.append(entry[entry.index('(+'):])
        self.assertEqual(deltas, expected)
        # The rates themselves are unchanged by the dropped suffix.
        round1 = next(line for line in lines if line.startswith('round 1'))
        self.assertIn('raw LAN 110 KB/s (+2 dropped)', round1.partition(': ')[2])
        self.assertIn('file tunnel 100 KB/s (+2 dropped)',
                      round1.partition(': ')[2])
        self.assertIn('PUT LAN 40 KB/s (+0 dropped)', round1.partition(': ')[2])
        self.assertIn('PUT tunnel 40 KB/s (+3 dropped)',
                      round1.partition(': ')[2])
        self.assertIn('median PUT LAN: 40 KB/s', lines)
        self.assertIn('median PUT tunnel: 40 KB/s', lines)


    def test_per_leg_dropped_failed_and_unreadable(self):
        # Copied from the per-leg loop in test/perf_tailscale.py:180-200.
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
                                            14, 14, 14, 14, 14, 14, 14, 14, 14,
                                            14, 14, 14]), \
             mock.patch.object(perf_tailscale, 'raw_rate', raw_rate), \
             mock.patch.object(perf_tailscale, 'file_rate', return_value=100), \
             mock.patch.object(perf_tailscale, 'put_rate', return_value=40), \
             mock.patch.object(perf_tailscale, 'ping', return_value=None):
            out = io.StringIO()
            with contextlib.redirect_stdout(out):
                rc = perf_tailscale.main(['http://lan', 'http://tunnel',
                                          '--rounds', '3', '--seconds', '1'])
        self.assertEqual(rc, 0)
        round1 = next(line for line in out.getvalue().splitlines()
                      if line.startswith('round 1')).partition(': ')[2]
        self.assertIn("raw LAN FAILED RuntimeError('boom') (+1 dropped)", round1)
        self.assertIn('raw tunnel 110 KB/s (? dropped)', round1)
        self.assertIn('file LAN 100 KB/s (+3 dropped)', round1)
        self.assertIn('PUT LAN 40 KB/s (+0 dropped)', round1)
        # The failed leg still counted a rate-free entry, the run went on
        # through all rounds, and the whole-run delta is from before=10.
        self.assertEqual(len(calls), 6)  # 2 raw legs a round, first raised
        self.assertIn('after: queueDropped=14 (delta 4)',
                      out.getvalue())


class SeedPut(unittest.TestCase):
    def test_seed_put_rate_printed(self):
        # The seed upload takes exactly 2.0 s of monotonic time
        # (1000.0 -> 1002.0), so 256 KiB / 2 s = 131 KB/s, printed before
        # the rounds; the mocked leg rates never call monotonic.
        with mock.patch.object(perf_tailscale, 'request',
                                return_value=(200, b'')), \
              mock.patch.object(perf_tailscale, 'status_snapshot',
                                return_value=(1000, 900, None)), \
              mock.patch.object(perf_tailscale, 'queue_dropped',
                                return_value=10), \
              mock.patch.object(perf_tailscale, 'raw_rate', return_value=110), \
              mock.patch.object(perf_tailscale, 'file_rate', return_value=100), \
              mock.patch.object(perf_tailscale, 'put_rate', return_value=40), \
              mock.patch.object(perf_tailscale, 'ping', return_value=None), \
              mock.patch.object(perf_tailscale.time, 'monotonic',
                                side_effect=[1000.0, 1002.0]):
            out = io.StringIO()
            with contextlib.redirect_stdout(out):
                rc = perf_tailscale.main(['http://lan', 'http://tunnel',
                                           '--rounds', '3', '--seconds', '1'])
        self.assertEqual(rc, 0)
        lines = out.getvalue().splitlines()
        self.assertIn('seed PUT 131 KB/s', lines)
        self.assertLess(lines.index('seed PUT 131 KB/s'),
                        next(i for i, line in enumerate(lines)
                             if line.startswith('round ')))
        self.assertIn('median PUT LAN: 40 KB/s', lines)
        self.assertIn('median PUT tunnel: 40 KB/s', lines)

    def test_seed_put_failure_returns_1_without_rate(self):
        # HTTP != 200 on the seed upload: the failure return is kept, no
        # seed rate is printed, and no round runs.
        with mock.patch.object(perf_tailscale, 'request',
                                side_effect=[(500, b''), (200, b'')]), \
              mock.patch.object(perf_tailscale, 'status_snapshot',
                                return_value=(1000, 900, None)), \
              mock.patch.object(perf_tailscale, 'queue_dropped',
                                return_value=10):
            out = io.StringIO()
            with contextlib.redirect_stdout(out):
                rc = perf_tailscale.main(['http://lan', 'http://tunnel',
                                           '--rounds', '3', '--seconds', '1'])
        self.assertEqual(rc, 1)
        lines = out.getvalue().splitlines()
        self.assertIn('upload failed: HTTP 500', lines)
        self.assertFalse(any('seed PUT' in line for line in lines))
        self.assertFalse(any(line.startswith('round ') for line in lines))


class DegradedVisit(unittest.TestCase):
    def run_main(self, raw_rate, file_rate, put_rate, ping_lines):
        with mock.patch.object(perf_tailscale, 'request',
                               return_value=(200, b'')), \
             mock.patch.object(perf_tailscale, 'status_snapshot',
                               return_value=(1000, 900, None)), \
             mock.patch.object(perf_tailscale, 'queue_dropped',
                               return_value=10), \
             mock.patch.object(perf_tailscale, 'raw_rate', raw_rate), \
             mock.patch.object(perf_tailscale, 'file_rate', file_rate), \
             mock.patch.object(perf_tailscale, 'put_rate', put_rate), \
             mock.patch.object(perf_tailscale, 'ping',
                               side_effect=ping_lines):
            out = io.StringIO()
            with contextlib.redirect_stdout(out):
                rc = perf_tailscale.main(['http://lan', 'http://tunnel',
                                          '--rounds', '3', '--seconds', '1'])
        self.assertEqual(rc, 0)
        return out.getvalue().splitlines()

    def test_lan_median_below_tunnel_is_degraded(self):
        # B2-shaped round set: raw LAN collapses to 281 while raw tunnel
        # stays at 550 (281 < 60% of 550), the other legs stay clean and
        # ping is clean, so only the LAN/tunnel ratio can flag the visit.
        def raw_rate(host, seconds):
            return 281 if host == 'lan' else 550

        lines = self.run_main(raw_rate, lambda url, seconds: 255,
                              lambda url, seconds: 40,
                              ['rtt min/avg/max/mdev = 1.0/12.0/30.0/5.0 ms',
                               'rtt min/avg/max/mdev = 5.0/20.0/40.0/8.0 ms'])
        self.assertIn('median raw LAN: 281 KB/s', lines)
        self.assertIn('median raw tunnel: 550 KB/s', lines)
        degraded = [line for line in lines if line.startswith('degraded:')]
        self.assertEqual(len(degraded), 1)
        self.assertIn('raw LAN', degraded[0])
        self.assertIn('raw tunnel', degraded[0])

    def test_ping_lan_avg_over_100ms_is_degraded(self):
        # Rates clean on both legs; only ping LAN avg (123.4 ms) exceeds
        # 100 ms, so only the ping check can flag the visit.
        lines = self.run_main(lambda host, seconds: 550,
                              lambda url, seconds: 255,
                              lambda url, seconds: 40,
                              ['rtt min/avg/max/mdev = 1.0/123.4/200.0/50.0 ms',
                               'rtt min/avg/max/mdev = 5.0/20.0/40.0/8.0 ms'])
        degraded = [line for line in lines if line.startswith('degraded:')]
        self.assertEqual(len(degraded), 1)
        self.assertIn('ping LAN avg 123.4 ms', degraded[0])

    def test_clean_run_is_not_degraded(self):
        # Equal LAN/tunnel medians and a fast ping: no degraded note.
        lines = self.run_main(lambda host, seconds: 550,
                              lambda url, seconds: 255,
                              lambda url, seconds: 40,
                              ['rtt min/avg/max/mdev = 1.0/12.0/30.0/5.0 ms',
                               'rtt min/avg/max/mdev = 5.0/20.0/40.0/8.0 ms'])
        self.assertFalse(any('degraded' in line for line in lines))


if __name__ == '__main__':
    unittest.main()
