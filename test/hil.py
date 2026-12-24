#!/usr/bin/env python3
"""Hardware in the loop: build, flash and test the boards on this machine.

  uv run --with requests --with websocket-client --with pyserial \\
      python test/hil.py test/hil_boards.json [--skip-build] [--skip-flash] [--build-only] [--only udp,device]

Builds examples/idf/full in each board's build (a profile, or its Ethernet
variant: the boards file's "builds") against the sibling commits deps.lock
pins, flashes each board after reading its MAC, waits for every board on the
network, then runs the end-to-end suites (device, files, secure, ethernet,
transfers, udp, services, power, dmx). The ota suite (OTA upload, confirm,
rollback and crash rollback on the peer board) is opt-in, `--only ota`: the
default run leaves it out, and builds examples/idf/minimal with
-DCRASH_AT_BOOT=1 for it only when it is asked for. After each suite it reads every board's lowest free heap
since boot (/sys/status/minHeap) and fails when one fell below its build's
floor ("heapFloors", by build; "heapFloor" for the others, 8 KB; internal
RAM, PSRAM apart): an out-of-memory abort is usually one allocation away
from there (DESIGN.md section 12, docs/review-2026-10-14-open.md, Roadmap ›
Phase 1).

The boards file (test/hil_boards.example.json) names each board's role, MAC,
serial port, address and build; a board without a "role" (an observer that
exists only as a linkLocal target) is legal: it gets wait_up, the heap checks
and e2e_udp's URL list, but no role-targeted suite.
A build for another chip than the ESP32 names it in "targets" ({"psram": "esp32s3"}), and esptool finds the chip itself.
The services, power and dmx suites run when the boards file has what they
need, and print a SKIP line saying what is missing otherwise:
  - "broker": "<host>[:port]", an anonymous MQTT broker (`uvx --from amqtt
    amqtt`) at an address both this machine and the boards reach: MQTT in
    services (Art-Net runs without it), Home Assistant discovery in power.
    hil sends it an MQTT CONNECT first and, without a CONNACK, skips those
    parts with a line instead of failing them;
  - power runs Log and Sleep on the board with the role "power", else the
    gateway; that board's "battery": true (its build has -DBATTERY_GPIO=<n>)
    adds the battery checks;
  - "dmx" on a board whose build has -DDMX_PROBE=<n> (and sACN: the classic
    and psram profiles): true, or test/e2e_dmx.py's options as {"universes":
    24, "fps": 44, "seconds": 20, "protocols": "artnet,sacn", "spread": true,
    "noUi": true}. This machine is the sender.
The ethernet suite expects a DHCP server on the board's cable, and its
"staticIp" adds the static checks. A cable without one (two boards cabled
to each other, or to a computer) is "linkLocal" on the ethernet board: true,
or the name of the board at the cable's other end, whose Ethernet is then
checked with it (test/e2e_ethernet.py --link-local --peer). Its "url" is
then the station's address: this machine reaches it over Wi-Fi.
"bssid" names the access point every board's station must be on: on a mesh,
the node this machine uses. Each request to a board on another node crosses
the mesh's backhaul, which froze 2-5 s at a time on the bench (2026-11-30:
three nights of failed reads). Once the boards are up, and again after each
suite (one may restore settings or reset a board), a board joined elsewhere
gets its saved network pinned to it (`networks/<ssid>/bssid`, the password
untouched) over its serial port ("port": no Wi-Fi in the way; opening it may
restart the board), or over HTTP without one, and is waited for; one that
doesn't get there stops the run.
Waits are bounded; every step prints what it saw. A boards file that fails
validation (a missing mac or port, a role main() does not know, two boards
with one name, a build naming no profile of its "builds", a linkLocal
naming no board) exits 2 with one line per problem, before any build.
When the boards file names a "bssid" too, hil needs pyserial in its own
process (it pins a board's network over its serial port) and exits with one
line before any build when it is missing.
Before the suites, every board's stored core dump is swept: flashing the full
set doesn't erase the coredump partition, so a dump outlives the image that
wrote it (2026-12-06-2200: gledopto-c's transfers suite met ram-census's
heap-trace dump). A stored dump is saved into the work dir, its ELF hash
printed, decoded into the report when an ELF of the run's builds matches it,
and cleared, with "board X had a stored core dump from an earlier image" noted
in the summary; a dump stored after the suites start is the run's own and
fails as before.
Each board's console starts right after its flash — esptool owns the
port during the flash — and is kept through the suites, timestamped,
read-only, in the work dir as serial-<board>.log, on passes as well as
failures: the 2026-12-02 restart_back failure could not name its reason code
afterwards with no console capture, and the board names it itself when a join
fails (`tesserkit: couldn't join "<ssid>": handshake failed (reason 202)`);
a log starting later leaves a board that dies during wait_up (never answers)
with none. A board whose port will not open (no pyserial, the port gone) is
said with a line and left out: the log is evidence, not a gate. The capture
owns a board's port while it runs: serial_pin pauses it while its envelopes
are on it, and the log goes on after, the gap marked. The transfers suite
shares it instead — hil stays the port's one reader and relays it over two
FIFOs to e2e_transfers.py (--shared-in/--shared-out) — so the console log
goes on through the uploads, no gap where a failure names its reason code.
Exit status: 0 when every suite passed and no board fell below the floor.
"""
import glob
import importlib.util
import json
import os
import socket
import subprocess
import sys
import threading
import time
import urllib.error
import urllib.parse
import urllib.request

from e2e_http import BadReply, Device, Unreachable, broker_reachable, fetch, parse, wait_event

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
sys.path.insert(0, os.path.join(ROOT, 'scripts'))
import tk  # noqa: E402  tk's core-dump code: the dump's ELF hash and the ELF match

FAILURES = []
NOTES = []  # what the summary says without the run failing on it (the core-dump sweep)
NODE = None  # the boards file's "bssid", checked after each suite too
JOIN_POLL_S = 3  # how often a moved board is asked where it is
ROLES = ('gateway', 'peer', 'ethernet', 'power')  # main()'s by_role picks these


ARTNET_PORT = 6454  # the Art-Net UDP port e2e_services.py binds on this machine


def artnet_port_busy(port=ARTNET_PORT):
    """True when UDP `port` can't be bound here, as test_artnet() in
    e2e_services.py sees it: SO_REUSEADDR set (it only coexists with a
    holder that set it too) and the bind fails against a plain one — a show
    machine's TouchDesigner, QLC+ or any Art-Net tool. An environment
    condition, not a device one: main() skips the Art-Net part then."""
    s = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    s.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
    try:
        s.bind(('', port))
        return False
    except OSError:
        return True
    finally:
        s.close()


