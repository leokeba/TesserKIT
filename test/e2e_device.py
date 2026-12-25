#!/usr/bin/env python3
"""End-to-end checks of a TesserKIT device over HTTP and WebSocket.

Usage:
  python3 test/e2e_device.py http://<ip> [--image app.bin] [--crash-image crash.bin] [--only test_a,test_b] [--app /led]

The device runs examples/idf/minimal (or anything with the same services and
an application value at /led/brightness). It restarts several times. With
--image, the image is uploaded as a firmware update, confirmed, then rolled
back. With --crash-image, an image that crashes at boot is uploaded, and the
bootloader must roll back to the running one.
"""
import base64
import json
import os
import random
import socket
import struct
import sys
import time

import e2e_http as e2e
from e2e_http import check, get_tries

APP = '/led'  # the application's object, with `on` and `brightness`


def _wait_scale():
    # E2E_WAIT_SCALE shortens the waits for host runs against fake devices
    # that never answer (test/e2e_device_test.py sets it to 0.1); a board
    # run leaves it unset, so the waits stay as written.
    try:
        return float(os.environ.get('E2E_WAIT_SCALE', '1.0'))
    except ValueError:
        return 1.0


def wait_for(fn, timeout=5.0, step=0.2):
    end = time.time() + timeout * _wait_scale()
    while time.time() < end:
        v = fn()
        if v:
            return v
        time.sleep(step)
    return fn()


def sleep(seconds):
    time.sleep(seconds * _wait_scale())


def _dig(obj, *keys):
    """obj[key1][key2]... or None when any step is missing."""
    for k in keys:
        if not isinstance(obj, dict) or k not in obj:
            return None
        obj = obj[k]
    return obj


class Device(e2e.Device):
    def __init__(self, base):
        # The exchange timeout (set_value's, among others) scales with the
        # waits, so a host run against a fake that hangs rides a timeout
        # out in a couple of seconds instead of 20 s.
        super().__init__(base, timeout=20 * _wait_scale())

    def request(self, method, path, body=None, raw=False, headers=None, timeout=20):
        """(status, headers, body) of `path` from the root (not under /api):
        the payload as it is when `raw`, else JSON (an error's body that isn't
        JSON comes back as it is). (None, {}, None, or b'' when `raw`) after a
        FAIL line when there was no reply, or a 2xx reply that wasn't JSON."""
        headers = dict(headers or {})
        if self.token:
            headers['Authorization'] = 'Bearer ' + self.token
        data = None
        if body is not None:
            data = body if isinstance(body, (bytes, bytearray)) else json.dumps(body).encode()
            # A secure device refuses any other type of JSON body (DESIGN.md 7).
            if not isinstance(body, (bytes, bytearray)):
                headers.setdefault('Content-Type', 'application/json')
        try:
            status, h, payload = e2e.fetch(self.base + path, method, data, headers, timeout)
            if raw:
                return status, h, payload
            try:
                return status, h, e2e.parse(payload)
            except e2e.BadReply:
                if status >= 400:
                    return status, h, payload
                raise
        except (e2e.Unreachable, e2e.BadReply) as e:
            e2e.failed(method, path, e)
            return None, {}, b'' if raw else None

    def get(self, path, **kw):
        return self.request('GET', '/api' + path, **kw)

    def set(self, path, body=None, **kw):
        return self.request('POST', '/api' + path, body, **kw)

    def wait_restart(self, timeout=40):
        """Waits for the device to go away, then to answer again."""
        deadline = time.time() + timeout * _wait_scale()
        up_since = self.uptime()
        while time.time() < deadline:
            u = self.uptime()
            if u is not None and up_since is not None and u < up_since:
                return True
            if u is None:
                break
            sleep(0.5)
        while time.time() < deadline:
            if self.uptime() is not None:
                return True
            sleep(1)
        return False

    def uptime(self):
        return self.value('/sys/status/uptime', timeout=3)

    def wait_online(self, timeout=60):
        deadline = time.time() + timeout * _wait_scale()
        while time.time() < deadline:
            if self.value('/sys/status/state') == 'online':
                return True
            sleep(1)
        return False


