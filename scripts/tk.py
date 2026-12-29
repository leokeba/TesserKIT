#!/usr/bin/env -S uv run --quiet --script
# /// script
# requires-python = ">=3.9"
# dependencies = ["pyserial", "zeroconf"]
# ///
"""tk: everyday commands for TesserKIT, its siblings and the boards on the desk.

Boards by name, from test/hil_boards.json (gitignored; the format of
test/hil_boards.example.json, shared with test/hil.py), or $TK_BOARDS.
Wherever a command takes a board, a port (/dev/...) or a URL (http://...)
works too.

  tk boards [--mac]                  the boards file's boards, and the other serial ports
  tk mac BOARD                       read a board's MAC over serial
  tk flash BOARD BUILD_DIR           a build's whole flash set (settings kept)
  tk flash BOARD BUILD_DIR --erase   the whole flash erased first (settings gone)
  tk flash BOARD --release [TAG] --image NAME
                                     a GitHub release's app (NAME: full, classic,
                                     classic-gledopto, minimal, psram, tailscale;
                                     settings kept)
  tk flash BOARD --release ... --factory
                                     the release's factory image (erases the settings)
  tk monitor BOARD [--seconds N] [--reset]
  tk serial-test BOARD               which "serialOpen" mode opens its port without a reset
  tk get BOARD /sys/status [--serial]
  tk set BOARD /sys/name '"lamp"' [--serial]
  tk backup BOARD [--flash] [-o FILE]   settings JSON over HTTP; --flash: the whole flash
  tk restore BOARD FILE              a settings .json (over HTTP) or a whole-flash .bin
  tk wifi BOARD [SSID] [--serial]    save a Wi-Fi network on the board (the boards file's "wifi" by default)
  tk ota BOARD IMAGE.bin [--wait]    a firmware update over HTTP: no cable
  tk fleet BRIDGE [--image FILE]... the nodes behind a board on USB, and each one's update to
                                     the image of its own firmware (project and variant)
  tk log BOARD [--recent]            the device's log lines over the network
  tk watch BOARD PATH                a path's changes and events, live
  tk coredump BOARD [--serial] [--elf F]   fetch the stored core dump; without --elf, find the
                                   crashed build's ELF by the dump's hash (--search DIR,
                                   $TK_ELF_PATH, $TK_BUILD_ROOT/build-*, ./build-*, and the
                                   release's .elf with --image NAME), then decode it
  tk coredump --file DUMP [--search DIR]   decode a dump already fetched, with no board
  tk find [--seconds N]              TesserKIT devices on the network (mDNS)
  tk build PROFILE [--pinned] [--flash BOARD]  an example's firmware (full, classic,
                                     classic-gledopto, psram, minimal, tailscale), its
                                     room printed;
                                     in an application, its firmware/ with no PROFILE
  tk test [REPO] [--gcc] [FILTER]    host tests (REPO: TesserKIT, TesserAPI, NowTP, TesserUI,
                                     an application's directory name, or a path)
  tk lint [REPO]                     pyflakes, shellcheck, actionlint, and the docs checks
  tk check [REPO] [--quick]          before pushing: lint, tests, GCC 14, the Xtensa syntax check
  tk check --affected                lint, then only the tests the changes against origin/main can reach
                                     (an application: its firmware for each released chip)

An application is any repository with a deps.lock and an ESP-IDF project in
firmware/: its deps.lock names the libraries it builds on, found beside it or
through <NAME>_PATH / <NAME>_DIR (TESSERMOTION_PATH), and --pinned builds its
deps.lock's commits.
  tk check --install-hook            run `tk check --quick` before each git push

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
import base64
import getpass
import fnmatch
import glob
import hashlib
import json
import os
import re
import shlex
import shutil
import tempfile
import struct
import subprocess
import sys
import time
import urllib.error
import urllib.request

KIT = os.path.dirname(os.path.dirname(os.path.abspath(os.path.realpath(__file__))))
DEV = os.path.dirname(KIT)
REPOS = ('TesserKIT', 'TesserAPI', 'TesserUI', 'NowTP')
# A repository is known by its sources, not its directory's name: worktrees
# and the bench's task directories name checkouts otherwise.
MARKERS = {'TesserKIT': 'src/tesserkit', 'TesserAPI': 'src/tesser', 'TesserUI': 'src/tesserui', 'NowTP': 'src/nowtp'}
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


def only_listed():
    """The boards file's "onlyListed": tk reaches only the boards it lists,
    by port and by URL (a shared machine whose other boards and devices
    belong to someone else: the nightly bench)."""
    try:
        return bool(json.load(open(boards_file())).get('onlyListed'))
    except (OSError, ValueError, AttributeError):
        return False


def mac_at(url):
    """The MAC a TesserKIT device at this URL reports, lowercase; None if none answers."""
    try:
        with urllib.request.urlopen(url + '/api/sys/status/mac', timeout=3) as r:
            mac = json.loads(r.read())
        return mac.lower() if isinstance(mac, str) else None
    except (OSError, ValueError):
        return None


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
            b = next((x for x in boards.values() if same_port(x.get('port'), spec)), None)
            if b is None and only_listed():
                die(f'{spec} is not in {boards_file()}, which allows only its own boards ("onlyListed")')
            b = b or {'port': spec}
        if b is None and spec.startswith(('http://', 'https://')):
            b = next((x for x in boards.values() if x.get('url', '').rstrip('/') == spec.rstrip('/')), None)
            if b is None and only_listed():
                # A listed board at a new address (DHCP moved it): known by the MAC it reports.
                mac = mac_at(spec.rstrip('/'))
                b = next((dict(x, url=spec.rstrip('/')) for x in boards.values()
                          if mac and (x.get('mac') or '').lower() == mac), None)
                if b is None:
                    die(f'{spec} is no board of {boards_file()}, which allows only its own ("onlyListed")')
            b = b or {'url': spec}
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

    def slug(self):
        """The board's name for a file name (a board named by its URL or port has slashes)."""
        return re.sub(r'[^A-Za-z0-9.]+', '-', re.sub(r'^\w+://|^/dev/', '', self.name)).strip('-')

    def need_url(self):
        if not self.url:
            die(f'{self.name}: no URL (add "url" to its entry in {boards_file()}, or pass http://<ip>; '
                f'`tk get {self.name} /sys/network/connection --serial` reads its address over the port)')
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
    say(f'Boards file: {boards_file()}' + ('' if boards else ' (no boards for this task: "onlyListed")' if only_listed()
                                             else ' (missing or empty: copy test/hil_boards.example.json)'))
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
            tag = '  neverTouch' if never_port(p.device, never) else '  not ours (onlyListed)' if only_listed() else ''
            mac = ''
            if a.mac and not tag:
                mac = f'  MAC {read_mac(p.device)}'
            say(f'  {p.device:34} {p.description or ""} {("sn " + p.serial_number) if p.serial_number else ""}{mac}{tag}')
    if not a.mac:
        say('(--mac reads each port\'s MAC through esptool, which resets the board)')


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


def release_asset(tag, image, target, factory, ext='.bin'):
    name = f"tesserkit-{image}-{target}{'-factory' if factory else ''}{ext}"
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
    """After a flash, the board is up when its console answers, a few seconds
    after its boot: the bench's Wi-Fi drops replies and a board with no
    network never answers over HTTP. A board with a port waits there, and its
    URL is only checked after, without waiting on it; a URL-only board keeps
    the HTTP wait."""
    if b.port:
        wait_console(b, seconds)
        if b.url:
            try:
                http(b, 'GET', '/sys/status', timeout=3, quiet=True)
                say(f'  on the network at {b.url}: yes')
            except SystemExit:
                say(f'  on the network at {b.url}: not yet')
        return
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


def wait_console(b, seconds):
    """The console answers a few seconds after the boot, whatever the network
    does: wait for the board's version and heap there (ask() resends each
    second until the board's transport is up)."""
    say(f'waiting for {b.name} on its console (at most {seconds} s)')
    s = open_serial(b)
    try:
        ver = ask(s, 'get', '/sys/firmware/version', timeout=seconds)
        if ver is None:
            say('  not online yet: `tk monitor` shows what it does')
            return
        st = ask(s, 'get', '/sys/status', timeout=8.0)
        body = st.get('body') if isinstance(st, dict) else None
        heap = body.get('heap', '?') if isinstance(body, dict) else '?'
        say(f"  online: firmware {ver.get('body')}, heap {heap}")
    finally:
        s.close()


def cmd_flash(a):
    b = Board(a.board)
    if bool(a.build_dir) == bool(a.release is not None):
        die('give a build directory, or --release [TAG] --image NAME')
    if a.erase and not a.build_dir:
        die('--erase goes with a build directory (a release erases with --factory)')
    port = b.need_port()
    baud = str(a.baud or b.baud)
    if a.build_dir:
        args = os.path.join(a.build_dir, 'flash_args')
        if not os.path.exists(args):
            die(f'{args} missing: build first (idf.py ... build)')
        b.check_mac()
        if a.erase:
            say(f'erasing the whole flash of {b.name}: settings, accounts and saved networks gone')
            if esptool('--port', port, '--baud', baud, 'erase-flash').returncode:
                die(f'{b.name}: erase-flash failed')
        say(f'flashing {b.name} from {a.build_dir} at {baud} baud'
            + ('' if a.erase else ' (NVS untouched: settings kept)'))
        rc = esptool('--port', port, '--baud', baud, 'write-flash', '@flash_args', cwd=a.build_dir).returncode
    else:
        if not a.image:
            die('--release needs --image (full, classic, classic-gledopto, minimal, psram, tailscale)')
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
    """One request over the console port (TesserAPI's serial envelopes).
    Eight seconds: a whole-tree schema takes five at 115200 baud."""
    s = open_serial(b)
    try:
        msg = ask(s, op, path, body, timeout)
    finally:
        s.close()
    if msg is None:
        die(f'{b.port}: no reply in {timeout:.0f} s (does its firmware serve this port? '
            f'an S3 or C3 on its own USB port needs UsbSerialJtagTransport)')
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


def http(b, method, path, body=None, token=None, timeout=10, raw=False, quiet=False,
         content_type='application/json'):
    url = b.need_url() + '/api' + path
    data = None
    headers = {}
    if token:
        headers['Authorization'] = 'Bearer ' + token
    if isinstance(body, (bytes, bytearray)):
        data = bytes(body)
        headers['Content-Type'] = content_type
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


def sha256(path):
    h = hashlib.sha256()
    with open(path, 'rb') as f:
        for chunk in iter(lambda: f.read(1 << 20), b''):
            h.update(chunk)
    return h.hexdigest()


def cmd_backup(a):
    b = Board(a.board)
    if a.flash:
        mac = b.check_mac()
        out = a.output or f"{b.slug()}-{mac.replace(':', '')}-{stamp()}.bin"
        say(f'reading the whole flash of {b.name} into {out} (4 MB: about 6 min at 115200, 1 at 460800)')
        rc = esptool('--port', b.port, '--baud', str(a.baud or b.baud), 'read-flash', '0', 'ALL', out).returncode
        if rc:
            die('reading the flash failed')
        run_reset(b.port)
        say(f'{out}: {os.path.getsize(out)} bytes, sha1 {sha1(out)}')
        say(f'restore with: tk restore {b.name} {out}')
        return
    payload, _ = http(b, 'GET', '/sys/backup/settings', token=token_for(b, a), raw=True)
    out = a.output or f'{b.slug()}-settings-{stamp()}.json'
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

def repo_kind(path):
    """TesserKIT, TesserAPI, TesserUI or NowTP, from the sources; None otherwise."""
    return next((k for k, m in MARKERS.items() if os.path.isdir(os.path.join(path, m))), None)


def app_firmware(path):
    """An application's ESP-IDF project, or None. An application is known by
    its layout, not its name: a deps.lock naming the libraries it builds on,
    and its firmware in firmware/ (tk knows no application by name)."""
    fw = os.path.join(path, 'firmware')
    if repo_kind(path) or not os.path.exists(os.path.join(path, 'deps.lock')):
        return None
    return fw if os.path.exists(os.path.join(fw, 'CMakeLists.txt')) else None