def board_roles(b):
    """A board's roles as a list: "role" is a string or a list, and a board
    without one (an observer that exists only as a linkLocal target, Leo
    2026-12-05) holds none: it gets wait_up, the heap checks and e2e_udp's
    URL list, but no role-targeted suite."""
    role = b.get('role')
    return [role] if isinstance(role, str) else (role if isinstance(role, list) else [])


def log(msg):
    print(msg, flush=True)


def run(cmd, cwd=ROOT, env=None, timeout=None, out=None):
    log('$ ' + ' '.join(cmd))
    with open(out, 'w') if out else open(os.devnull, 'w') as f:
        p = subprocess.run(cmd, cwd=cwd, env=env, timeout=timeout,
                           stdout=f if out else None, stderr=subprocess.STDOUT if out else None)
    return p.returncode


def pinned():
    deps = {}
    with open(os.path.join(ROOT, 'deps.lock')) as f:
        for line in f:
            line = line.strip()
            if line and not line.startswith('#'):
                repo, sha = line.split('@')
                deps[repo.split('/')[1]] = (repo, sha)
    return deps


def fetch_siblings(work):
    """The pinned commits, checked out in `work`/<name>, fetched once."""
    paths = {}
    for name, (repo, sha) in pinned().items():
        d = os.path.join(work, 'deps', name)
        if not os.path.isdir(os.path.join(d, '.git')):
            os.makedirs(d, exist_ok=True)
            run(['git', 'init', '-q'], cwd=d)
        have = subprocess.run(['git', 'rev-parse', 'HEAD'], cwd=d, capture_output=True, text=True).stdout.strip()
        if have != sha:
            if run(['git', 'fetch', '-q', '--depth', '1', f'https://github.com/{repo}', sha], cwd=d) or \
               run(['git', 'checkout', '-q', 'FETCH_HEAD'], cwd=d):
                sys.exit(f'could not fetch {repo}@{sha}')
        paths[name] = d
        log(f'  {repo} {sha[:7]}')
    return paths


def build(work, siblings, variant, args, target='esp32', example='examples/idf/full',
          bin_name='tesserkit_full.bin'):
    """example built into work/build-<variant>; returns the app image."""
    out = os.path.join(work, f'build-{variant}')
    env = dict(os.environ, TESSERAPI_PATH=siblings['TesserAPI'], TESSERUI_PATH=siblings['TesserUI'],
               NOWTP_PATH=siblings['NowTP'], TSESP_PATH=siblings['tsesp'])
    # ESP-IDF's export.sh picks the first python on PATH: not uv's, which
    # runs this script, but its own environment's.
    venv = env.pop('VIRTUAL_ENV', None)
    env.pop('PYTHONHOME', None)
    env['PATH'] = os.pathsep.join(p for p in env['PATH'].split(os.pathsep)
                                  if not (venv and p.startswith(venv)) and os.sep + 'uv' + os.sep not in p)
    idf = os.path.expanduser('~/esp/esp-idf/export.sh')
    cmd = ['bash', '-c', f'. "{idf}" > /dev/null && idf.py -C {example} -B "{out}" '
           f'-DSDKCONFIG="{out}/sdkconfig" {" ".join(args)} set-target {target} build']
    logf = out + '.log'
    os.makedirs(work, exist_ok=True)
    if run(cmd, env=env, out=logf):
        sys.exit(f'build {variant} failed: see {logf}')
    with open(logf) as f:
        size = [l for l in f if 'binary size' in l]
    if size:
        log('  ' + size[-1].strip())
    return os.path.join(out, bin_name)


def mac_of(port):
    p = subprocess.run(['uvx', 'esptool', '--port', port, '--baud', '115200', 'read-mac'],
                       capture_output=True, text=True, timeout=60)
    for line in p.stdout.splitlines():
        if line.startswith('MAC:'):
            return line.split()[1]
    return None


def flash(board, image):
    """The whole flash set (bootloader, partition table, otadata, app), not
    the app alone: a board that ran other firmware (NowTP's or TesserAPI's
    test images) has another partition table, where the app doesn't fit.
    NVS isn't written, so the board keeps its settings."""
    got = mac_of(board['port'])
    if got != board['mac']:
        sys.exit(f"{board['name']}: {board['port']} has MAC {got}, expected {board['mac']}: not flashing")
    rc = run(['uvx', 'esptool', '--port', board['port'], '--baud', str(board.get('baud', 460800)),
              'write-flash', '@flash_args'], cwd=os.path.dirname(image), timeout=900)
    if rc:
        sys.exit(f"{board['name']}: flashing failed")
    # write-flash's own reset has left boards outside their app (seen on
    # all three after a downgrade, 2026-10-15): reset into it explicitly.
    run(['uvx', 'esptool', '--port', board['port'], '--baud', '115200', 'run'], timeout=60)
    log(f"  {board['name']} flashed")


def status(board, timeout=3):
    try:
        with urllib.request.urlopen(board['url'] + '/api/sys/status', timeout=timeout) as r:
            return json.loads(r.read())
    except Exception:
        return None


def wait_up(boards, settle):
    """Every board on the network. One still away after 90 s is reset once
    (its first boot after a flash has stayed off the network until then:
    DEVKIT-V3, a weak supply, 2026-10-15), then waited for again."""
    start, reset = time.time(), False
    while True:
        down = [b for b in boards if not status(b)]
        if not down:
            break
        waited = time.time() - start
        if waited > 90 and not reset:
            for b in down:
                log(f"  {b['name']} still away after 90 s: resetting it")
                run(['uvx', 'esptool', '--port', b['port'], '--baud', '115200', 'run'], timeout=60)
            reset = True
        elif waited > 210:
            sys.exit(f'not on the network after 210 s: {", ".join(b["name"] for b in down)}')
        time.sleep(5)
    log(f'  all up; settling {settle} s')
    time.sleep(settle)


def wifi_status(board, timeout=5, tries=1):
    """The board's /sys/network/wifi/status over HTTP, None without one;
    `tries` rides out a backhaul freeze (2-5 s on the bench)."""
    for _ in range(tries):
        try:
            with urllib.request.urlopen(board['url'] + '/api/sys/network/wifi/status', timeout=timeout) as r:
                st = json.loads(r.read())
                return st if isinstance(st, dict) else None
        except Exception:
            pass
    return None


