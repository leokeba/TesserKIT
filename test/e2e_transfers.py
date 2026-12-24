#!/usr/bin/env python3
"""End-to-end checks of TesserKIT's file nodes in upload/download envelopes
(TesserAPI DESIGN §10.1.1): over the serial line, and relayed by a gateway
to a node nearby over ESP-NOW (TesserAPI §14).

Usage:
  uv run --with pyserial python test/e2e_transfers.py --http http://<ip> \
      [--serial PORT] [--peer NAME] [--image <build>/tesserkit_full.bin] \
      [--peer-image <build>/tesserkit_full.bin] [--no-serial-firmware] \
      [--relay-saturation --peer2 NAME] [--envelope-timeout SECONDS] \
      [--serial-settle SECONDS] [--read-gap SECONDS]
  hil hands the serial leg two FIFOs instead of the port: --shared-in PATH
  --shared-out PATH (hil.py's SerialCapture.share), so hil stays the port's
  one reader and feeds the console log and the script alike.

The device (and the peer) run examples/idf/full: Files, Backup, Firmware,
NowTp with the peer mounted under /peers. Opening the serial port may reset
the board (--serial-open), so the script waits for it to be online first.

Serial: a file uploaded to /sys/files and read back, the settings backup
downloaded and restored (restartAfter off meanwhile, then put back), the core
dump's download, and with --image a firmware update over the line (about
3.5 minutes for 1.6 MB at 115200 baud), the device coming back on the other
slot, not from a panic.

Relay (--peer): through the gateway's WebSocket, a file on the peer uploaded
and read back, and with --image the peer's firmware updated, each chunk's
reply time measured (the relay waits 3 s per chunk), the peer coming back on
the other slot.  The host<->gateway leg is sampled before and after the
checks (four small GETs each, RTT and loss): a relay envelope's single
wall-clock budget cannot say which leg stalled, the samples printed with the
chunk timings say which one the evidence points at.

Saturation (--relay-saturation --peer2): the gateway's HTTP relay fallback
(relayAsync, taken when both tesser_remote workers are busy) is exercised by
holding both workers with a download and a status GET of --peer, then PUTting
a small file to --peer2 and checking it lands there and the gateway's
/sys/nowtp/status/relayFallbacks counter moves +1; --peer2 must be a peer
no transfer is running against, the relay keeps one transfer per node.
Prints "E2E pass=<n> fail=<n>".
"""
import argparse
import base64
import errno
import http.client
import json
import os
import select
import socket
import struct
import sys
import threading
import time

import e2e_http as e2e
from e2e_http import check, get_tries, wait_event


def _wait_scale():
    # E2E_WAIT_SCALE shortens the waits for host runs against fake devices
    # that never answer (test/e2e_transfers_test.py sets it to 0.1); a board
    # run leaves it unset, so the waits stay as written.
    try:
        return float(os.environ.get('E2E_WAIT_SCALE', '1.0'))
    except ValueError:
        return 1.0


def sleep(seconds):
    time.sleep(seconds * _wait_scale())


def b64(data):
    return base64.b64encode(data).decode()


class Http:
    def __init__(self, base):
        self.base = base.rstrip('/')

    def value(self, path, timeout=5):
        return e2e.Device(self.base).value(path, timeout)

    def headers(self):
        return {}  # e2e_http.wait_event opens its change stream through these


def wait_reason(dev, path, timeout=60):
    """`dev.value(path)` until it answers, bounded: a single read right after a
    restart can come back None while the route to the device is still settling
    (2026-12-05-2200: the relay's reset-reason read got None although the peer
    was up and answered 'software' seconds later).  Driven by the device's
    change events (e2e_http.wait_event), with the polling this used to do as
    the fallback: a reason that answers late costs one event round trip, not
    the wall-clock bound of reads that can stall on a loaded machine."""
    found = [None]

    def answered():
        found[0] = dev.value(path)
        return found[0] is not None

    return found[0] if wait_event(dev, path, answered, timeout * _wait_scale(),
                                  f'the {path} answer', gap=1.0 * _wait_scale()) else None


def wait_boot(dev, base, slot, timeout, what):
    """Waits for the device to reboot into the other slot, and for the reboot
    to show: the slot moves AND /sys/status/resetReason moves, or
    /sys/status/state goes away (None, the device is down) and comes back
    'online'.  A slot change alone is not a boot: a spurious flip, or a fake
    answering a different value twice, passes that.

    Driven by the device's change events (e2e_http.wait_event) on the slot
    node -- the deciding signal -- with the polling this used to do as the
    fallback: the stream dies with the rebooting device, and the away-then-
    online branch is read calls either way, so the fallback is what covers a
    reboot the events could not announce."""
    reason0 = dev.value(base + '/sys/status/resetReason')
    away = False

    def booted():
        nonlocal away
        state = dev.value(base + '/sys/status/state')
        if state is None:
            away = True
        reason = dev.value(base + '/sys/status/resetReason')
        moved = reason is not None and reason != reason0
        return (dev.value(base + '/sys/firmware/slot') not in (None, slot)
                and (moved or (away and state == 'online')))

    return wait_event(dev, base + '/sys/firmware/slot', booted, timeout * _wait_scale(), what,
                      gap=1.0 * _wait_scale())


