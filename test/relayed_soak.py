#!/usr/bin/env python3
"""Relayed soak: tunnel file GETs with ping, after a disable/re-enable.

Usage:
  python3 test/relayed_soak.py TUNNEL_URL [--filename NAME]
      [--disable-seconds 60] [--soak-seconds 300] [--sample-seconds 10]

Disables Tailscale for a minute, re-enables it and waits until the
status reports relayed > 0, then spends the soak period doing file
GETs over the tunnel URL while ping runs without -q (so every reply's
time= line survives). Every sample interval prints queueDropped and
/sys/status heap/minHeap/psram. At the end it prints the ping
median/p95/max and packet loss parsed from the per-packet lines, and
the queueDropped delta over the whole run.
"""
import argparse
import json
import math
import re
import shutil
import statistics
import subprocess
import sys
import time
import urllib.parse
import urllib.request

TIME_RE = re.compile(r'time=([0-9]*\.?[0-9]+)\s*ms')
LOSS_RE = re.compile(
    r'(\d+) packets transmitted,\s*(\d+) received'
    r'(?:,\s*([0-9]*\.?[0-9]+)% packet loss)?')
SUMMARY_RE = re.compile(
    r'min/avg/max/mdev\s*=\s*([0-9]*\.?[0-9]+)/([0-9]*\.?[0-9]+)/'
    r'([0-9]*\.?[0-9]+)/([0-9]*\.?[0-9]+)')


def _percentile(sorted_values, fraction):
    """Nearest-rank percentile of an already sorted list."""
    if not sorted_values:
        return None
    rank = max(1, math.ceil(fraction * len(sorted_values)))
    return sorted_values[min(rank, len(sorted_values)) - 1]


def _loss_percent(output):
    match = LOSS_RE.search(output)
    if not match:
        return 0.0, None
    transmitted, received = int(match.group(1)), int(match.group(2))
    if match.group(3) is not None:
        return float(match.group(3)), received
    if transmitted:
        return round((1.0 - received / transmitted) * 100.0, 1), received
    return 0.0, received


def parse_ping_stats(output):
    """Median/p95/max RTT and packet loss from ping output.

    Per-packet `time=` lines give the RTT distribution. Without them
    (e.g. `ping -q`) the summary line is all that survives: median
    falls back to avg, and p95 to max, the only defensible bound from
    a summary. Returns None when neither is present. The result is a
    dict with keys median, p95, max, loss (percent) and received,
    all RTTs in ms rounded to one decimal.
    """
    times = [float(m) for m in TIME_RE.findall(output)]
    if not times:
        summary = SUMMARY_RE.search(output)
        if not summary:
            return None
        _min, avg, max_ms, _mdev = (float(m) for m in summary.groups())
        loss, received = _loss_percent(output)
        return {
            'median': round(avg, 1),
            'p95': round(max_ms, 1),
            'max': round(max_ms, 1),
            'loss': round(loss, 1),
            'received': received if received is not None else 0,
        }
    loss, received = _loss_percent(output)
    ordered = sorted(times)
    return {
        'median': round(statistics.median(times), 1),
        'p95': round(_percentile(ordered, 0.95), 1),
        'max': round(ordered[-1], 1),
        'loss': round(loss, 1),
        'received': received if received is not None else len(times),
    }


def format_ping_stats(stats):
    """One summary line for parse_ping_stats' result."""
    if not stats:
        return 'ping: unavailable'
    return (f"ping: median {stats['median']:.1f} ms "
            f"p95 {stats['p95']:.1f} ms max {stats['max']:.1f} ms "
            f"loss {stats['loss']:.1f}%")


def host_of(url):
    return urllib.parse.urlparse(url.rstrip('/')).hostname


def request(url, path, data=None, method='GET', timeout=15):
    req = urllib.request.Request(url.rstrip('/') + '/api' + path, data=data,
                                 method=method)
    with urllib.request.urlopen(req, timeout=timeout) as reply:
        return reply.status, reply.read()


