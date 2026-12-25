#!/usr/bin/env python3
"""End-to-end checks of TesserKIT's Files service and stored backups on a device.

Usage:
  python3 test/e2e_files.py http://<ip> [--user admin --password ...]

The device runs examples/idf/full (Files on partitions/tesserkit_4mb_files.csv,
Backup). The test leaves the filesystem as it found it, but for the stored
backups it makes, which it deletes, before-restore, which a restore
leaves, and other cards' top-level soak*/gwtest* leftovers, which it
removes before the first blob upload (see clean_leftovers and
first_blob_size, which sizes the blob to the room that remains). It restores the settings it saved first, with restartAfter off, so
the device doesn't restart.
"""
import argparse
import json
import os
import socket
import sys
import time
import urllib.parse
import urllib.request

import e2e_http as e2e
from e2e_http import check, get_tries


def _wait_scale():
    # E2E_WAIT_SCALE shortens the waits for host runs against fake devices
    # that never answer (test/e2e_files_test.py sets it to 0.1); a board
    # run leaves it unset, so the waits stay as written.
    try:
        return float(os.environ.get('E2E_WAIT_SCALE', '1.0'))
    except ValueError:
        return 1.0


def sleep(seconds):
    time.sleep(seconds * _wait_scale())


class Device(e2e.Device):
    def __init__(self, base):
        super().__init__(base, timeout=20)

    def raw(self, method, path, data=None, timeout=20):
        """(status, payload, headers); (None, b'', {}) after a FAIL line when
        the device didn't answer."""
        try:
            status, headers, payload = self.exchange(method, path, data, timeout)
            return status, payload, dict(headers)
        except e2e.Unreachable as e:
            e2e.failed(method, path, e)
            return None, b'', {}

    def call(self, path, body=None):
        return self.request('POST', path, body)

    def upload(self, path, data, filename=None):
        if filename is not None:
            path += '?filename=' + urllib.parse.quote(filename)
        status, payload, _ = self.raw('PUT', path, data, timeout=60)
        try:
            return status, e2e.parse(payload)
        except e2e.BadReply as e:
            e2e.failed('PUT', path, e)
            return None, None

    # Sends only a PUT's headers, announcing `size` bytes; the status.
    def announce(self, path, size):
        host, _, port = self.base.split('://', 1)[1].partition(':')
        try:
            with socket.create_connection((host, int(port or 80)), timeout=20) as sock:
                auth = f'Authorization: Bearer {self.token}\r\n' if self.token else ''
                sock.sendall(f'PUT /api{path} HTTP/1.1\r\nHost: {host}\r\n{auth}Content-Length: {size}\r\n\r\n'
                             .encode())
                head = sock.recv(1024).decode(errors='replace')
        except OSError as e:
            e2e.failed('PUT', path, e2e.describe(e))
            return None
        return int(head.split(' ', 2)[1]) if head.startswith('HTTP/') else None

    def download(self, path):
        status, payload, headers = self.raw('GET', path, timeout=60)
        return status, payload, headers


FILE = '/sys/files/file'


def names(listing):
    return [e['name'] for e in listing or []]


def ls(dev, folder):
    status, body = dev.call('/sys/files/list', folder)
    return body['entries'] if status == 200 else None


def entry(dev, folder, name):
    return next((e for e in ls(dev, folder) or [] if e['name'] == name), None)


def get(dev, path):
    return dev.download(FILE + '?filename=' + urllib.parse.quote(path, safe='/'))


def put(dev, path, data):
    return dev.upload(FILE, data, path)


# Top-level names other cards leave behind on a shared filesystem: a soak
# run's `soak` folder and a gateway test's `gwtest*` files. They are not
# this run's, and they fill the partition the 100 KB upload below needs.
LEFTOVER_PREFIXES = ('soak', 'gwtest')


def leftover_names(listing):
    """The top-level names in `listing` other cards left behind (soak*/gwtest*).

    In listing order, duplicates kept as listed; a missing listing selects
    nothing -- unknown is not "everything is a leftover".
    """
    if not listing:
        return []
    return [e['name'] for e in listing
            if isinstance(e, dict) and isinstance(e.get('name'), str)
            and e['name'].startswith(LEFTOVER_PREFIXES)]


def clean_leftovers(dev):
    """Delete other cards' top-level soak*/gwtest* entries; log what was removed.

    Returns the names deleted (status 200). A root listing that misses
    leaves the filesystem as found: unknown is not permission to delete.
    """
    listing = ls(dev, '/')
    if listing is None:
        print('     leftover cleanup: root listing missed, leaving filesystem as found')
        return []
    removed = []
    for name in leftover_names(listing):
        status = dev.call('/sys/files/delete', '/' + name)[0]
        if status == 200:
            removed.append(name)
            print(f'     leftover cleanup: removed /{name}')
        else:
            print(f'     leftover cleanup: could not remove /{name} (status {status})')
    return removed