def post(url, value, timeout=10):
    """The HTTP status of POST `url` with `value` as JSON (None without one)."""
    req = urllib.request.Request(url, data=json.dumps(value).encode(), method='POST',
                                 headers={'Content-Type': 'application/json'})
    try:
        with urllib.request.urlopen(req, timeout=timeout) as r:
            return r.status
    except urllib.error.HTTPError as e:
        return e.code
    except Exception:
        return None


class Line:
    """TesserAPI's envelopes on a board's serial port: a JSON line each way,
    matched by id. It doesn't go through Wi-Fi, so neither a freeze nor the
    board's own reconnection loses a reply.

    The board's "serialOpen" says how to open its port without a reset
    (e2e_http.open_serial)."""

    def __init__(self, port, mode='keep'):
        from e2e_http import open_serial
        self.s = open_serial(port, mode)
        time.sleep(0.5 if mode == 'keep' else 2)  # after a restart: its boot messages, then a clean line
        self.s.reset_input_buffer()
        self.s.write(b'\n')
        self.buf = b''
        self.next_id = 1

    def call(self, fields, timeout=5):
        """(status, body) of one envelope; ('no_reply', None) after `timeout`."""
        rid = self.next_id
        self.next_id += 1
        self.s.write(json.dumps({'id': rid, **fields}).encode() + b'\n')
        end = time.time() + timeout
        while time.time() < end:
            self.buf += self.s.read(max(1, self.s.in_waiting))
            while b'\n' in self.buf:
                line, self.buf = self.buf.split(b'\n', 1)
                text = line.decode('utf-8', 'replace')
                at = text.find('{"')
                if at < 0:
                    continue
                try:
                    msg = json.loads(text[at:])
                except ValueError:
                    continue
                if isinstance(msg, dict) and msg.get('id') == rid:
                    return msg.get('status'), msg.get('body')
        return 'no_reply', None

    def close(self):
        self.s.close()


open_line = Line  # the host tests put a fake board here


def open_console(port, mode):
    """A board's console port to read: e2e_http.open_serial, opened as
    Line's is (the board's "serialOpen" says keep or release, and keep does
    not reset these CH340 boards). The host tests put a fake port here."""
    from e2e_http import open_serial
    return open_serial(port, mode)