def get_json(url, path, timeout=10):
    status, payload = request(url, path, timeout=timeout)
    if status != 200:
        raise RuntimeError(f'{path}: HTTP {status}')
    return json.loads(payload)


def status_snapshot(url):
    """(heap, minHeap, psram) from /sys/status, or None when unreadable."""
    try:
        st = get_json(url, '/sys/status')
        return st['heap'], st['minHeap'], st.get('psram')
    except Exception:
        return None


def queue_dropped(url):
    """queueDropped from /sys/tailscale/status, or None when unreadable."""
    try:
        return get_json(url, '/sys/tailscale/status')['queueDropped']
    except Exception:
        return None


def set_enabled(url, enabled):
    request(url, '/sys/tailscale/enabled', data=json.dumps(enabled).encode(),
            method='PUT', timeout=10)


def wait_relayed(url, timeout=120):
    """Wait until the status reports relayed > 0; return its value."""
    deadline = time.monotonic() + timeout
    while time.monotonic() < deadline:
        try:
            relayed = get_json(url, '/sys/tailscale/status')['relayed']
        except Exception:
            relayed = 0
        if relayed > 0:
            return relayed
        time.sleep(2)
    return 0


def main(argv=None):
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument('tunnel_url')
    ap.add_argument('--filename', default='relayed_soak.bin')
    ap.add_argument('--disable-seconds', type=int, default=60)
    ap.add_argument('--soak-seconds', type=int, default=300)
    ap.add_argument('--sample-seconds', type=int, default=10)
    ap.add_argument('--ping-interval', type=float, default=0.2)
    args = ap.parse_args(argv)
    if args.disable_seconds < 0 or args.soak_seconds <= 0 \
            or args.sample_seconds <= 0 or args.ping_interval <= 0:
        ap.error('--disable-seconds is non-negative, the rest positive')

    url = args.tunnel_url
    print(f'disabling Tailscale for {args.disable_seconds} s')
    set_enabled(url, False)
    time.sleep(args.disable_seconds)
    set_enabled(url, True)
    relayed = wait_relayed(url)
    if relayed <= 0:
        print('relayed did not become > 0 after re-enabling; aborting')
        return 1
    print(f'relayed = {relayed}')

    before_dropped = queue_dropped(url)
    print(f'before: queueDropped={before_dropped} '
          f'heap/minHeap/psram={status_snapshot(url)}')
    path = '/sys/files/file?filename=' + urllib.parse.quote(args.filename)
    ping = None
    if shutil.which('ping'):
        count = max(1, int(args.soak_seconds / args.ping_interval))
        ping = subprocess.Popen(
            ['ping', '-i', str(args.ping_interval), '-c', str(count),
             host_of(url)], stdout=subprocess.PIPE, text=True)
    start = time.monotonic()
    next_sample = start
    gets = errors = 0
    while time.monotonic() - start < args.soak_seconds:
        try:
            request(url, path, timeout=min(15.0, args.sample_seconds))
            gets += 1
        except Exception:
            errors += 1
        if time.monotonic() >= next_sample:
            print(f'sample t={int(time.monotonic() - start)}s '
                  f'queueDropped={queue_dropped(url)} '
                  f'heap/minHeap/psram={status_snapshot(url)}')
            next_sample += args.sample_seconds
    after_dropped = queue_dropped(url)
    delta = None if before_dropped is None or after_dropped is None \
        else after_dropped - before_dropped
    print(f'after: queueDropped={after_dropped} (delta {delta}) '
          f'heap/minHeap/psram={status_snapshot(url)}')
    print(f'file GETs: {gets} ok, {errors} failed')
    if ping is not None:
        try:
            ping_out = ping.communicate(timeout=args.soak_seconds + 30)[0]
        except subprocess.TimeoutExpired:
            ping.kill()
            ping_out = ping.communicate()[0]
        print(format_ping_stats(parse_ping_stats(ping_out)))
    return 0


if __name__ == '__main__':
    sys.exit(main())