def repo_label(path):
    """A repository's name for messages: its kind, else its directory's name."""
    return repo_kind(path) or os.path.basename(os.path.abspath(path))


def dep_vars(name):
    """The variables a build reads for a dependency's checkout, by convention
    in every repository built on these libraries: CMake's <NAME>_DIR and
    ESP-IDF's <NAME>_PATH (NowTP -> NOWTP_PATH, TesserMotion ->
    TESSERMOTION_PATH)."""
    return (name.upper() + '_DIR', name.upper() + '_PATH')


def toplevel(path='.'):
    p = subprocess.run(['git', 'rev-parse', '--show-toplevel'], cwd=path, capture_output=True, text=True)
    return p.stdout.strip() if p.returncode == 0 else None


def sibling(name, near=None):
    """A sibling's checkout: the build's variable for it, else beside `near`
    (the repository being worked on), else beside TesserKIT."""
    for var in dep_vars(name):
        if os.environ.get(var) and os.path.isdir(os.environ[var]):
            return os.path.abspath(os.environ[var])
    for base in ([os.path.dirname(near)] if near else []) + [DEV]:
        d = os.path.join(base, name)
        # A library tk knows must have its sources (a directory can be named
        # otherwise); any other (TesserMotion) is taken by its name.
        if os.path.isdir(d) and (repo_kind(d) == name or (name not in MARKERS and not repo_kind(d))):
            return d
    return os.path.join(DEV, name)


def repo_dir(name):
    """A repository: a path, a name (a sibling), or by default the one the
    current directory is in (a library or an application), else TesserKIT."""
    known = lambda p: repo_kind(p) or app_firmware(p)  # noqa: E731
    if not name:
        top = toplevel()
        path = top if top and known(top) else KIT
    elif os.path.isdir(name) and (os.path.sep in name or name in ('.', '..')):
        path = toplevel(name) or name
    else:
        match = next((r for r in REPOS if r.lower() == name.lower()), None)
        here = toplevel()
        if match:
            path = sibling(match, here if here and known(here) else None)
        else:
            # An application beside the current repository or TesserKIT.
            bases = ([os.path.dirname(here)] if here else []) + [DEV]
            path = next((os.path.join(b, name) for b in bases if os.path.isdir(os.path.join(b, name))), name)
    if not os.path.isdir(path) or not known(path):
        die(f'{path}: not one of {", ".join(REPOS)}, nor an application (a deps.lock and firmware/)')
    return os.path.abspath(path)


def run(cmd, cwd, label):
    say(f'--- {label}')
    return subprocess.run(cmd, cwd=cwd, shell=isinstance(cmd, str)).returncode


def cmd_test(a):
    sys.exit(test_repo(a.repo, a.filter, a.gcc))


def cmake_extra():
    """$TK_CMAKE_ARGS: extra configure options, such as FetchContent's local
    copies on a machine whose downloads stall (the bench sets it)."""
    return shlex.split(os.environ.get('TK_CMAKE_ARGS', ''))


def gcc14_image():
    """$TK_GCC14_IMAGE: the image `tk test --gcc` runs in. CI's plain gcc:14,
    whose script installs cmake, is the default; a machine whose apt-get stalls
    points it at a prebuilt image with cmake, make and ctest."""
    return os.environ.get('TK_GCC14_IMAGE') or 'gcc:14'


def cmake_mounts():
    """`-v` pairs for $TK_CMAKE_ARGS' host paths: the gcc:14 container sees
    only what docker mounts, and a local FetchContent copy lives outside the
    repository's parent (the gcc branch's one mount, at /src). Same path in
    and out of the container, since the configure line passes an option's
    value as it is on the host; only absolute paths that exist, so a stale
    option cannot have docker create an empty directory where sources
    should be."""
    mounts = []
    for a in cmake_extra():
        if a.startswith('-D') and '=' in a:
            p = a.split('=', 1)[1]
            if os.path.isabs(p) and os.path.exists(p) and f'{p}:{p}' not in mounts:
                mounts.append(f'{p}:{p}')
    return mounts


# Tests at once. Most of TesserKIT's wait on fake devices rather than compute
# (6.5 minutes one by one, 30 s of CPU), so this isn't the core count.
CTEST_JOBS = 8

# A repository's test binary, whose cases it filters by name
# (`./build/tesser_tests <filter>`). A per-case filter goes to the binary
# itself, not to `ctest -R`: that matches ctest case names, and a
# repository registers a single *_tests case wrapping the whole binary, so
# a case-name filter matched nothing and ctest exited 0. Other
# repositories (applications) keep `ctest -R`.
TEST_BINARY = {
    'TesserAPI': 'tesser_tests',
    'TesserKIT': 'tesserkit_tests',
    'NowTP': 'nowtp_tests',
    'TesserUI': 'tesserui_tests',
}


def test_repo(repo, filt=None, gcc=False):
    path = repo_dir(repo)
    name = repo_label(path)
    if gcc:
        if not shutil.which('docker'):
            die('--gcc needs Docker')
        extra = ''.join(' ' + shlex.quote(a) for a in cmake_extra())
        image = gcc14_image()
        # The plain gcc:14 image has no cmake, so it gets installed; an image
        # that already has one ($TK_GCC14_IMAGE) skips apt, whose update stalls
        # on some networks with no timeout.
        install = ('command -v cmake >/dev/null || { apt-get -qq update >/dev/null; '
                   'apt-get -qq install -y cmake >/dev/null; }; ')
        # The container runs as root over a checkout owned by the host user, so
        # git would refuse it as a dubious ownership and spec_refs.py's
        # `git ls-files` would fall back to scanning gitignored
        # managed_components. Trust this checkout for git (an env config, so
        # it covers every git call in the container and leaves no config
        # behind) before anything runs git.
        checkout = f'/src/{os.path.basename(path)}'
        git_trust = (f'export GIT_CONFIG_COUNT=1 GIT_CONFIG_KEY_0=safe.directory '
                     f'GIT_CONFIG_VALUE_0={shlex.quote(checkout)}; ')
        if filt and name in TEST_BINARY:
            tests = f'/b/{TEST_BINARY[name]} {shlex.quote(filt)}'
        else:
            tests = (f'ctest --test-dir /b -j{CTEST_JOBS} --output-on-failure '
                     f'{"-R " + shlex.quote(filt) + " --no-tests=error" if filt else ""}')
        script = (f'set -e; {git_trust}{install}'
                  f'cmake -S . -B /b -Wno-dev{extra} >/dev/null; cmake --build /b -j"$(nproc)"; '
                  f'{tests}')
        # The repository's parent is mounted, so CMake finds the siblings beside it;
        # cmake_mounts() adds the host paths $TK_CMAKE_ARGS names.
        mounts = [x for m in cmake_mounts() for x in ('-v', m)]
        cmd = ['docker', 'run', '--rm', '-v', f'{os.path.dirname(path)}:/src', *mounts,
               '-w', f'/src/{os.path.basename(path)}', '--tmpfs', '/b:exec', image, 'bash', '-c', script]
        return run(cmd, path, f'{name} host tests, {image}')
    build = os.path.join(path, 'build')
    for cmd, what in ((['cmake', '-S', '.', '-B', build, '-Wno-dev', *cmake_extra()], 'configure'),
                      (['cmake', '--build', build, '-j'], 'build')):
        if run(cmd, path, f'{name} host {what}'):
            return 1
    if filt and name in TEST_BINARY:
        # Run the binary with the filter, as in the gcc branch; `ctest -R
        # <filter>` would match no ctest case.
        rc = run([os.path.join(build, TEST_BINARY[name]), filt], path,
                 f'{name} host tests, {filt}')
    else:
        cmd = ['ctest', '--test-dir', build, f'-j{CTEST_JOBS}', '--output-on-failure']
        if filt:
            # --no-tests=error: a filter matching no ctest case exits
            # non-zero, instead of printing "No tests were found!!!" and
            # passing (CMake 3.20+).
            cmd += ['-R', filt, '--no-tests=error']
        rc = run(cmd, path, f'{name} host tests')
    if name == 'TesserUI' and not filt:
        web = os.path.join(path, 'web')
        if not shutil.which('pnpm'):
            say('--- TesserUI web tests: skipped (no pnpm; Node 22 and pnpm run them: `pnpm test` in web/)')
        else:
            if not os.path.isdir(os.path.join(web, 'node_modules')):
                run(['pnpm', 'install', '--frozen-lockfile'], web, 'TesserUI: pnpm install')
            rc = run(['pnpm', 'test'], web, 'TesserUI web tests') or rc
    return rc


# ---- tk check --affected -----------------------------------------------------
# The ctest cases a change can reach, against origin/main. A file the mapping
# does not know (or any CMake file, deps.lock, or no change at all) falls back
# to everything: --affected must never run less than it should without saying
# so. The case names come from the build's own add_test() calls, so a renamed
# case falls back instead of silently matching nothing.

def ctest_cases(path):
    """The add_test(NAME ...) cases of every CMakeLists.txt under path
    (build/, managed_components/ and .git excluded), in first-seen order."""
    found = []
    for root, dirs, files in os.walk(path):
        dirs[:] = [d for d in dirs if d not in ('build', 'managed_components', '.git', '__pycache__')]
        if 'CMakeLists.txt' not in files:
            continue
        text = open(os.path.join(root, 'CMakeLists.txt'), errors='replace').read()
        # foreach(s device dmx ...) add_test(NAME e2e_${s} ...) registers one
        # case per item: expand ${var} before collecting, or the loop's
        # cases never appear and every e2e change falls back.
        loops = {m.group(1): m.group(2).split() for m in re.finditer(r'foreach\((\w+)\s+([^)]+)\)', text)}
        for m in re.finditer(r'add_test\s*\(\s*NAME\s+([^\s)]+)', text):
            name = m.group(1)
            for var, items in loops.items():
                if '${' + var + '}' in name:
                    for item in items:
                        expanded = name.replace('${' + var + '}', item)
                        if expanded not in found:
                            found.append(expanded)
                    name = None
                    break
            if name and name not in found:
                found.append(name)
    return found


def changed_files(path):
    """Files changed against origin/main: committed, staged and unstaged
    (`git diff origin/main`) plus untracked ones. None when origin/main is
    not there (no base to diff against)."""
    p = subprocess.run(['git', 'diff', '--name-only', 'origin/main'], cwd=path,
                       capture_output=True, text=True)
    if p.returncode:
        return None
    files = {ln for ln in p.stdout.splitlines() if ln}
    p = subprocess.run(['git', 'ls-files', '--others', '--exclude-standard'], cwd=path,
                       capture_output=True, text=True)
    if p.returncode:
        return None
    files |= {ln for ln in p.stdout.splitlines() if ln}
    return sorted(files)