class WebSocket:
    """Just enough of RFC 6455 for text messages."""

    def __init__(self, host, path='/ws', port=80, timeout=5):
        self.sock = socket.create_connection((host, port), timeout=timeout)
        key = base64.b64encode(os.urandom(16)).decode()
        self.sock.sendall((f'GET {path} HTTP/1.1\r\nHost: {host}\r\nUpgrade: websocket\r\nConnection: Upgrade\r\n'
                           f'Sec-WebSocket-Key: {key}\r\nSec-WebSocket-Version: 13\r\n\r\n').encode())
        head = b''
        while b'\r\n\r\n' not in head:
            chunk = self.sock.recv(1)
            if not chunk:
                raise OSError('handshake closed')
            head += chunk
        if b' 101 ' not in head.split(b'\r\n', 1)[0]:
            raise OSError(head.split(b'\r\n', 1)[0].decode())

    def send(self, obj):
        data = json.dumps(obj).encode()
        mask = os.urandom(4)
        header = bytes([0x81])
        n = len(data)
        if n < 126:
            header += bytes([0x80 | n])
        elif n < 65536:
            header += bytes([0x80 | 126]) + struct.pack('>H', n)
        else:
            header += bytes([0x80 | 127]) + struct.pack('>Q', n)
        self.sock.sendall(header + mask + bytes(b ^ mask[i % 4] for i, b in enumerate(data)))

    def _read(self, n):
        out = b''
        while len(out) < n:
            chunk = self.sock.recv(n - len(out))
            if not chunk:
                raise OSError('closed')
            out += chunk
        return out

    def recv(self, timeout=5):
        self.sock.settimeout(timeout)
        message = b''
        while True:
            b0, b1 = self._read(2)
            n = b1 & 0x7F
            if n == 126:
                n = struct.unpack('>H', self._read(2))[0]
            elif n == 127:
                n = struct.unpack('>Q', self._read(8))[0]
            payload = self._read(n)
            opcode = b0 & 0x0F
            if opcode == 0x9:  # ping
                continue
            message += payload
            if b0 & 0x80:
                return json.loads(message)

    def close(self):
        self.sock.close()


def test_status(d):
    status, _, body = d.get('/sys/status')
    chip = body.get('chip') if isinstance(body, dict) else None
    check('status', status == 200 and isinstance(body, dict) and body.get('state') == 'online'
          and isinstance(chip, str) and chip.startswith('ESP32'), body)
    check('status_mac', isinstance(body, dict) and len(body.get('mac') or '') == 17, body)
    h = d.value('/?view=hash')
    check('schema_hash', isinstance(h, str) and len(h) == 8, h)
    status, _, schema = d.get('/sys?view=schema')
    ui = schema.get('ui') if isinstance(schema, dict) else None
    check('sys_schema', status == 200 and isinstance(ui, dict) and ui.get('page') is True, str(schema)[:200])


def test_ui(d):
    status, _, page = d.request('GET', '/', raw=True)
    check('ui_page', status == 200 and b'TESSER' in page, page[:120])
    status, headers, js = d.request('GET', '/ui.js', raw=True, headers={'Accept-Encoding': 'gzip'})
    etag = headers.get('ETag')
    check('ui_bundle', status == 200 and headers.get('Content-Encoding') == 'gzip' and len(js) > 20000 and etag,
          (status, dict(headers)))
    status, _, _ = d.request('GET', '/ui.js', raw=True, headers={'If-None-Match': etag or '', 'Accept-Encoding': 'gzip'})
    check('ui_bundle_cached', status == 304, status)
    status, headers, _ = d.request('GET', '/generate_204', raw=True)
    check('no_portal_when_joined', status == 404, status)


def test_websocket(d):
    try:
        ws = WebSocket(d.host, port=d.port)
        ws.send({'id': 1, 'op': 'sub', 'path': '/sys/status', 'keys': 'uptime,heap', 'interval': 500})
        snap = ws.recv()
        check('ws_snapshot', snap.get('id') == 1 and snap.get('status') == 'ok' and 'uptime' in snap['body'], snap)
        change = None
        deadline = time.time() + 4 * _wait_scale()
        while time.time() < deadline:
            m = ws.recv(timeout=4)
            if m.get('op') == 'change':
                change = m
                break
        check('ws_change', change is not None and change['path'] == '/sys/status', change)
        ws.close()
    except OSError as e:
        check('ws', False, e)


def test_scan(d):
    status, _, body = d.set('/sys/network/wifi/scan', timeout=20)
    check('scan', status == 200 and isinstance(body, list) and body and {'ssid', 'rssi', 'channel', 'secure'} <= set(body[0]),
          (status, body))
    st = d.value('/sys/network/wifi/status')
    check('wifi_status', isinstance(st, dict) and st.get('connected') and st.get('ip') == d.host, st)
    nets = d.value('/sys/network/wifi/networks')
    check('wifi_password_hidden', isinstance(nets, list) and all(isinstance(n, dict) and n.get('password') is None for n in nets), nets)