class SerialCapture:
    """One board's console log: every line the board says, timestamped, into
    <work>/serial-<board>.log (the report dir), read-only, kept on passes as
    well as failures.

    HIL kept no console capture, so the 2026-12-02 restart_back failure
    could not name its reason code afterwards; the board names it itself on
    its console when a join fails (`tesserkit: couldn't join "<ssid>":
    handshake failed (reason 202)` — network.cpp's failed() and joinFailure(),
    the code wifi_esp.cpp's "reason N") and nothing was listening. The
    pattern is `board monitor`'s and task 2026-12-06-2047's
    repro/serial_log.py: a line is held until its newline arrives (the
    board's log arrives in small chunks), \\r is stripped, every line gets an
    HH:MM:SS.

    One reader owns a port alone: two readers on one tty split its bytes,
    which would break the envelope protocol of whoever else opens it
    (serial_pin, e2e_transfers' upload). So the capture owns the port while
    it runs. serial_pin pauses it and resumes it after, the log marking the
    gap; the transfers suite shares it instead (share()): hil stays the
    port's one reader and relays it over two FIFOs to e2e_transfers.py, so
    the log goes on through the uploads — the suite whose failures most need
    the console (a firmware upload's reason code is named on it) had a
    "--- paused" gap exactly where the evidence is (2193e2a). A read error
    ends the capture with a marker — the log is evidence, not a gate, and
    never fails the run."""

    FWD_LIMIT = 4 << 20  # console bytes held for a shared reader that is not reading

    def __init__(self, b, work):
        self.name = b['name']
        self.port = b['port']
        self.mode = b.get('serialOpen', 'keep')
        self.path = os.path.join(work, f'serial-{self.name}.log')
        self.stop_evt = threading.Event()
        self.thread = None
        self.s = None
        self.f = None
        self._share_in = None   # FIFO the suite's reader takes the console from
        self._share_out = None  # FIFO the suite's requests come from
        self._fwd_r = None      # its write side, None until it opens
        self._fwd_w = None      # its read side, None until it opens
        self._fwd_q = bytearray()
        self._fwd_dead = False
        self._saved_timeout = None

    def start(self):
        """Open the port and start the log. Whatever the open raises goes to
        the caller: a board without a console costs the run nothing (the
        capture is evidence, and main() says so with a line)."""
        self.stop_evt.clear()
        self.s = open_console(self.port, self.mode)
        self.f = open(self.path, 'w', encoding='utf-8', buffering=1)  # line-buffered: a hard exit keeps the lines
        self._mark(f'--- {self.port} started {time.strftime("%Y-%m-%d %H:%M:%S")} ---')
        self._spawn()

    def stop(self):
        """Let the pump drain what is left (the last lines before a suite
        ends are the ones a failure names), then close the port and the log."""
        self.unshare()
        self._quiet()
        if self.f:
            self._mark(f'--- ended {time.strftime("%Y-%m-%d %H:%M:%S")} ---')
            self.f.close()
            self.f = None

    def pause(self):
        """Release the port to its next owner (serial_pin, or a suite that
        hands --serial to its script) and mark the gap: one reader owns a
        port alone, two would split its bytes."""
        self._quiet()
        if self.f:
            self._mark('--- paused: another owner has the port ---')

    def resume(self):
        """Take the port back after its owner closed it; the log goes on.
        A port that will not reopen ends the log with a marker — evidence,
        not a gate."""
        if not self.f:
            return
        try:
            self.s = open_console(self.port, self.mode)
        except (OSError, ValueError, ImportError) as e:
            self._mark(f'--- the console will not reopen ({e}): the log ends here ---')
            self.f.close()
            self.f = None
            return
        self.stop_evt.clear()
        self._mark('--- resumed ---')
        self._spawn()

    def share(self, work):
        """Hand the console to a suite's script without a pause: hil stays the
        port's one reader and relays it over two FIFOs — <work>/serial-<name>.to-script
        (the console, for the script's --shared-in) and serial-<name>.from-script
        (the script's requests, for --shared-out). The log goes on through the
        suite: one reader owns the port, and the two get its bytes from hil,
        never from the tty. Returns the two paths."""
        self.unshare()
        self._share_in = os.path.join(work, f'serial-{self.name}.to-script')
        self._share_out = os.path.join(work, f'serial-{self.name}.from-script')
        for p in (self._share_in, self._share_out):
            if os.path.exists(p):
                os.unlink(p)
            os.mkfifo(p)
        self._fwd_q = bytearray()
        self._fwd_dead = False
        # The pump's writes of the suite's requests are bounded: a board that
        # stopped reading must not block the pump (and the log) for ever.
        if self._saved_timeout is None:
            self._saved_timeout = getattr(self.s, 'timeout', None)
        try:
            self.s.timeout = 0.02
            self.s.write_timeout = 15
        except (AttributeError, TypeError):
            pass
        return self._share_in, self._share_out

    def unshare(self):
        """Stop relaying and remove the FIFOs (stop() and main()'s transfers
        finally do). The pump lets the FIFO descriptors go on its next round;
        this waits for that, so one thread closes each."""
        if self._share_in is None:
            return
        self._fwd_dead = True
        end = time.time() + 2
        while time.time() < end and (self._fwd_r is not None or self._fwd_w is not None):
            time.sleep(0.01)
        self._close_relay()
        for p in (self._share_in, self._share_out):
            try:
                os.unlink(p)
            except OSError:
                pass
        self._share_in = self._share_out = None
        self._fwd_q = bytearray()
        if self._saved_timeout is not None:
            try:
                self.s.timeout = self._saved_timeout
            except (AttributeError, TypeError):
                pass
            self._saved_timeout = None

    def _close_relay(self):
        for attr in ('_fwd_r', '_fwd_w'):
            fd = getattr(self, attr)
            if fd is not None:
                # None before the close: unshare() waits for these, and a
                # close-then-null window could let it close the same number
                # again — or one another open has taken since.
                setattr(self, attr, None)
                try:
                    os.close(fd)
                except OSError:
                    pass

    def _relay(self):
        """Service the shared console one round: the suite's requests to the
        port, then the console's queued bytes to the suite. A FIFO side that
        is not up yet is retried next round (a write-open of a FIFO is ENXIO
        until its reader opens it); a relay that breaks ends itself with a
        marker — the log goes on, as always: the capture is evidence, not a
        gate."""
        if self._share_in is None:
            return
        if self._fwd_dead:
            self._close_relay()
            return
        if self._fwd_w is None:
            try:
                self._fwd_w = os.open(self._share_out, os.O_RDONLY | os.O_NONBLOCK)
            except OSError:
                pass  # ENXIO until the suite opens it for writing
        if self._fwd_w is not None:
            broken = False
            try:
                req = os.read(self._fwd_w, 65536)
            except BlockingIOError:
                req = None
            except OSError:
                req, broken = b'', True
            if req:
                self._port_write(req)
            elif broken:
                # The read side broke: let it go, the open retries next round.
                try:
                    os.close(self._fwd_w)
                except OSError:
                    pass
                self._fwd_w = None
            # b'' means no writer has opened the FIFO yet, or the suite is
            # gone. The read side stays open either way: closing it every
            # round made the suite's write-open race a microsecond window and
            # fail ENXIO for ever (the 2026-12-18 hardware run's transfers).
        if self._fwd_q:
            self._flush_fwd()

    def _port_write(self, data):
        """The suite's request bytes to the port. A write the port does not
        take in 15 s (share()'s write_timeout) or a port that went ends the
        relay with a marker: the script's envelopes then time out as
        no_reply, and the log says why."""
        try:
            self.s.write(data)
        except Exception as e:  # OSError, or pyserial's SerialTimeoutException
            self._mark(f"--- the console took the suite's write not ({e}): the relay ends ---")
            self._fwd_dead = True

    def _relay_in(self, data):
        """A chunk the console said: to the suite's reader too, non-blocking,
        and what it has not read waits in the queue (bounded: a suite that
        stops reading must not grow hil's memory for ever)."""
        if self._share_in is None or self._fwd_dead:
            return
        self._fwd_q += data
        if len(self._fwd_q) > self.FWD_LIMIT:
            del self._fwd_q[:len(self._fwd_q) - self.FWD_LIMIT]  # the oldest bytes go first
        self._flush_fwd()

    def _flush_fwd(self):
        if self._fwd_dead or not self._fwd_q:
            return
        if self._fwd_r is None:
            try:
                self._fwd_r = os.open(self._share_in, os.O_WRONLY | os.O_NONBLOCK)
            except OSError:
                return  # ENXIO until the suite opens it for reading: the queue holds the bytes
        while self._fwd_q:
            try:
                n = os.write(self._fwd_r, self._fwd_q)
            except BlockingIOError:
                return  # the suite has not read yet: the queue holds the rest
            except BrokenPipeError:
                # The suite is gone: let the write side go, so a later
                # reader can open it; the queue holds what is left, bounded.
                # None before the close, as _close_relay's comment says.
                self._fwd_r, fd = None, self._fwd_r
                try:
                    os.close(fd)
                except OSError:
                    pass
                return
            except OSError as e:
                self._mark(f"--- the shared console's reader broke ({e}): the relay ends ---")
                self._fwd_dead = True
                return
            del self._fwd_q[:n]

    def _spawn(self):
        self.thread = threading.Thread(target=self._pump, daemon=True, name=f'serial-{self.name}')
        self.thread.start()

    def _quiet(self):
        """Drain the pump and close the port, keeping the log open."""
        self.stop_evt.set()
        if self.thread:
            self.thread.join(timeout=5)
            self.thread = None
        if self.s:
            self.s.close()
            self.s = None

    def _mark(self, text):
        self.f.write(f'{time.strftime("%H:%M:%S")} {text}\n')

    def _pump(self):
        buf = b''
        try:
            while not self.stop_evt.is_set() or self.s.in_waiting:
                self._relay()  # a shared console: the suite's requests and queued bytes
                data = self.s.read(max(1, self.s.in_waiting))
                if not data:
                    continue  # a read timeout: recheck the stop event
                self._relay_in(data)
                buf += data
                while b'\n' in buf:
                    line, buf = buf.split(b'\n', 1)
                    self._line(line)
            if buf:
                self._line(buf)  # a partial line at the end, like serial_log.py
        except OSError as e:
            self._mark(f'--- console read failed: {e} ---')

    def _line(self, data):
        text = data.decode('utf-8', 'replace').rstrip('\r')
        self.f.write(f'{time.strftime("%H:%M:%S")} {text}\n')


SERIAL_LOGS = {}  # port -> SerialCapture: main() starts one per board after its flash, before the suites


def start_serial_log(b, work):
    """One board's console log (SerialCapture), right after its flash:
    esptool owns the port during the flash, and the log starts when it is
    free — before wait_up, so a board that dies there (never answers)
    leaves its boot output in the log instead of nothing. Returns the
    capture, None for a board without a port or one whose port will not
    open (said with a line: the log is evidence, not a gate)."""
    if not b.get('port'):
        return None
    cap = SerialCapture(b, work)
    try:
        cap.start()
    except (OSError, ValueError, ImportError) as e:
        log(f'  {b["name"]}: no console log ({e})')
        return None
    SERIAL_LOGS[cap.port] = cap
    return cap