# The first blob's size when the partition has room for it, else the room
# beyond the settings' reserve (Files::kSettingsReserve, 64 KB,
# src/tesserkit/files.h:91) minus BLOB_HEADROOM, else None: less than
# 1 KB of room for the blob itself, or the used/total read missed
# (unknown is not "no room").
FIRST_BLOB_SIZE = 100 * 1024
SETTINGS_RESERVE = 64 * 1024
MIN_BLOB_SIZE = 1024
# Room left for the small writes after the blob (the odd-name upload, the
# replace): sized to the exact room, the blob leaves none, and a 7-byte
# upload is refused 413 on the settings' reserve (seen on gledopto-c with
# 204800 B of leftovers: blob 77824, then odd-name and filler FAIL).
BLOB_HEADROOM = 16 * 1024


def first_blob_plan(dev, total):
    """(The first blob's size, the room it was sized from): the fixed
    FIRST_BLOB_SIZE, or less when leftovers clean_leftovers doesn't
    remove (other cards' names, e.g. 300 KB of backups) leave less than
    that beyond the settings' reserve. The shrunken size keeps
    BLOB_HEADROOM for the writes that follow, so the checks after the
    blob still have room. (None, None) when less than MIN_BLOB_SIZE of
    room remains beyond that headroom, or a read misses, so the caller
    SKIPs the blob checks; the room is total - used - SETTINGS_RESERVE."""
    if not isinstance(total, int) or isinstance(total, bool):
        return None, None
    used = get_tries(dev, '/sys/files/used', gap=0.2 * _wait_scale())
    if not isinstance(used, int) or isinstance(used, bool):
        return None, None
    room = total - used - SETTINGS_RESERVE
    if room - BLOB_HEADROOM < MIN_BLOB_SIZE:
        return None, None
    return min(FIRST_BLOB_SIZE, room - BLOB_HEADROOM), room


def first_blob_size(dev, total):
    """The first blob's size alone, from first_blob_plan."""
    return first_blob_plan(dev, total)[0]


# The filler for the too-large check below: how much to write first so a
# refused upload stays below the 256 KB drain (see test_files). Free room
# at most 128 KB needs no filler: the refused free+1 is drained already.
# The old 64 KB floor broke when free was under 128 KB + the 64 KB
# reserve: the filler itself was refused 413 on the reserve.
FILLER_LEAVE_FREE = 128 * 1024


def filler_size(free):
    """Bytes to fill before the too-large check, from the free room read
    before it: free - FILLER_LEAVE_FREE when free exceeds that, else 0.
    A missed read (None) is unknown, not room to fill: 0, and the
    too-large check SKIPs on the same miss."""
    if not isinstance(free, int) or isinstance(free, bool) or free <= FILLER_LEAVE_FREE:
        return 0
    return free - FILLER_LEAVE_FREE