def affected_mapping(name, files, all_cases):
    """(cases, reasons) for changed `files`, or None to run everything.

    cases are ctest case names, except the sentinels '__bridge__' (TesserUI's
    bridge, node --test) and '__web__' (TesserUI's web, pnpm test) when only
    that part changed. reasons: one (file, why) per file, printed with the
    plan so a skipped case is never silent."""
    if not files or not all_cases:
        return None

    if name == 'TesserKIT':
        reasons, cases = [], []
        for f in sorted(files):
            base = os.path.basename(f)
            if base == 'CMakeLists.txt' or f.startswith('cmake/') or f == 'deps.lock' \
                    or f.startswith('examples/'):
                return None
            m = re.fullmatch(r'test/e2e_([a-z]+)(?:_test)?\.py', f)
            if f in ('test/e2e_http.py', 'test/e2e_fakes.py'):
                picked = [c for c in all_cases if c.startswith('e2e_')]
                why = 'shared by every e2e case'
            elif m:
                picked, why = [f'e2e_{m.group(1)}'], 'its own e2e case'
            elif f in ('test/hil.py', 'test/hil_test.py'):
                picked, why = ['hil'], 'hil.py'
            elif f == 'test/tk_test.py':
                picked, why = ['tk', 'hil'], 'hil_test imports tk_test'
            elif f == 'scripts/tk.py':
                picked, why = ['tk', 'hil'], 'hil.py imports tk'
            elif f == 'scripts/arduino_check.sh':
                picked, why = ['arduino_check'], 'arduino_check.sh'
            elif f == 'test/arduino_check_test.py':
                picked, why = ['arduino_check'], 'arduino_check_test'
            elif f == 'test/spec_refs.py':
                picked, why = ['spec_refs', 'spec_refs_fallback'], 'spec_refs.py'
            elif f == 'test/spec_refs_test.py':
                picked, why = ['spec_refs_fallback'], 'spec_refs_test'
            elif f == 'test/example_cmake_test.py':
                picked, why = ['example_cmake'], 'example_cmake_test'
            elif f == 'test/size_delta_test.py':
                picked, why = ['size_delta'], 'size_delta_test'
            elif f == 'test/firmware_step_test.py':
                picked, why = ['firmware_step'], 'firmware_step_test'
            elif f == 'test/wait_for_dependencies_test.py':
                picked, why = ['wait_dependencies'], 'wait_for_dependencies_test'
            elif f == 'scripts/wait_for_dependencies.py':
                picked, why = ['wait_dependencies'], 'wait_for_dependencies'
            elif f == 'test/e2e_scripts_test.py':
                picked, why = ['e2e_scripts_help'], 'e2e_scripts_test'
            elif f.startswith('src/') or (f.startswith('test/') and f.endswith(('.cpp', '.h'))):
                picked, why = ['tesserkit_tests', 'tesserkit_fixtures'], 'C++ sources/tests'
            elif f.startswith('docs/'):
                picked, why = ['spec_refs'], 'DESIGN.md references'
            else:
                return None
            if any(c not in all_cases for c in picked):
                return None
            cases += [c for c in picked if c not in cases]
            reasons.append((f, why))
        return cases, reasons
    # Other repositories: one C++ binary (TesserAPI, NowTP), or TesserUI's
    # three, so a source change runs every ctest case. Only a change wholly
    # inside TesserUI's bridge/ or web/ skips the rest: plainly unrelated.
    if any(os.path.basename(f) == 'CMakeLists.txt' or f.startswith('cmake/') or f == 'deps.lock'
           for f in files):
        return None
    if name == 'TesserUI':
        # Each touched part runs its own tests; a mixed change unions them
        # rather than dropping the web or bridge tests because the other
        # part also changed.
        reasons, cases = [], []
        for f in sorted(files):
            if f.startswith('bridge/'):
                picked, why = ['__bridge__'], 'bridge: node tests'
            elif f.startswith('web/'):
                picked, why = ['__web__'], 'web: pnpm test'
            else:
                picked, why = list(all_cases), 'C++ test binary: every case'
            cases += [c for c in picked if c not in cases]
            reasons.append((f, why))
        return cases, reasons
    if name not in MARKERS:  # an application: any name but the four libraries
        # (repo_dir only accepts applications beside them, known by layout,
        # not by name). Its host tests are test/<name>_test.py, registered by
        # add_test(NAME <name>) in firmware/ or the root CMakeLists.txt,
        # which ctest_cases already lists. Changing one runs only its own
        # case; anything else falls back, as above (a CMake file or
        # deps.lock already returned None).
        reasons, cases = [], []
        for f in sorted(files):
            m = re.fullmatch(r'test/([A-Za-z0-9_-]+)_test\.py', f)
            if not m or m.group(1) not in all_cases:
                return None
            cases += [m.group(1)] if m.group(1) not in cases else []
            reasons.append((f, m.group(1) + ': its own Python case'))
        return cases, reasons
    return list(all_cases), [(f, 'single C++ test binary: every case') for f in sorted(files)]


def ctest_pattern(cases):
    """An anchored ctest -R pattern: a substring match could pick a case that
    was not asked for, and `ctest` exits 0 when nothing matches."""
    return '^(' + '|'.join(re.escape(c) for c in cases) + ')$'


def selected_cases(build, pattern):
    """The case names `ctest -N -R <pattern>` lists in build (empty if none)."""
    p = subprocess.run(['ctest', '--test-dir', build, '-N', '-R', pattern],
                       capture_output=True, text=True)
    return [ln.split(':', 1)[1].strip() for ln in p.stdout.splitlines()
            if re.match(r'\s*Test\s+#\d+:', ln)]  # ctest pads: "Test  #9:"


def test_repo_cases(path, cases):
    """Build, then run only `cases` (ctest case names). Fails when ctest
    selects anything other than exactly those cases: `ctest` alone exits 0
    on an empty match, which must not pass."""
    name = repo_label(path)
    build = os.path.join(path, 'build')
    for cmd, what in ((['cmake', '-S', '.', '-B', build, '-Wno-dev', *cmake_extra()], 'configure'),
                      (['cmake', '--build', build, '-j'], 'build')):
        if run(cmd, path, f'{name} host {what}'):
            return 1
    pattern = ctest_pattern(cases)
    got = selected_cases(build, pattern)
    if sorted(got) != sorted(cases):
        say(f'{name} host tests, affected: ctest selected {got}, expected {sorted(cases)}: '
            'running nothing rather than passing on an empty match')
        return 1
    return run(['ctest', '--test-dir', build, f'-j{CTEST_JOBS}', '--output-on-failure', '-R', pattern],
               path, f'{name} host tests, affected: {", ".join(cases)}')


def tracked(path, *patterns):
    p = subprocess.run(['git', 'ls-files', '-z', '--', *patterns], cwd=path, capture_output=True)
    return [f for f in p.stdout.decode().split('\0') if f]


def cmd_lint(a):
    sys.exit(lint_repo(a.repo))


def lint_repo(repo):
    path = repo_dir(repo)
    name = repo_label(path)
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
    return 1 if failed else 0



def syntax_check(repo):
    """Each portable source through ESP-IDF's Xtensa GCC with the host's
    warnings: CI's GCC is stricter than Apple clang about -Wconversion."""
    path = repo_dir(repo)
    name = repo_kind(path)
    if not name:
        say(f'--- Xtensa syntax check: not for {repo_label(path)} (its firmware builds check it)')
        return 0
    gxx = sorted(glob.glob(os.path.expanduser(
        '~/.espressif/tools/xtensa-esp-elf/*/xtensa-esp-elf/bin/xtensa-esp32-elf-g++')))
    if not gxx:
        say('--- Xtensa syntax check: skipped (no ESP-IDF Xtensa toolchain in ~/.espressif)')
        return 0
    # As each repository's AGENTS.md runs it: NowTP is C++11 without ArduinoJson;
    # files that need ESP-IDF's or LVGL's headers are left to the firmware builds.
    std, skip, deps = {
        'TesserKIT': ('gnu++17', (), ('TesserAPI', 'TesserUI', 'NowTP')),
        'TesserAPI': ('gnu++17', (), ()),
        'TesserUI': ('gnu++17', ('lvgl_*.cpp',), ('TesserAPI',)),
        'NowTP': ('c++11', ('espnow_transport.cpp',), ()),
    }[name]
    incs = ['-Isrc'] + [f'-I{sibling(d, path)}/src' for d in deps]
    if name != 'NowTP':
        # ArduinoJson, where it is: FetchContent's local copy first ($TK_CMAKE_ARGS
        # names it on a bench whose downloads stall; its headers are in <p>/src,
        # and the host build keeps no _deps there), then the build's own copies.
        aj = []
        for a in cmake_extra():
            if a.startswith('-DFETCHCONTENT_SOURCE_DIR_ARDUINOJSON='):
                src = os.path.join(a.split('=', 1)[1], 'src')
                if os.path.isdir(src):
                    aj.append(src)
        aj += (glob.glob(os.path.join(path, 'build', '_deps', 'arduinojson-src', 'src'))
               + glob.glob(os.path.join(sibling('TesserAPI', path), 'build', '_deps', 'arduinojson-src', 'src')))
        if not aj:
            say('--- Xtensa syntax check: skipped (no ArduinoJson found: run tk test, or check TK_CMAKE_ARGS\'s -DFETCHCONTENT_SOURCE_DIR_ARDUINOJSON still points at a copy with src/)')
            return 0
        incs += ['-isystem', aj[0]]
    files = [f for f in sorted(glob.glob(os.path.join(path, MARKERS[name], '*.cpp')))
             if not any(fnmatch.fnmatch(os.path.basename(f), s) for s in skip)]
    say(f'--- Xtensa syntax check ({len(files)} files)')
    bad = 0
    for f in files:
        r = subprocess.run([gxx[-1], f'-std={std}', *incs, '-Wall', '-Wextra', '-Wpedantic', '-Wshadow',
                            '-Wconversion', '-Werror', '-fno-exceptions', '-fno-rtti', '-fsyntax-only', f],
                           cwd=path, capture_output=True, text=True)
        if r.returncode:
            bad += 1
            sys.stdout.write(r.stderr)
    return 1 if bad else 0


def app_targets(path):
    """The chips an application releases for: the `targets:` its workflows
    give TesserKIT's firmware.yml, else firmware.yml's default (esp32)."""
    found = []
    for wf in glob.glob(os.path.join(path, '.github', 'workflows', '*.y*ml')):
        for m in re.finditer(r'^\s*targets:\s*[\'"]?(\[[^\]]*\])', open(wf, errors='replace').read(), re.M):
            try:
                found += [t for t in json.loads(m.group(1)) if t not in found]
            except ValueError:
                pass
    return found or ['esp32']


def app_build(path, target):
    """An application's firmware for one chip, through `tk build` (its own
    deps.lock's libraries, as the checkouts beside it)."""
    say(f'--- {repo_label(path)} firmware for {target}')
    return subprocess.run([sys.executable, os.path.realpath(__file__), 'build', '--example', app_firmware(path),
                           '--target', target], cwd=path).returncode


def cmd_check(a):
    path = repo_dir(a.repo)
    if a.install_hook:
        hooks = subprocess.run(['git', 'rev-parse', '--git-path', 'hooks'], cwd=path, capture_output=True,
                               text=True).stdout.strip()
        hook = os.path.join(path, hooks, 'pre-push')
        if os.path.exists(hook) and 'tk.py' not in open(hook).read():
            die(f'{hook} exists and isn\'t tk\'s: add `{os.path.realpath(__file__)} check --quick` to it yourself')
        with open(hook, 'w') as f:
            f.write(f'#!/bin/sh\n# tk check --quick before each push (git push --no-verify skips it)\n'
                    f'exec "{os.path.realpath(__file__)}" check --quick\n')
        os.chmod(hook, 0o755)
        say(f'{hook}: `tk check --quick` runs before each push (`git push --no-verify` skips it)')
        return
    if getattr(a, 'affected', False):
        # --affected is a --quick run (lint, then the reachable cases): the
        # full suite, GCC 14 and the Xtensa check still run on the finished
        # branch, as the runner checks it. It never runs less silently: the
        # plan prints which cases were chosen and why, or "everything".
        if not a.quick:
            say('--- --affected: lint and affected host tests only (the full suite runs on the finished branch)')
        files = changed_files(path)
        plan = affected_mapping(repo_label(path), files, ctest_cases(path)) if files else None
        if plan is None:
            why = 'no origin/main to diff against' if files is None else \
                'no changed files' if not files else 'a changed file the mapping does not know, a CMake file or deps.lock'
            say(f'--- affected: everything ({why})')
            steps = [('lint', lambda: lint_repo(path)), ('host tests (everything)', lambda: test_repo(path))]
        else:
            cases, reasons = plan
            for f, why in reasons:
                say(f'--- affected: {f}: {why}')
            say(f'--- affected: {", ".join(cases)}')
            steps = [('lint', lambda: lint_repo(path)),
                     ('affected host tests', lambda: run_affected(path, cases))]
        failed = [n for n, fn in steps if fn()]
        say(f'check {repo_label(path)}: ' + ('failed: ' + ', '.join(failed) if failed else 'all passed'))
        sys.exit(1 if failed else 0)
    steps = [('lint', lambda: lint_repo(path)), ('host tests', lambda: test_repo(path))]
    if not a.quick:
        steps += [('host tests, gcc:14', lambda: test_repo(path, gcc=True))]
        if app_firmware(path):
            # An application: its firmware for each chip it releases for (the
            # libraries' Xtensa check is theirs).
            steps += [(f'firmware {t}', lambda t=t: app_build(path, t)) for t in app_targets(path)]
        else:
            steps += [('Xtensa syntax check', lambda: syntax_check(path))]
    failed = [n for n, fn in steps if fn()]
    say(f'check {repo_label(path)}: ' + ('failed: ' + ', '.join(failed) if failed else 'all passed'))
    sys.exit(1 if failed else 0)


