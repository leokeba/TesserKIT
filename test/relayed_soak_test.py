#!/usr/bin/env python3
"""Host cases for test/relayed_soak.py: no board.

  python3 test/relayed_soak_test.py [-v]
"""
import os
import sys
import unittest

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
import relayed_soak  # noqa: E402


class PingStats(unittest.TestCase):
    def test_ping_stats_from_per_packet_lines(self):
        # Scenario: canned `ping -i 0.2` output without -q, as the soak
        # records it. Eleven packets transmitted, ten replies, one lost
        # (9.1% loss), reply times 200.0, 205.0, 210.0, 215.0, 219.6,
        # 220.0, 225.0, 230.0, 240.0, 260.0 ms. The summary line's
        # min/avg/max/mdev (200.0/219.6/260.0/18.2 ms) agrees with the
        # per-packet lines. parse_ping_stats must derive median 219.8 ms,
        # p95 260.0 ms, max 260.0 ms and 9.1% loss from the per-packet
        # lines, not just copy the summary.
        output = (
            'PING 100.64.0.1 (100.64.0.1) 56(84) bytes of data.\n'
            '64 bytes from 100.64.0.1: icmp_seq=1 ttl=64 time=200.0 ms\n'
            '64 bytes from 100.64.0.1: icmp_seq=2 ttl=64 time=205.0 ms\n'
            '64 bytes from 100.64.0.1: icmp_seq=3 ttl=64 time=210.0 ms\n'
            '64 bytes from 100.64.0.1: icmp_seq=4 ttl=64 time=215.0 ms\n'
            '64 bytes from 100.64.0.1: icmp_seq=5 ttl=64 time=219.6 ms\n'
            '64 bytes from 100.64.0.1: icmp_seq=6 ttl=64 time=220.0 ms\n'
            '64 bytes from 100.64.0.1: icmp_seq=7 ttl=64 time=225.0 ms\n'
            '64 bytes from 100.64.0.1: icmp_seq=8 ttl=64 time=230.0 ms\n'
            '64 bytes from 100.64.0.1: icmp_seq=9 ttl=64 time=240.0 ms\n'
            '64 bytes from 100.64.0.1: icmp_seq=10 ttl=64 time=260.0 ms\n'
            '\n'
            '--- 100.64.0.1 ping statistics ---\n'
            '11 packets transmitted, 10 received, 9.1% packet loss, time 2000ms\n'
            'rtt min/avg/max/mdev = 200.0/219.6/260.0/18.2 ms\n'
        )
        stats = relayed_soak.parse_ping_stats(output)
        self.assertEqual(stats, {
            'median': 219.8, 'p95': 260.0, 'max': 260.0, 'loss': 9.1,
            'received': 10})
        self.assertEqual(
            relayed_soak.format_ping_stats(stats),
            'ping: median 219.8 ms p95 260.0 ms max 260.0 ms loss 9.1%')


    def test_ping_stats_from_summary_line_only(self):
        # Scenario: canned `ping -q` output, as the 2026-12-25 soak
        # recorded it: no per-packet time= lines, only the statistics
        # block. Eleven packets transmitted, ten received (9.1% loss),
        # rtt min/avg/max/mdev = 200.0/219.6/260.0/18.2 ms. With no
        # distribution available, parse_ping_stats must fall back to
        # the summary: median = avg 219.6, max = 260.0, p95 = max
        # (the summary's worst case, the only defensible bound), and
        # loss 9.1, and format_ping_stats must print the same line
        # shape as the per-packet case.
        output = (
            'PING 100.64.0.1 (100.64.0.1) 56(84) bytes of data.\n'
            '\n'
            '--- 100.64.0.1 ping statistics ---\n'
            '11 packets transmitted, 10 received, 9.1% packet loss, time 2000ms\n'
            'rtt min/avg/max/mdev = 200.0/219.6/260.0/18.2 ms\n'
        )
        stats = relayed_soak.parse_ping_stats(output)
        self.assertEqual(stats, {
            'median': 219.6, 'p95': 260.0, 'max': 260.0, 'loss': 9.1,
            'received': 10})
        self.assertEqual(
            relayed_soak.format_ping_stats(stats),
            'ping: median 219.6 ms p95 260.0 ms max 260.0 ms loss 9.1%')


if __name__ == '__main__':
    unittest.main()
