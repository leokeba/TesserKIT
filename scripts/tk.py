#!/usr/bin/env -S uv run --quiet --script
# /// script
# requires-python = ">=3.9"
# dependencies = ["pyserial"]
# ///
"""tk: everyday commands for TesserKIT, its siblings and the boards on the desk.

Boards by name, from test/hil_boards.json (gitignored; the format of
test/hil_boards.example.json, shared with test/hil.py), or $TK_BOARDS.
Wherever a command takes a board, a port (/dev/...) or a URL (http://...)
works too.

  tk boards [--mac]                  the boards file's boards, and the other serial ports
  tk mac BOARD                       read a board's MAC over serial
  tk flash BOARD BUILD_DIR           a build's whole flash set (settings kept)
  tk flash BOARD --release [TAG] --image NAME
                                     a GitHub release's app (NAME: full, classic,
                                     classic-gledopto, minimal, psram; settings kept)
  tk flash BOARD --release ... --factory
                                     the release's factory image (erases the settings)
  tk monitor BOARD [--seconds N] [--reset]
  tk serial-test BOARD               which "serialOpen" mode opens its port without a reset
  tk get BOARD /sys/status [--serial]
  tk set BOARD /sys/name '"lamp"' [--serial]
  tk backup BOARD [--flash] [-o FILE]   settings JSON over HTTP; --flash: the whole flash
  tk restore BOARD FILE              a settings .json (over HTTP) or a whole-flash .bin
  tk test [REPO] [--gcc] [FILTER]    host tests (REPO: TesserKIT, TesserAPI, NowTP, TesserUI)
  tk lint [REPO]                     pyflakes, shellcheck, actionlint, and the docs checks

Every command that writes a board's flash reads its MAC first and refuses a
board whose MAC isn't the one the boards file gives, and any port or MAC
listed in the boards file's "neverTouch" (["/dev/cu.usbserial-7",
"b0:a7:32:14:b2:58"]) is never opened or flashed.

A board's entry: "name", "port", "mac", "url" (http://<ip>), and optionally
"baud" (esptool's, default 460800; CH340 boards want 115200), "target"
(esp32, esp32s3, esp32c3: for --release), "token", and "serialOpen" ("keep",
the default, or "release": how to open its port without resetting it; `tk
serial-test BOARD` finds out). test/hil.py ignores the fields it doesn't use.

Signed-in devices (secure mode): --token, or $TK_TOKEN, or a board's "token"
in the boards file; `--user NAME` signs in first (the password is asked).

Run it as scripts/tk.py (uv provides pyserial), or link it into your PATH:
  ln -s "$PWD/scripts/tk.py" ~/.local/bin/tk
"""
import argparse
import getpass
import hashlib
import json
import os
import shutil
import subprocess
import sys
import time
import urllib.error
import urllib.request

KIT = os.path.dirname(os.path.dirname(os.path.abspath(os.path.realpath(__file__))))
DEV = os.path.dirname(KIT)
REPOS = ('TesserKIT', 'TesserAPI', 'TesserUI', 'NowTP')
GITHUB = 'https://github.com/leokeba/TesserKIT/releases'
CACHE = os.path.join(os.path.expanduser('~'), '.cache', 'tesserkit')


def die(msg, code=1):
    print(f'tk: {msg}', file=sys.stderr)
    sys.exit(code)


def say(msg):
    print(msg, flush=True)


# ---- boards -----------------------------------------------------------------

def boards_file():
    return os.environ.get('TK_BOARDS') or os.path.join(KIT, 'test', 'hil_boards.json')


def load_boards():
    path = boards_file()
    if not os.path.exists(path):
        return {}, []
    try:
        cfg = json.load(open(path))
    except ValueError as e:
        die(f'{path}: {e}')
    boards = {b['name']: b for b in cfg.get('boards', []) if isinstance(b, dict) and b.get('name')}
    return boards, [str(x).lower() for x in cfg.get('neverTouch', [])]