def run_affected(path, cases):
    """The affected plan's test step: ctest cases via test_repo_cases, and
    TesserUI's bridge/web sentinels (alone or mixed with the C++ cases). A
    missing node/pnpm falls back to the whole suite rather than skipping the
    part that did change."""
    bridge = '__bridge__' in cases
    web = '__web__' in cases
    ctests = [c for c in cases if c not in ('__bridge__', '__web__')]
    if (bridge and not shutil.which('node')) or (web and not shutil.which('pnpm')):
        say(f'--- affected: no {"node" if bridge else "pnpm"}: running everything instead')
        return test_repo(path)
    rc = 0
    if ctests:
        rc = test_repo_cases(path, ctests) or rc
    if bridge:
        rc = run(['node', '--test', 'test/*.test.mjs'], os.path.join(path, 'bridge'),
                 'TesserUI bridge tests (affected)') or rc
    if web:
        rc = test_repo_web(path) or rc
    return rc


def test_repo_web(path):
    """TesserUI's web tests alone (pnpm install first if needed)."""
    web = os.path.join(path, 'web')
    if not os.path.isdir(os.path.join(web, 'node_modules')):
        if run(['pnpm', 'install', '--frozen-lockfile'], web, 'TesserUI: pnpm install'):
            return 1
    return run(['pnpm', 'test'], web, 'TesserUI web tests (affected)')


# ---- Wi-Fi, updates, logs ---------------------------------------------------

def boards_cfg():
    try:
        return json.load(open(boards_file()))
    except (OSError, ValueError):
        return {}


def read_tree(b, path, serial_, a):
    if serial_:
        r = envelope(b, 'get', path)
        if r.get('status') not in ('ok', 200):
            die(f"{path}: {r.get('status')} {r.get('body')}")
        return r.get('body')
    return http(b, 'GET', path, token=token_for(b, a))


def write_tree(b, path, value, serial_, token):
    if serial_:
        r = envelope(b, 'set', path, value)
        if r.get('status') not in ('ok', 200):
            die(f"{path}: {r.get('status')} {r.get('body')}")
        return r.get('body')
    return http(b, 'POST', path, value, token=token)


def cmd_wifi(a):
    """Save a network on the board, so any image (a release has no secrets.h)
    keeps it. The list is written whole, without the other networks'
    passwords: items patch the networks they name, which keep theirs."""
    b = Board(a.board)
    default = boards_cfg().get('wifi') or {}
    ssid = a.ssid or default.get('ssid')
    if not ssid:
        die('which network? give an SSID, or a "wifi": {"ssid", "password"} in the boards file')
    password = a.password
    if password is None:
        password = default.get('password') if default.get('ssid') == ssid else None
    if password is None:
        password = getpass.getpass(f'{ssid} password (empty for an open network): ')
    tok = None if a.serial else token_for(b, a)
    nets = read_tree(b, '/sys/network/wifi/networks', a.serial, a) or []
    items = [{k: v for k, v in n.items() if k != 'password'} for n in nets if isinstance(n, dict)]
    item = next((n for n in items if n.get('ssid') == ssid), None)
    if item is None:
        item = {'ssid': ssid}
        items = [item] + items if a.first else items + [item]
    item['password'] = password
    if a.bssid is not None:
        item['bssid'] = a.bssid
    write_tree(b, '/sys/network/wifi/networks', items, a.serial, tok)
    say(f"{b.name}: saved networks {[n.get('ssid') for n in items]}; it joins {ssid} when it next tries")


def cmd_ota(a):
    b = Board(a.board)
    if not os.path.exists(a.image):
        die(f'{a.image}: no such file')
    data = open(a.image, 'rb').read()
    if data[:1] != b'\xe9':
        die(f'{a.image} isn\'t an app image (a factory image goes over serial: tk flash --release --factory)')
    tok = token_for(b, a)
    before = http(b, 'GET', '/sys/firmware/version', token=tok)
    say(f'uploading {a.image} ({len(data)} bytes) to {b.url} (running {before})')
    t = time.time()
    r = http(b, 'PUT', '/sys/firmware/image', data, token=tok, timeout=300, content_type='application/octet-stream')
    say(f'  accepted in {time.time() - t:.0f} s: {json.dumps(r) if r is not None else "ok"}')
    if a.wait:
        say('waiting for it to restart into the new image (at most 120 s)')
        end = time.time() + 120
        time.sleep(5)
        while time.time() < end:
            try:
                now = http(b, 'GET', '/sys/firmware/version', token=tok, timeout=3, quiet=True)
                say(f'  running {now}' + ('' if now != before else ' (the same version string as before)'))
                return
            except SystemExit:
                time.sleep(3)
        say('  not back yet: `tk monitor` shows what it does')


# ---- fleet: the nodes behind a USB bridge -----------------------------------
# A board on USB that runs TesserKIT with NowTP (or UDP) mounts the nodes it
# hears under /peers, and serves its tree on its console UART: tk reaches each
# node through it, with TesserAPI's envelopes relayed (DESIGN.md section 5.4,
# "Fleets"). An update sends each node the image of its own firmware: the same
# project, the same variant (the build: a profile, a board), never another's.

APP_DESC_MAGIC = 0xABCD5432


def app_image(path):
    """An app image's project, version and chip id, read from its descriptor
    (esp_app_desc_t after the image header and the first segment's header)."""
    if not os.path.exists(path):
        die(f'{path}: no such file')
    data = open(path, 'rb').read()
    if len(data) < 128 or data[0] != 0xE9 or struct.unpack_from('<I', data, 32)[0] != APP_DESC_MAGIC:
        die(f'{path} isn\'t an app image (a build\'s <project>.bin, or a release\'s non-factory .bin)')

    def text(at, n):
        return data[at:at + n].split(b'\0')[0].decode('utf-8', 'replace')
    return {'path': path, 'data': data, 'version': text(48, 32), 'project': text(80, 32),
            'chip': struct.unpack_from('<H', data, 12)[0]}


def fleet_images(specs):
    """--image FILE[=VARIANT]: the variant is the file's name by default, as
    a release's asset names it (tesserkit-classic-gledopto-esp32.bin), which
    is the variant a firmware built with fw.github() reports."""
    images = []
    for spec in specs or []:
        path, _, variant = spec.partition('=')
        img = app_image(path)
        img['variant'] = variant or os.path.basename(path)
        images.append(img)
    return images


def version_key(text):
    """A version in semver order, as Firmware's compareVersions(): a leading
    v ignored, a git describe suffix (-3-g1a2b3c4, -dirty) after its tag and
    before the next; None if it isn't one."""
    s = (text or '').strip()
    s = s[1:] if s[:1] in ('v', 'V') else s
    s = s.split('+', 1)[0]
    dev = 0
    if s.endswith('-dirty'):
        s, dev = s[:-6], 1
    m = re.match(r'^(.*)-(\d+)-g[0-9a-fA-F]+$', s)
    if m:
        s, dev = m.group(1), 1 + int(m.group(2))
    m = re.match(r'^(\d+)(?:\.(\d+))?(?:\.(\d+))?(?:-(.+))?$', s)
    if not m:
        return None
    nums = tuple(int(x or 0) for x in m.group(1, 2, 3))
    pre = m.group(4)
    # A prerelease is before its release; identifiers compare as numbers or text.
    pre_key = (1,) if pre is None else (0,) + tuple((0, int(p), '') if p.isdigit() else (1, 0, p)
                                                    for p in pre.split('.'))
    return nums + (pre_key, dev)


def fleet_choose(node, images, named=False, by_project=False, force=False):
    """The image for a node, or why none: (image, None) or (None, reason).
    `node` has project, version and variant (None if its firmware predates
    variants). Never another project's image, never another variant's."""
    mine = [i for i in images if i['project'] == node.get('project')]
    if not mine:
        return None, f"no image of {node.get('project') or 'its firmware'}"
    variant = node.get('variant')
    if variant:
        mine = [i for i in mine if i['variant'] == variant]
        if not mine:
            return None, f'no image of its variant ({variant})'
    elif len(mine) > 1:
        return None, 'too old to say its variant, and several images of its project'
    elif not (named or by_project):
        return None, 'too old to say its variant: name it with --only, or --by-project'
    img = mine[0]
    if force:
        return img, None
    have, new = version_key(node.get('version')), version_key(img['version'])
    if have is not None and new is not None:
        if have == new:
            return None, 'up to date'
        if have > new:
            return None, f"newer ({node.get('version')})"
    elif node.get('version') == img['version']:
        return None, 'up to date'
    return img, None


class Line:
    """The bridge's console, kept open for a whole run: one envelope at a
    time. With `log`, every byte the console sent goes there too (its log
    lines, and replies that came too late or garbled), for a run that went
    wrong."""

    def __init__(self, b, log=None):
        self.b = b
        self.s = open_serial(b)
        self.s.write_timeout = 15
        self.next_id = int(time.time()) % 100000 * 10
        self.log = log

    def call(self, env, timeout=20.0):
        self.next_id += 1
        env = dict(env, id=self.next_id)
        try:
            self.s.write(b'\n' + json.dumps(env).encode() + b'\n')
        except Exception as e:  # serial.SerialTimeoutException and the like
            return {'status': 'write_failed', 'body': {'message': str(e)}}
        buf, end = b'', time.time() + timeout
        garbled = False
        while time.time() < end:
            got = self.s.read(max(1, self.s.in_waiting))
            if got and self.log:
                self.log.write(got)
                self.log.flush()
            buf += got
            while b'\n' in buf:
                line, buf = buf.split(b'\n', 1)
                text = line.decode('utf-8', 'replace')
                at = text.find('{"')  # log lines can share it
                if at < 0:
                    continue
                try:
                    msg = json.loads(text[at:])
                except ValueError:
                    # A reply whose start was lost (seen: its first 64 bytes,
                    # one USB packet, read as 0xff): give its own a second
                    # more, then say so rather than wait out the timeout.
                    if not garbled and ('\ufffd' in text or text.rstrip().endswith('}')):
                        garbled, end = True, min(end, time.time() + 1.0)
                    continue
                if msg.get('id') == self.next_id:
                    return msg
        return {'status': 'garbled' if garbled else 'no_reply', 'body': None}

    def close(self):
        self.s.close()


def fleet_nodes(call):
    """The nodes under /peers, from the bridge's own tree (the schema view
    at depth 1 asks no node): name, online, device id."""
    r = call({'op': 'get', 'path': '/peers', 'view': 'schema', 'depth': 1}, 10)
    if r.get('status') == 'not_found':
        return []
    if r.get('status') != 'ok':
        die(f"/peers: {r.get('status')} {r.get('body')}")
    out = []
    for name, c in ((r.get('body') or {}).get('children') or {}).items():
        if isinstance(c, dict) and c.get('type') == 'remote':
            # "online": false only while the node is lost (TesserAPI's remote
            # node stub, its DESIGN section 14.1); absent otherwise.
            out.append({'name': name, 'online': c.get('online') is not False, 'id': c.get('id')})
    return out


def fleet_firmware(call, base):
    """A node's /sys/firmware values (base '' for the bridge itself), or the
    error's text."""
    r = call({'op': 'get', 'path': base + '/sys/firmware', 'depth': 1}, 15)
    if r.get('status') != 'ok' or not isinstance(r.get('body'), dict):
        body = r.get('body')
        why = body.get('message') if isinstance(body, dict) and body.get('message') else r.get('status')
        return None, str(why)
    fw = r['body']
    return {'project': fw.get('project'), 'version': fw.get('version'), 'variant': fw.get('variant')}, None