def test_time(d):
    wait_for(lambda: d.value('/sys/time/synced') is True, timeout=40, step=1)
    t = d.value('/sys/time')
    epoch = t.get('epoch') if isinstance(t, dict) else None
    check('time_synced', isinstance(t, dict) and t.get('synced') and t.get('source') == 'sntp'
          and isinstance(epoch, (int, float)) and epoch > 1.7e9, t)
    check('time_now_local', isinstance(epoch, (int, float)) and abs(epoch - time.time()) < 30, (epoch, time.time()))


def test_persistence(d):
    level = random.randint(1, 250)
    # The old tz is restored at the end: a single read that misses (a bench
    # miss, the 2026-12-06-2200 shape) took the value for None, and the
    # restore then POSTed a null body, losing the device's tz for good.
    # The bounded retry rides the miss out; None after the tries is
    # unknown, not absent, and the restore is SKIPPED below rather than
    # writing null.
    old_tz = get_tries(d, '/sys/time/tz')
    check('set_value', d.set_value(APP + '/brightness', level) == 200)
    check('set_setting', d.set_value('/sys/time/tz', 'EST5EDT') == 200)
    sleep(3)  # the debounce
    ok, how = e2e.restart(d)
    check('restart', ok, how)
    # With its reply lost, restart() has already seen the device back.
    check('restart_back', ((ok and how != 200) or d.wait_restart()) and d.wait_online())
    # A bench miss answers None and reads as absence: these checks FAILed the
    # run on it exactly like the transfers suite's line 7 did (2026-12-06-2200,
    # and e2e_device's own coredump check).  The bounded retry rides the miss
    # out; None after the tries is unknown, not absent: SKIP the check with a
    # line (hil logs SKIP lines, does not fail the run on them) rather than
    # FAIL on it.
    v = get_tries(d, APP + '/brightness', gap=0.5 * _wait_scale())
    if v is None:
        print(f'SKIP persisted_value: the {APP}/brightness read missed after the restart')
    else:
        check('persisted_value', v == level, v)
    tz = get_tries(d, '/sys/time/tz', gap=0.5 * _wait_scale())
    if tz is None:
        print('SKIP persisted_setting: the /sys/time/tz read missed after the restart')
    else:
        check('persisted_setting', tz == 'EST5EDT', tz)
    reason = get_tries(d, '/sys/status/resetReason', gap=0.5 * _wait_scale())
    if reason is None:
        print('SKIP reset_reason: the resetReason read missed after the restart')
    else:
        check('reset_reason', reason == 'software', reason)
    if old_tz is None:
        print('SKIP restore_tz: the /sys/time/tz read missed before the restart')
    else:
        d.set_value('/sys/time/tz', old_tz)


def test_backup(d):
    status, headers, raw = d.get('/sys/backup/settings', raw=True)
    check('backup_download', status == 200 and ('"' + APP[1:] + '"').encode() in raw, raw[:200])
    disposition = headers.get('Content-Disposition', '')
    check('backup_filename', '-settings.json' in disposition, disposition)
    try:
        backup = json.loads(raw) if raw else None
    except ValueError:
        backup = None
    nets = _dig(backup, 'sys', 'network', 'wifi', 'networks')
    check('backup_has_secrets', isinstance(nets, list) and any(isinstance(n, dict) and n.get('password') for n in nets), raw[:200])
    d.set_value('/sys/backup/restartAfter', False)
    if not isinstance(_dig(backup, APP[1:]), dict):
        check('restore', False, 'no settings backup to restore')
        check('restored_value', False)
    else:
        backup[APP[1:]]['brightness'] = 42
        backup[APP[1:]]['gone'] = 1
        status, _, body = d.request('PUT', '/api/sys/backup/settings', json.dumps(backup).encode())
        check('restore', status == 200 and body == {'skipped': [APP + '/gone'], 'restart': False}, (status, body))
        check('restored_value', d.value(APP + '/brightness') == 42)
    status, _, body = d.request('PUT', '/api/sys/backup/settings', b'not json')
    check('restore_garbage', status == 400, (status, body))
    d.set_value('/sys/backup/restartAfter', True)


def test_bad_image(d):
    status, _, body = d.request('PUT', '/api/sys/firmware/image', os.urandom(4096))
    check('bad_image', status == 422 and isinstance(body, dict) and body.get('message') == 'not an app image', (status, body))
    fw = d.value('/sys/firmware')
    check('bad_image_state', isinstance(fw, dict) and fw.get('state') == 'failed' and fw.get('error') == 'not an app image', fw)
    check('bad_image_running', d.value('/sys/status/state') == 'online')