def same_port(a, b):
    """Two names of one port: /dev/serial/by-path/... links to /dev/ttyUSB3."""
    return bool(a and b) and (a == b or os.path.realpath(a) == os.path.realpath(b))


def never_port(port, never):
    return any(x.startswith('/dev/') and same_port(port, x) for x in never) or port.lower() in never


class Board:
    """A board from the boards file, or one named by its port or URL."""

    def __init__(self, spec):
        boards, self.never = load_boards()
        self.name = spec
        b = boards.get(spec)
        if b is None:
            lower = {k.lower(): v for k, v in boards.items()}
            b = lower.get(spec.lower())
        if b is None and spec.startswith('/dev/'):
            b = next((x for x in boards.values() if x.get('port') == spec), {'port': spec})
        if b is None and spec.startswith(('http://', 'https://')):
            b = next((x for x in boards.values() if x.get('url', '').rstrip('/') == spec.rstrip('/')), {'url': spec})
        if b is None:
            names = ', '.join(boards) or f'none: {boards_file()} is missing or empty'
            die(f'no board {spec!r} (the boards file has: {names}); a port or a URL works too')
        self.cfg = b
        self.name = b.get('name', spec)
        self.port = b.get('port')
        self.mac = (b.get('mac') or '').lower() or None
        self.url = (b.get('url') or '').rstrip('/') or None
        self.baud = int(b.get('baud', 460800))
        self.target = b.get('target', 'esp32')

    def need_port(self):
        if not self.port:
            die(f'{self.name}: no port (add "port" to its entry in {boards_file()})')
        if never_port(self.port, self.never):
            die(f'{self.port} is listed in neverTouch: not opening it')
        if not os.path.exists(self.port):
            die(f'{self.name}: {self.port} is not there (unplugged, or the port moved: `tk boards`)')
        return self.port

    def need_url(self):
        if not self.url:
            die(f'{self.name}: no URL (add "url" to its entry in {boards_file()}, or pass http://<ip>)')
        return self.url

    def check_mac(self):
        """Read the MAC and refuse a board that isn't this one: before any write."""
        port = self.need_port()
        got = read_mac(port)
        if got is None:
            die(f'{port}: no MAC read (is a monitor holding the port? is it an Espressif chip?)')
        if got in self.never:
            die(f'{port} has MAC {got}, listed in neverTouch: not touching it')
        if self.mac and got != self.mac:
            die(f'{self.name}: {port} has MAC {got}, expected {self.mac}: not touching it')
        if not self.mac:
            say(f'{port}: MAC {got} (not in the boards file: no name to check it against)')
        return got


def esptool(*args, **kw):
    return subprocess.run(['uvx', '--quiet', 'esptool', *args], **kw)


def read_mac(port):
    p = esptool('--port', port, '--baud', '115200', 'read-mac', capture_output=True, text=True, timeout=60)
    for line in p.stdout.splitlines():
        if line.startswith('MAC:'):
            return line.split()[1].lower()
    return None


def cmd_boards(a):
    from serial.tools import list_ports
    boards, never = load_boards()
    ports = {p.device: p for p in list_ports.comports()}
    if sys.platform == 'darwin':  # each port is there as tty.* and cu.*: keep cu.*
        ports = {k: v for k, v in ports.items() if '/tty.' not in k}
    say(f'Boards file: {boards_file()}' + ('' if boards else ' (missing or empty: copy test/hil_boards.example.json)'))
    for name, b in boards.items():
        port = b.get('port', '')
        plugged = any(same_port(port, d) for d in ports)
        here = 'here' if plugged else 'not plugged in'
        line = f"  {name:16} {port or '-':34} {b.get('mac', '-'):18} {b.get('url', '-'):24} {here}"
        if a.mac and plugged and not never_port(port, never):
            got = read_mac(port)
            line += '' if got == (b.get('mac') or '').lower() else f'  MAC {got}: NOT THIS BOARD'
        say(line)
    known = [b.get('port') for b in boards.values()]
    others = [p for d, p in sorted(ports.items()) if not any(same_port(d, k) for k in known)
              and 'Bluetooth' not in d and 'debug-console' not in d]
    if others:
        say('Other serial ports:')
        for p in others:
            tag = '  neverTouch' if never_port(p.device, never) else ''
            mac = ''
            if a.mac and not tag:
                mac = f'  MAC {read_mac(p.device)}'
            say(f'  {p.device:34} {p.description or ""} {("sn " + p.serial_number) if p.serial_number else ""}{mac}{tag}')
    if not a.mac:
        say('(--mac reads each port\'s MAC: opening a port resets most boards)')