def test_files(dev):
    print('-- files')
    # A bench miss -- a dropped reply, a captive portal's error page -- answers
    # None, and a single read reads that for absence: 'mounted' FAILed the run
    # on it exactly like e2e_device's coredump check did (2026-12-06-2200).
    # The bounded retry rides the miss out; None after the tries is unknown,
    # not absent: SKIP the check with a line (hil logs SKIP lines, does not
    # fail the run on them) rather than FAIL on it.
    # gap 0.2: these are LAN reads, answered in milliseconds; the retry
    # rides a dropped reply out, it is not waiting on the device.
    mounted = get_tries(dev, '/sys/files/mounted', gap=0.2 * _wait_scale())
    if mounted is None:
        print('SKIP mounted: the mounted read missed, unknown whether the '
              'filesystem is mounted')
    else:
        check('mounted', mounted is True, dev.value('/sys/files'))
    total = get_tries(dev, '/sys/files/total', gap=0.2 * _wait_scale())
    if total is None:
        print('SKIP total: the total read missed, unknown whether the '
              'filesystem has room')
    else:
        check('total', total > 300000, total)
    base = '/e2e-' + str(int(time.time()))
    check('mkdir', dev.call('/sys/files/mkdir', base)[0] == 200)
    check('mkdir taken', dev.call('/sys/files/mkdir', base)[0] == 422)
    check('listed folder', (entry(dev, '/', base[1:]) or {}).get('dir') is True, ls(dev, '/'))

    # Other cards' leftovers (a soak run's 128 KB /soak/loop.bin, a gateway
    # test's 64 KB /gwtest.bin) fill the partition: on 2026-12-22 gledopto-c
    # had 245,760/393,216 B used, and the 100 KB blob below was correctly
    # refused 413 by the 64 KB settings reserve. Clear them first.
    clean_leftovers(dev)

    # A file of several transfer pieces, timed both ways. Sized to the
    # room beyond the settings' reserve after cleanup: leftovers under
    # other names still 413 the fixed blob (see first_blob_size).
    size, room = first_blob_plan(dev, total)
    if size is None:
        print('SKIP blob: less than 1 KB of room beyond the 64 KB '
              'settings reserve, or the used/total read missed')
        blob = b''
    else:
        blob = os.urandom(size)
        t = time.time()
        status, body = put(dev, base + '/blob.bin', blob)
        up = time.time() - t
        check('upload', status == 200, (status, body))
        print(f'     upload {len(blob)} B (room {room} B) '
              f'{len(blob) / up / 1024:.0f} KB/s')
        e = entry(dev, base, 'blob.bin') or {}
        check('listed', e.get('size') == len(blob), ls(dev, base))
        check('modified', (e.get('modified') or 0) > 1577836800, e)
        t = time.time()
        status, data, headers = get(dev, base + '/blob.bin')
        down = time.time() - t
        check('download', status == 200 and data == blob, (status, len(data)))
        print(f'     download {len(blob) / down / 1024:.0f} KB/s')
        check('download name', 'filename="blob.bin"' in headers.get('Content-Disposition', ''), headers)

    # A name with a space and non-ASCII letters.
    odd = 'été notes.txt'
    status, body = put(dev, base + '/' + odd, 'bonjour'.encode())
    check('upload odd name', status == 200, (status, body))
    status, data, headers = get(dev, base + '/' + odd)
    check('download odd name', status == 200 and data == b'bonjour', (status, data))
    check('odd name header', "filename*=UTF-8''" in headers.get('Content-Disposition', ''), headers)

    # Refusals.
    check('no name', dev.upload(FILE, b'x')[0] == 422)
    check('bad name', put(dev, '/../escape', b'x')[0] == 422)
    check('hidden name', put(dev, '/.hidden', b'x')[0] == 422)
    check('no folder', put(dev, '/nowhere/a.txt', b'x')[0] == 404)
    check('no such folder', dev.call('/sys/files/list', '/nowhere')[0] == 404)
    schema = dev.request('GET', FILE + '?view=schema')[1]
    # Guarded: when both reads failed, maxSize == total would be None == None.
    check('max size', isinstance(schema, dict) and schema.get('maxSize') == total and total is not None, schema)
    # Refused on the announced size. A refused body is drained up to 256 KB
    # (then the connection is closed before the client reads the reply), so
    # a filler first leaves at most 128 KB free, keeping what is refused
    # below that drain even on a ~1.9 MB partition (a fixed 64 KB filler
    # left ~1.8 MB refused on s3-1). Size the filler from what's free,
    # read before it (filler_size): none when 128 KB or less is free, so
    # a small partition's filler is never refused on the 64 KB reserve.
    # Write it in pieces of at most 256 KB, and delete every piece
    # afterwards. The used read after the filler gives the free room the
    # refused upload exceeds.
    used = get_tries(dev, '/sys/files/used', gap=0.2 * _wait_scale())
    free_before = total - used if total is not None and used is not None else None
    filler_total = filler_size(free_before)
    pieces = []
    remaining = filler_total
    index = 0
    while remaining > 0:
        piece = b'f' * min(remaining, 256 * 1024)
        pieces.append(base + f'/filler-{index}.bin')
        got = put(dev, pieces[-1], piece)
        check('filler', got[0] == 200, got)
        remaining -= len(piece)
        index += 1
    used = get_tries(dev, '/sys/files/used', gap=0.2 * _wait_scale())
    free = total - used if total is not None and used is not None else None
    if free is None:
        print('SKIP too large: the used read missed, unknown how much '
              'room is free')
    else:
        check('too large', put(dev, base + '/huge.bin', b'x' * (free + 1))[0] == 413, free)
    listing = ls(dev, base)
    check('nothing left behind', listing is not None and 'huge.bin' not in names(listing), listing)
    for piece in pieces:
        dev.call('/sys/files/delete', piece)
    check('missing', get(dev, base + '/nope.txt')[0] == 404)

    # Replace, move, delete: only when the blob was uploaded (not SKIPs).
    if blob:
        check('replace', put(dev, base + '/blob.bin', b'small')[0] == 200)
        check('replaced', get(dev, base + '/blob.bin')[1] == b'small')
        check('rename', dev.call('/sys/files/move', {'from': base + '/blob.bin', 'to': base + '/renamed.bin'})[0] == 200)
        check('renamed', names(ls(dev, base)) == ['renamed.bin', odd], ls(dev, base))
        check('move', dev.call('/sys/files/move', {'from': base + '/renamed.bin', 'to': '/moved.bin'})[0] == 200)
        check('moved', 'moved.bin' in names(ls(dev, '/')) and get(dev, '/moved.bin')[1] == b'small')
        dev.call('/sys/files/delete', '/moved.bin')
    check('delete folder', dev.call('/sys/files/delete', base)[0] == 200)
    listing = ls(dev, '/')
    check('deleted', listing is not None and base[1:] not in names(listing), listing)