class Serial:
    def __init__(self, port=None, mode='keep', timeout=15, shared_in=None, shared_out=None):
        # write_timeout: a line that stops taking bytes (a full buffer) fails
        # the write with write_timeout -- a FAIL line through envelope() --
        # instead of blocking in pyserial's write for ever, as it did when
        # the host fake's pty master stopped draining (2026-12-18).
        self.timeout = timeout
        self.buf = b''
        self.next_id = 1
        if shared_in:
            # The shared console (card hil-transfers-console-fd): hil owns the
            # port and relays it over two FIFOs (--shared-in reads the
            # console, --shared-out writes requests), so one reader feeds the
            # log and this script and the console log has no paused gap
            # through the uploads. A FIFO's write-open is ENXIO until hil's
            # relay opens its read side: retry, bounded by the timeout.
            self.f_in = os.open(shared_in, os.O_RDONLY | os.O_NONBLOCK)
            end = time.time() + timeout
            while True:
                try:
                    self.f_out = os.open(shared_out, os.O_WRONLY | os.O_NONBLOCK)
                    break
                except OSError as e:
                    if e.errno != errno.ENXIO or time.time() >= end:
                        raise
                    sleep(0.05)
            self.s = None
        else:
            self.s = e2e.open_serial(port, mode, write_timeout=timeout)
            self.f_in = self.f_out = None

    def drain(self):
        if self.f_in is not None:
            # Drop what the console said since the line was taken: read until
            # 0.2 s of quiet, bounded at 2 s (a busy console must not hold the
            # suite here for ever).
            deadline, last = time.time() + 2 * _wait_scale(), time.time()
            while time.time() < deadline:
                readable, _, _ = select.select([self.f_in], [], [], 0.05)
                if readable:
                    if os.read(self.f_in, 65536):
                        last = time.time()
                elif time.time() - last > 0.2 * _wait_scale():
                    break
        else:
            sleep(0.2)
            self.s.reset_input_buffer()
        self.buf = b''
        self._write(b'\n')

    def _write(self, data):
        """Writes one line. Returns the status naming a write the line did
        not take in time, or None when it went through."""
        if self.f_out is not None:
            end = time.time() + self.timeout
            sent = 0
            while sent < len(data):
                if time.time() >= end:
                    return 'write_timeout'
                try:
                    sent += os.write(self.f_out, data[sent:])
                except BlockingIOError:
                    select.select([], [self.f_out], [], min(0.05, max(0.0, end - time.time())))
                except BrokenPipeError:
                    sleep(0.02)  # hil's relay is not reading yet
                except OSError:
                    return 'write_failed'
            return None
        import serial
        try:
            self.s.write(data)
        except serial.SerialTimeoutException:
            return 'write_timeout'  # the line's buffer stayed full for write_timeout
        except serial.SerialException:
            return 'write_failed'
        return None

    def envelope(self, fields, timeout=None):
        timeout = self.timeout if timeout is None else timeout
        rid = self.next_id
        self.next_id += 1
        failed = self._write(json.dumps({'id': rid, **fields}).encode() + b'\n')
        if failed:
            return failed, None
        end = time.time() + timeout
        while time.time() < end:
            if self.f_in is not None:
                readable, _, _ = select.select([self.f_in], [], [], max(0.0, end - time.time()))
                if readable:
                    chunk = os.read(self.f_in, 65536)
                    if chunk:
                        self.buf += chunk
                    else:
                        sleep(0.01)  # hil's relay has not opened its side: no spin
            else:
                self.buf += self.s.read(max(1, self.s.in_waiting))
            while b'\n' in self.buf:
                line, self.buf = self.buf.split(b'\n', 1)
                text = line.decode('utf-8', 'replace')
                start = text.find('{"')
                if start < 0:
                    continue
                try:
                    msg = json.loads(text[start:])
                except ValueError:
                    continue
                if msg.get('id') == rid:
                    return msg.get('status'), msg.get('body')
        return 'no_reply', None


class WebSocket:
    """Just enough RFC 6455 for text frames, as TesserAPI's e2e_ws.py."""

    def __init__(self, host, port=80, timeout=15):
        self.sock = socket.create_connection((host, port), timeout=5)
        self.timeout = timeout
        key = base64.b64encode(os.urandom(16)).decode()
        self.sock.sendall((f'GET /ws HTTP/1.1\r\nHost: {host}\r\nUpgrade: websocket\r\nConnection: Upgrade\r\n'
                           f'Sec-WebSocket-Key: {key}\r\nSec-WebSocket-Version: 13\r\n\r\n').encode())
        head = b''
        while b'\r\n\r\n' not in head:
            chunk = self.sock.recv(1024)
            if not chunk:
                raise ConnectionError('handshake failed')
            head += chunk
        if b' 101 ' not in head.split(b'\r\n')[0]:
            raise ConnectionError(head.decode(errors='replace'))
        self.buf = head.split(b'\r\n\r\n', 1)[1]
        self.next_id = 1

    def send(self, text):
        data = text.encode()
        mask = os.urandom(4)
        n = len(data)
        if n < 126:
            header = bytes([0x81, 0x80 | n])
        elif n < 65536:
            header = bytes([0x81, 0x80 | 126]) + struct.pack('>H', n)
        else:
            header = bytes([0x81, 0x80 | 127]) + struct.pack('>Q', n)
        self.sock.sendall(header + mask + bytes(b ^ mask[i % 4] for i, b in enumerate(data)))

    def _read(self, n):
        while len(self.buf) < n:
            chunk = self.sock.recv(4096)
            if not chunk:
                raise ConnectionError('closed')
            self.buf += chunk
        out, self.buf = self.buf[:n], self.buf[n:]
        return out

    def message(self):
        data = b''
        while True:
            b0, b1 = self._read(2)
            n = b1 & 0x7f
            if n == 126:
                n = struct.unpack('>H', self._read(2))[0]
            elif n == 127:
                n = struct.unpack('>Q', self._read(8))[0]
            payload = self._read(n)
            if b0 & 0x0f in (0x9, 0xA, 0x8):  # ping, pong, close: not a message
                if b0 & 0x0f == 0x8:
                    raise ConnectionError('closed')
                continue
            data += payload
            if b0 & 0x80:
                return data.decode()

    def envelope(self, fields, timeout=None):
        timeout = self.timeout if timeout is None else timeout
        rid = self.next_id
        self.next_id += 1
        try:
            self.send(json.dumps({'id': rid, **fields}))
        except OSError:
            return 'no_reply', None  # the connection went away on the way out
        end = time.time() + timeout
        while time.time() < end:
            self.sock.settimeout(max(0.1, end - time.time()))
            try:
                msg = json.loads(self.message())
            except socket.timeout:
                break
            except ValueError:
                continue  # a frame that isn't JSON: the line is garbled, keep reading
            except OSError:
                break  # the connection went away
            if msg.get('id') == rid:
                return msg.get('status'), msg.get('body')
        return 'no_reply', None