def cmd_mac(a):
    b = Board(a.board)
    say(b.check_mac())


# ---- flashing ---------------------------------------------------------------

def run_reset(port):
    # write-flash's own reset has left boards in their ROM (test/hil.py, 2026-10-15).
    esptool('--port', port, '--baud', '115200', 'run', capture_output=True, timeout=60)


def partitions(port):
    """{name: (type, subtype, offset, size)} read off the board's partition table."""
    out = os.path.join(CACHE, 'pt.bin')
    os.makedirs(CACHE, exist_ok=True)
    p = esptool('--port', port, '--baud', '115200', 'read-flash', '0x8000', '0xc00', out,
                capture_output=True, text=True, timeout=120)
    if p.returncode:
        die(f'reading the partition table failed:\n{p.stdout}{p.stderr}')
    return parse_partitions(open(out, 'rb').read())


def parse_partitions(data):
    table = {}
    for i in range(0, len(data), 32):
        e = data[i:i + 32]
        if e[:2] != b'\xaa\x50':
            break
        name = e[12:28].split(b'\0')[0].decode(errors='replace')
        table[name] = (e[2], e[3], int.from_bytes(e[4:8], 'little'), int.from_bytes(e[8:12], 'little'))
    return table


def release_asset(tag, image, target, factory):
    name = f"tesserkit-{image}-{target}{'-factory' if factory else ''}.bin"
    url = f'{GITHUB}/download/{tag}/{name}' if tag else f'{GITHUB}/latest/download/{name}'
    dest = os.path.join(CACHE, tag or 'latest', name)
    if tag and os.path.exists(dest):
        return dest
    os.makedirs(os.path.dirname(dest), exist_ok=True)
    say(f'downloading {url}')
    try:
        with urllib.request.urlopen(url, timeout=60) as r, open(dest + '.part', 'wb') as f:
            shutil.copyfileobj(r, f)
    except urllib.error.HTTPError as e:
        die(f'{url}: {e.code} (no such release or image: see {GITHUB})')
    except OSError as e:
        die(f'{url}: {e}')
    os.replace(dest + '.part', dest)
    return dest


def wait_online(b, seconds=90):
    if not b.url:
        return
    say(f'waiting for {b.url} (at most {seconds} s)')
    end = time.time() + seconds
    while time.time() < end:
        try:
            v = http(b, 'GET', '/sys/status', timeout=3, quiet=True)
            ver = http(b, 'GET', '/sys/firmware/version', timeout=3, quiet=True)
            say(f"  online: firmware {ver}, heap {v.get('heap', '?') if isinstance(v, dict) else '?'}")
            return
        except SystemExit:
            time.sleep(3)
    say('  not online yet: `tk monitor` shows what it does')