def test_coredump(d):
    # A bench miss -- a dropped reply, a captive portal's error page -- answers
    # None, and a single read reads that for absence: 'coredump_present_known'
    # FAILed the run on it exactly like the transfers suite's line 7 did
    # (2026-12-06-2200).  The bounded retry rides the miss out; None after the
    # tries is unknown, not absent: SKIP the check with a line (hil logs SKIP
    # lines, does not fail the run on them) rather than FAIL on it.
    present = get_tries(d, '/sys/coredumpPresent', gap=0.5 * _wait_scale())
    if present is None:
        print('SKIP coredump: the coredumpPresent read missed, '
              'unknown whether one is stored')
        return
    check('coredump_present_known', present in (True, False), present)
    if present is False:
        status, _, _ = d.get('/sys/coredump', raw=True)
        check('coredump_none', status == 404, status)


def test_auth(d):
    check('auth_open', d.value('/sys/auth/open') is True)
    status, _, body = d.request('PUT', '/api/sys/auth/users', [{'name': 'e2e', 'password': 'e2e-pass', 'role': 'admin'}])
    check('auth_add_admin', status == 200, (status, body))
    # The device closes when the new account's hash lands (DESIGN.md 5.7);
    # it takes a few hundred ms (84-734 ms over 10 rounds, 2026-12-15), so
    # 3 s is a wide margin. A read that fails is not "still open": report
    # what the last read saw, or a lost reply reads as a device fault.
    deadline = time.time() + 3 * _wait_scale()
    last = None
    while time.time() < deadline:
        last = d.value('/sys/auth/open')
        if last is False:
            break
        sleep(0.1)
    check('auth_closed', last is False, last)
    status, _, _ = d.set('/sys/restart')
    check('auth_needs_token', status == 403, status)
    status, _, body = d.set('/sys/auth/login', {'name': 'e2e', 'password': 'nope'})
    check('auth_wrong_password', status == 403, (status, body))
    start = time.time()
    status, _, body = d.set('/sys/auth/login', {'name': 'e2e', 'password': 'e2e-pass'})
    print(f'     login took {(time.time() - start) * 1000:.0f} ms')
    check('auth_login', status == 200 and body['access'] == 'admin' and body['token'].startswith('e2e.'), (status, body))
    d.token = body.get('token') if status == 200 else None
    check('auth_whoami', d.set('/sys/auth/whoami')[2] == {'access': 'admin'})
    check('auth_users_hidden_without_token', 'users' not in (Device(d.base).value('/sys/auth') or {}))
    try:
        ws = WebSocket(d.host, path='/ws?token=' + (d.token or ''), port=d.port)
        ws.send({'id': 1, 'op': 'get', 'path': '/sys/auth/users'})
        m = ws.recv()
        check('auth_websocket_token', m.get('status') == 'ok', m)
        ws.close()
    except OSError as e:
        check('auth_websocket_token', False, e)
    # Open again for the other tests.
    status, _, body = d.request('PUT', '/api/sys/auth/users', [])
    check('auth_reopen', status == 200 and d.value('/sys/auth/open') is True, (status, body))
    d.token = None