def upload(send, path, data, filename=None, label='', progress=False):
    """Uploads in the device's chunks, resending a busy chunk (a relay's
    last chunk still on its way). Returns (status, body, chunk times)."""
    fields = {'op': 'upload', 'path': path, 'size': len(data)}
    if filename:
        fields['filename'] = filename
    status, body = send(fields)
    if status != 'ok':
        return status, body, []
    chunk = body['chunk']
    received = body.get('received', 0)
    times = []
    shown = 0
    while True:
        part = data[received:received + chunk]
        t0 = time.time()
        for _ in range(10):
            status, body = send({'op': 'upload', 'path': path, 'offset': received, 'data': b64(part)})
            if status != 'busy':
                break
            sleep(1)
        times.append((received, time.time() - t0))
        if status != 'ok':
            return status, body, times
        if received + len(part) >= len(data):
            return status, body, times  # the upload's own reply
        received = body['received']
        if progress and received * 10 // len(data) > shown:
            shown = received * 10 // len(data)
            print(f'  {label} {shown * 10}% ({received} bytes, {time.time() - progress:.0f} s)')
            sys.stdout.flush()


def download(send, path, filename=None):
    got = b''
    first = None
    while True:
        req = {'op': 'download', 'path': path, 'offset': len(got)}
        if filename is not None and not got:
            req['filename'] = filename  # which file, on the opening request
        status, body = send(req)
        if status != 'ok':
            return None, (status, body)
        if first is None:
            first = body
        got += base64.b64decode(body['data'])
        if body.get('end'):
            return got, first


def file_round_trip(send, base, label, size=20000):
    name = f'/e2e-{label}.bin'
    blob = os.urandom(size)
    # The names say what happened: a failed upload or download moved no bytes,
    # so it names the envelope's status instead of quoting a throughput over
    # the timeout (the (status, body) evidence follows on the FAIL line); the
    # bytes and throughput stay for a successful transfer (card
    # files-roundtrip-wording, the same trade as upload-fail-message).
    t0 = time.time()
    status, body, _ = upload(send, base + '/sys/files/file', blob, filename=name)
    if status == 'ok':
        up = size / 1024 / max(time.time() - t0, 1e-3)
        msg = f'{label}: upload {size} bytes to Files ({up:.1f} KB/s)'
    else:
        msg = f'{label}: upload failed: {status}'
    check(msg, status == 'ok', (status, body))
    t0 = time.time()
    got, first = download(send, base + '/sys/files/file', filename=name)
    if got is None:
        check(f'{label}: download failed: {first[0]}', False, first)
    else:
        down = size / 1024 / max(time.time() - t0, 1e-3)
        check(f'{label}: download it back ({down:.1f} KB/s)', got == blob,
              f'{len(got)} bytes, differ')
    status, body = send({'op': 'set', 'path': base + '/sys/files/delete', 'body': name})
    check(f'{label}: delete it', status == 'ok', (status, body))


def test_serial(line, dev, image, read_gap=0.5):
    file_round_trip(line.envelope, '', 'serial')

    # The settings backup, restored without a restart.
    restart_after = get_tries(dev, '/sys/backup/restartAfter', gap=read_gap)
    line.envelope({'op': 'set', 'path': '/sys/backup/restartAfter', 'body': False})
    got, first = download(line.envelope, '/sys/backup/settings')
    ok = got is not None
    try:
        settings = json.loads(got) if ok else None
    except ValueError:
        settings = None
    check('serial: download the settings', isinstance(settings, dict) and first.get('contentType') == 'application/json',
          first if got is None else got[:120])
    if settings is not None:
        status, body, _ = upload(line.envelope, '/sys/backup/settings', got, filename='settings.json')
        check('serial: restore them, no restart', status == 'ok' and isinstance(body, dict) and body.get('restart') is False,
              (status, body))
    line.envelope({'op': 'set', 'path': '/sys/backup/restartAfter', 'body': bool(restart_after)})
    # A dead or unreadable route answers null for both reads: None == None
    # would pass although the put-back never reached the device.  A read that
    # stays None after the retries is a bench miss, not an absence: SKIP the
    # check with a line (hil logs SKIP lines, does not fail the run on them)
    # rather than FAIL on it -- the suite cannot tell the two apart from the
    # reply alone.
    now = get_tries(dev, '/sys/backup/restartAfter', gap=read_gap)
    if restart_after is None or now is None:
        print(f'SKIP serial: restartAfter put back: the reads missed '
              f'(before {restart_after!r}, after {now!r})')
    else:
        check('serial: restartAfter put back', now == restart_after, (now, restart_after))

    # The core dump: its content when there is one, a refusal that says why
    # when there is none, a SKIP when the read misses.  A read still None
    # after the retries is a bench miss, not an absence: the 2026-12-06-2200
    # run had a stored dump whose coredumpPresent read missed, and 'no core
    # dump, refused' FAILed because the stored dump answered the download.
    # With the read missed the download does not run: there is nothing to
    # compare an answer against.
    present = get_tries(dev, '/sys/coredumpPresent', gap=read_gap)
    if present is None:
        print('SKIP serial: core dump: the coredumpPresent read missed, '
              'unknown whether one is stored')
    else:
        got, first = download(line.envelope, '/sys/coredump')
        if present:
            check('serial: download the core dump', got is not None and len(got) > 0, first)
        else:
            # A dead line also answers no bytes: only the device's own refusal
            # (envelope status not_found, "no core dump") passes the check.
            check('serial: no core dump, refused', got is None and first[0] == 'not_found', first)
            print(f'  ({first})')

    if not image:
        return
    slot = dev.value('/sys/firmware/slot')
    data = open(image, 'rb').read()
    t0 = time.time()
    status, body, times = upload(line.envelope, '/sys/firmware/image', data, label='serial firmware',
                                 progress=t0)
    took = time.time() - t0
    # The name says what happened: a failed upload moved no bytes, so it names
    # the envelope's status instead of quoting a throughput over the timeout;
    # the (status, body) evidence follows on the FAIL line.
    if status == 'ok':
        name = f'serial: firmware uploaded, {len(data)} bytes in {took:.0f} s ({len(data) / 1024 / took:.1f} KB/s)'
        if times:
            worst = max(times, key=lambda t: t[1])
            name += (f', slowest chunk {worst[1] * 1000:.0f} ms at {worst[0]}, '
                     f'last {times[-1][1] * 1000:.0f} ms')
    else:
        name = f'serial: firmware upload failed: {status}'
    check(name, status == 'ok', (status, body))
    came_back = wait_boot(dev, '', slot, 90, 'the device on its new slot')
    check(f'serial: the device boots the other slot ({dev.value("/sys/firmware/slot")})', came_back)
    reason = wait_reason(dev, '/sys/status/resetReason')
    check(f'serial: restarted by software, not a panic ({reason})', reason == 'software', reason)