def cmd_flash(a):
    b = Board(a.board)
    if bool(a.build_dir) == bool(a.release is not None):
        die('give a build directory, or --release [TAG] --image NAME')
    port = b.need_port()
    baud = str(a.baud or b.baud)
    if a.build_dir:
        args = os.path.join(a.build_dir, 'flash_args')
        if not os.path.exists(args):
            die(f'{args} missing: build first (idf.py ... build)')
        b.check_mac()
        say(f'flashing {b.name} from {a.build_dir} at {baud} baud (NVS untouched: settings kept)')
        rc = esptool('--port', port, '--baud', baud, 'write-flash', '@flash_args', cwd=a.build_dir).returncode
    else:
        if not a.image:
            die('--release needs --image (full, classic, classic-gledopto, minimal, psram)')
        target = a.target or b.target
        path = release_asset(a.release or None, a.image, target, a.factory)
        b.check_mac()
        if a.factory:
            say(f'flashing {b.name} with {os.path.basename(path)} at 0x0: the whole flash, settings erased')
            rc = esptool('--port', port, '--baud', baud, 'write-flash', '0x0', path).returncode
        else:
            pt = partitions(port)
            ota0, otadata = pt.get('ota_0'), next((v for v in pt.values() if v[0] == 1 and v[1] == 0), None)
            if not ota0 or not otadata:
                die(f'{b.name} has no ota_0/otadata partitions ({", ".join(pt) or "no table"}): '
                    'use --factory for a board coming from other firmware')
            if os.path.getsize(path) > ota0[3]:
                die(f'{os.path.basename(path)} is larger than ota_0 ({ota0[3]} bytes)')
            say(f'flashing {b.name}: {os.path.basename(path)} into ota_0 at {ota0[2]:#x}, otadata erased '
                '(boots ota_0); settings kept')
            rc = esptool('--port', port, '--baud', baud, 'write-flash', hex(ota0[2]), path).returncode
            if rc == 0:
                rc = esptool('--port', port, '--baud', '115200', 'erase-region',
                             hex(otadata[2]), hex(otadata[3])).returncode
    if rc:
        die('flashing failed')
    run_reset(port)
    say(f'{b.name} flashed')
    if a.wait:
        wait_online(b)


# ---- serial -----------------------------------------------------------------

SERIAL_MODES = ('keep', 'release')


def open_serial(b, reset=False, mode=None):
    """The board's console at 115200, opened as its "serialOpen" says.

    ESP boards reset through EN when RTS and DTR disagree (the two-transistor
    auto-reset circuit, and USB-Serial-JTAG's emulation of it). keep (the
    default): DTR and RTS stay as the driver raises them, both together, and
    stay so when the port closes (HUPCL cleared), so neither opening nor
    closing resets. release: both dropped before opening, DTR first (the old
    way, TesserAPI's e2e_serial.py): a short DTR-low RTS-high moment that
    resets most boards, for those it doesn't. `tk serial-test BOARD` tells.
    """
    import serial
    mode = mode or b.cfg.get('serialOpen', 'keep')
    if mode not in SERIAL_MODES:
        die(f'{b.name}: serialOpen {mode!r} is none of {", ".join(SERIAL_MODES)}')
    s = serial.Serial()
    s.port, s.baudrate, s.timeout = b.need_port(), 115200, 0.1
    if mode == 'release':
        s.dtr = s.rts = False
    s.open()
    if mode == 'keep':
        try:
            import termios
            attrs = termios.tcgetattr(s.fd)
            attrs[2] &= ~termios.HUPCL
            termios.tcsetattr(s.fd, termios.TCSANOW, attrs)
        except (ImportError, OSError, AttributeError):
            pass
    if reset:  # EN low through RTS, IO0 high (DTR low): a normal boot
        s.dtr = False
        s.rts = True
        time.sleep(0.1)
        s.rts = False
    return s


def cmd_monitor(a):
    b = Board(a.board)
    s = open_serial(b, a.reset)
    say(f'--- {b.name} {b.port} 115200' + (f', {a.seconds} s' if a.seconds else ', Ctrl-C to stop') + ' ---')
    end = time.time() + a.seconds if a.seconds else None
    try:
        while end is None or time.time() < end:
            data = s.read(max(1, s.in_waiting))
            if data:
                sys.stdout.write(data.decode('utf-8', 'replace'))
                sys.stdout.flush()
    except KeyboardInterrupt:
        pass
    finally:
        s.close()