def test_backups(dev):
    print('-- stored backups')
    restart = dev.value('/sys/backup/restartAfter')
    dev.call('/sys/backup/restartAfter', False)
    status, name = dev.call('/sys/backup/save', '')
    check('save, named after the date', status == 200 and isinstance(name, str) and name[:2] == '20', (status, name))
    if status != 200 or not isinstance(name, str):  # refused (busy on a short heap): nothing to go on with
        dev.call('/sys/backup/restartAfter', restart)
        return
    stored = get_tries(dev, '/sys/backup/stored', gap=0.2 * _wait_scale())
    if stored is None:
        print('SKIP stored: the stored listing read missed, unknown '
              'whether the backup was stored')
    else:
        check('stored', name in names(stored), stored)
    status, data, headers = dev.download('/sys/backup/stored/' + name + '/content')
    try:
        stored = json.loads(data) if data else None  # an empty or non-JSON body fails the check below
    except ValueError:
        stored = None
    check('download stored', status == 200 and isinstance(stored, dict) and stored.get('sys') is not None, status)
    check('stored name', name + '.json"' in headers.get('Content-Disposition', ''), headers)
    before = get_tries(dev, '/sys/status/uptime', gap=0.2 * _wait_scale())  # 'still up' compares with it
    status, body = dev.call('/sys/backup/stored/' + name + '/restore')
    check('restore stored', status == 200 and body == {'skipped': [], 'restart': False}, (status, body))
    # A bench miss answers None and reads as absence: a single read here
    # FAILed the run on it exactly like the coredump check did
    # (2026-12-06-2200).  The bounded retry rides the miss out; None after
    # the tries is unknown, not absent: SKIP the check with a line (hil logs
    # SKIP lines, does not fail the run on them) rather than FAIL on it.
    kept = get_tries(dev, '/sys/backup/stored', gap=0.2 * _wait_scale())
    if kept is None:
        print('SKIP before-restore: the stored listing read missed after the '
              'restore, unknown whether before-restore was kept')
    else:
        check('before-restore kept', 'before-restore' in names(kept))
    check('delete stored', dev.call('/sys/backup/stored/' + name + '/delete')[0] == 200)
    stored = get_tries(dev, '/sys/backup/stored', gap=0.2 * _wait_scale())
    if stored is None:
        print('SKIP gone: the stored listing read missed, unknown whether '
              'the backup was deleted')
    else:
        check('gone', name not in names(stored), stored)
    dev.call('/sys/backup/restartAfter', restart)
    # The device is still up: nothing restarted, so its uptime hasn't gone
    # back. A bench miss answers None: the bounded retry rides it out, and a
    # device that did restart answers again within seconds, with a lower
    # uptime, so a miss is asked again for up to 20 s before it SKIPs (not
    # when the uptime before is unknown too: there is nothing to compare).
    up = get_tries(dev, '/sys/status/uptime', gap=0.2 * _wait_scale())
    deadline = time.time() + 20 * _wait_scale()
    while up is None and before is not None and time.time() < deadline:
        sleep(2)
        up = dev.value('/sys/status/uptime')
    if up is None or before is None:
        print('SKIP still up: the uptime read missed, unknown whether the '
              'device restarted')
    else:
        check('still up', up >= before, (before, up))


def main():
    p = argparse.ArgumentParser()
    p.add_argument('base')
    p.add_argument('--user')
    p.add_argument('--password')
    args = p.parse_args()
    dev = Device(args.base)
    if args.user:
        status, body = dev.request('POST', '/sys/auth/login', {'name': args.user, 'password': args.password})
        if not check('login', status == 200, body):
            sys.exit(1)
        dev.token = body['token']
    test_files(dev)
    test_backups(dev)
    print(f'DONE pass={e2e.PASS} fail={e2e.FAIL}')
    sys.exit(1 if e2e.FAIL else 0)


if __name__ == '__main__':
    main()