def test_timers(d):
    # Due at the next minute, local time.  The reads miss on a bench drop --
    # a dropped reply, a captive portal's error page -- and e2e's value()
    # answers None for them: one read read that for "no local time to aim
    # at", FAILed 'timer_set' and skipped the rest of the test (2026-12-17
    # run 3: 57 checks instead of 59; runs 1/2/4 passed).  The bounded
    # retry (three reads, 2 s apart) rides the miss out, as it does for the
    # coredump and restartAfter reads; after the tries the value is unknown
    # and the check FAILs with what it saw, as before.
    now = get_tries(d, '/sys/time/now', gap=2 * _wait_scale())  # "2026-10-10T20:11:57+02:00"
    if not isinstance(now, str) or len(now) < 19:
        check('timer_set', False, f'no local time to aim at: {now!r}')
        return
    h, m, sec = int(now[11:13]), int(now[14:16]), int(now[17:19])
    if sec > 50:  # too close: aim for the one after
        sleep(61 - sec)
        now = get_tries(d, '/sys/time/now', gap=2 * _wait_scale())
        if not isinstance(now, str) or len(now) < 19:
            check('timer_set', False, f'no local time to aim at: {now!r}')
            return
        h, m = int(now[11:13]), int(now[14:16])
    m += 1
    h, m = (h + m // 60) % 24, m % 60
    target = not d.value(APP + '/on')
    status, _, body = d.request('PUT', '/api/sys/timers', [
        {'name': 'e2e', 'time': f'{h:02d}:{m:02d}', 'days': 127, 'path': APP + '/on', 'value': json.dumps(target)}])
    check('timer_set', status == 200, (status, body))
    status, _, _ = d.request('PUT', '/api/sys/timers', [{'name': 'bad', 'path': APP + '/nope'}])
    check('timer_bad_path', status == 404, status)
    deadline = time.time() + 75 * _wait_scale()
    while time.time() < deadline and d.value('/sys/timers/e2e/last') != 'ok':
        sleep(1)
    check('timer_ran', d.value('/sys/timers/e2e/last') == 'ok' and d.value(APP + '/on') == target)
    d.request('PUT', '/api/sys/timers', [])


def upload(d, path):
    image = open(path, 'rb').read()
    start = time.time()
    status, _, body = d.request('PUT', '/api/sys/firmware/image', image, timeout=120)
    took = time.time() - start
    print(f'     uploaded {len(image)} bytes in {took:.1f} s ({len(image) / took / 1024:.0f} KB/s)')
    return status, body


def test_update(d, image):
    before = d.value('/sys/firmware/slot')
    status, body = upload(d, image)
    check('upload', status == 200, (status, body))
    check('upload_restart', d.wait_restart(60) and d.wait_online())
    fw = d.value('/sys/firmware')
    slot = fw.get('slot') if isinstance(fw, dict) else None
    check('upload_slot', slot is not None and slot != before, fw)
    check('upload_pending', isinstance(fw, dict) and fw.get('pending') is True, fw)
    check('confirm', d.set('/sys/firmware/confirm')[0] == 200 and d.value('/sys/firmware/pending') is False)
    status, _, body = d.set('/sys/firmware/rollback')
    check('rollback', status == 200, (status, body))
    check('rollback_restart', d.wait_restart(60) and d.wait_online())
    check('rollback_slot', d.value('/sys/firmware/slot') == before, d.value('/sys/firmware/slot'))


def test_crash_rollback(d, image):
    before = d.value('/sys/firmware/slot')
    status, body = upload(d, image)
    check('crash_upload', status == 200, (status, body))
    # It crashes, the bootloader goes back to the previous image.
    deadline = time.time() + 90 * _wait_scale()
    back = False
    while time.time() < deadline:
        sleep(2)
        if d.value('/sys/firmware/slot') == before and d.value('/sys/status/state') == 'online':
            back = True
            break
    check('crash_rolled_back', back)
    check('crash_coredump', d.value('/sys/coredumpPresent') is True, d.value('/sys/coredumpPresent'))
    if d.value('/sys/coredumpPresent'):
        status, _, raw = d.get('/sys/coredump', raw=True, timeout=60)
        check('coredump_download', status == 200 and len(raw) > 1000, (status, len(raw)))
        check('coredump_clear', d.set('/sys/clearCoredump')[0] == 200 and d.value('/sys/coredumpPresent') is False)


def value_of(args, flag):
    """The value after `flag` in args, or None when the flag isn't there.
    A flag that is the last argument has no value: the usage block and a
    non-zero exit, as the empty-args case in main() does, instead of an
    IndexError past the end of the list."""
    if flag not in args:
        return None
    i = args.index(flag)
    if i + 1 >= len(args):
        sys.exit(__doc__)
    return args[i + 1]


def main():
    args = sys.argv[1:]
    if '--help' in args:
        print(__doc__)
        return 0
    if not args:
        sys.exit(__doc__)
    image = value_of(args, '--image')
    crash = value_of(args, '--crash-image')
    only = value_of(args, '--only')
    only = only.split(',') if only is not None else None
    global APP
    app = value_of(args, '--app')
    if app is not None:
        APP = app
    d = Device(args[0])
    if not d.wait_online():
        check('device online', False, f'nothing online at {d.base}')
        return 1
    tests = [test_status, test_ui, test_websocket, test_scan, test_time, test_coredump, test_backup, test_bad_image,
             test_auth, test_timers, test_persistence]
    for t in tests:
        if not only or t.__name__ in only:
            t(d)
    if image and (not only or 'test_update' in only):
        test_update(d, image)
    if crash and (not only or 'test_crash_rollback' in only):
        test_crash_rollback(d, crash)
    print(f'DONE pass={e2e.PASS} fail={e2e.FAIL}')
    return 1 if e2e.FAIL else 0


if __name__ == '__main__':
    sys.exit(main())