def ask(s, op, path, body=None, timeout=8.0, seen=None):
    """One envelope on an open port, sent again each second until a reply
    (a board that just booted ignores what came before its transport)."""
    rid = int(time.time() * 1000) % 1000000
    env = {'id': rid, 'op': op, 'path': path}
    if body is not None:
        env['body'] = body
    buf, end, sent = b'', time.time() + timeout, 0.0
    while time.time() < end:
        if time.time() - sent >= 1.0:
            s.write(b'\n' + json.dumps(env).encode() + b'\n')
            sent = time.time()
        data = s.read(max(1, s.in_waiting))
        if seen is not None:
            seen.extend(data)
        buf += data
        while b'\n' in buf:
            line, buf = buf.split(b'\n', 1)
            text = line.decode('utf-8', 'replace')
            at = text.find('{"')  # log lines can share it
            if at < 0:
                continue
            try:
                msg = json.loads(text[at:])
            except ValueError:
                continue
            if msg.get('id') == rid:
                return msg
    return None


def envelope(b, op, path, body=None, timeout=8.0):
    """One request over the console UART (TesserAPI's serial envelopes)."""
    s = open_serial(b)
    try:
        msg = ask(s, op, path, body, timeout)
    finally:
        s.close()
    if msg is None:
        die(f'{b.port}: no reply in {timeout:.0f} s (does its firmware serve the console UART?)')
    return msg


def booted(data):
    return b'rst:0x' in data or b'ets Jul' in data or b'ESP-ROM:' in data


def cmd_serial_test(a):
    """Which serialOpen mode leaves the board running: each mode opens the
    port, asks the uptime, closes, then opens and asks again."""
    b = Board(a.board)
    say(f'{b.name}: each mode is tried twice (open, uptime, close); about 30 s')
    verdict = {}
    for mode in SERIAL_MODES:
        ups, opened = [], False
        for _ in range(2):
            seen = bytearray()
            s = open_serial(b, mode=mode)
            t = time.time()
            msg = ask(s, 'get', '/sys/status/uptime', seen=seen)
            time.sleep(0.5)
            seen.extend(s.read(max(1, s.in_waiting)))
            s.close()
            opened = opened or booted(bytes(seen))
            ups.append((t, msg.get('body') if msg and isinstance(msg.get('body'), (int, float)) else None))
            time.sleep(2)
        (t1, u1), (t2, u2) = ups
        if u1 is None or u2 is None:
            closed = 'unknown (no uptime over serial)'
        else:
            closed = 'yes' if u2 < u1 + (t2 - t1) - 2 and not opened else 'no'
        verdict[mode] = not opened and closed == 'no'
        say(f'  {mode:8} resets on open: {"yes" if opened else "no"}; on close: {closed}')
    good = [m for m in SERIAL_MODES if verdict[m]]
    if good:
        say(f'use "serialOpen": "{good[0]}" for {b.name} in {boards_file()}')
    else:
        say(f'{b.name} resets in every mode: its adapter or circuit resets on any open')


# ---- HTTP -------------------------------------------------------------------

def token_for(b, a=None):
    tok = getattr(a, 'token', None) or os.environ.get('TK_TOKEN') or b.cfg.get('token')
    user = getattr(a, 'user', None)
    if user:
        pw = getpass.getpass(f'{user}@{b.name} password: ')
        r = http(b, 'POST', '/sys/auth/login', {'name': user, 'password': pw}, token='')
        tok = r.get('token') if isinstance(r, dict) else None
        if not tok:
            die(f'sign-in refused: {r}')
    return tok


def http(b, method, path, body=None, token=None, timeout=10, raw=False, quiet=False):
    url = b.need_url() + '/api' + path
    data = None
    headers = {}
    if token:
        headers['Authorization'] = 'Bearer ' + token
    if isinstance(body, (bytes, bytearray)):
        data = bytes(body)
        headers['Content-Type'] = 'application/json'
    elif body is not None:
        data = json.dumps(body).encode()
        headers['Content-Type'] = 'application/json'
    req = urllib.request.Request(url, data=data, method=method, headers=headers)
    try:
        with urllib.request.urlopen(req, timeout=timeout) as r:
            payload = r.read()
            if raw:
                return payload, dict(r.headers)
    except urllib.error.HTTPError as e:
        text = e.read().decode('utf-8', 'replace')
        if quiet:
            sys.exit(1)
        hint = ' (signed-in device: --token, $TK_TOKEN or --user)' if e.code in (401, 403) else ''
        die(f'{method} {url}: {e.code} {text}{hint}')
    except OSError as e:
        if quiet:
            sys.exit(1)
        die(f'{method} {url}: {getattr(e, "reason", e)}')
    if not payload:
        return None
    try:
        return json.loads(payload)
    except ValueError:
        return payload.decode('utf-8', 'replace')