FLEET_LOST = ('no_reply', 'write_failed', 'garbled')
# A relayed chunk gets the gateway's answer within its three tries, 3 s
# apart (TesserAPI's DESIGN.md section 14): waiting longer only lets the
# node drop the upload, idle, while the gateway answers resends itself.
FLEET_CHUNK_S = 12.0


def fleet_upload(call, path, data, label='', pause=2.0):
    """An upload in the device's chunks (the relay's when below /peers):
    (status, message). A busy chunk goes again after a second. A chunk whose
    reply was lost goes again too, twice: the device skips the bytes it
    already has (TesserAPI's DESIGN.md section 10.1.1), so it is acknowledged,
    not written twice. Except the last one, whose reply ends the upload and
    can't be asked again."""
    r = call({'op': 'upload', 'path': path, 'size': len(data), 'filename': 'firmware.bin'})
    if r.get('status') != 'ok':
        return r.get('status'), json.dumps(r.get('body'))
    body = r.get('body') or {}
    chunk, received = int(body.get('chunk') or 0), int(body.get('received') or 0)
    if chunk <= 0:
        return 'bad_reply', 'no chunk size in the upload\'s opening'
    t0, shown = time.time(), 0
    while received < len(data):
        part = data[received:received + chunk]
        last = received + len(part) >= len(data)
        busy = lost = 0
        while True:
            r = call({'op': 'upload', 'path': path, 'offset': received,
                      'data': base64.b64encode(part).decode()}, FLEET_CHUNK_S)
            st = r.get('status')
            if st == 'busy' and busy < 10:
                busy += 1
                time.sleep(1)
            elif st in FLEET_LOST and not last and lost < 2:
                lost += 1
                say(f'  {label}: {st} at {received // 1024} KB, sending that chunk again')
                time.sleep(pause)
            else:
                break
        if r.get('status') != 'ok':
            if last and r.get('status') in FLEET_LOST:
                return r.get('status'), 'the last chunk\'s reply was lost: the version read afterwards tells'
            return r.get('status'), json.dumps(r.get('body'))
        if received + len(part) >= len(data):
            break  # the upload's own reply
        received = int((r.get('body') or {}).get('received', received + len(part)))
        pct = received * 100 // len(data)
        if pct // 10 > shown:
            shown = pct // 10
            rate = received / max(0.1, time.time() - t0) / 1024
            say(f'  {label} {pct}% ({received // 1024} KB, {rate:.1f} KB/s)')
    return 'ok', f'{len(data) // 1024} KB in {time.time() - t0:.0f} s'


def cmd_fleet(a):
    b = Board(a.bridge)
    images = fleet_images(a.image)
    log_path = os.path.join(tempfile.gettempdir(), f'tk-fleet-{time.strftime("%Y%m%d-%H%M%S")}.log')
    log = None if a.dry_run else open(log_path, 'ab')
    line = Line(b, log)
    call = line.call
    failed = []
    try:
        me, why = fleet_firmware(call, '')
        if me is None:
            die(f'{b.name}: its /sys/firmware over the console: {why} (does its firmware serve the console UART?)')
        nodes = fleet_nodes(call)
        # Which NowTP nodes are held on another channel, by device id: they
        # are in the list but out of reach (DESIGN.md section 5.2).
        held = {}
        r = call({'op': 'get', 'path': '/sys/nowtp/nodes'}, 5)
        if r.get('status') == 'ok' and isinstance(r.get('body'), list):
            for n in r['body']:
                if isinstance(n, dict) and n.get('otherChannel'):
                    held[(n.get('mac') or '').replace(':', '').lower()] = n.get('channel')
        say(f"{b.name} (the bridge): {me['project']} {me['version']}"
            + (f" ({me['variant']})" if me.get('variant') else '') + f'; {len(nodes)} nodes under /peers')
        only = set(a.only or [])
        unknown = only - {n['name'] for n in nodes}
        if unknown:
            die(f"no node {', '.join(sorted(unknown))} under {b.name}'s /peers")
        plan = []
        for n in nodes:
            if only and n['name'] not in only:
                continue
            base = '/peers/' + n['name']
            if not n['online']:
                ch = held.get((n.get('id') or '').lower())
                reason = f'offline (held on channel {ch} by its access point)' if ch else 'offline'
                say(f"  {n['name']:24} {reason}")
                continue
            fw, why = fleet_firmware(call, base)
            if fw is None:
                say(f"  {n['name']:24} couldn't read its firmware: {why}")
                continue
            desc = f"{fw['project']} {fw['version']}" + (f" ({fw['variant']})" if fw.get('variant') else '')
            if not images:
                say(f"  {n['name']:24} {desc}")
                continue
            img, reason = fleet_choose(fw, images, named=n['name'] in only, by_project=a.by_project, force=a.force)
            if img is None:
                say(f"  {n['name']:24} {desc}: skipped, {reason}")
                continue
            say(f"  {n['name']:24} {desc}: gets {img['version']} ({os.path.basename(img['path'])})")
            plan.append((n['name'], base, fw, img))
        bridge_img = None
        if a.bridge_too and images:
            bridge_img, reason = fleet_choose(me, images, named=True, force=a.force)
            say(f'  {b.name} (the bridge): ' + (f"gets {bridge_img['version']}, last" if bridge_img
                                                else f'skipped, {reason}'))
        if not images:
            return
        if a.dry_run or not (plan or bridge_img):
            say('nothing sent' + (' (--dry-run)' if a.dry_run else ''))
            return
        # About 7.5 KB/s of image over a 115200-baud console (base64), the
        # relay's 18 KB/s behind it: the line sets the pace.
        total = sum(len(img['data']) for _, _, _, img in plan) + (len(bridge_img['data']) if bridge_img else 0)
        say(f'sending {len(plan) + (1 if bridge_img else 0)} images, {total // 1024} KB: '
            f'about {total / 7500 / 60:.0f} min at the console\'s 115200 baud')
        sent = []
        for name, base, fw, img in plan:
            say(f'{name}: sending {img["version"]}')
            for attempt in range(a.attempts):
                status, msg = fleet_upload(call, base + '/sys/firmware/image', img['data'], name)
                say(f'{name}: {status}: {msg}')
                # The relay ended (the link failed past its retries, or the
                # node dropped the upload): an upload starts again from zero,
                # since the gateway's next transfer drops the node's image.
                if status not in ('timeout', 'bad_request', 'busy') or attempt + 1 == a.attempts:
                    break
                say(f'{name}: again from the start ({attempt + 2} of {a.attempts})')
                time.sleep(3)
            if status == 'ok' or (status in FLEET_LOST and msg.startswith('the last chunk')):
                sent.append((name, base, fw, img))
            else:
                failed.append(name)
        if sent:
            say(f'waiting for {len(sent)} nodes to come back on their new firmware (at most {a.wait:.0f} s)')
            left = {name: (base, fw, img) for name, base, fw, img in sent}
            end = time.time() + a.wait
            while left and time.time() < end:
                for name in list(left):
                    base, fw, img = left[name]
                    r = call({'op': 'get', 'path': base + '/sys/firmware/version'}, 5)
                    if r.get('status') == 'ok' and r.get('body') == img['version']:
                        say(f'  {name}: runs {img["version"]}')
                        del left[name]
                if left:
                    time.sleep(5)
            for name, (base, fw, img) in left.items():
                say(f"  {name}: not back on {img['version']} yet (it ran {fw['version']}): "
                    f"`tk fleet {a.bridge} --only {name}` tells later")
                failed.append(name)
        if bridge_img and failed:
            say(f'{b.name}: not updating the bridge itself while {", ".join(failed)} failed '
                '(it would restart, and the next run needs it)')
        elif bridge_img:
            say(f'{b.name}: sending {bridge_img["version"]} to the bridge itself')
            status, msg = fleet_upload(call, '/sys/firmware/image', bridge_img['data'], b.name)
            say(f'{b.name}: {status}: {msg}' + ('; it restarts now' if status == 'ok' else ''))
            if status != 'ok':
                failed.append(b.name)
    finally:
        line.close()
        if log:
            log.close()
    if failed:
        say(f"the console's bytes are in {log_path}")
        die(f'not updated: {", ".join(failed)}')

def stream(b, path, params, tok, timeout=90):
    """The JSON messages of a streamed subscription (GET ?sub)."""
    url = f'{b.need_url()}/api{path}?{params}'
    req = urllib.request.Request(url, headers={'Authorization': 'Bearer ' + tok} if tok else {})
    with urllib.request.urlopen(req, timeout=timeout) as r:
        for line in r:
            line = line.strip()
            if line:
                try:
                    yield json.loads(line)
                except ValueError:
                    continue


def follow(b, path, params, tok, show_msg, seconds=None):
    """A subscription, connected again when it drops, until Ctrl-C or `seconds`."""
    end = time.time() + seconds if seconds else None
    try:
        while not end or time.time() < end:
            left = min(90.0, end - time.time()) if end else 90.0
            try:
                for msg in stream(b, path, params, tok, timeout=max(1.0, left)):
                    show_msg(msg)
                    if end and time.time() >= end:
                        return
            except urllib.error.HTTPError as e:
                die(f'{path}: {e.code} {e.read().decode("utf-8", "replace")}')
            except OSError as e:
                if end and time.time() >= end:
                    return
                say(f'--- {b.name}: {getattr(e, "reason", e)}; connecting again in 3 s')
                time.sleep(3)
    except KeyboardInterrupt:
        pass


def cmd_log(a):
    b = Board(a.board)
    tok = token_for(b, a)
    if a.recent:
        recent = http(b, 'GET', '/sys/log/recent', token=tok)
        if isinstance(recent, str):
            print(recent.rstrip('\n'))
    say(f'--- {b.name}: log lines (the device sends what its log level lets through; '
        + (f'for {a.seconds:.0f} s)' if a.seconds else 'Ctrl-C to stop)'))

    def line(msg):
        if msg.get('op') == 'event' and isinstance(msg.get('body'), str):
            print(msg['body'].rstrip('\n'), flush=True)
    follow(b, '/sys/log', 'sub&changes=false&snapshot=false&interval=60000', tok, line, a.seconds)


def cmd_watch(a):
    b = Board(a.board)

    def line(msg):
        what = msg.get('op', '?')
        where = msg.get('path', '')
        print(f"{time.strftime('%H:%M:%S')} {what} {where} {json.dumps(msg.get('body'), ensure_ascii=False)}",
              flush=True)
    follow(b, a.path, 'sub' + ('' if a.snapshot else '&snapshot=false'), token_for(b, a), line, a.seconds)


# Core dump header sizes per version (esp-coredump's corefile/loader.py, from
# ESP-IDF's esp_core_dump_priv.h): the ELF core file starts after the header.
_CORE_DUMP_HDR = {0x0001: 16, 0x0002: 20, 0x0003: 24,
                  0x0100: 20, 0x0101: 20, 0x0102: 24, 0x0103: 24, 0x0104: 12}
# ESP-IDF's core_dump_elf.c: the note's name (NUL included) and type.
ESP_CORE_DUMP_INFO = b'ESP_CORE_DUMP_INFO\x00'
ESP_CORE_DUMP_INFO_TYPE = 8266
PT_NOTE = 4