def start_serial_logs(boards, work):
    """Every board's console log at once, for a run that flashes nothing
    (--skip-flash): main() starts them right after each board's flash
    itself when it flashes. Kept through the suites (SerialCapture): the
    run's evidence for whatever the board says after the flash — a join
    failure's reason code, a restart's cause — on passes as well as
    failures."""
    for b in boards:
        start_serial_log(b, work)


def stop_serial_logs():
    """Close every console log the run opened (SerialCapture.stop drains the
    port's last lines first: they are the ones a failure names)."""
    for cap in SERIAL_LOGS.values():
        try:
            cap.stop()
        except OSError as e:
            log(f'  {cap.name}: the console log could not be closed ({e})')
    SERIAL_LOGS.clear()


def serial_pin(b, bssid, wait):
    """Over board b's serial port: check its MAC, wait for its station
    (opening the port may have restarted it: see "serialOpen"), pin its
    network to `bssid` if it is elsewhere and wait for it there. True when it
    was moved."""
    cap = SERIAL_LOGS.get(b['port'])
    if cap:
        cap.pause()  # the pin owns the port alone: two readers on one tty would split its bytes
    line = open_line(b['port'], b.get('serialOpen', 'keep'))
    try:
        start = time.time()
        mac = None
        while mac is None and time.time() - start < 60:
            status, body = line.call({'op': 'get', 'path': '/sys/status/mac'}, timeout=3)
            mac = body if status == 'ok' and isinstance(body, str) else None
        if mac is None:
            sys.exit(f"{b['name']}: no answer on {b['port']}")
        if b.get('mac') and mac.lower() != b['mac'].lower():
            sys.exit(f"{b['name']}: {b['port']} is {mac}, not {b['mac']}")
        st = None
        while time.time() - start < 90:
            status, st = line.call({'op': 'get', 'path': '/sys/network/wifi/status'})
            if status == 'ok' and isinstance(st, dict) and st.get('ssid'):
                break
            time.sleep(JOIN_POLL_S)
        if not (isinstance(st, dict) and st.get('ssid')):
            log(f"  {b['name']}: no joined station: not checked")
            return False
        now = (st.get('bssid') or '').lower()
        if now == bssid:
            log(f"  {b['name']}: on {bssid}")
            return False
        status, body = line.call({'op': 'set', 'path': f"/sys/network/wifi/networks/{st['ssid']}/bssid",
                                  'body': bssid})
        if status != 'ok':
            sys.exit(f"{b['name']}: can't pin {st['ssid']!r} to {bssid} ({status}: {body})")
        log(f"  {b['name']}: on {now or 'no access point'}, pinned to {bssid} over {b['port']}: it reconnects")
        moved_at = time.time()
        while time.time() - moved_at < wait:
            time.sleep(JOIN_POLL_S)
            status, st = line.call({'op': 'get', 'path': '/sys/network/wifi/status'})
            if status == 'ok' and isinstance(st, dict) and (st.get('bssid') or '').lower() == bssid:
                log(f"  {b['name']}: on {bssid} after {time.time() - moved_at:.0f} s")
                return True
        sys.exit(f"{b['name']}: not on {bssid} after {wait} s")
    finally:
        line.close()
        if cap:
            cap.resume()  # the log goes on: the gap is marked, the reason codes after it kept


def join_node(boards, bssid, wait=120, quiet=False):
    """Every board's station on the access point `bssid`. Each is asked over
    HTTP first (no restart); one elsewhere, or not answering, is pinned over
    its serial port ("port") and waited for there, then for HTTP again (the
    port may have restarted it). One without a port is pinned over HTTP. One
    that isn't there after `wait` s stops the run; one without a joined
    station (on Ethernet alone) isn't checked. Returns how many were moved.

    The boards pinned over HTTP are waited for on their change streams
    (e2e_http.wait_event on /sys/network/wifi/status), the polling this used
    to do the fallback: a board that reconnects late answers with one event,
    not by riding out the bound on reads that can stall on a loaded machine
    (2026-12-08: every read missing and the 120 s bound running out)."""
    bssid = bssid.lower()
    moved, moving, opened = 0, [], []
    for b in boards:
        st = wifi_status(b, tries=3)
        if st and not st.get('ssid'):
            if not quiet:
                log(f"  {b['name']}: no joined station: not checked")
            continue
        now = ((st or {}).get('bssid') or '').lower()
        if st and now == bssid:
            if not quiet:
                log(f"  {b['name']}: on {bssid}")
            continue
        if b.get('port'):
            moved += serial_pin(b, bssid, wait)
            opened.append(b)
            continue
        if not st:
            sys.exit(f"{b['name']}: not answering over HTTP, and no serial port to reach it by")
        code = post(b['url'] + '/api/sys/network/wifi/networks/' + urllib.parse.quote(st['ssid'], safe='') + '/bssid',
                    bssid)
        if code != 200:
            sys.exit(f"{b['name']}: can't pin {st['ssid']!r} to {bssid} (HTTP {code})")
        log(f"  {b['name']}: on {now or 'no access point'}, pinned to {bssid}: it reconnects")
        moving.append(b)
    moved += len(moving)
    start = time.time()
    end = start + wait
    arrived = {}

    def watch(b):
        def on_bssid():
            return ((wifi_status(b) or {}).get('bssid') or '').lower() == bssid

        ok = wait_event(Device(b['url']), '/sys/network/wifi/status', on_bssid,
                        max(0.0, end - time.time()), f"{b['name']} on {bssid}", gap=JOIN_POLL_S)
        arrived[b['name']] = (ok, time.time())

    # Together, to the shared bound: they reconnect in parallel, and one
    # board's wait must not eat another's room.
    threads = [threading.Thread(target=watch, args=(b,)) for b in moving]
    for t in threads:
        t.start()
    for t in threads:
        t.join()
    for b in moving:
        ok, at = arrived[b['name']]
        if ok:
            log(f"  {b['name']}: on {bssid} after {at - start:.0f} s")
    late = [b['name'] for b in moving if not arrived[b['name']][0]]
    if late:
        sys.exit(f'not on {bssid} after {wait} s: {", ".join(late)}')
    if opened:
        wait_up(opened, 0)  # back on HTTP after the port's restart
    return moved