def show(v):
    print(json.dumps(v, indent=2, ensure_ascii=False))  # JSON, so `tk set B P "$(tk get B P)"` round-trips


def parse_value(text):
    try:
        return json.loads(text)
    except ValueError:
        return text  # a bare word is a string: tk set lamp /sys/name lamp


def cmd_get(a):
    b = Board(a.board)
    if a.serial:
        r = envelope(b, 'get', a.path)
        if r.get('status') not in ('ok', 200):
            die(f"{r.get('status')}: {r.get('body')}")
        return show(r.get('body'))
    show(http(b, 'GET', a.path, token=token_for(b, a)))


def cmd_set(a):
    b = Board(a.board)
    value = parse_value(a.value)
    if a.serial:
        r = envelope(b, 'set', a.path, value)
        if r.get('status') not in ('ok', 200):
            die(f"{r.get('status')}: {r.get('body')}")
        return show(r.get('body') if r.get('body') is not None else 'ok')
    r = http(b, 'POST', a.path, value, token=token_for(b, a))
    show(r if r is not None else 'ok')


# ---- backups ----------------------------------------------------------------

def stamp():
    return time.strftime('%Y%m%d-%H%M')


def sha1(path):
    h = hashlib.sha1()
    with open(path, 'rb') as f:
        for chunk in iter(lambda: f.read(1 << 20), b''):
            h.update(chunk)
    return h.hexdigest()


def cmd_backup(a):
    b = Board(a.board)
    if a.flash:
        mac = b.check_mac()
        out = a.output or f"{b.name}-{mac.replace(':', '')}-{stamp()}.bin"
        say(f'reading the whole flash of {b.name} into {out} (4 MB: about 6 min at 115200, 1 at 460800)')
        rc = esptool('--port', b.port, '--baud', str(a.baud or b.baud), 'read-flash', '0', 'ALL', out).returncode
        if rc:
            die('reading the flash failed')
        run_reset(b.port)
        say(f'{out}: {os.path.getsize(out)} bytes, sha1 {sha1(out)}')
        say(f'restore with: tk restore {b.name} {out}')
        return
    payload, _ = http(b, 'GET', '/sys/backup/settings', token=token_for(b, a), raw=True)
    out = a.output or f'{b.name}-settings-{stamp()}.json'
    with open(out, 'wb') as f:
        f.write(payload)
    say(f'{out}: {len(payload)} bytes (it holds Wi-Fi passwords and accounts: keep it private)')


def cmd_restore(a):
    b = Board(a.board)
    if not os.path.exists(a.file):
        die(f'{a.file}: no such file')
    if a.file.endswith('.json'):
        data = open(a.file, 'rb').read()
        try:
            json.loads(data)
        except ValueError as e:
            die(f'{a.file}: not JSON ({e})')
        r = http(b, 'PUT', '/sys/backup/settings', data, token=token_for(b, a), timeout=30)
        show(r)
        if isinstance(r, dict) and r.get('restart'):
            say('the device restarts to apply them')
        return
    b.check_mac()
    say(f'writing {a.file} (sha1 {sha1(a.file)}) over the whole flash of {b.name}')
    rc = esptool('--port', b.port, '--baud', str(a.baud or b.baud), 'write-flash', '0x0', a.file).returncode
    if rc:
        die('writing the flash failed')
    run_reset(b.port)
    say(f'{b.name} restored')


# ---- repositories -----------------------------------------------------------