def core_dump_elf_sha(path):
    """The crashed build's ELF sha256 a core dump stores, lowercase hex
    (CONFIG_APP_RETRIEVE_LEN_ELF_SHA characters, 9 by default), or None when
    the dump holds none: a legacy raw dump (no ELF inside), a truncated file,
    or no ESP_CORE_DUMP_INFO note. The layout is ESP-IDF's core_dump_elf.c:
    a core_dump_header_t, then an ELF core file whose PT_NOTE segment holds
    the note -- a version and the app ELF's sha256 as hex, NUL-padded -- and
    esp-coredump's corefile/loader.py reads the same note."""
    try:
        with open(path, 'rb') as f:
            data = f.read()
    except OSError:
        return None
    if len(data) < 8:
        return None
    hdr = _CORE_DUMP_HDR.get(struct.unpack_from('<I', data, 4)[0] & 0xFFFF)
    if hdr is None or data[hdr:hdr + 4] != b'\x7fELF' or len(data) < hdr + 52:
        return None  # 52: a 32-bit ELF header (ELF_HLEN in core_dump_elf.c)
    e_phoff = struct.unpack_from('<I', data, hdr + 28)[0]
    e_phentsize, e_phnum = struct.unpack_from('<HH', data, hdr + 42)
    for i in range(e_phnum):
        ph = hdr + e_phoff + i * e_phentsize
        if ph + 32 > len(data):
            break
        p_type, p_offset, _vaddr, _paddr, p_filesz = struct.unpack_from('<IIIII', data, ph)
        if p_type != PT_NOTE:
            continue
        at, end = hdr + p_offset, min(hdr + p_offset + p_filesz, len(data))
        while at + 12 <= end:
            namesz, descsz, n_type = struct.unpack_from('<III', data, at)
            desc_at = at + 12 + namesz + ((-namesz) % 4)
            nxt = desc_at + descsz + ((-descsz) % 4)
            if data[at + 12:at + 12 + namesz] == ESP_CORE_DUMP_INFO \
                    and n_type == ESP_CORE_DUMP_INFO_TYPE and descsz > 4:
                # The note's data: a version, then the hash as hex, NUL-padded.
                sha = data[desc_at + 4:desc_at + descsz].rstrip(b'\0')
                try:
                    sha = sha.decode('ascii').lower()
                except UnicodeDecodeError:
                    sha = ''
                if re.fullmatch(r'[0-9a-f]+', sha):
                    return sha
            at = nxt
    return None


def find_build_elf(sha_prefix, dirs):
    """The build's ELF whose sha256 starts with sha_prefix: (path, sha256) of
    the first match looking in dirs in order, else None. Every *.elf under a
    directory is hashed, not just the first: a wrong ELF decodes to a plausible
    but false backtrace."""
    for d in dirs:
        if not os.path.isdir(d):
            continue
        for root, subs, files in os.walk(d):
            subs.sort()
            for name in sorted(files):
                if name.endswith('.elf'):
                    path = os.path.join(root, name)
                    full = sha256(path)
                    if full.startswith(sha_prefix):
                        return path, full
    return None


def elf_search_dirs(a):
    """Where tk looks for the crashed build's ELF, in order: the --search DIRs,
    $TK_ELF_PATH (colon-separated), $TK_BUILD_ROOT's build dirs, and the
    current directory's build dirs."""
    dirs = list(a.search or [])
    dirs += [d for d in os.environ.get('TK_ELF_PATH', '').split(os.pathsep) if d]
    root = os.environ.get('TK_BUILD_ROOT')
    if root:
        dirs += [d for d in sorted(glob.glob(os.path.join(root, 'build-*'))) if os.path.isdir(d)]
    dirs += [d for d in sorted(glob.glob('build-*')) if os.path.isdir(d)]
    return list(dict.fromkeys(dirs))  # no directory looked in twice


def _env_reply(s, rid, timeout):
    """One envelope's reply on an open port: its body when `rid` answers, None
    on silence. Unlike ask() it does not resend: a download asked again at
    offset 0 restarts the transfer (TesserAPI's file.cpp)."""
    buf, end = b'', time.time() + timeout
    while time.time() < end:
        data = s.read(max(1, s.in_waiting))
        if not data:
            continue
        end = time.time() + timeout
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
                if msg.get('status') not in ('ok', 200):
                    die(f"{msg.get('status')}: {msg.get('body')}")
                return msg.get('body')
    return None


def serial_download(b, path, dest, timeout=30.0):
    """Fetch a file over the console: TesserAPI's download envelope, base64
    chunks (DESIGN §10.1.1). The board's serial is about 10 KB/s: a 64 KB
    core dump takes about half a minute."""
    s = open_serial(b)
    try:
        rid, offset, total, size = int(time.time() * 1000) % 1000000, 0, 0, None
        with open(dest, 'wb') as f:
            while True:
                s.write(b'\n' + json.dumps({'id': rid, 'op': 'download', 'path': path,
                                            'offset': offset}).encode() + b'\n')
                body = _env_reply(s, rid, timeout)
                if not isinstance(body, dict):
                    die(f'{b.port}: no reply to the download in {timeout:.0f} s')
                if offset == 0 and isinstance(body.get('size'), int):
                    size = body['size']
                    say(f'{path}: {size} bytes over the console (about 10 KB/s)')
                data = base64.b64decode(body.get('data') or '')
                if not data and not body.get('end'):
                    die(f'{b.port}: an empty chunk at offset {offset}: not fetching')
                f.write(data)
                total += len(data)
                if body.get('end'):
                    break
                offset = body.get('offset', offset) + len(data)
                rid = (rid + 1) % 1000000
        if size is not None and total != size:
            die(f'{dest}: {total} bytes, the board said {size}: the line lost some')
    finally:
        s.close()


def cmd_coredump(a):
    if bool(a.board) == bool(a.file):
        die('give a board, or --file DUMP for a dump already fetched')
    b = tok = None
    if a.file:
        if a.serial:
            die('--serial fetches from a board: --file needs none')
        if not os.path.exists(a.file):
            die(f'{a.file}: no such file')
        dump = a.file
    else:
        b = Board(a.board)
        tok = token_for(b, a)
        if a.serial:
            r = envelope(b, 'get', '/sys/coredumpPresent')
            if r.get('status') not in ('ok', 200) or r.get('body') is not True:
                say(f'{b.name}: no core dump stored')
                return
        elif http(b, 'GET', '/sys/coredumpPresent', token=tok) is not True:
            say(f'{b.name}: no core dump stored')
            return
        dump = a.output or f'{b.slug()}-coredump-{stamp()}.bin'
        if a.serial:
            serial_download(b, '/sys/coredump', dump)
        else:
            payload, _ = http(b, 'GET', '/sys/coredump', token=tok, raw=True, timeout=60)
            with open(dump, 'wb') as f:
                f.write(payload)
        say(f'{dump}: {os.path.getsize(dump)} bytes')
    sha = core_dump_elf_sha(dump)
    if sha:
        say(f'crashed build: sha256 {sha}' + ('' if len(sha) == 64 else '…'))
    elf = a.elf
    if not elf:
        dirs = elf_search_dirs(a)
        found = find_build_elf(sha, dirs) if sha else None
        if not found and sha and b is not None:
            # The release the board runs: its .elf asset, when the version is a tag.
            if a.serial:
                r = envelope(b, 'get', '/sys/firmware/version')
                ver = r.get('body') if r.get('status') in ('ok', 200) else None
            else:
                ver = http(b, 'GET', '/sys/firmware/version', token=tok)
            tag = ver if isinstance(ver, str) and ver.startswith('v') else f'v{ver}'
            if ver is not None and re.fullmatch(r'v\d+\.\d+\.\d+', tag):
                if a.image:
                    rel = release_asset(tag, a.image, a.target or b.target, False, ext='.elf')
                    full = sha256(rel)
                    if full.startswith(sha):
                        found = (rel, full)
                    else:
                        say(f'the release\'s {a.image} ELF is sha256 {full}, not the crashed build\'s')
                else:
                    say(f'{b.name} runs the release {tag}: --image NAME would try its ELF')
            elif a.image:
                say(f'{b.name} runs {ver}, not a release: --image has no ELF to fetch')
        if found:
            elf, full = found
            say(f'found the crashed build\'s ELF: {elf} (sha256 {full})')
        else:
            if not sha:
                say('the dump holds no ELF hash (a legacy raw dump, or not a core dump)')
            else:
                say(f'no ELF whose sha256 starts with {sha}, the crashed build\'s: not decoding,')
                say('a wrong ELF gives a plausible but false backtrace. Looked for *.elf in:')
                for d in dirs:
                    say(f'  {d}' + ('' if os.path.isdir(d) else '  (not there)'))
            die("give --elf <the crashed build's .elf>"
                + ('' if a.file else ', or --image NAME for the release the board runs'))
    say(f'decoding against {elf} (the ELF must be the build that crashed)')
    rc = idf_shell(f'esp-coredump info_corefile -t raw -c "{os.path.abspath(dump)}" "{os.path.abspath(elf)}"')
    if rc:
        die('esp-coredump failed (it needs ESP-IDF\'s environment: IDF_PATH or ~/esp/esp-idf)')


def cmd_find(a):
    from zeroconf import ServiceBrowser, Zeroconf
    found = {}

    class Listener:
        def add_service(self, zc, type_, name):
            info = zc.get_service_info(type_, name, timeout=2000)
            if info:
                txt = {k.decode(): (v or b'').decode() for k, v in info.properties.items()}
                found[name] = (info.server.rstrip('.'), info.parsed_addresses(), info.port, txt)

        def update_service(self, zc, type_, name):
            self.add_service(zc, type_, name)

        def remove_service(self, zc, type_, name):
            pass
    zc = Zeroconf()
    try:
        ServiceBrowser(zc, ['_tesser._tcp.local.', '_http._tcp.local.'], Listener())
        time.sleep(a.seconds)
    finally:
        zc.close()
    boards, _ = load_boards()
    by_host = {}
    for name, (host, addrs, port, txt) in found.items():
        if '_tesser' in name or txt.get('tesser') == '1':
            entry = by_host.setdefault(host, {'addrs': addrs, 'port': port, 'txt': {}})
            entry['txt'].update(txt)
    if not by_host:
        say(f'no TesserKIT device answered in {a.seconds:.0f} s (same network? mDNS allowed?)')
        return
    updates = {}
    for host, e in sorted(by_host.items()):
        ip = next((x for x in e['addrs'] if ':' not in x), e['addrs'][0] if e['addrs'] else '?')
        url = f"http://{ip}" + ('' if e['port'] == 80 else f":{e['port']}")
        known = match_board(boards, host, url)
        group = e['txt'].get('group', '')
        say(f"  {host:32} {url:26} {e['txt'].get('version', ''):24} {('group ' + group) if group else ''}"
            + (f'  = {known}' if known else ''))
        if known and (boards[known].get('url') or '').rstrip('/') != url:
            updates[known] = url
    if updates and a.update:
        path = boards_file()
        cfg = json.load(open(path))
        for b in cfg.get('boards', []):
            if b.get('name') in updates:
                b['url'] = updates[b['name']]
        try:
            with open(path, 'w') as f:
                json.dump(cfg, f, indent=2)
                f.write('\n')
        except OSError as e:
            die(f'{path}: {e.strerror}; pass the address instead of the name (tk get http://<ip> ...)')
        say(f'{path}: ' + ', '.join(f'{n} {u}' for n, u in updates.items()))
    elif updates:
        say('addresses that differ from the boards file: ' + ', '.join(f'{n} {u}' for n, u in updates.items())
            + ' (--update writes them)')


def match_board(boards, host, url):
    """The boards file's board at this address: by URL, by the MAC end of a
    default hostname (tesserkit-bde4), else by the MAC it reports (not on an
    onlyListed machine, where other devices aren't ours to ask)."""
    for n, b in boards.items():
        if (b.get('url') or '').rstrip('/') == url:
            return n
    m = re.search(r'-([0-9a-f]{4})(?:\.local)?$', host.lower())
    if m:
        hits = [n for n, b in boards.items() if (b.get('mac') or '').lower().replace(':', '').endswith(m.group(1))]
        if len(hits) == 1:
            return hits[0]
    if only_listed():
        return None
    mac = mac_at(url)
    return next((n for n, b in boards.items() if mac and (b.get('mac') or '').lower() == mac), None)


# ---- firmware builds --------------------------------------------------------

PROFILES = {
    'full': ('examples/idf/full', [], 'esp32'),
    'classic': ('examples/idf/full', ['-DPROFILE=classic'], 'esp32'),
    'classic-gledopto': ('examples/idf/full', ['-DPROFILE=classic', '-DETHERNET_BOARD=gledopto'], 'esp32'),
    'psram': ('examples/idf/full', ['-DPROFILE=psram'], 'esp32s3'),
    'minimal': ('examples/idf/minimal', [], 'esp32'),
    'tailscale': ('examples/idf/tailscale', [], 'esp32'),
}