def check_heap(boards, floors, after):
    for b in boards:
        floor = floors(b)
        s = status(b)
        # A suite may end with a restart (transfers: the peer's new image),
        # so a board away is waited for a minute before it counts.
        waited = 0
        while not s and waited < 60:
            time.sleep(5)
            waited += 5
            s = status(b)
        if not s:
            FAILURES.append(f'{after}: {b["name"]} not answering')
            log(f'  {b["name"]}: not answering')
            continue
        line = f'  {b["name"]}: heap {s["heap"]}, lowest {s["minHeap"]}, uptime {s["uptime"]} s, reset {s["resetReason"]}'
        log(line)
        if s['minHeap'] < floor:
            FAILURES.append(f'{after}: {b["name"]} lowest heap {s["minHeap"]} < {floor}')
        if s['resetReason'] in ('panic', 'watchdog', 'brownout'):
            FAILURES.append(f'{after}: {b["name"]} restarted by {s["resetReason"]}')


def sweep_coredumps(boards, work):
    """Every board's stored core dump, before the suites: flashing the full set
    doesn't erase the coredump partition, so a dump outlives the image that
    wrote it (2026-12-06-2200: gledopto-c's transfers suite failed "serial: no
    core dump, refused" on ram-census's heap-trace dump, ELF sha 6e051628b).
    A stored dump is saved into the work dir (the report dir), its ELF hash
    printed and, when an ELF of the run's builds matches it, decoded into the
    report with tk coredump; the board is then cleared and the fact noted in
    the summary (NOTES), without failing the run. A dump stored after the
    suites start is the run's own, and fails as before."""
    for b in boards:
        name = b['name']
        try:
            status, _headers, payload = fetch(b['url'] + '/api/sys/coredumpPresent', timeout=5)
            present = parse(payload) if status == 200 else None
        except (Unreachable, BadReply):
            continue  # a board not answering is wait_up's failure, not this sweep's
        if present is not True:
            continue
        log(f'  {name}: a core dump is stored, from an earlier image')
        stamp = time.strftime('%Y%m%d-%H%M')
        dump = os.path.join(work, f'{name}-coredump-{stamp}.bin')
        sha = None
        try:
            status, _headers, payload = fetch(b['url'] + '/api/sys/coredump', timeout=60)
            if status == 200:
                with open(dump, 'wb') as f:
                    f.write(payload)
                log(f'  {name}: saved to {dump} ({len(payload)} bytes)')
                sha = tk.core_dump_elf_sha(dump)
            else:
                log(f'  {name}: the stored dump answered {status}: not saved')
        except (Unreachable, BadReply) as e:
            log(f'  {name}: the stored dump could not be fetched ({e})')
        if sha:
            log(f'  {name}: crashed build: sha256 {sha}' + ('' if len(sha) == 64 else '…'))
            dirs = [d for d in sorted(glob.glob(os.path.join(work, 'build-*'))) if os.path.isdir(d)]
            found = tk.find_build_elf(sha, dirs)
            if found:
                elf, _full = found
                backtrace = os.path.join(work, f'{name}-coredump-{stamp}.backtrace.txt')
                log(f'  {name}: decoding against {elf} (the build that crashed)')
                rc = run([sys.executable, os.path.join(ROOT, 'scripts', 'tk.py'), 'coredump',
                          '--file', dump, '--elf', elf], out=backtrace, timeout=600)
                log(f'  {name}: backtrace in {backtrace} (exit {rc})')
            else:
                log(f'  {name}: no ELF of this run matches {sha}: not decoding')
        else:
            log(f'  {name}: the dump holds no ELF hash (a legacy raw dump, or not a core dump)')
        try:
            status, _headers, _payload = fetch(b['url'] + '/api/sys/clearCoredump', method='POST', timeout=10)
            if status != 200:
                log(f'  {name}: clearCoredump answered {status}')
        except (Unreachable, BadReply) as e:
            log(f'  {name}: clearCoredump failed ({e})')
        NOTES.append(f'board {name} had a stored core dump from an earlier image'
                     + (f' (sha {sha})' if sha else ' (no ELF hash in it)'))


def suite(name, cmd, boards, floors, work, restart_after=None):
    logf = os.path.join(work, f'suite-{name}.log')
    rc = run(['uv', 'run', '-q', '--with', 'requests', '--with', 'websocket-client', '--with', 'pyserial',
              '--with', 'paho-mqtt', 'python', '-u'] + cmd, out=logf, timeout=1800)
    with open(logf) as f:
        text = f.read()
    lines = text.splitlines()
    passed = sum(l.startswith('PASS') for l in lines)
    failed = sum(l.startswith('FAIL') for l in lines)
    log(f'== {name}: exit {rc}, {passed} passed, {failed} failed ({logf})')
    lost = sum(1 for l in lines if l.startswith('  POST ')
               and ('asked again' in l or 'no reply, but it restarted' in l))
    if lost:
        log(f'  {lost} replies lost')
    for line in text.splitlines():
        if line.startswith('FAIL') or line.startswith('SKIP'):
            log('  ' + line)
    if rc:
        FAILURES.append(f'{name}: exit {rc}')
    if restart_after:
        # A suite may leave a board with a reset reason the heap check below
        # reads as a failure although the suite wanted it: the ota suite's
        # crash rollback ends with the board's last reset being the crash
        # (2026-12-17: hil --only ota exited 1 on devkit-2's 59/59). Restart
        # that board once, so the check sees a clean boot and the state of
        # the image it was flashed with; one that does not answer is logged.
        if post(restart_after['url'] + '/api/sys/restart', {}) == 200:
            # The restart takes a second or two to take: wait for the board to
            # go down first, so wait_up and the heap check below read the new
            # boot and not the old one's reset reason (2026-12-17: the check
            # read the crash's rollback boot, "panic", after the restart was
            # already asked for). A board that never goes down is waited for
            # as it is: the check then reads what it reads.
            deadline = time.time() + 30
            while time.time() < deadline and status(restart_after):
                time.sleep(1)
            wait_up([restart_after], 0)
        else:
            log(f"  {name}: {restart_after['name']} did not answer a restart: "
                "its reset reason stays the suite's last reset")
    check_heap(boards, floors, name)
    if NODE and join_node(boards, NODE, quiet=True):
        time.sleep(15)  # the moved boards' routes and peers settle