def repo_dir(name):
    name = name or 'TesserKIT'
    path = name if os.path.isdir(name) and os.path.sep in name else os.path.join(DEV, name)
    if not os.path.isdir(path):
        die(f'{path}: no such repository (siblings are looked for beside TesserKIT: {DEV})')
    return os.path.abspath(path)


def run(cmd, cwd, label):
    say(f'--- {label}')
    return subprocess.run(cmd, cwd=cwd, shell=isinstance(cmd, str)).returncode


def cmd_test(a):
    path = repo_dir(a.repo)
    name = os.path.basename(path)
    if name == 'TesserUI' and not os.path.exists(os.path.join(path, 'CMakeLists.txt')):
        die('TesserUI: run `pnpm test` there')
    if a.gcc:
        if not shutil.which('docker'):
            die('--gcc needs Docker')
        script = ('set -e; apt-get -qq update >/dev/null; apt-get -qq install -y cmake >/dev/null; '
                  'cmake -S . -B /b -Wno-dev >/dev/null; cmake --build /b -j"$(nproc)"; '
                  f'ctest --test-dir /b --output-on-failure {"-R " + a.filter if a.filter else ""}')
        cmd = ['docker', 'run', '--rm', '-v', f'{DEV}:/src', '-w', f'/src/{name}', '--tmpfs', '/b:exec',
               'gcc:14', 'bash', '-c', script]
        sys.exit(run(cmd, path, f'{name}, gcc:14'))
    build = os.path.join(path, 'build')
    for cmd in (['cmake', '-S', '.', '-B', build, '-Wno-dev'], ['cmake', '--build', build, '-j']):
        if run(cmd, path, name):
            die('build failed')
    cmd = ['ctest', '--test-dir', build, '--output-on-failure'] + (['-R', a.filter] if a.filter else [])
    sys.exit(run(cmd, path, name))


def tracked(path, *patterns):
    p = subprocess.run(['git', 'ls-files', '-z', '--', *patterns], cwd=path, capture_output=True)
    return [f for f in p.stdout.decode().split('\0') if f]


def cmd_lint(a):
    path = repo_dir(a.repo)
    name = os.path.basename(path)
    failed = []
    py = [f for f in tracked(path, '*.py') if not f.startswith(('managed_components/', 'examples/'))]
    if py and run(['uvx', '--quiet', 'pyflakes', *py], path, f'pyflakes ({len(py)} files)'):
        failed.append('pyflakes')
    sh = tracked(path, '*.sh')
    if sh and run(['uvx', '--quiet', '--from', 'shellcheck-py', 'shellcheck', *sh], path, 'shellcheck'):
        failed.append('shellcheck')
    if os.path.isdir(os.path.join(path, '.github', 'workflows')):
        # actionlint checks run: blocks only with shellcheck on its PATH (GitHub's runners have it).
        if run(['uv', 'run', '--quiet', '--no-project', '--with', 'shellcheck-py', '--with', 'actionlint-py',
                'actionlint'], path, 'actionlint'):
            failed.append('actionlint')
    md = os.path.join(KIT, 'scripts', 'md_breaks.py')
    docs = [f for f in ('docs/DESIGN.md', 'AGENTS.md') if os.path.exists(os.path.join(path, f))]
    if name == 'TesserKIT' and docs and run([sys.executable, md, '--check', *docs], path, 'one sentence per line'):
        failed.append('md_breaks')
    refs = os.path.join(path, 'test', 'spec_refs.py')
    if os.path.exists(refs) and run([sys.executable, refs], path, 'DESIGN.md references'):
        failed.append('spec_refs')
    say(f'lint {name}: ' + ('failed: ' + ', '.join(failed) if failed else 'clean'))
    sys.exit(1 if failed else 0)


# ---- main -------------------------------------------------------------------