def idf_shell(command, cwd=None):
    """A shell command in ESP-IDF's environment (export.sh when idf.py isn't on the PATH)."""
    # Without uv's environment: tk runs in one, and export.sh would take its
    # python3 for ESP-IDF's and look for a virtual environment that isn't there.
    env = dict(os.environ)
    venv = env.pop('VIRTUAL_ENV', None)
    if venv:
        env['PATH'] = os.pathsep.join(p for p in env.get('PATH', '').split(os.pathsep)
                                      if not p.startswith(venv))
    # Already exported: IDF_PATH set and idf.py on the PATH. An idf.py alone
    # may be a wrapper that exports only for itself (the nightly bench's
    # ~/.local/bin/idf.py), which leaves esp-coredump and the toolchain out.
    if env.get('IDF_PATH') and shutil.which('idf.py', path=env.get('PATH')):
        return subprocess.run(['bash', '-c', command], cwd=cwd, env=env).returncode
    idf = env.get('IDF_PATH') or os.path.expanduser('~/esp/esp-idf')
    if not os.path.exists(os.path.join(idf, 'export.sh')):
        die(f'no ESP-IDF at {idf} (set IDF_PATH)')
    # export.sh takes the first python3 on the PATH and looks for the virtual
    # environment made for that version: put the one ESP-IDF installed first,
    # or a system Python of another version stops it (the bench: 3.11 against
    # an environment made for 3.12).
    try:
        with open(os.path.join(idf, 'tools', 'cmake', 'version.cmake')) as f:
            v = dict(re.findall(r'set\(IDF_VERSION_(MAJOR|MINOR) (\d+)\)', f.read()))
        ver = f"{v['MAJOR']}.{v['MINOR']}"
    except (OSError, KeyError):
        ver = '*'
    envs = sorted(glob.glob(os.path.expanduser(f'~/.espressif/python_env/idf{ver}_py*_env/bin')))
    if envs:
        env['PATH'] = envs[-1] + os.pathsep + env.get('PATH', '')
    log = os.path.join(CACHE, 'export.log')
    os.makedirs(CACHE, exist_ok=True)
    script = (f'. "{idf}/export.sh" >"{log}" 2>&1; command -v idf.py >/dev/null || '
              f'{{ cat "{log}" >&2; echo "tk: ESP-IDF\'s export.sh failed" >&2; exit 1; }}; {command}')
    return subprocess.run(['bash', '-c', script], cwd=cwd, env=env).returncode


def kit_here():
    """The TesserKIT checkout the current directory is in, else tk's own."""
    top = toplevel()
    return top if top and repo_kind(top) == 'TesserKIT' else KIT


def pins(repo=None):
    """deps.lock's {repository: commit}: `repo`'s (an application's), else TesserKIT's."""
    out = {}
    for line in open(os.path.join(repo or kit_here(), 'deps.lock')):
        line = line.split('#')[0].strip()
        if '@' in line:
            repo, sha = line.split('@', 1)
            out[repo.split('/')[-1]] = sha.strip()
    return out


def pinned_sources(owner, skip=frozenset()):
    """`owner`'s deps.lock commits as clean trees under ~/.cache/tesserkit/src: a
    directory named after the repository (NowTP's transport is built only
    for a component named NowTP). `skip` names pins no build needs (tsesp,
    when Tailscale isn't requested) whose checkout may not exist."""
    env = {}
    for repo, sha in pins(owner).items():
        if repo in skip:
            continue
        dest = os.path.join(CACHE, 'src', sha[:12], repo)
        if not os.path.isdir(dest):
            src = sibling(repo, owner)
            if subprocess.run(['git', 'cat-file', '-e', sha + '^{commit}'], cwd=src,
                              capture_output=True).returncode:
                run(['git', 'fetch', '-q', 'origin'], src, f'{repo}: fetching {sha[:7]}')
            os.makedirs(os.path.dirname(dest), exist_ok=True)
            # A directory of its own: another build may be fetching the same commit.
            with tempfile.TemporaryDirectory(prefix=repo + '.', dir=os.path.dirname(dest)) as tmp:
                part = os.path.join(tmp, repo)
                os.mkdir(part)
                tar = subprocess.run(f'set -o pipefail; git archive {sha} | tar -x -C "{part}"',
                                     shell=True, executable='/bin/bash', cwd=src)
                if tar.returncode:
                    die(f'{repo}: no commit {sha} (is {src} a clone of it?)')
                try:
                    os.rename(part, dest)
                except OSError:
                    if not os.path.isdir(dest):  # not the other build's copy: a real error
                        raise
        env[dep_vars(repo)[1]] = dest
    return env


def read_sdkconfig(path):
    """{CONFIG_NAME: value} of an sdkconfig; a bool that is off reads n."""
    out = {}
    for line in open(path, errors='replace'):
        m = re.match(r'(CONFIG_\w+)=(.*)$', line.strip()) or re.match(r'# (CONFIG_\w+) is not set$', line.strip())
        if m:
            out[m.group(1)] = m.group(2) if m.lastindex == 2 else 'n'
    return out


def set_sdkconfig(path, configs):
    lines = open(path, errors='replace').read().splitlines()
    for c in configs:
        key, value = c.split('=', 1)
        new = f'# {key} is not set' if value == 'n' else f'{key}={value}'
        hits = [i for i, ln in enumerate(lines) if ln.startswith(key + '=') or ln == f'# {key} is not set']
        for i in hits:
            lines[i] = new
        if not hits:
            lines.append(new)
    open(path, 'w').write('\n'.join(lines) + '\n')


def defaults_hash(example, target, kit):
    """Hash of the project's sdkconfig defaults: `sdkconfig.defaults`,
    `sdkconfig.defaults.<target>`, every file under `profiles/`, if any, and
    `cmake/app.defaults` of the TesserKIT checkout `kit`, which they share.
    A missing file counts as a distinct state, so adding or removing one
    changes the hash."""
    files = [os.path.join(example, 'sdkconfig.defaults'),
             os.path.join(example, f'sdkconfig.defaults.{target}')]
    profiles = os.path.join(example, 'profiles')
    if os.path.isdir(profiles):
        files += [os.path.join(profiles, name) for name in sorted(os.listdir(profiles))
                  if os.path.isfile(os.path.join(profiles, name))]
    named = [(os.path.relpath(path, example), path) for path in files]
    # Named without its checkout's place: only its content counts.
    named.append(('app.defaults', os.path.join(kit, 'cmake', 'app.defaults')))
    h = hashlib.sha256()
    for name, path in named:
        h.update(name.encode())
        h.update(b'\0')
        if os.path.isfile(path):
            h.update(open(path, 'rb').read())
        h.update(b'\0')
    return h.hexdigest()