def validate_boards(cfg, need_url=True):
    """The boards file's mistakes, one line each (empty when sound). Checked
    before any build: a missing MAC or port would show up after a 10-minute
    build, or as a KeyError in the middle of a suite. `need_url` is false
    for --build-only, which reaches no board: the nightly bench builds from a
    boards file without addresses and finds each board's URL by its MAC only
    after flashing (2026-12-17's HIL stopped here before building)."""
    problems = []
    boards = cfg.get('boards')
    if not isinstance(boards, list):
        return ['"boards" is not a list of boards']
    builds = cfg.get('builds', {})
    seen = set()
    for i, b in enumerate(boards):
        if not isinstance(b, dict):
            problems.append(f'boards[{i}]: not an object')
            continue
        name = b.get('name') or f'boards[{i}]'
        if b.get('name'):
            if b['name'] in seen:
                problems.append(f'duplicate board name {b["name"]!r}')
            else:
                seen.add(b['name'])
        if not b.get('mac'):
            problems.append(f'{name}: missing "mac"')
        if not b.get('port'):
            problems.append(f'{name}: missing "port"')
        if need_url and not b.get('url'):
            problems.append(f'{name}: missing "url"')
        if b.get('serialOpen', 'keep') not in ('keep', 'release'):
            problems.append(f'{name}: serialOpen {b["serialOpen"]!r} is not keep or release')
        for r in board_roles(b):
            if r not in ROLES:
                problems.append(f'{name}: role {r!r} is not one of ' + ', '.join(ROLES))
        build = b.get('build')
        if build is not None and builds and build not in builds:
            problems.append(f'{name}: build {build!r} names no profile in the boards file\'s "builds"')
        ll = b.get('linkLocal')
        if isinstance(ll, str) and not any(o.get('name') == ll and o is not b for o in boards
                                           if isinstance(o, dict)):
            problems.append(f'{name}: linkLocal names {ll!r}, not another board of the boards file')
    return problems