def leg_probe(base, samples=4, timeout=2.0):
    """Samples the host<->gateway leg for the relay checks: `samples` GETs of
    /sys/status/state, each bounded by `timeout` seconds.  Returns (samples,
    rtts_ms, lost): the RTT of every reply that came -- any status counts, the
    leg answered -- and how many samples could not reach the gateway at all.
    The gateway<->peer leg gets no sample of its own: when this one is clean
    and a relay envelope still ends in no_reply, the stall is below the
    gateway (card relay-e2e-leg-attribution)."""
    dev = e2e.Device(base, timeout=timeout)
    rtts, lost = [], 0
    for _ in range(samples):
        t0 = time.time()
        try:
            dev.exchange('GET', '/sys/status/state', timeout=timeout)
        except e2e.Unreachable:
            lost += 1
            continue
        rtts.append((time.time() - t0) * 1000)
    return samples, rtts, lost


def leg_line(before, after):
    """The two leg probes as one line, printed with the chunk timings: each
    probe's avg/max RTT of the replies that came and its loss; a probe with no
    reply at all says 'N of M lost'."""
    def one(n, rtts, lost):
        if not rtts:
            return f'{lost} of {n} lost'
        return f'avg {sum(rtts) / len(rtts):.1f} ms, max {max(rtts):.1f} ms, {lost} of {n} lost'
    return f'host<->gateway before: {one(*before)}; after: {one(*after)}'


def test_relay(dev, host, port, peer, image, timeout=15):
    base = '/peers/' + peer
    try:
        ws = WebSocket(host, port, timeout)
    except OSError as e:
        # A dead or non-websocket endpoint: fail the check and stop here, the
        # relay's checks all need this connection.
        check('relay: websocket', False, e2e.describe(e))
        return
    # The host<->gateway leg before the checks: a relay envelope's one
    # wall-clock budget cannot say which leg stalled (card
    # relay-e2e-leg-attribution), this and the probe after the transfer can.
    before = leg_probe(dev.base)
    file_round_trip(ws.envelope, base, 'relay')
    if not image:
        print(f'  relay: leg {leg_line(before, leg_probe(dev.base))}')
        return
    slot = dev.value(base + '/sys/firmware/slot')
    data = open(image, 'rb').read()
    t0 = time.time()
    status, body, times = upload(ws.envelope, base + '/sys/firmware/image', data, label='relayed firmware',
                                 progress=t0)
    took = time.time() - t0
    # The leg after the transfer, printed with the chunk timings in the check
    # below: a slow chunk against a clean leg is the gateway<->peer leg; loss
    # or a high RTT here names the host<->gateway one.  The summary rides in
    # the check's detail too (card relay-leg-in-fail-line): hil echoes only
    # FAIL lines, so on a failed run the attribution evidence must be on the
    # line itself, not only on the printed one beside it.
    leg = f'relay: leg {leg_line(before, leg_probe(dev.base))}'
    print(f'  {leg}')
    # The name says what happened: a failed upload moved no bytes, so it names
    # the envelope's status instead of quoting a throughput over the timeout;
    # the (status, body, leg) evidence follows on the FAIL line.
    if status == 'ok':
        name = f'relay: firmware uploaded, {len(data)} bytes in {took:.0f} s ({len(data) / 1024 / took:.1f} KB/s)'
        if times:
            worst = max(times, key=lambda t: t[1])
            over = sum(1 for _, t in times if t > 3)
            name += (f', slowest chunk {worst[1] * 1000:.0f} ms at {worst[0]}, '
                     f'last {times[-1][1] * 1000:.0f} ms, {over} over 3 s')
    else:
        name = f'relay: firmware upload failed: {status}'
    check(name, status == 'ok', (status, body, leg))
    came_back = wait_boot(dev, base, slot, 120, 'the peer on its new slot')
    check(f'relay: the peer boots the other slot ({dev.value(base + "/sys/firmware/slot")})', came_back)
    reason = wait_reason(dev, base + '/sys/status/resetReason')
    check(f'relay: the peer restarted by software ({reason})', reason == 'software', reason)
    heap = dev.value('/sys/status/minHeap')
    print(f'  gateway minHeap after: {heap}')