def cmd_build(a):
    kit = kit_here()
    top = None
    here = toplevel()
    if not a.example and not a.profile and here and app_firmware(here):
        a.example = app_firmware(here)  # in an application: its firmware
    if a.example:
        # Any ESP-IDF project: a sibling's test firmware, an application.
        example = os.path.abspath(a.example)
        if not os.path.exists(os.path.join(example, 'CMakeLists.txt')):
            die(f'{example}: no CMakeLists.txt (an ESP-IDF project directory)')
        top = toplevel(example) or example
        a.profile = a.profile or (repo_kind(top) or os.path.basename(top)) + '-' + \
            os.path.relpath(example, top).replace(os.sep, '-').replace('.', 'root')
        defs, target = [], 'esp32'
    elif not a.profile:
        die(f'a profile ({", ".join(PROFILES)}), or --example DIR, or run it in an application')
    elif a.profile not in PROFILES:
        die(f'no profile {a.profile!r}: {", ".join(PROFILES)} (or --example DIR for another ESP-IDF project)')
    else:
        example, defs, target = PROFILES[a.profile]
        example = os.path.join(kit, example)
    target = a.target or target
    # The project's dependencies are its repository's deps.lock (an
    # application's), else TesserKIT's (its examples, a sibling's test firmware).
    owner = top if top and os.path.exists(os.path.join(top, 'deps.lock')) else kit
    locked = pins(owner)
    # tsesp is the one deps.lock pin only some builds need: the Tailscale
    # service's engine, asked for with -D TAILSCALE=y (or the sdkconfig
    # option), or built with it always (the tailscale example). Without it, a
    # build goes on with no tsesp checkout at all.
    def wants_tailscale():
        if os.path.basename(os.path.normpath(example)) == 'tailscale':
            return True
        for d in a.define or []:
            name, _, value = (d[2:] if d.startswith('-D') else d).partition('=')
            if name == 'TAILSCALE' and value.lower() not in ('n', '0', 'off', 'false', 'no'):
                return True
        return any(c.startswith('CONFIG_TESSERKIT_TAILSCALE=') and c.rsplit('=', 1)[1] != 'n'
                   for c in a.config or [])
    needs_tsesp = wants_tailscale()
    if a.pinned:
        if needs_tsesp and 'tsesp' in locked and not os.path.isdir(sibling('tsesp', owner)):
            die(f'tsesp: no checkout at {sibling("tsesp", owner)} (clone leokeba/tsesp beside '
                f'{repo_label(owner)}, or set TSESP_PATH, to build with -D TAILSCALE=y)')
        env = pinned_sources(owner, skip=frozenset({'tsesp'}) if not needs_tsesp else frozenset())
        say('dependencies: deps.lock\'s commits (' + ', '.join(f'{r} {s[:7]}' for r, s in locked.items()) + ')')
    else:
        env, notes = {}, []
        for repo, pin in locked.items():
            path = sibling(repo, owner)
            if not os.path.isdir(path):
                if repo == 'tsesp' and not needs_tsesp:
                    continue  # optional: only a Tailscale build needs it
                if repo == 'tsesp':
                    die(f'tsesp: no checkout at {path} (clone leokeba/tsesp beside '
                        f'{repo_label(owner)}, or set TSESP_PATH, to build with -D TAILSCALE=y)')
                die(f'{repo}: no checkout at {path} (clone it beside {repo_label(owner)}, set {dep_vars(repo)[1]}, '
                    'or build --pinned)')
            env[dep_vars(repo)[1]] = path
            head = subprocess.run(['git', 'rev-parse', 'HEAD'], cwd=path, capture_output=True, text=True).stdout.strip()
            dirty = subprocess.run(['git', 'status', '--porcelain'], cwd=path, capture_output=True, text=True).stdout.strip()
            notes.append(f"{repo} {head[:7]}{' +changes' if dirty else ''}"
                         + ('' if head == pin else f' (deps.lock: {pin[:7]})'))
        say('dependencies: your checkouts: ' + ', '.join(notes) + ('' if all('deps.lock' not in n for n in notes)
                                                                 else '; --pinned builds what CI releases'))
    if a.example and repo_label(top) in locked:
        env[dep_vars(repo_label(top))[1]] = top  # the example's own repository is the checkout it is in
    # Forward any other <NAME>_PATH already in the environment whose directory
    # exists (TSESP_PATH for TAILSCALE=y, ...), so a checkout outside
    # deps.lock reaches the example's CMake the same way the siblings do.
    # deps.lock siblings (and the example's own repository) win on a clash.
    for key in sorted(os.environ):
        if key.endswith('_PATH') and key not in env and os.path.isdir(os.environ[key]):
            env[key] = os.environ[key]
    root = os.environ.get('TK_BUILD_ROOT') or os.path.join(CACHE, 'build')
    bdir = os.path.abspath(a.dir or os.path.join(root, f"build-{a.profile}-{target}{'-pinned' if a.pinned else ''}"))
    os.makedirs(bdir, exist_ok=True)
    stamp_file = os.path.join(bdir, 'tk-stamp.json')
    # -D NAME=VALUE: the example's own options, which its CMakeLists turns
    # into sdkconfig defaults (FULL_SACN=y, LED_GPIO=4...). argparse leaves
    # the -D off; an sdkconfig option given that way would reach nothing (idf.py
    # doesn't take CONFIG_ options on its command line), so it goes to --config.
    configs = [c if c.startswith('CONFIG_') else 'CONFIG_' + c for c in (a.config or [])]
    for d in a.define or []:
        d = d[2:] if d.startswith('-D') else d
        if d.startswith('CONFIG_'):
            say(f'-D {d}: an sdkconfig option, set with --config')
            configs.append(d)
        else:
            defs = defs + ['-D' + d]
    for c in configs:
        if not re.fullmatch(r'CONFIG_[A-Z0-9_]+=.*', c):
            die(f'--config {c}: give CONFIG_NAME=VALUE (y, n, a number or a "string")')
    want = {'env': env, 'defs': defs, 'target': target, 'config': configs}
    old = json.load(open(stamp_file)) if os.path.exists(stamp_file) else None
    sdkconfig = os.path.join(bdir, 'sdkconfig')
    # sdkconfig.defaults apply only when the sdkconfig is first created: a
    # rebuild keeps its values, so a changed defaults file must be said
    # aloud. The stamp keeps the hash from the sdkconfig's creation (out of
    # `want`, so it never forces a reconfigure by itself); a stamp without
    # one has no baseline to compare against.
    sdkconfig_existed = os.path.exists(sdkconfig)
    current_defaults = defaults_hash(example, target, env.get('TESSERKIT_PATH', kit))
    recorded_defaults = old.get('defaults') if isinstance(old, dict) else None
    if sdkconfig_existed and recorded_defaults and recorded_defaults != current_defaults:
        say(f'WARNING: {bdir}/sdkconfig was created from different sdkconfig.defaults '
            '(a rebuild does not re-read them): rebuild in another --dir, '
            f'or remove {sdkconfig} so it is created anew')
    log_path = os.path.join(bdir, 'tk-build.log')
    exports = ' '.join(f'{k}="{v}"' for k, v in env.items())

    def idf(steps, append=False):
        out = ('tee -a' if append else 'tee') if a.verbose else ('cat >>' if append else 'cat >')
        cmd = (f'{exports} idf.py -C "{example}" -B "{bdir}" -DSDKCONFIG="{sdkconfig}" '
               f'-DIDF_TARGET={target} {" ".join(defs)} {steps} 2>&1 | {out} "{log_path}"; exit ${{PIPESTATUS[0]}}')
        if idf_shell(cmd):
            if not a.verbose:
                lines = open(log_path, errors='replace').read().splitlines()
                errors = [ln for ln in lines if re.search(r'error:|Error:|ERROR|FAILED', ln)]
                say('\n'.join((errors[:20] + ['...'] if errors else []) + lines[-25:]))
            die(f'build failed (log: {log_path})')

    say(f'--- {a.profile} for {target} in {bdir} (log: tk-build.log there' + ('' if a.verbose else '; -v shows it') + ')')
    # The examples read the siblings' paths when CMake configures: a change needs a reconfigure.
    # The stamp's `defaults` hash is not part of `want`: it must not by
    # itself force a reconfigure (only the warning above reports it).
    old_want = {k: v for k, v in old.items() if k != 'defaults'} if isinstance(old, dict) else None
    fresh = old_want != want or not os.path.exists(sdkconfig)
    if configs:
        # sdkconfig options: written into the build's sdkconfig after a
        # configure, as menuconfig would, then the build runs Kconfig again
        # (an option whose dependencies aren't met is dropped: checked below).
        if fresh:
            idf('reconfigure')
        set_sdkconfig(sdkconfig, configs)
        idf('build', append=fresh)
        kept = read_sdkconfig(sdkconfig)
        for c in configs:
            key, value = c.split('=', 1)
            got = kept.get(key, 'n')
            if got != value:
                say(f'WARNING: {key} is {got} after the build, not {value}: Kconfig changed it '
                    '(an unmet dependency, a choice, or a range)')
    else:
        idf('reconfigure build' if fresh else 'build')
    stamp = dict(want)
    # Record the hash only when the sdkconfig is created anew (or a stamp
    # has no baseline yet): keeping the old one is what makes the warning
    # above repeat until the sdkconfig is recreated.
    stamp['defaults'] = current_defaults if not sdkconfig_existed or not recorded_defaults \
        else recorded_defaults
    json.dump(stamp, open(stamp_file, 'w'))
    log = open(log_path, errors='replace').read()
    m = re.findall(r'binary size (0x[0-9a-f]+) bytes\. Smallest app partition is (0x[0-9a-f]+)', log)
    if m:
        size, slot = (int(x, 16) for x in m[-1])
        say(f'{a.profile}-{target}: {size} bytes, {(slot - size) / 1024:.1f} KB of the {slot // 1024} KB slot free '
            '(local ESP-IDF: CI\'s release run is the reference)')
    if a.flash:
        a.board, a.build_dir, a.release, a.wait = a.flash, bdir, None, True
        a.image = a.factory = a.baud = None
        a.erase = getattr(a, 'erase', False)  # callers other than the build parser may leave it out
        cmd_flash(a)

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
    p.add_argument('--image', help='with --release: full, classic, classic-gledopto, minimal, psram or tailscale')
    p.add_argument('--target', help='with --release: esp32, esp32s3, esp32c3 (else the board\'s "target", or esp32)')
    p.add_argument('--factory', action='store_true', help='with --release: the whole flash at 0x0, erasing the settings')
    p.add_argument('--erase', action='store_true',
                   help='with a build directory: erase the whole flash first (the settings too); '
                        'a board still running TesserKIT can instead: tk set BOARD /sys/factoryReset true --serial')
    p.add_argument('--baud', type=int, help='else the board\'s "baud", or 460800 (CH340 boards want 115200)')
    p.add_argument('--wait', action='store_true',
                   help='then wait for the board to answer: its console if it has a port, else its URL')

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

    p = board_cmd('wifi', cmd_wifi, 'save a Wi-Fi network on the board')
    p.add_argument('ssid', nargs='?', help='else the boards file\'s "wifi": {"ssid", "password"}')
    p.add_argument('--password', help='else the boards file\'s, or asked')
    p.add_argument('--bssid', help='pin an access point (empty: any)')
    p.add_argument('--first', action='store_true', help='a new network goes first in the list')
    p.add_argument('--serial', action='store_true', help='over the console UART: for a board off the network')
    auth(p)

    p = board_cmd('ota', cmd_ota, 'update the firmware over HTTP')
    p.add_argument('image', help='an app image (a build\'s <project>.bin, or a release\'s non-factory .bin)')
    p.add_argument('--wait', action='store_true', help='then wait for it to come back and say what it runs')
    auth(p)

    p = sub.add_parser('fleet', help='the nodes behind a USB bridge (/peers), and their firmware updates')
    p.add_argument('bridge', help='the board on USB: a name from the boards file, or its port')
    p.add_argument('--image', action='append', metavar='FILE[=VARIANT]',
                   help='an app image to send to the nodes running its firmware (repeatable: one per firmware); '
                        'its variant is the file\'s name, as a release\'s asset, unless given after =')
    p.add_argument('--only', action='append', metavar='NODE', help='only this node (repeatable)')
    p.add_argument('--by-project', action='store_true',
                   help='nodes too old to say their variant get their project\'s one image')
    p.add_argument('--force', action='store_true', help='also nodes that run the same or a newer version')
    p.add_argument('--bridge-too', action='store_true', help='then the bridge itself, last (it restarts)')
    p.add_argument('--dry-run', action='store_true', help='say what would be sent, send nothing')
    p.add_argument('--wait', type=float, default=180, help='seconds to wait for the nodes to come back (180)')
    p.add_argument('--attempts', type=int, default=2,
                   help='uploads per node when the relay ends one part-way (2; each starts from zero)')
    p.set_defaults(fn=cmd_fleet)

    p = board_cmd('log', cmd_log, 'the device\'s log lines over the network')
    p.add_argument('--recent', action='store_true', help='first the lines it kept (/sys/log/recent)')
    p.add_argument('--seconds', type=float, help='stop after this long (else Ctrl-C)')
    auth(p)

    p = board_cmd('watch', cmd_watch, 'a path\'s changes and events, live')
    p.add_argument('path', help='e.g. /sys/status, /led')
    p.add_argument('--snapshot', action='store_true', help='start with the current value')
    p.add_argument('--seconds', type=float, help='stop after this long (else Ctrl-C)')
    auth(p)

    p = sub.add_parser('coredump', help='fetch the stored core dump, and decode it')
    p.add_argument('board', nargs='?', help='a name from the boards file, a port or a URL')
    p.add_argument('--file', metavar='DUMP', help='decode a dump already fetched, with no board')
    p.add_argument('-o', '--output', help='where to save the fetched dump (default: <board>-coredump-<time>.bin)')
    p.add_argument('--serial', action='store_true', help='fetch over the console UART instead of HTTP')
    p.add_argument('--elf', help='the ELF of the build that crashed (else found by the dump\'s hash)')
    p.add_argument('--search', action='append', metavar='DIR',
                   help='a directory to look for that ELF in, walked for *.elf, first (repeatable)')
    p.add_argument('--image', help='a release image name (full, classic, ...): its ELF from the release the board runs')
    p.add_argument('--target', help='with --image: else the board\'s "target", or esp32')
    auth(p)
    p.set_defaults(fn=cmd_coredump)

    p = sub.add_parser('find', help='TesserKIT devices on the network (mDNS)')
    p.add_argument('--seconds', type=float, default=5.0)
    p.add_argument('--update', action='store_true', help='write the addresses found into the boards file')
    p.set_defaults(fn=cmd_find)

    p = sub.add_parser('build', help='an example\'s firmware for a profile')
    p.add_argument('profile', nargs='?', help=', '.join(PROFILES) + ' (or a name for --example\'s build)')
    p.add_argument('--example', metavar='DIR', help='another ESP-IDF project: a sibling\'s test/hardware, an app')
    p.add_argument('--pinned', action='store_true', help='with deps.lock\'s sibling commits, as CI builds')
    p.add_argument('--target', help='esp32, esp32s3, esp32c3 (else the profile\'s)')
    p.add_argument('--dir', help='the build directory (default: $TK_BUILD_ROOT or ~/.cache/tesserkit/build, then build-<profile>-<target>)')
    p.add_argument('-D', '--define', action='append', metavar='NAME=VALUE',
                   help='one of the example\'s own options (its CMakeLists.txt): -D LED_GPIO=4, -D DMX_PROBE=2')
    p.add_argument('--config', action='append', metavar='CONFIG_NAME=VALUE',
                   help='any sdkconfig option, e.g. --config CONFIG_TESSERKIT_MDNS_NONE=y (repeatable); '
                        'tk says if Kconfig changed it')
    p.add_argument('--flash', metavar='BOARD', help='then flash it on BOARD and wait for it')
    p.add_argument('--erase', action='store_true',
                   help='with --flash: erase the whole flash first (the settings too)')
    p.add_argument('-v', '--verbose', action='store_true', help='show idf.py\'s output (else only on failure)')
    p.set_defaults(fn=cmd_build)

    p = sub.add_parser('test', help='a repository\'s host tests')
    p.add_argument('repo', nargs='?', help='TesserKIT (default), TesserAPI, NowTP, or a path')
    p.add_argument('filter', nargs='?',
                   help='only the cases whose name contains this, forwarded to the test binary')
    p.add_argument('--gcc', action='store_true',
                   help='with GCC 14 in Docker, as CI\'s Linux jobs (stricter than clang); '
                        '$TK_GCC14_IMAGE picks the image, default gcc:14')
    p.set_defaults(fn=cmd_test)

    p = sub.add_parser('lint', help='pyflakes, shellcheck, actionlint and the docs checks')
    p.add_argument('repo', nargs='?', help='TesserKIT (default), TesserAPI, TesserUI, NowTP, or a path')
    p.set_defaults(fn=cmd_lint)

    p = sub.add_parser('check', help='before pushing: lint, host tests, gcc:14, the Xtensa syntax check')
    p.add_argument('repo', nargs='?', help='TesserKIT (default), TesserAPI, NowTP, or a path')
    p.add_argument('--quick', action='store_true', help='lint and host tests only')
    p.add_argument('--affected', action='store_true',
                   help='lint, then only the host tests the changes against origin/main can reach '
                        '(everything, said aloud, when a change is not mapped)')
    p.add_argument('--install-hook', action='store_true', help='run `tk check --quick` before each git push')
    p.set_defaults(fn=cmd_check)

    a = ap.parse_args()
    a.fn(a)


if __name__ == '__main__':
    main()