def main():
    ap = argparse.ArgumentParser(prog='tk', description=__doc__.split('\n\n')[0],
                                 epilog='tk <command> --help for each; scripts/tk.py\'s header has the overview.')
    sub = ap.add_subparsers(dest='cmd', required=True)

    def board_cmd(name, fn, help_text):
        p = sub.add_parser(name, help=help_text)
        p.add_argument('board', help='a name from the boards file, a port or a URL')
        p.set_defaults(fn=fn)
        return p

    def auth(p):
        p.add_argument('--token', help='a bearer token (else $TK_TOKEN, or the board\'s "token")')
        p.add_argument('--user', help='sign in as this account first (the password is asked)')

    p = sub.add_parser('boards', help='the boards file\'s boards, and the other serial ports')
    p.add_argument('--mac', action='store_true', help='read each port\'s MAC (resets most boards)')
    p.set_defaults(fn=cmd_boards)

    board_cmd('mac', cmd_mac, 'read a board\'s MAC and check it against the boards file')

    p = board_cmd('flash', cmd_flash, 'flash a build directory, or a GitHub release')
    p.add_argument('build_dir', nargs='?', help='an ESP-IDF build directory (its flash_args)')
    p.add_argument('--release', nargs='?', const='', metavar='TAG', help='a release (default: the latest)')
    p.add_argument('--image', help='with --release: full, classic, classic-gledopto, minimal or psram')
    p.add_argument('--target', help='with --release: esp32, esp32s3, esp32c3 (else the board\'s "target", or esp32)')
    p.add_argument('--factory', action='store_true', help='with --release: the whole flash at 0x0, erasing the settings')
    p.add_argument('--baud', type=int, help='else the board\'s "baud", or 460800 (CH340 boards want 115200)')
    p.add_argument('--wait', action='store_true', help='then wait for the board to answer on its URL')

    p = board_cmd('monitor', cmd_monitor, 'print the serial console')
    p.add_argument('--seconds', type=float, help='stop after this long (default: Ctrl-C)')
    p.add_argument('--reset', action='store_true', help='reset the board first')

    board_cmd('serial-test', cmd_serial_test, 'find the serialOpen mode that doesn\'t reset the board')

    p = board_cmd('get', cmd_get, 'read a path of the tree')
    p.add_argument('path', help='e.g. /sys/status')
    p.add_argument('--serial', action='store_true', help='over the console UART instead of HTTP')
    auth(p)

    p = board_cmd('set', cmd_set, 'write a value, or call an action, at a path')
    p.add_argument('path', help='e.g. /sys/name')
    p.add_argument('value', help='JSON (\'"lamp"\', 42, true, {"a": 1}); a bare word is a string')
    p.add_argument('--serial', action='store_true', help='over the console UART instead of HTTP')
    auth(p)

    p = board_cmd('backup', cmd_backup, 'save the settings (JSON over HTTP), or the whole flash')
    p.add_argument('--flash', action='store_true', help='the whole flash over serial, with its sha1')
    p.add_argument('-o', '--output', help='the file (default: <board>-settings-<time>.json, <board>-<mac>-<time>.bin)')
    p.add_argument('--baud', type=int)
    auth(p)

    p = board_cmd('restore', cmd_restore, 'put back a settings .json (HTTP) or a whole-flash .bin (serial)')
    p.add_argument('file')
    p.add_argument('--baud', type=int)
    auth(p)

    p = sub.add_parser('test', help='a repository\'s host tests')
    p.add_argument('repo', nargs='?', help='TesserKIT (default), TesserAPI, NowTP, or a path')
    p.add_argument('filter', nargs='?', help='only the ctest cases matching this')
    p.add_argument('--gcc', action='store_true', help='with GCC 14 in Docker, as CI\'s Linux jobs (stricter than clang)')
    p.set_defaults(fn=cmd_test)

    p = sub.add_parser('lint', help='pyflakes, shellcheck, actionlint and the docs checks')
    p.add_argument('repo', nargs='?', help='TesserKIT (default), TesserAPI, TesserUI, NowTP, or a path')
    p.set_defaults(fn=cmd_lint)

    a = ap.parse_args()
    a.fn(a)


if __name__ == '__main__':
    main()