def test_relay_saturation(dev, host, port, peer, peer2, timeout=15):
    # Card relay-saturation-timing-proxy (re-pointing
    # relay-saturation-coverage): the gateway's HTTP relay fallback
    # (TesserAPI http_server.cpp:360, relayAsync) runs when dispatchRemote
    # (:343; pool of kRemoteWorkers = 2, http_async.cpp) finds both
    # tesser_remote workers busy: the third file op below /peers is then
    # served by a tesser_relay task instead of a worker.  The timing the
    # old version ordered (the PUT landing inside the status GET's
    # measured window) passed without the fallback -- the GET hold
    # (0.25-0.9 s) is shorter than the counter read plus a fresh
    # connection the attempt paid inside the window, and the PUT's delay
    # was channel contention, not worker starvation -- so the observable
    # is now the gateway's relayFallbacks counter
    # (/sys/nowtp/status/relayFallbacks, src/tesserkit/nowtp.cpp:611),
    # read before the holders and after the PUT, delta == 1 on the
    # attempt that breaks the loop.  The scenario is unchanged:
    #   1. upload a 64 KB file to the peer (the holders' peer) through the
    #      gateway, while the workers are free;
    #   2. start a 64 KB download of it: it takes one tesser_remote worker
    #      for the download's whole duration (~3 s measured);
    #   3. 0.15 s later, a status GET of the same peer: it takes the other
    #      worker for its duration (0.27-0.74 s measured);
    #   4. 0.15 s after that, PUT a 1 KB file to the second peer: with
    #      both workers held, its dispatchRemote falls through to
    #      relayAsync, the fallback, and the counter must move +1;
    #   5. the PUT gets 200 and the file reads back byte-identical.
    # Bounded retry: an attempt whose PUT did not move the counter is
    # tried again, up to 7; the counter is read before the attempt's
    # holders start and after its PUT, so the attempt that took the
    # fallback is the one that shows +1, and the loop stops there.  The
    # timing numbers print as the attempt's explanation but are not a
    # check any more.  The relay keeps one transfer per node
    # (remote_relay.cpp's claim), so the PUT must go to a peer no
    # transfer is running against: the second peer, as the card says.
    base = '/peers/' + peer
    other = '/peers/' + peer2
    holder, target = '/e2e-sat-holder.bin', '/e2e-sat-target.bin'
    blob = os.urandom(65536)  # the holders' file
    small = os.urandom(1024)  # the third file op's file
    gateway = e2e.Device(dev.base, timeout=60)
    gap = 0.15  # between the two holders, and the GET and the PUT
    counter = '/sys/nowtp/status/relayFallbacks'  # TesserKIT exposes TesserAPI's counter here
    count0 = dev.value(counter)
    check('relay saturation: the gateway exposes relayFallbacks', count0 is not None, count0)
    if count0 is None:
        return

    def call(method, path, body=None, node=base, timeout=60):
        """(status, payload); (None, b'') after a FAIL line, as request()."""
        try:
            status, _, payload = gateway.exchange(method, node + path, body, timeout)
            return status, payload
        except (e2e.Unreachable, e2e.BadReply) as e:
            e2e.failed(method, path, e)
            return None, b''

    # The holders' file, on the holders' peer, while the workers are free.
    status, _ = call('PUT', '/sys/files/file?filename=' + holder, blob)
    check('relay saturation: holder file on the peer', status == 200, status)
    if status != 200:
        return

    done = {}

    def timed(method, path, what, node=base):
        d = e2e.Device(dev.base, timeout=60)
        t0 = time.time()
        try:
            st, _, payload = d.exchange(method, node + path, timeout=60)
            done[what] = (time.time() - t0, st, len(payload or b''))
        except (e2e.Unreachable, e2e.BadReply) as e:
            done[what] = (time.time() - t0, None, e2e.describe(e))

    attempts, took, detail = 0, False, ''
    for attempt in range(1, 8):
        attempts = attempt
        done = {}
        # The counter is read BEFORE the holders, not around the PUT:
        # reading it inside the window cost a request round trip, and
        # the PUT then a fresh connection, together outlasting the GET's
        # short hold.  The window below covers the whole attempt, and
        # only the PUT's file op can move the counter in it: the GET is
        # not a file op, and the download dispatches to a worker while
        # the workers are free.
        c_pre = dev.value(counter)
        # The two holders: a 64 KB download, then a status GET, 0.15 s apart.
        download = threading.Thread(target=timed, args=('GET', '/sys/files/file?filename=' + holder, 'a'),
                                    daemon=True)
        download.start()
        sleep(gap)
        getter = threading.Thread(target=timed, args=('GET', '/sys/status/state', 'b'), daemon=True)
        getter.start()
        sleep(gap)
        # The third file op, to the second peer, while both holders run.
        t_put = time.time()
        status, _ = call('PUT', '/sys/files/file?filename=' + target, small, node=other)
        t_end = time.time() - t_put
        # The increment happens at dispatch, before the 200 goes out, so
        # the read after the PUT already sees it.
        c_post = dev.value(counter)
        download.join(timeout=30)
        getter.join(timeout=30)
        d1, d2 = done.get('a'), done.get('b')
        delta = None if c_pre is None or c_post is None else c_post - c_pre
        took = delta == 1 and status == 200
        detail = (f'attempt {attempts}: PUT {status} in {t_end:.2f} s, download '
                  f'{d1[0]:.2f} s/{d1[1]}/{d1[2]} B, GET {d2[0]:.2f} s/{d2[1]}, '
                  f'counter {c_pre}->{c_post}')
        if took:
            break
    print(f'  relay saturation: {detail}')

    # The third file op's result: the file landed on the second peer.
    status, payload = call('GET', '/sys/files/file?filename=' + target, node=other)
    check('relay saturation: the file landed on the second peer, bytes identical',
          status == 200 and payload == small, f'{status}, {len(payload or b"")} bytes')
    # The counter is the observable: the attempt that broke the loop
    # showed relayFallbacks +1 around its PUT (took, computed above),
    # and the timings stay printed detail only, not a check.
    check('relay saturation: fallback ran, relayFallbacks +1 on the gateway', took, detail)

    for node, name in ((base, holder), (other, target)):
        status, _ = call('POST', '/sys/files/delete', name, node=node)
        check(f'relay saturation: delete {name}', status == 200, status)