def main():
    args = sys.argv[1:]
    if not args:
        sys.exit(__doc__)
    if '--help' in args:
        print(__doc__)
        return 0
    with open(args[0]) as f:
        cfg = json.load(f)
    problems = validate_boards(cfg, need_url='--build-only' not in args)
    if problems:
        for problem in problems:
            log(problem)
        sys.exit(2)
    # With a "bssid", hil pins a board's network over its serial port, and
    # pyserial is the only import this process can be missing (the suites get
    # their own through uv): one line before any build or flash, not a
    # traceback mid-run (2026-12-07 nightly: plain python3 died in join_node
    # after the flash). Without one nothing here pins over serial; the
    # console logs (SerialCapture) try every board's port and say a line per
    # board they cannot open, and the run goes on.
    if cfg.get('bssid') and '--build-only' not in args:
        if importlib.util.find_spec('serial') is None:
            sys.exit("pyserial is not installed: hil needs it to pin boards over their serial ports "
                     "(run `uv run --with pyserial python test/hil.py ...`)")
    # --only last, with no value: the usage and a non-zero exit, as the
    # empty-args case above does, not an IndexError past the end of args
    # (e2e_device.py's value_of got the same guard in 582a212). It fires
    # before fetch_siblings, so no board step is touched.
    only = None
    if '--only' in args:
        i = args.index('--only')
        if i + 1 >= len(args):
            sys.exit(__doc__)
        only = set(args[i + 1].split(','))
    # The ota suite is opt-in: it uploads two images to a board and lets it
    # crash and roll back, which the default run does not do (its device
    # suite's --only list leaves test_update and test_crash_rollback out).
    want_ota = only is not None and 'ota' in only
    work = os.path.expanduser(cfg.get('work', '/tmp/tesserkit-hil'))
    # A profile's floor: the classic one, without Bluetooth, keeps far more
    # headroom than the full one on the same board (DESIGN.md 11, Profiles).
    def floors(b):
        build = b.get('build', 'full')
        return cfg.get('heapFloors', {}).get(build, cfg.get('heapFloor', 8192))
    boards = cfg['boards']
    # A board may hold several roles ("role": ["gateway", "ethernet"]) when
    # fewer boards are plugged in; one without a role (an observer that is
    # only a linkLocal target) simply holds none.
    by_role = {r: b for b in boards for r in board_roles(b)}

    log('== siblings (deps.lock)')
    siblings = fetch_siblings(work)
    images = {}
    if '--skip-build' not in args:
        for b in boards:
            variant = b.get('build', 'full')
            if variant not in images:
                images[variant] = build(work, siblings, variant, cfg.get('builds', {}).get(variant, []),
                                        cfg.get('targets', {}).get(variant, 'esp32'))
        if want_ota:
            # The crash image of the ota suite: examples/idf/minimal that
            # crashes at boot (-DCRASH_AT_BOOT=1), in its own dir beside the
            # per-board images. e2e_device.py uploads it, the board crashes
            # and the bootloader rolls back (test_crash_rollback). The peer
            # boards of a HIL run are ESP32s; a crash image for another chip
            # would need a "targets" entry of its own.
            images['minimal-crash'] = build(work, siblings, 'minimal-crash', ['-DCRASH_AT_BOOT=1'],
                                            example='examples/idf/minimal', bin_name='tesserkit_minimal.bin')
    if '--build-only' in args:
        return 0
    if '--skip-flash' not in args:
        log('== flash')
        for b in boards:
            image = images.get(b.get('build', 'full')) or os.path.join(work, f"build-{b.get('build', 'full')}",
                                                                       'tesserkit_full.bin')
            flash(b, image)
            # The console log starts right after the board's flash, before
            # wait_up: esptool owns the port during the flash, and a board
            # that dies there (never answers) leaves its boot output in
            # serial-<board>.log instead of nothing.
            start_serial_log(b, work)
    else:
        start_serial_logs(boards, work)
    if SERIAL_LOGS:
        log(f'== console logs: {len(SERIAL_LOGS)} board(s) in {work} (serial-<board>.log)')
    log('== boards')
    wait_up(boards, cfg.get('settle', 60))
    global NODE
    NODE = cfg.get('bssid')
    if NODE:
        log(f'== access point {NODE}')
        if join_node(boards, NODE):
            time.sleep(15)  # the moved boards' routes and peers settle
    check_heap(boards, floors, 'boot')
    sweep_coredumps(boards, work)

    def want(n):
        return only is None or n in only

    gw, peer, eth = by_role.get('gateway'), by_role.get('peer'), by_role.get('ethernet')
    if gw and want('device'):
        suite('device', ['test/e2e_device.py', gw['url'], '--only',
                         'test_status,test_ui,test_websocket,test_time,test_persistence,test_backup,test_auth,test_timers'],
              boards, floors, work)
    # OTA upload/confirm/rollback and crash rollback on the peer board: the
    # device suite's --only list leaves them out, and they need two images
    # (the peer's own build and the minimal one that crashes at boot), so
    # they are their own suite, run only with --only ota.
    if want_ota and peer:
        cmd = ['test/e2e_device.py', peer['url'],
               '--image', images.get(peer.get('build', 'full'),
                                     os.path.join(work, f"build-{peer.get('build', 'full')}", 'tesserkit_full.bin')),
               '--crash-image', images.get('minimal-crash',
                                           os.path.join(work, 'build-minimal-crash', 'tesserkit_minimal.bin'))]
        # The suite ends with test_crash_rollback, whose crash is the board's
        # last reset: /sys/status/resetReason stays "panic" until the next
        # restart, which the heap check after the suite reads as a failure
        # (2026-12-17: hil --only ota exited 1 on devkit-2's 59/59). The
        # restart_after hook restarts the peer inside suite(), before that
        # check, so the run ends on a clean reset reason and on the state of
        # the image it was flashed with.
        suite('ota', cmd, boards, floors, work, restart_after=peer)
    elif want_ota:
        log('SKIP ota: no "peer" board in the boards file')
    if gw and want('files'):
        suite('files', ['test/e2e_files.py', gw['url']], boards, floors, work)
    # Secure mode, on and off again: the board is open when it ends.
    if gw and want('secure'):
        suite('secure', ['test/e2e_secure.py', gw['url']], boards, floors, work)
    if eth and want('ethernet'):
        cmd = ['test/e2e_ethernet.py', eth['url']]
        ll = eth.get('linkLocal')
        if ll:
            cmd += ['--link-local']
            if isinstance(ll, str):
                cmd += ['--peer', next(b for b in boards if b['name'] == ll)['url']]
        elif eth.get('staticIp'):
            cmd += ['--static', eth['staticIp']]
        suite('ethernet', cmd, boards, floors, work)
    if gw and peer and want('transfers'):
        cmd = ['test/e2e_transfers.py', '--http', gw['url'], '--peer', peer['hostname'],
               '--image', images.get(gw.get('build', 'full'),
                                     os.path.join(work, f"build-{gw.get('build', 'full')}", 'tesserkit_full.bin'))]
        if peer.get('build', 'full') != gw.get('build', 'full'):
            cmd += ['--peer-image', images.get(peer.get('build', 'full'),
                                               os.path.join(work, f"build-{peer.get('build', 'full')}", 'tesserkit_full.bin'))]
        cap = SERIAL_LOGS.get(gw['port']) if gw.get('port') else None
        if cap:
            # One reader feeds the log and the suite: hil keeps the port and
            # relays it over two FIFOs (SerialCapture.share), so the console
            # log goes on through the uploads — a firmware upload's failure
            # names its reason code on the console, and 2193e2a's pause left
            # a gap exactly where the evidence is.
            shared = cap.share(work)
            cmd += ['--shared-in', shared[0], '--shared-out', shared[1]]
        elif gw.get('port'):
            cmd += ['--serial', gw['port'], '--serial-open', gw.get('serialOpen', 'keep')]
        try:
            suite('transfers', cmd, boards, floors, work)
        finally:
            if cap:
                cap.unshare()
    if len(boards) >= 2 and want('udp'):
        suite('udp', ['test/e2e_udp.py'] + [b['url'] for b in boards], boards, floors, work)
    broker = cfg.get('broker')
    # Without a broker answering, the MQTT parts would fail on reconnect
    # loops: skip them with a line instead.
    if broker and (want('services') or want('power')):
        ok, why = broker_reachable(broker)
        if not ok:
            log(f'broker {broker} unreachable ({why})')
            broker = None
    # Art-Net needs nothing but the gateway; MQTT a broker. Art-Net also
    # needs UDP 6454 free on this machine: e2e_services binds it to send,
    # and a show machine's TouchDesigner or QLC+ holding it fails the suite
    # with artnet_port_busy — an environment condition, not a device one.
    # Skip the Art-Net part then, as above for the broker: with a broker
    # the suite runs --only mqtt, without one there is nothing left to run.
    if gw and want('services'):
        busy = artnet_port_busy()
        cmd = ['test/e2e_services.py', gw['url']]
        if broker:
            cmd += ['--broker', broker]
        elif cfg.get('broker'):
            log(f'SKIP services/mqtt: broker {cfg["broker"]} unreachable (see above)')
        else:
            log('SKIP services/mqtt: no "broker" in the boards file')
        run_suite = True
        if busy:
            if broker:
                log(f'SKIP services/artnet: UDP {ARTNET_PORT} is in use on this machine')
                cmd += ['--only', 'mqtt']
            else:
                log(f'SKIP services: UDP {ARTNET_PORT} is in use on this machine and no "broker" for the MQTT part')
                run_suite = False
        if run_suite:
            suite('services', cmd, boards, floors, work)
    # Log and Sleep on any board, discovery with a broker, the battery on a
    # board built with a battery pin. The board sleeps for a few seconds.
    power = by_role.get('power') or gw
    if power and want('power'):
        cmd = ['test/e2e_power.py', power['url']]
        if broker:
            cmd += ['--broker', broker]
        elif cfg.get('broker'):
            log(f'SKIP power/discovery: broker {cfg["broker"]} unreachable (see above)')
        else:
            log('SKIP power/discovery: no "broker" in the boards file')
        if power.get('battery'):
            cmd += ['--battery']
        else:
            log(f'SKIP power/battery: {power["name"]} has no "battery" (a build with -DBATTERY_GPIO=<n>)')
        suite('power', cmd, boards, floors, work)
    # The DMX load test: this machine sends, the board's probe counts.
    dmx = next((b for b in boards if b.get('dmx')), None)
    if want('dmx'):
        if dmx:
            opts = dmx['dmx'] if isinstance(dmx['dmx'], dict) else {}
            cmd = ['test/e2e_dmx.py', dmx['url']]
            for key in ('universes', 'fps', 'seconds', 'protocols'):
                if key in opts:
                    cmd += [f'--{key}', str(opts[key])]
            if opts.get('spread'):
                cmd += ['--spread']
            if opts.get('noUi'):
                cmd += ['--no-ui']
            suite('dmx', cmd, boards, floors, work)
        else:
            log('SKIP dmx: no board with "dmx" in the boards file (a build with -DDMX_PROBE=<n>)')

    stop_serial_logs()
    log('== result')
    for n in NOTES:
        log('  note: ' + n)
    for f in FAILURES:
        log('  FAIL ' + f)
    log('  passed' if not FAILURES else f'  {len(FAILURES)} failures')
    return 1 if FAILURES else 0


if __name__ == '__main__':
    sys.exit(main())
