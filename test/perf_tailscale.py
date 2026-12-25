#!/usr/bin/env python3
"""Speed test of the Tailscale tunnel against the LAN, on one device.

Usage:
  python3 test/perf_tailscale.py LAN_URL TUNNEL_URL [--rounds N] [--seconds S]

The device runs examples/idf/full built with -DPROFILE=psram -DTAILSCALE=y
-DTAILSCALE_PROBE=y: the probe sends zeros on TCP port 5001, so a raw
connection measures the tunnel itself, with no file server in the way.
Each round measures, 5 seconds each by default: raw TCP over the LAN,
raw TCP over the tunnel, a file GET over the LAN, a file GET over the
tunnel, a file PUT over the LAN and a file PUT over the tunnel,
starting on the other leg on alternate rounds. Then ping
over each. Prints every round with each leg's /sys/tailscale/status
queueDropped delta, the medians, the before/after queueDropped, and
/sys/status heap, minHeap and psram.
The 256 KB test file it uploads is deleted afterwards.
"""
import argparse
import json
import shutil
import socket
import statistics
import subprocess
import sys
import time
import urllib.parse
import urllib.request

PROBE_PORT = 5001
FILENAME = 'perf_tailscale.bin'
FILE_BYTES = 256 * 1024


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


def queue_dropped(urls):
    """queueDropped from /sys/tailscale/status, first URL that answers."""
    for url in urls:
        try:
            return get_json(url, '/sys/tailscale/status')['queueDropped']
        except Exception:
            continue
    return None


def raw_rate(host, seconds):
    """KB/s received from the probe on port 5001, for `seconds` seconds."""
    with socket.create_connection((host, PROBE_PORT), timeout=10) as conn:
        start = time.monotonic()
        total = 0
        while True:
            left = seconds - (time.monotonic() - start)
            if left <= 0:
                break
            conn.settimeout(left)
            try:
                chunk = conn.recv(65536)
            except socket.timeout:
                break
            if not chunk:
                break
            total += len(chunk)
    return total / (time.monotonic() - start) / 1000


def file_rate(url, seconds):
    """KB/s of repeated GETs of the uploaded file, for `seconds` seconds."""
    path = '/sys/files/file?filename=' + urllib.parse.quote(FILENAME)
    start = time.monotonic()
    total, errors = 0, 0
    while True:
        left = seconds - (time.monotonic() - start)
        if left <= 0:
            break
        try:
            _, payload = request(url, path, timeout=max(1.0, min(15.0, left)))
            total += len(payload)
        except Exception:
            errors += 1
    rate = total / (time.monotonic() - start) / 1000
    return (rate, errors) if errors else rate


def put_rate(url, seconds):
    """KB/s of repeated PUTs of the test file, for `seconds` seconds."""
    path = '/sys/files/file?filename=' + urllib.parse.quote(FILENAME)
    data = bytes(range(256)) * (FILE_BYTES // 256)
    start = time.monotonic()
    total, errors = 0, 0
    while True:
        left = seconds - (time.monotonic() - start)
        if left <= 0:
            break
        try:
            status, _ = request(url, path, data=data, method='PUT',
                                timeout=max(15.0, min(60.0, left)))
            if status == 200:
                total += len(data)
            else:
                errors += 1
        except Exception:
            errors += 1
    rate = total / (time.monotonic() - start) / 1000
    return (rate, errors) if errors else rate


def ping(host):
    """The min/avg/max line of `ping -c 15`, or None when unavailable."""
    if not shutil.which('ping'):
        return None
    out = subprocess.run(['ping', '-q', '-i', '0.2', '-c', '15', host],
                         capture_output=True, text=True, timeout=30).stdout
    for line in out.splitlines():
        if 'min/avg/max' in line:
            return line.strip()
    return None


def main(argv=None):
    ap = argparse.ArgumentParser(description=__doc__)
    ap.add_argument('lan_url')
    ap.add_argument('tunnel_url')
    ap.add_argument('--rounds', type=int, default=3)
    ap.add_argument('--seconds', type=int, default=5)
    args = ap.parse_args(argv)
    if args.rounds < 3 or args.seconds <= 0:
        ap.error('--rounds is at least 3 and --seconds is positive')
    lan, tunnel = args.lan_url, args.tunnel_url

    before_status = status_snapshot(tunnel) or status_snapshot(lan)
    before_dropped = queue_dropped([tunnel, lan])
    print(f'before: queueDropped={before_dropped} heap/minHeap/psram={before_status}')

    try:
        status, _ = request(lan, '/sys/files/file?filename=' + FILENAME,
                            data=bytes(range(256)) * (FILE_BYTES // 256),
                            method='PUT', timeout=60)
        if status != 200:
            print(f'upload failed: HTTP {status}')
            return 1
        legs = {'raw LAN': [], 'raw tunnel': [], 'file LAN': [], 'file tunnel': [],
                'PUT LAN': [], 'PUT tunnel': []}
        last_dropped = before_dropped
        for round_ in range(1, args.rounds + 1):
            order = [('raw LAN', lambda: raw_rate(host_of(lan), args.seconds)),
                     ('raw tunnel', lambda: raw_rate(host_of(tunnel), args.seconds)),
                     ('file LAN', lambda: file_rate(lan, args.seconds)),
                     ('file tunnel', lambda: file_rate(tunnel, args.seconds)),
                     ('PUT LAN', lambda: put_rate(lan, args.seconds)),
                     ('PUT tunnel', lambda: put_rate(tunnel, args.seconds))]
            if round_ % 2 == 0:
                order.reverse()
            results = []
            for name, measure in order:
                try:
                    rate = measure()
                    if isinstance(rate, tuple):
                        entry = f'{name} {rate[0]:.0f} KB/s ({rate[1]} errors)'
                        rate = rate[0]
                    else:
                        entry = f'{name} {rate:.0f} KB/s'
                    legs[name].append(rate)
                except Exception as e:
                    entry = f'{name} FAILED {e!r}'
                # A failed leg measured no rate, but the dropped read below
                # still attributes any drops during it to that leg.
                dropped = queue_dropped([tunnel, lan])
                if dropped is not None and last_dropped is not None:
                    entry += f' (+{dropped - last_dropped} dropped)'
                else:
                    entry += ' (? dropped)'
                if dropped is not None:
                    last_dropped = dropped
                results.append(entry)
            print(f'round {round_}: ' + '  '.join(results), flush=True)
    finally:
        try:
            status, _ = request(lan, '/sys/files/delete',
                                data=json.dumps(FILENAME).encode(),
                                method='POST', timeout=15)
            print(f'deleted {FILENAME}: HTTP {status}')
        except Exception as e:
            print(f'deleted {FILENAME}: FAILED {e!r}')

    for name in ('raw LAN', 'raw tunnel', 'file LAN', 'file tunnel',
                 'PUT LAN', 'PUT tunnel'):
        if legs[name]:
            print(f'median {name}: {statistics.median(legs[name]):.0f} KB/s')
    print(f'ping LAN: {ping(host_of(lan))}')
    print(f'ping tunnel: {ping(host_of(tunnel))}')
    after_dropped = queue_dropped([tunnel, lan])
    after_status = status_snapshot(tunnel) or status_snapshot(lan)
    print(f'after: queueDropped={after_dropped} (delta '
          f'{after_dropped - before_dropped if after_dropped is not None and before_dropped is not None else "?"}) '
          f'heap/minHeap/psram={after_status}')
    return 0


if __name__ == '__main__':
    sys.exit(main())