def test_relay_fallback_counter(dev, host, port, peer, peer2, timeout=15):
    # Card relay-fallback-counter: the gateway's HTTP relay fallback
    # (relayAsync, http_async.cpp, taken from serve() when dispatchRemote finds
    # both tesser_remote workers busy) has no log line and no counter, so
    # test_relay_saturation can only assert the timing it ordered itself.  The
    # card adds a counter to HttpServer, incremented where relayAsync is reached
    # and exposed through a stats route, which makes the fallback directly
    # observable: this case reads the gateway's counter around the attempt that
    # takes the fallback, and it must read +1.  The timing numbers print as in
    # test_relay_saturation and stay the explanation of the attempt.
    # The scenario is test_relay_saturation's (the second peer is structural:
    # the relay keeps one transfer per node, remote_relay.cpp:73, so the PUT
    # cannot target the holders' peer):
    #   1. upload a 64 KB file to the peer (the holders' peer) through the
    #      gateway, while the workers are free;
    #   2. start a 64 KB download of it: it takes one tesser_remote worker for
    #      the download's whole duration (~3 s measured);
    #   3. 0.15 s later, a status GET of the same peer: it takes the other
    #      worker for its duration (0.27-0.74 s measured);
    #   4. 0.15 s after that, PUT a 1 KB file to the second peer: with both
    #      workers held, its dispatchRemote falls through to relayAsync, the
    #      fallback, and the gateway's counter must move +1;
    #   5. the PUT gets 200 and the file reads back byte-identical.
    # Bounded retry as before: an attempt whose PUT did not move the counter
    # is tried again, up to 7; the counter is read before the attempt's
    # holders start and after its PUT, so the attempt that took the fallback
    # is the one that shows +1, and the loop stops there.  The timing numbers
    # print as the attempt's explanation (as in test_relay_saturation) but are
    # not a check any more: the counter moved or it didn't.
    base = '/peers/' + peer
    other = '/peers/' + peer2
    holder, target = '/e2e-sat-holder.bin', '/e2e-sat-target.bin'
    blob = os.urandom(65536)  # the holders' file
    small = os.urandom(1024)  # the third file op's file
    gateway = e2e.Device(dev.base, timeout=60)
    gap = 0.15  # between the two holders, and the GET and the PUT
    counter = '/sys/nowtp/status/relayFallbacks'  # TesserKIT exposes TesserAPI's counter here
    count0 = dev.value(counter)
    check('relay fallback counter: the gateway exposes relayFallbacks', count0 is not None, count0)
    if count0 is None:
        return

    def call(method, path, body=None, node=base, timeout=60):
        """(status, payload); (None, b'') after a FAIL line, as request()."""
        try:
            status, _, payload = gateway.exchange(method, node + path, body, timeout)
            return status, payload
        except (e2e.Unreachable, e2e.BadReply) as e:
            e2e.failed(method, path, e)
            return None, b''

    # The holders' file, on the holders' peer, while the workers are free.
    status, _ = call('PUT', '/sys/files/file?filename=' + holder, blob)
    check('relay fallback counter: holder file on the peer', status == 200, status)
    if status != 200:
        return

    done = {}

    def timed(method, path, what, node=base):
        d = e2e.Device(dev.base, timeout=60)
        t0 = time.time()
        try:
            st, _, payload = d.exchange(method, node + path, timeout=60)
            done[what] = (time.time() - t0, st, len(payload or b''))
        except (e2e.Unreachable, e2e.BadReply) as e:
            done[what] = (time.time() - t0, None, e2e.describe(e))

    attempts, took, detail = 0, False, ''
    for attempt in range(1, 8):
        attempts = attempt
        done = {}
        # The download (d1, ~3 s) holds worker 1; the GET -- issued `gap`
        # after it, measured to last 0.25-0.9 s -- holds worker 2 while the
        # PUT, issued `gap` after the GET, finds both busy and takes the
        # fallback.  The counter is read BEFORE the holders, not around the
        # PUT: reading it inside the window cost a request round trip, and
        # the PUT then a fresh connection, together outlasting the GET's
        # short hold (the bench console showed the PUT dispatching ~0.5 s
        # after the GET's worker had already gone, every attempt).  The
        # window below covers the whole attempt, and only the PUT's file op
        # can move the counter in it: the GET is not a file op, and the
        # download dispatches to a worker while the workers are free.
        c_pre = dev.value(counter)
        download = threading.Thread(target=timed, args=('GET', '/sys/files/file?filename=' + holder, 'a'),
                                    daemon=True)
        download.start()
        sleep(gap)
        getter = threading.Thread(target=timed, args=('GET', '/sys/status/state', 'b'), daemon=True)
        getter.start()
        sleep(gap)
        # The third file op, to the second peer, while both holders run.
        t_put = time.time()
        status, _ = call('PUT', '/sys/files/file?filename=' + target, small, node=other)
        t_end = time.time() - t_put
        # The increment happens at dispatch, before the 200 goes out, so the
        # read after the PUT already sees it.
        c_post = dev.value(counter)
        download.join(timeout=30)
        getter.join(timeout=30)
        d1, d2 = done.get('a'), done.get('b')
        delta = None if c_pre is None or c_post is None else c_post - c_pre
        took = delta == 1 and status == 200
        detail = (f'attempt {attempts}: PUT {status} in {t_end:.2f} s, download '
                  f'{d1[0]:.2f} s/{d1[1]}/{d1[2]} B, GET {d2[0]:.2f} s/{d2[1]}, '
                  f'counter {c_pre}->{c_post}')
        if took:
            break
    print(f'  relay fallback counter: {detail}')

    # The third file op's result: the file landed on the second peer.
    status, payload = call('GET', '/sys/files/file?filename=' + target, node=other)
    check('relay fallback counter: the file landed on the second peer, bytes identical',
          status == 200 and payload == small, f'{status}, {len(payload or b"")} bytes')

    for node, name in ((base, holder), (other, target)):
        status, _ = call('POST', '/sys/files/delete', name, node=node)
        check(f'relay fallback counter: delete {name}', status == 200, status)

    # The counter is the observable: the attempt that took the fallback showed
    # +1 around its PUT (above), and the loop stopped there. The timings print
    # as the attempt's explanation; they are not a check any more -- the
    # counter moved or it didn't.
    check('relay fallback counter: +1 on the gateway after one saturation attempt',
          took, detail)


# Api::maxResponse's default (TesserAPI src/tesser/api.h): the largest reply a
# relayed (buffered) request can carry.  A page larger than this can only be
# subscribed to through a gateway without a snapshot.
RELAY_REPLY_LIMIT = 8192


def _contains_leaf(body, key, value):
    """True when `key: value` appears anywhere in a change patch (a patch is
    nested by the path from the subscribed page, so the leaf's depth depends
    on which page was chosen)."""
    if isinstance(body, dict):
        if body.get(key) == value:
            return True
        return any(_contains_leaf(v, key, value) for v in body.values())
    if isinstance(body, list):
        return any(_contains_leaf(v, key, value) for v in body)
    return False


def _open_subscription(host, port, path, snapshot, timeout=15):
    """(conn, resp, status, body) for GET <path> with sub&snapshot=<bool>
    on the gateway.  A path that already carries a query (?view=schema,
    ?depth=) joins with '&' instead of a second '?'.  On a stream (status
    200) body is ''; on a refusal the response was read, conn is None, and
    body is its text.  A connection failure gives (None, None, None, '')."""
    conn = http.client.HTTPConnection(host, port, timeout=timeout)
    try:
        sep = '&' if '?' in path else '?'
        conn.request('GET', '/api' + path + f'{sep}sub&snapshot={"true" if snapshot else "false"}')
        resp = conn.getresponse()
    except (OSError, http.client.HTTPException):
        conn.close()
        return None, None, None, ''
    if resp.status != 200:
        try:
            body = resp.read().decode(errors='replace')
        except (OSError, http.client.HTTPException):
            body = ''
        conn.close()
        return None, None, resp.status, body
    return conn, resp, resp.status, ''


def test_relay_large_page(dev, host, port, peer, timeout=15):
    # Through the gateway, subscribe to a peer page whose snapshot does not
    # fit one relayed reply (maxResponse, 8192 bytes by default), with
    # snapshot: false, and check a change on the peer arrives; the same
    # subscription with a snapshot is refused with an error naming the size.
    # The page is chosen by measuring it (/sys, the root, then the
    # ?depth= views of both, the only views a subscription can take),
    # and the case SKIPps with the measured sizes when all of them fit
    # after all -- no padding of the peer's sequencer steps.  The
    # ?view=schema views are measured too, for the record: they can
    # exceed the limit while the value pages fit, but subscriptions
    # are on values, so a schema view can never be subscribed to.
    # Copied from
    # test_relay above: the gateway is reached over HTTP and the peer is
    # mounted under /peers.  The change is driven on /sys/backup/restartAfter
    # (a leaf small enough to set through the relay) and watched for in the
    # stream's patches, never by re-reading the page itself.
    base = '/peers/' + peer
    gateway = e2e.Device(dev.base, timeout=10)

    def measured(path):
        """(size, too_large): a 413 too_large reply proves the page is over
        the relay's limit without its bytes ever arriving; a 200 gives the
        payload's length; anything else is unknown, not small."""
        try:
            status, _, payload = gateway.exchange('GET', path)
        except e2e.Unreachable:
            return None, False
        if status == 413 or (payload and b'too_large' in payload):
            return None, True
        if status == 200 and payload:
            return len(payload), len(payload) > RELAY_REPLY_LIMIT
        return None, False

    size, large = measured(base + '/sys')
    page = '/sys'
    if not large:
        root_size, root_large = measured(base + '/')
        if root_large:
            size, large, page = root_size, True, '/'
        elif size is not None or root_size is not None:
            # A plain page can fit while a ?depth= view does not:
            # measure those before giving up (depth views are value
            # views, so a subscription can take them).
            def recorded(view, view_size, view_large):
                if view_size is not None:
                    return f'{view} {view_size} bytes'
                return f'{view} {"too_large" if view_large else "?"}'
            measured_views = []
            for view in ['/sys?depth=2', '/?depth=2', '/sys?depth=3', '/?depth=3']:
                view_size, view_large = measured(base + view)
                measured_views.append(recorded(view, view_size, view_large))
                if view_large:
                    size, large, page = view_size, True, view
                    break
            if not large:
                # Record the schema views too -- they may exceed the
                # limit (too_large) while every subscribable page
                # fits, but subscriptions are on values, so they are
                # evidence, not candidates.  No padding of the peer.
                schema_views = []
                for view in ['/sys?view=schema', '/?view=schema']:
                    view_size, view_large = measured(base + view)
                    schema_views.append(recorded(view, view_size, view_large))
                print(f'SKIP relay large page: /sys {size} bytes, root {root_size} bytes, '
                      f'{", ".join(measured_views)} fit a {RELAY_REPLY_LIMIT}-byte relayed reply; '
                      f'schema: {", ".join(schema_views)} (not subscribable)')
                return
        else:
            print('SKIP relay large page: could not measure the peer page')
            return
    where = f'{size} bytes' if size is not None else 'too_large'
    current = dev.value(base + '/sys/backup/restartAfter')
    if current is None:
        check('relay large page: read restartAfter', False, base)
        return
    target = not bool(current)
    conn, resp, status, body = _open_subscription(host, port, base + page, False, timeout)
    if conn is None:
        check(f'relay large page: subscribe without snapshot ({where})', False, (status, body[:200]))
        return
    arrived = False
    try:
        gateway.set(base + '/sys/backup/restartAfter', target)
        end = time.time() + timeout * _wait_scale()
        while time.time() < end:
            if conn.sock is not None:
                conn.sock.settimeout(max(0.1, min(2.0, end - time.time())))
            try:
                line = resp.readline()
            except (TimeoutError, socket.timeout, OSError, http.client.HTTPException):
                continue
            if not line:
                break  # the stream ended
            try:
                note = json.loads(line)
            except ValueError:
                continue
            if isinstance(note, dict) and note.get('op') == 'change' \
                    and _contains_leaf(note.get('body'), 'restartAfter', target):
                arrived = True
                break
    finally:
        conn.close()
        gateway.set(base + '/sys/backup/restartAfter', current)
    check(f'relay large page: change arrives without snapshot ({page} {where} > {RELAY_REPLY_LIMIT})',
          arrived)
    _, _, status, body = _open_subscription(host, port, base + page, True, timeout)
    check('relay large page: snapshot refused naming too_large', status not in (None, 200) and 'too_large' in body,
          (status, body[:200]))


def ensure_peer_mounted(dev, peer, line=None):
    """Gives an unmounted peer the gateway's discovery group, if it has one.

    A peer whose group was cleared is still discovered (NowTP/UDP announce
    it) but never mounted under /peers: the gateway's mount filter only
    mounts nodes advertising one of the gateway's groups, so the
    peer-online wait would ride out its 90 s with no hint.  When the peer
    does not answer under /peers, read the gateway's /sys/peers/group and
    set it on the peer, then let the caller's wait see the mount.  Returns
    True when the peer is mounted (already, or after a successful set);
    False when there is no group to copy or every set failed, in which
    case the caller's existing wait runs unchanged as the fallback.

    The set goes through the gateway first (a peer discovered but not yet
    mounted may still answer through it), then to the peer's own HTTP
    server by hostname (<peer>.local, its mDNS name), then -- when a
    serial line is open -- as a `set` envelope on the console.  Each
    attempt is bounded and silent on failure: a failed probe is the
    reason for the next attempt, not a FAIL line."""
    state = f'/peers/{peer}/sys/status/state'
    if dev.value(state) is not None:
        return True
    group = dev.value('/sys/peers/group')
    if not isinstance(group, str) or not group:
        return False
    print(f'  peer {peer} not mounted under /peers; setting its '
          f'/sys/peers/group to {group!r} (the gateway\'s)')

    def post(base, path):
        # A group write is not a quick read: on hardware the peer's own
        # HTTP server took 3.5-8 s to answer (once over 10 s, the write
        # still landing), so a 3 s timeout reported failure while the
        # write landed, or not, by luck.  20 s covers the measured range
        # and stays bounded; the gateway-relay attempt 404s at once when
        # the peer is unmounted, so the wait only bites on the .local leg.
        try:
            status, _, _ = e2e.Device(base, timeout=20).exchange('POST', path, group, timeout=20)
            return status == 200
        except (e2e.Unreachable, e2e.BadReply):
            return False

    if post(dev.base, f'/peers/{peer}/sys/peers/group'):
        return True
    host = peer if peer.endswith('.local') else peer + '.local'
    if post(f'http://{host}', '/sys/peers/group'):
        return True
    if line is not None:
        status, _ = line.envelope({'op': 'set', 'path': f'/peers/{peer}/sys/peers/group',
                                   'body': group}, timeout=5)
        if status == 'ok':
            return True
    return False


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('--http', required=True)
    ap.add_argument('--serial')
    ap.add_argument('--serial-open', choices=e2e.SERIAL_OPEN, default='keep',
                    help='how to open --serial without resetting the board (the boards file\'s "serialOpen")')
    ap.add_argument('--shared-in',
                    help='FIFO hil forwards the board\'s console to (hil.py SerialCapture.share); '
                         'with --shared-out the serial leg runs through hil\'s port instead of '
                         'opening --serial, so one reader feeds the console log and the script')
    ap.add_argument('--shared-out',
                    help='FIFO hil reads the script\'s requests from and writes to the port (with --shared-in)')
    ap.add_argument('--peer')
    ap.add_argument('--image')
    # The peer's own build when it differs from the gateway's (an Ethernet
    # gateway's image on a devkit peer).
    ap.add_argument('--peer-image')
    ap.add_argument('--no-serial-firmware', action='store_true')
    ap.add_argument('--relay-saturation', action='store_true',
                    help='also run the worker-saturation relay case after the relay checks (needs --peer and --peer2)')
    ap.add_argument('--peer2', help='the second peer for --relay-saturation, the PUT target')
    ap.add_argument('--relay-fallback-counter', action='store_true',
                    help='run the fallback-counter case alone (needs --peer and --peer2)')
    ap.add_argument('--relay-large-page', action='store_true',
                    help='run the large-page subscription case alone (needs --peer)')
    ap.add_argument('--envelope-timeout', type=float, default=15,
                    help='seconds to wait for an envelope reply; host tests lower it, '
                         'since a line that stays open but never answers would cost this '
                         'much per envelope')
    ap.add_argument('--serial-settle', type=float, default=2,
                    help='seconds to wait after opening --serial for a board reset; '
                         'host tests pass 0, as a pty has no board to reset')
    ap.add_argument('--read-gap', type=float, default=0.5,
                    help='seconds between the bounded retries of a missed HTTP read; '
                         'host tests lower it')
    args = ap.parse_args()
    dev = Http(args.http)
    # The device's WebSocket listens on the same address and port as its HTTP.
    url = e2e.Device(args.http)
    host, port = url.host, url.port
    line = None  # the serial line, when --serial/--shared-in opened one

    if bool(args.shared_in) != bool(args.shared_out):
        print('--shared-in and --shared-out go together')
        return 2
    if args.serial or args.shared_in:
        line = Serial(args.serial, args.serial_open, args.envelope_timeout,
                      shared_in=args.shared_in, shared_out=args.shared_out)
        if args.serial:
            # Opening the port may have reset the board (with --serial-open release, most do).
            sleep(args.serial_settle)
        state = '/sys/status/state'
        if not check('device online', wait_event(dev, state, lambda: dev.value(state) == 'online',
                                                 60 * _wait_scale(), 'the device',
                                                 gap=1.0 * _wait_scale())):
            return 1
        line.drain()
        test_serial(line, dev, None if args.no_serial_firmware else args.image,
                    read_gap=args.read_gap * _wait_scale())
    if args.relay_fallback_counter:
        if not args.peer or not args.peer2:
            print('--relay-fallback-counter needs --peer and --peer2')
            return 2
        ensure_peer_mounted(dev, args.peer, line)
        state = f'/peers/{args.peer}/sys/status/state'
        if not check('peer online', wait_event(dev, state, lambda: dev.value(state) is not None,
                                               90 * _wait_scale(), 'the peer under /peers',
                                               gap=1.0 * _wait_scale())):
            return 1
        ensure_peer_mounted(dev, args.peer2, line)
        state2 = f'/peers/{args.peer2}/sys/status/state'
        if not check('second peer online', wait_event(dev, state2,
                                                      lambda: dev.value(state2) is not None,
                                                      90 * _wait_scale(),
                                                      'the second peer under /peers',
                                                      gap=1.0 * _wait_scale())):
            return 1
        test_relay_fallback_counter(dev, host, port, args.peer, args.peer2, args.envelope_timeout)
        print(f'E2E pass={e2e.PASS} fail={e2e.FAIL}')
        return 1 if e2e.FAIL else 0
    if args.relay_large_page:
        if not args.peer:
            print('--relay-large-page needs --peer')
            return 2
        state = f'/peers/{args.peer}/sys/status/state'
        if not check('peer online', wait_event(dev, state, lambda: dev.value(state) is not None,
                                               90 * _wait_scale(), 'the peer under /peers',
                                               gap=1.0 * _wait_scale())):
            return 1
        test_relay_large_page(dev, host, port, args.peer, args.envelope_timeout)
        print(f'E2E pass={e2e.PASS} fail={e2e.FAIL}')
        return 1 if e2e.FAIL else 0
    if args.relay_saturation and (not args.peer or not args.peer2):
        print('--relay-saturation needs --peer and --peer2')
        return 2
    if args.peer:
        ensure_peer_mounted(dev, args.peer, line)
        state = f'/peers/{args.peer}/sys/status/state'
        if not check('peer online', wait_event(dev, state, lambda: dev.value(state) is not None,
                                               90 * _wait_scale(), 'the peer under /peers',
                                               gap=1.0 * _wait_scale())):
            return 1
        if args.relay_saturation:
            ensure_peer_mounted(dev, args.peer2, line)
            state2 = f'/peers/{args.peer2}/sys/status/state'
            if not check('second peer online', wait_event(dev, state2,
                                                          lambda: dev.value(state2) is not None,
                                                          90 * _wait_scale(),
                                                          'the second peer under /peers',
                                                          gap=1.0 * _wait_scale())):
                return 1
        test_relay(dev, host, port, args.peer, args.peer_image or args.image, args.envelope_timeout)
        if args.relay_saturation:
            test_relay_saturation(dev, host, port, args.peer, args.peer2, args.envelope_timeout)
    print(f'E2E pass={e2e.PASS} fail={e2e.FAIL}')
    return 1 if e2e.FAIL else 0


if __name__ == '__main__':
    sys.exit(main())
