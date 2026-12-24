#!/usr/bin/env python3
"""Host cases for test/e2e_transfers.py against a device that isn't there or answers garbage: no board needed."""
import base64
import importlib.util
import json
import os
import pty
import select
import subprocess
import sys
import tempfile
import threading
import time
import unittest

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
from e2e_fakes import GARBAGE, JSON, ONLINE, PtyLine, Server, WsServer, dead_url  # noqa: E402
import e2e_transfers  # noqa: E402


class SharedLine:
    """The hil side of a shared console: the two FIFOs hil.py's
    SerialCapture.share hands e2e_transfers.py (--shared-in to read the
    console, --shared-out to write requests) instead of the port hil owns,
    with hil's relay in a thread. Answers envelopes like PtyLine(working=True)'s
    upload branch, and rides each answer out with a console line before it, as
    hil's relay carries the board's log to the script alike: the firmware
    check's success wording then proves both FIFO directions carry the
    protocol under the noise. No port, no pyserial."""

    def __init__(self, tmp):
        self.in_path = os.path.join(tmp, 'to-script')
        self.out_path = os.path.join(tmp, 'from-script')
        os.mkfifo(self.in_path)
        os.mkfifo(self.out_path)
        self.done = threading.Event()
        self.thread = threading.Thread(target=self._serve, daemon=True)
        self.thread.start()

    def _serve(self):
        r = os.open(self.out_path, os.O_RDONLY | os.O_NONBLOCK)  # the script's requests
        w = None  # the console, to the script: a write-open is ENXIO until it opens for reading
        buf = b''
        try:
            while not self.done.is_set():
                rr, _, _ = select.select([r], [], [], 0.05)
                if not rr:
                    continue
                chunk = os.read(r, 65536)
                if not chunk:
                    continue  # no writer yet, or between the script's opens
                buf += chunk
                while b'\n' in buf:
                    line, buf = buf.split(b'\n', 1)
                    start = line.find(b'{')
                    if start < 0:
                        continue
                    try:
                        req = json.loads(line[start:])
                    except ValueError:
                        continue
                    reply = {'id': req.get('id')}
                    if req.get('op') == 'upload':
                        if 'offset' in req:
                            data = base64.b64decode(req.get('data') or '')
                            reply['status'] = 'ok'
                            reply['body'] = {'received': req['offset'] + len(data)}
                        else:
                            reply['status'] = 'ok'
                            reply['body'] = {'chunk': req.get('size', 0), 'received': 0}
                    if w is None:
                        try:
                            w = os.open(self.in_path, os.O_WRONLY | os.O_NONBLOCK)
                        except OSError:
                            pass  # ENXIO until the script opens it for reading
                    if w is not None:
                        # A console line before the answer: hil's relay carries
                        # the board's log and the protocol alike, and the
                        # script's envelope reader must skip what is not an
                        # envelope.
                        noise = b'tesserkit: console chatter through the shared line\n'
                        try:
                            os.write(w, noise + json.dumps(reply).encode() + b'\n')
                        except OSError:
                            pass  # the script is gone
        finally:
            os.close(r)
            if w is not None:
                os.close(w)

    def stop(self):
        self.done.set()
        self.thread.join(timeout=2)


class Scripts(unittest.TestCase):
    def run_script(self, *args, timeout=120):
        # Host runs sit out wait_event's timeouts against fake devices that
        # never answer: scale them to a tenth; board runs keep the defaults.
        env = os.environ.copy()
        env['E2E_WAIT_SCALE'] = '0.1'
        p = subprocess.run([sys.executable, os.path.join(HERE, args[0])] + list(args[1:]),
                           stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True,
                           timeout=timeout, env=env)
        return p.returncode, p.stdout

    def test_wait_for_scales_with_env(self):
        # wait_boot honours E2E_WAIT_SCALE through wait_event: a device
        # that never boots with a 5 s timeout at 0.1 gives up after about
        # half a second, not 5 s. (The SlotWait cases below call wait_boot
        # in-process, where the variable is unset, so their bounds stay.)
        old = os.environ.get('E2E_WAIT_SCALE')
        os.environ['E2E_WAIT_SCALE'] = '0.1'
        try:
            start = time.time()
            self.assertFalse(e2e_transfers.wait_boot(e2e_transfers.Http(dead_url()), '',
                                                     'ota_0', 5.0, 'the device'))
            self.assertLess(time.time() - start, 2.0)
            start = time.time()
            e2e_transfers.sleep(1.0)
            self.assertLess(time.time() - start, 0.5)
            os.environ['E2E_WAIT_SCALE'] = 'not-a-float'
            self.assertEqual(e2e_transfers._wait_scale(), 1.0)
        finally:
            if old is None:
                del os.environ['E2E_WAIT_SCALE']
            else:
                os.environ['E2E_WAIT_SCALE'] = old

    def test_transfers_http_dead(self):
        # --http only (no serial line on the host): no check runs yet, but the
        # script must still end cleanly against a dead address.
        rc, out = self.run_script('e2e_transfers.py', '--http', dead_url())
        self.assertEqual(rc, 0, out)
        self.assertNotIn('Traceback', out)
        self.assertIn('E2E pass=0 fail=0', out)

    def test_transfers_http_html(self):
        s = Server(default=GARBAGE)
        try:
            rc, out = self.run_script('e2e_transfers.py', '--http', s.url)
        finally:
            s.stop()
        self.assertEqual(rc, 0, out)
        self.assertNotIn('Traceback', out)
        self.assertIn('E2E pass=0 fail=0', out)

    def test_transfers_http_closed(self):
        s = Server(default='close')
        try:
            rc, out = self.run_script('e2e_transfers.py', '--http', s.url)
        finally:
            s.stop()
        self.assertEqual(rc, 0, out)
        self.assertNotIn('Traceback', out)
        self.assertIn('E2E pass=0 fail=0', out)

    def test_transfers_relay_garbled_rest(self):
        # /peers/x/sys/status/state answers so 'peer online' passes; the
        # WebSocket upgrade gets HTML. The relay must fail its checks, not die
        # on the handshake: without the state answer the script stops at
        # 'peer online' and never reaches test_relay, so the plain scenarios
        # above don't cover it.
        s = Server({'/peers/x/sys/status/state': JSON}, default=GARBAGE)
        try:
            rc, out = self.run_script('e2e_transfers.py', '--http', s.url, '--peer', 'x')
        finally:
            s.stop()
        self.assertNotEqual(rc, 0, out)
        self.assertNotIn('Traceback', out)
        self.assertIn('E2E pass=', out)  # it went on to the end
        self.assertIn('FAIL relay: websocket', out)

    def test_transfers_saturation_peer_group_cleared(self):
        # The gateway has a persisted /sys/peers/group ('ballet'); the
        # second peer's group was cleared, so it is discovered but never
        # mounted under /peers (its state answers nothing, the fake's
        # default).  Before the peer-online wait for
        # --relay-fallback-counter the script must read the gateway's
        # group and set it on the unmounted peer, then wait again,
        # keeping the existing 90 s wait as fallback.  The fake mounts
        # the peer only when the group write arrives with the gateway's
        # value, and the counter route answers 0, so the case reaches
        # the relayFallbacks counter check -- and fails there, as a fake
        # cannot move the counter -- instead of riding out the wait.
        writes = []

        def on_write(path, method, body):
            writes.append((path, method, body))
            if path == '/peers/y/sys/peers/group' and body == b'"ballet"':
                s.routes['/peers/y/sys/status/state'] = JSON  # the peer mounts

        s = Server({'/peers/x/sys/status/state': JSON,
                    '/sys/peers/group': (200, 'application/json', b'"ballet"'),
                    '/sys/nowtp/status/relayFallbacks': (200, 'application/json', b'0')},
                   default=GARBAGE, on_write=on_write)
        try:
            rc, out = self.run_script('e2e_transfers.py', '--http', s.url,
                                      '--relay-fallback-counter', '--peer', 'x', '--peer2', 'y')
        finally:
            s.stop()
        self.assertNotEqual(rc, 0, out)  # the fake moves no counter
        self.assertNotIn('Traceback', out)
        self.assertIn('E2E pass=', out)  # it went on to the end
        self.assertIn('PASS peer online', out)
        self.assertIn('PASS second peer online', out)  # mounted after the fixup
        self.assertEqual([w for w in writes if w[0].endswith('/sys/peers/group')],
                         [('/peers/y/sys/peers/group', 'POST', b'"ballet"')], out)
        self.assertIn('PASS relay fallback counter: the gateway exposes relayFallbacks', out)
        self.assertIn('relay fallback counter: +1 on the gateway', out)  # reached the counter check

    def test_transfers_relay_saturation_peer_group_cleared(self):
        # As in test_transfers_saturation_peer_group_cleared, but on the
        # --relay-saturation branch: the second peer's group was
        # cleared, so it is discovered but never mounted under /peers.
        # Before the 'second peer online' wait the script must read the
        # gateway's /sys/peers/group and set it on the unmounted peer, then
        # wait again, keeping the existing 90 s wait as fallback; the case
        # must still reach test_relay_saturation's counter check.  The
        # fake mounts the peer only on the group write, as above.
        writes = []

        def on_write(path, method, body):
            writes.append((path, method, body))
            if path == '/peers/y/sys/peers/group' and body == b'"ballet"':
                s.routes['/peers/y/sys/status/state'] = JSON  # the peer mounts

        s = Server({'/peers/x/sys/status/state': JSON,
                    '/sys/peers/group': (200, 'application/json', b'"ballet"'),
                    '/sys/nowtp/status/relayFallbacks': (200, 'application/json', b'0')},
                   default=GARBAGE, on_write=on_write)
        try:
            rc, out = self.run_script('e2e_transfers.py', '--http', s.url,
                                      '--relay-saturation', '--peer', 'x', '--peer2', 'y')
        finally:
            s.stop()
        self.assertNotEqual(rc, 0, out)  # the fake moves no counter
        self.assertNotIn('Traceback', out)
        self.assertIn('E2E pass=', out)  # it went on to the end
        self.assertIn('PASS peer online', out)
        self.assertIn('PASS second peer online', out)  # mounted after the fixup
        self.assertEqual([w for w in writes if w[0].endswith('/sys/peers/group')],
                         [('/peers/y/sys/peers/group', 'POST', b'"ballet"')], out)
        self.assertIn('PASS relay saturation: the gateway exposes relayFallbacks', out)
        self.assertIn('relay saturation: fallback ran, relayFallbacks +1 on the gateway', out)

    def test_transfers_fallback_counter_first_peer_group_cleared(self):
        # The first peer's group was cleared (the second is mounted).
        # The fallback-counter branch must give the first
        # peer the gateway's /sys/peers/group before its peer-online wait,
        # as it does for the second peer, and still reach the counter
        # check.  The fake mounts the first peer only on the group write.
        writes = []

        def on_write(path, method, body):
            writes.append((path, method, body))
            if path == '/peers/x/sys/peers/group' and body == b'"ballet"':
                s.routes['/peers/x/sys/status/state'] = JSON  # the peer mounts

        s = Server({'/peers/y/sys/status/state': JSON,
                    '/sys/peers/group': (200, 'application/json', b'"ballet"'),
                    '/sys/nowtp/status/relayFallbacks': (200, 'application/json', b'0')},
                   default=GARBAGE, on_write=on_write)
        try:
            rc, out = self.run_script('e2e_transfers.py', '--http', s.url,
                                      '--relay-fallback-counter', '--peer', 'x', '--peer2', 'y')
        finally:
            s.stop()
        self.assertNotEqual(rc, 0, out)  # the fake moves no counter
        self.assertNotIn('Traceback', out)
        self.assertIn('E2E pass=', out)  # it went on to the end
        self.assertIn('PASS peer online', out)  # mounted after the fixup
        self.assertIn('PASS second peer online', out)
        self.assertEqual([w for w in writes if w[0].endswith('/sys/peers/group')],
                         [('/peers/x/sys/peers/group', 'POST', b'"ballet"')], out)
        self.assertIn('PASS relay fallback counter: the gateway exposes relayFallbacks', out)
        self.assertIn('relay fallback counter: +1 on the gateway', out)  # reached the counter check

    def test_transfers_relay_ws_partial(self):
        # The relay against a gateway that answers the WebSocket handshake and
        # then half-answers every envelope (its id only, no status or body):
        # every check must fail with a FAIL line through to the summary.  The
        # firmware upload's first send fails, so upload() returns empty times:
        # before the fix the check's message indexed times[-1] and the run
        # died with an IndexError.  The slot route answers a new value after
        # the first read, and the reset reason moves from 'power-on' to
        # 'software' -- the reboot's proof the boot wait now requires next to
        # the slot change -- so the wait for the other slot ends at its first
        # poll instead of running out its 120 s; the resetReason route answers
        # on the healthy HTTP side (the ws line is what half-answers here) so
        # the reason's bounded retry does not wait out its 60 s on the default
        # null.
        slot = [(200, 'application/json', b'"1"'), (200, 'application/json', b'"2"')]
        reason = [(200, 'application/json', b'"power-on"'), (200, 'application/json', b'"software"')]
        s = WsServer({'/peers/x/sys/status/state': JSON, '/peers/x/sys/firmware/slot': slot,
                      '/peers/x/sys/status/resetReason': reason})
        with tempfile.TemporaryDirectory(prefix='e2e-transfers-') as tmp:
            image = os.path.join(tmp, 'fw.bin')
            with open(image, 'wb') as f:
                f.write(b'\x00' * 16)
            try:
                rc, out = self.run_script('e2e_transfers.py', '--http', s.url, '--peer', 'x', '--image', image)
            finally:
                s.stop()
        self.assertNotEqual(rc, 0, out)
        self.assertNotIn('Traceback', out)
        self.assertIn('E2E pass=', out)  # it went on to the end
        # The Files upload check names what happened like the firmware one
        # (card files-roundtrip-wording): the half-answer's missing status,
        # not a throughput quoted over the failed transfer.
        self.assertIn('FAIL relay: upload failed: None', out)
        # The firmware check names what happened -- here the half-answer's
        # missing status -- instead of quoting bytes and a throughput over a
        # failed upload.
        self.assertIn('FAIL relay: firmware upload failed: None', out)

    def test_transfers_serial_pty_partial(self):
        # The serial line against a device that half-answers every envelope
        # (its id only, no status or body), over a pty: every check must fail
        # with a FAIL line through to the summary.  The put-back of
        # restartAfter is read from the HTTP routes, which answer null here:
        # after the retries a null read is unknown rather than absence, so
        # that check SKIPs with a line (a single read took it for absence and
        # compared None == None, passing although the envelope that was
        # supposed to apply it never was).  The core dump reads the same null
        # route: its check SKIPs with a line too, and the download never runs
        # (absence is unknown, there is no refusal to prove).  The slot route
        # answers a new value after the first read, and the reset reason moves
        # from 'power-on' to 'software' -- the reboot's proof, which the boot
        # wait now requires next to the slot change -- so the wait for the
        # other slot ends at its first poll instead of running out its 90 s.
        if importlib.util.find_spec('serial') is None:
            self.skipTest('pyserial is not installed')
        line = PtyLine()
        slot = [(200, 'application/json', b'"1"'), (200, 'application/json', b'"2"')]
        reason = [(200, 'application/json', b'"power-on"'), (200, 'application/json', b'"software"')]
        s = Server({'/sys/status/state': ONLINE, '/sys/firmware/slot': slot,
                    '/sys/status/resetReason': reason})
        with tempfile.TemporaryDirectory(prefix='e2e-transfers-') as tmp:
            image = os.path.join(tmp, 'fw.bin')
            with open(image, 'wb') as f:
                f.write(b'\x00' * 16)
            try:
                rc, out = self.run_script('e2e_transfers.py', '--http', s.url, '--serial', line.path,
                                          '--serial-settle', '0', '--read-gap', '0.05', '--image', image)
            finally:
                s.stop()
                line.stop()
        self.assertNotEqual(rc, 0, out)
        self.assertNotIn('Traceback', out)
        self.assertIn('E2E pass=', out)  # it went on to the end
        # The Files upload check names what happened like the firmware one
        # (card files-roundtrip-wording): the half-answer's missing status,
        # not a throughput quoted over the failed transfer.
        self.assertIn('FAIL serial: upload failed: None', out)
        self.assertIn('SKIP serial: restartAfter put back', out)
        self.assertIn('SKIP serial: core dump', out)
        # The serial firmware check fails the same way the relay's does: the
        # half-answer's missing status, not a throughput over a failed upload.
        self.assertIn('FAIL serial: firmware upload failed: None', out)

    def test_transfers_serial_pty_silent(self):
        # A serial line that stays open but never answers -- the serial twin
        # of WsServer's ws='drop': the pty reads and discards every envelope
        # without answering, so each of the script's serial envelopes waits
        # out --envelope-timeout (0.2 s here) and ends in no_reply, where the
        # partial line's id-only answer ends in (None, None).  Every envelope
        # check must fail with a FAIL line through to the summary; the
        # restartAfter put-back and the core-dump check, whose HTTP reads
        # answer the Server's null, SKIP with lines (a null read after the
        # retries is unknown, not absence).  The run must finish in seconds.
        # The run is --serial --http --envelope-timeout with no --image: the
        # file round trip and the settings backup still put silent envelopes
        # through Serial.envelope (the core dump's download no longer runs:
        # its read misses, and a miss is unknown); the host run passes
        # --serial-settle 0, as a pty has no board to reset.  The firmware
        # leg stays with the answering partial case, which covers it at every
        # envelope.
        if importlib.util.find_spec('serial') is None:
            self.skipTest('pyserial is not installed')
        line = PtyLine(silent=True)
        # The run reads only /sys/status/state (the online wait); the settings
        # backup and core-dump routes it also reads answer the Server's null.
        s = Server({'/sys/status/state': ONLINE})
        try:
            t0 = time.time()
            rc, out = self.run_script('e2e_transfers.py', '--http', s.url, '--serial', line.path,
                                      '--serial-settle', '0', '--read-gap', '0.05', '--envelope-timeout', '0.2')
            took = time.time() - t0
        finally:
            s.stop()
            line.stop()
        self.assertNotEqual(rc, 0, out)
        self.assertNotIn('Traceback', out)
        self.assertIn('E2E pass=', out)  # it went on to the end
        # The Files upload check names what happened like the firmware one
        # (card files-roundtrip-wording): the timeout's no_reply, not a
        # throughput quoted over the failed transfer.
        self.assertIn('FAIL serial: upload failed: no_reply', out)
        self.assertIn('SKIP serial: restartAfter put back', out)
        self.assertIn('SKIP serial: core dump', out)
        # The silent line's proof: the line stayed open and never answered, so
        # the timeout ended each envelope -- no_reply, not partial's (None, None).
        self.assertIn("FAIL serial: delete it: ('no_reply', None)", out)
        # The knob's point: seconds, not the 15 s per envelope the default
        # costs -- the drop answers nothing at any timeout, so a small one is
        # deterministic and keeps the suite fast.  The time is the silent
        # envelopes plus the route reads that miss (each riding out its
        # retries' gaps); --serial-settle 0 skips the board-reset wait a host
        # pty does not need.
        self.assertLess(took, 5, out)

    def test_transfers_serial_pty_stalled(self):
        # A pty whose slave->master buffer is already full and whose master
        # is never read: a write to the slave blocks for ever with pyserial's
        # default write_timeout None (the 2026-12-18 hang, when PtyLine's
        # reader thread had exited on an early EOF and the buffer filled).
        # The script bounds each write with write_timeout (the envelope
        # timeout) and reports the failed line as its envelope's status, so
        # the checks fail at once with FAIL lines instead of hanging.
        if importlib.util.find_spec('serial') is None:
            self.skipTest('pyserial is not installed')
        master, slave = pty.openpty()
        path = os.ttyname(slave)
        os.set_blocking(slave, False)
        try:
            while True:
                try:
                    os.write(slave, b'x' * 4096)
                except BlockingIOError:
                    break  # the pty buffer is full
            s = Server({'/sys/status/state': ONLINE})
            try:
                t0 = time.time()
                rc, out = self.run_script('e2e_transfers.py', '--http', s.url, '--serial', path,
                                          '--serial-settle', '0', '--read-gap', '0.05',
                                          '--envelope-timeout', '0.2', timeout=10)
                took = time.time() - t0
            finally:
                s.stop()
        finally:
            os.close(slave)
            os.close(master)
        self.assertNotEqual(rc, 0, out)
        self.assertNotIn('Traceback', out)
        self.assertIn('E2E pass=', out)  # it went on to the end
        # macOS's pty refuses the write (write_timeout); Linux's sometimes
        # takes it and the device never answers (no_reply): either way the
        # line fails at once.
        self.assertRegex(out, r'FAIL serial: upload failed: (write_timeout|no_reply)')
        self.assertRegex(out, r"FAIL serial: delete it: \('(write_timeout|no_reply)', None\)")
        self.assertLess(took, 8, out)

    def test_transfers_serial_pty_working(self):
        # The serial line against a device that works like one for the
        # firmware upload -- the pty twin of WsHandler's 'working' mode
        # (test_transfers_relay_ws_working): the upload's
        # opening answered with a chunk size and each data chunk with what
        # it has received, so the serial firmware check reaches its success
        # wording -- 'serial: firmware uploaded, 16 bytes in N s (X KB/s)'
        # with the slowest-chunk times -- which today has no host case: the
        # pty half-answers every envelope
        # (test_transfers_serial_pty_partial) or stays silent
        # (test_transfers_serial_pty_silent), so only the failure side is
        # covered.  The file round trip and the settings backup pass now
        # too (test_transfers_serial_pty_roundtrip and
        # test_transfers_serial_pty_backup cover them); only the
        # restartAfter and core-dump HTTP reads miss here, so those two
        # checks SKIP and the run ends clean.  The HTTP side
        # answers the
        # boot wait's routes (the slot moves after the first read, the reset
        # reason from 'power-on' to 'software'), so the wait for the other
        # slot ends at its first poll.
        if importlib.util.find_spec('serial') is None:
            self.skipTest('pyserial is not installed')
        line = PtyLine(working=True)
        slot = [(200, 'application/json', b'"1"'), (200, 'application/json', b'"2"')]
        reason = [(200, 'application/json', b'"power-on"'), (200, 'application/json', b'"software"')]
        s = Server({'/sys/status/state': ONLINE, '/sys/firmware/slot': slot,
                    '/sys/status/resetReason': reason})
        with tempfile.TemporaryDirectory(prefix='e2e-transfers-') as tmp:
            image = os.path.join(tmp, 'fw.bin')
            with open(image, 'wb') as f:
                f.write(b'\x00' * 16)
            try:
                rc, out = self.run_script('e2e_transfers.py', '--http', s.url, '--serial', line.path,
                                          '--serial-settle', '0', '--read-gap', '0.05', '--image', image)
            finally:
                s.stop()
                line.stop()
        self.assertEqual(rc, 0, out)  # the missed reads SKIP, nothing FAILs
        self.assertNotIn('Traceback', out)
        self.assertIn('E2E pass=', out)  # it went on to the end
        # The success side of the firmware check's wording (card
        # serial-success-coverage): one line with the bytes and the
        # throughput, its slowest-chunk times, and no FAIL line for the
        # firmware leg.
        passed = [l for l in out.splitlines() if l.startswith('PASS serial: firmware uploaded')]
        self.assertEqual(len(passed), 1, out)
        self.assertRegex(passed[0], r'^PASS serial: firmware uploaded, 16 bytes in \d+ s '
                                    r'\(\d+\.\d KB/s\)')
        self.assertIn('slowest chunk', passed[0])  # the success name's chunk times
        self.assertNotIn('FAIL serial: firmware', out)

    def test_transfers_serial_pty_roundtrip(self):
        # The serial file round trip's success side on a working pty (card
        # serial-roundtrip-success): the line answers the whole round trip
        # like a device would -- the upload's opening with a chunk size and
        # each data chunk with what it has received, the bytes kept per
        # (path, filename) so the download answers with them and 'end', the
        # delete answered ok -- so the round trip's three checks reach their
        # success wording ('PASS serial: upload 20000 bytes to Files
        # (X.X KB/s)', 'PASS serial: download it back (X.X KB/s)',
        # 'PASS serial: delete it'), which has no host case yet: the pty's
        # working mode answers the upload only, so download and delete fail
        # on id-only answers.  The settings backup passes too now
        # (test_transfers_serial_pty_backup covers it); the core dump's
        # HTTP read misses and skips -- not asserted here; the
        # firmware leg's success wording is
        # test_transfers_serial_pty_working's, so this run carries no
        # --image.
        if importlib.util.find_spec('serial') is None:
            self.skipTest('pyserial is not installed')
        line = PtyLine(working=True)
        s = Server({'/sys/status/state': ONLINE})
        try:
            rc, out = self.run_script('e2e_transfers.py', '--http', s.url, '--serial', line.path,
                                      '--serial-settle', '0', '--read-gap', '0.05')
        finally:
            s.stop()
            line.stop()
        self.assertNotIn('Traceback', out)
        self.assertIn('E2E pass=', out)  # it went on to the end
        # The round trip's success wording (card serial-roundtrip-success):
        # the upload and the download keep their bytes and throughput in the
        # PASS name (a failed one names the status instead), the delete
        # passes, and no FAIL line for any of the three.  The settings
        # backup passes too (covered by test_transfers_serial_pty_backup)
        # and the core dump's check skips on the missed HTTP read --
        # neither asserted here.
        uploaded = [l for l in out.splitlines()
                    if l.startswith('PASS serial: upload 20000 bytes to Files')]
        self.assertEqual(len(uploaded), 1, out)
        self.assertRegex(uploaded[0], r'^PASS serial: upload 20000 bytes to Files '
                                      r'\(\d+\.\d KB/s\)')
        downloaded = [l for l in out.splitlines() if l.startswith('PASS serial: download it back')]
        self.assertEqual(len(downloaded), 1, out)
        self.assertRegex(downloaded[0], r'^PASS serial: download it back \(\d+\.\d KB/s\)')
        self.assertIn('PASS serial: delete it', out)
        self.assertNotIn('FAIL serial: upload', out)
        self.assertNotIn('FAIL serial: download failed', out)
        self.assertNotIn('FAIL serial: delete', out)

    def test_transfers_serial_pty_backup(self):
        # The serial settings backup's success wording on a working pty
        # (card serial-backup-success): the line answers a download of
        # /sys/backup/settings with a small JSON dict (base64 data, 'end',
        # contentType 'application/json') and the restore upload with
        # restart: false, so test_serial's two backup checks reach their
        # success wording ('PASS serial: download the settings',
        # 'PASS serial: restore them, no restart'); the Server answers
        # /sys/backup/restartAfter false so the put-back check passes too.
        # The core dump keeps its id-only answer and stays unasserted.
        if importlib.util.find_spec('serial') is None:
            self.skipTest('pyserial is not installed')
        line = PtyLine(working=True)
        s = Server({'/sys/status/state': ONLINE,
                    '/sys/backup/restartAfter': (200, 'application/json', b'false')})
        try:
            rc, out = self.run_script('e2e_transfers.py', '--http', s.url, '--serial', line.path,
                                      '--serial-settle', '0', '--read-gap', '0.05')
        finally:
            s.stop()
            line.stop()
        self.assertNotIn('Traceback', out)
        self.assertIn('E2E pass=', out)  # it went on to the end
        # The backup's success wording (card serial-backup-success): the
        # download answers a JSON dict with contentType
        # 'application/json', the restore answers restart: false, and
        # the put-back reads the Server's false both times.  The core
        # dump's check stays unasserted, as in the round-trip case.
        self.assertIn('PASS serial: download the settings', out)
        self.assertIn('PASS serial: restore them, no restart', out)
        self.assertIn('PASS serial: restartAfter put back', out)
        self.assertNotIn('FAIL serial: download the settings', out)
        self.assertNotIn('FAIL serial: restore them', out)
        self.assertNotIn('FAIL serial: restartAfter put back', out)

    def test_transfers_serial_pty_coredump_present(self):
        # The serial core dump's success wording on a working pty (card
        # serial-coredump-success): the Server answers
        # /sys/coredumpPresent true and the line answers a download of
        # /sys/coredump with a small canned blob (base64 data, 'end'), so
        # test_serial's core-dump check reaches its success wording
        # ('PASS serial: download the core dump') instead of skipping on a
        # missed HTTP read or failing on the fake's not_found answer.
        if importlib.util.find_spec('serial') is None:
            self.skipTest('pyserial is not installed')
        line = PtyLine(working=True)
        s = Server({'/sys/status/state': ONLINE,
                    '/sys/backup/restartAfter': (200, 'application/json', b'false'),
                    '/sys/coredumpPresent': (200, 'application/json', b'true')})
        try:
            rc, out = self.run_script('e2e_transfers.py', '--http', s.url, '--serial', line.path,
                                      '--serial-settle', '0', '--read-gap', '0.05')
        finally:
            s.stop()
            line.stop()
        self.assertNotIn('Traceback', out)
        self.assertIn('E2E pass=', out)  # it went on to the end
        # The core dump's success wording (card
        # serial-coredump-success): coredumpPresent true and the fake's
        # canned blob make the download check PASS, with no FAIL line
        # for it (a present dump that answers not_found FAILs instead).
        self.assertIn('PASS serial: download the core dump', out)
        self.assertNotIn('FAIL serial: download the core dump', out)

    def test_transfers_serial_pty_coredump_absent(self):
        # The serial core dump's refusal wording on a working pty (card
        # serial-coredump-success): the Server answers
        # /sys/coredumpPresent false, so test_serial downloads
        # /sys/coredump expecting the device's own refusal (envelope
        # status not_found) and reaches its refusal wording ('PASS serial:
        # no core dump, refused') rather than skipping on a missed HTTP
        # read.  The working fake answers not_found for /sys/coredump
        # when coredump_present is false, which is what a device with
        # no stored dump answers.
        if importlib.util.find_spec('serial') is None:
            self.skipTest('pyserial is not installed')
        line = PtyLine(working=True, coredump_present=False)
        s = Server({'/sys/status/state': ONLINE,
                    '/sys/backup/restartAfter': (200, 'application/json', b'false'),
                    '/sys/coredumpPresent': (200, 'application/json', b'false')})
        try:
            rc, out = self.run_script('e2e_transfers.py', '--http', s.url, '--serial', line.path,
                                      '--serial-settle', '0', '--read-gap', '0.05')
        finally:
            s.stop()
            line.stop()
        self.assertNotIn('Traceback', out)
        self.assertIn('E2E pass=', out)  # it went on to the end
        # The core dump's refusal wording (card
        # serial-coredump-success): coredumpPresent false and the fake's
        # not_found make the download check PASS on the refusal, with
        # no FAIL line for it (a stored dump answering here FAILs).
        self.assertIn('PASS serial: no core dump, refused', out)
        self.assertNotIn('FAIL serial: no core dump, refused', out)
        self.assertNotIn('FAIL serial: download the core dump', out)

    def test_transfers_serial_shared_fifo(self):
        # The shared console (card hil-transfers-console-fd): hil owns the
        # port and relays it over two FIFOs (--shared-in/--shared-out,
        # hil.py's SerialCapture.share) instead of the script opening
        # --serial, so one reader feeds the log and the script and the
        # console log has no paused gap through the uploads — the suite whose
        # failures most need it, a firmware upload's reason code being named
        # on the console. The fake hil side (SharedLine) answers the upload
        # like a device and rides each answer out with console chatter: the
        # firmware check must reach its success wording, proving both FIFO
        # directions carry the protocol under the noise. No pyserial here:
        # the shared line opens no port.
        with tempfile.TemporaryDirectory(prefix='e2e-transfers-') as tmp:
            image = os.path.join(tmp, 'fw.bin')
            with open(image, 'wb') as f:
                f.write(b'\x00' * 16)
            slot = [(200, 'application/json', b'"1"'), (200, 'application/json', b'"2"')]
            reason = [(200, 'application/json', b'"power-on"'), (200, 'application/json', b'"software"')]
            s = Server({'/sys/status/state': ONLINE, '/sys/firmware/slot': slot,
                        '/sys/status/resetReason': reason})
            line = SharedLine(tmp)
            try:
                rc, out = self.run_script('e2e_transfers.py', '--http', s.url,
                                          '--shared-in', line.in_path, '--shared-out', line.out_path,
                                          '--serial-settle', '0', '--read-gap', '0.05', '--image', image)
            finally:
                s.stop()
                line.stop()
        self.assertNotEqual(rc, 0, out)  # the other serial checks still fail on id-only answers
        self.assertNotIn('Traceback', out)
        self.assertIn('E2E pass=', out)  # it went on to the end
        passed = [l for l in out.splitlines() if l.startswith('PASS serial: firmware uploaded')]
        self.assertEqual(len(passed), 1, out)
        self.assertNotIn('FAIL serial: firmware', out)

    def test_transfers_relay_reason_settles(self):
        # The relay's reset-reason read right after the peer boots: the first
        # read comes back busy (the gateway's route to the peer is still
        # settling; 2026-12-05-2200 failed "restarted by software (None)" on
        # exactly this), the next answers 'software'.  A single read took the
        # None as the answer and failed the check; a bounded retry waits for
        # the reason.  The sequence feeds both waits: the boot wait reads
        # 'power-on' at its start and 'software' at its first poll -- the
        # reason moving is the reboot's proof it now requires next to the slot
        # change, so the 120 s wait ends at once -- and then the read after
        # the boot comes back busy once, as in the incident, before the retry
        # gets 'software'.
        slot = [(200, 'application/json', b'"1"'), (200, 'application/json', b'"2"')]
        reason = [(200, 'application/json', b'"power-on"'),
                  (200, 'application/json', b'"software"'),
                  (503, 'application/json', b'{"error": "busy"}'),
                  (200, 'application/json', b'"software"')]
        s = WsServer({'/peers/x/sys/status/state': JSON, '/peers/x/sys/firmware/slot': slot,
                      '/peers/x/sys/status/resetReason': reason})
        with tempfile.TemporaryDirectory(prefix='e2e-transfers-') as tmp:
            image = os.path.join(tmp, 'fw.bin')
            with open(image, 'wb') as f:
                f.write(b'\x00' * 16)
            try:
                rc, out = self.run_script('e2e_transfers.py', '--http', s.url, '--peer', 'x', '--image', image)
            finally:
                s.stop()
        self.assertNotIn('Traceback', out)
        self.assertIn('PASS relay: the peer restarted by software (software)', out)
        self.assertNotIn('FAIL relay: the peer restarted by software', out)

    def test_transfers_serial_reason_settles(self):
        # The serial reset-reason read right after the device boots: the first
        # read comes back busy (the route to the device is still settling; the
        # same single-read pattern that failed the relay check with None at
        # 2026-12-05-2200), the next answers 'software'.  A single read took the
        # None as the answer and failed the check; wait_reason's bounded retry
        # waits for the reason.  The route sequence feeds both waits: the boot
        # wait reads 'power-on' at its start and 'software' at its first poll --
        # the reason moving is the reboot's proof it requires next to the slot
        # change, so the 90 s wait ends at once -- and then the read after the
        # boot comes back busy once, as in the incident, before the retry gets
        # 'software'.  The device answers the reason over HTTP here (the serial
        # line carries only the file envelopes), so the race is smaller than the
        # relay's, but the None-on-timeout semantics are the same.
        if importlib.util.find_spec('serial') is None:
            self.skipTest('pyserial is not installed')
        line = PtyLine()
        slot = [(200, 'application/json', b'"1"'), (200, 'application/json', b'"2"')]
        reason = [(200, 'application/json', b'"power-on"'),
                  (200, 'application/json', b'"software"'),
                  (503, 'application/json', b'{"error": "busy"}'),
                  (200, 'application/json', b'"software"')]
        s = Server({'/sys/status/state': ONLINE, '/sys/firmware/slot': slot,
                    '/sys/status/resetReason': reason})
        with tempfile.TemporaryDirectory(prefix='e2e-transfers-') as tmp:
            image = os.path.join(tmp, 'fw.bin')
            with open(image, 'wb') as f:
                f.write(b'\x00' * 16)
            try:
                rc, out = self.run_script('e2e_transfers.py', '--http', s.url, '--serial', line.path,
                                          '--serial-settle', '0', '--read-gap', '0.05', '--image', image)
            finally:
                s.stop()
                line.stop()
        self.assertNotIn('Traceback', out)
        self.assertIn('PASS serial: restarted by software, not a panic (software)', out)
        self.assertNotIn('FAIL serial: restarted by software', out)

    def test_transfers_serial_restart_after_miss_settles(self):
        # The settings backup's restartAfter reads over a bench miss: the
        # leading read (test/e2e_transfers.py:297) gets the miss -- an error
        # page instead of JSON, like the captive portal the 2026-12-06-2200
        # bench answered -- and the reads after it get the stored value.  The
        # route list serves GARBAGE first and repeats the last answer, so the
        # leading read misses and every read after it answers 'false'.  Before
        # the fix the single leading read took the miss for absence and the
        # put-back comparison ran against None: the run FAILed 'serial:
        # restartAfter put back: (False, None)' on exactly this.  The bounded
        # retry must recover the value (the check PASSes) or, when the reads
        # stay None, the check SKIPs with a line; either way the run must not
        # FAIL it.  The copy: test_transfers_serial_reason_settles above, the
        # same first-read-misses-then-answers shape for resetReason.
        if importlib.util.find_spec('serial') is None:
            self.skipTest('pyserial is not installed')
        line = PtyLine()
        restart = [GARBAGE, (200, 'application/json', b'false')]
        s = Server({'/sys/status/state': ONLINE, '/sys/backup/restartAfter': restart})
        try:
            rc, out = self.run_script('e2e_transfers.py', '--http', s.url, '--serial', line.path,
                                      '--serial-settle', '0', '--read-gap', '0.05')
        finally:
            s.stop()
            line.stop()
        self.assertNotIn('Traceback', out)
        # The bounded retry rides the miss out and reads the stored value:
        # the check PASSes where a single read FAILed the run on the miss
        # (the 2026-12-06-2200 shape, (False, None)).
        self.assertIn('PASS serial: restartAfter put back', out)
        self.assertNotIn('FAIL serial: restartAfter put back', out)

    def test_transfers_serial_coredump_miss_skips(self):
        # The core-dump check when the coredumpPresent read misses: the
        # 2026-12-06-2200 run had a stored dump whose coredumpPresent read
        # answered None, and 'no core dump, refused' FAILed because the stored
        # dump answered the download.  A read still None after the retries is
        # unknown, not absent: the check must SKIP with a line rather than
        # FAIL the run.  The route answers GARBAGE every time (a list repeats
        # its last answer), so every read misses; restartAfter answers 'false'
        # so its check PASSes and this SKIP is the run's only one.
        if importlib.util.find_spec('serial') is None:
            self.skipTest('pyserial is not installed')
        line = PtyLine()
        s = Server({'/sys/status/state': ONLINE,
                    '/sys/backup/restartAfter': (200, 'application/json', b'false'),
                    '/sys/coredumpPresent': [GARBAGE]})
        try:
            rc, out = self.run_script('e2e_transfers.py', '--http', s.url, '--serial', line.path,
                                      '--serial-settle', '0', '--read-gap', '0.05')
        finally:
            s.stop()
            line.stop()
        self.assertNotIn('Traceback', out)
        # A read that misses every retry is unknown: the check SKIPs with a
        # line (hil logs SKIP lines, does not fail the run on them) instead of
        # FAILing the dump checks on the miss.
        self.assertIn('SKIP serial: core dump', out)
        self.assertNotIn('FAIL serial: no core dump, refused', out)
        self.assertNotIn('FAIL serial: download the core dump', out)

    def test_transfers_relay_ws_garble(self):
        # The relay against a gateway that answers the WebSocket handshake and
        # then garbles: one frame that isn't JSON, then the connection drops.
        # Before the hardening, json.loads on the frame raised ValueError (and
        # the drop, ConnectionError) and stopped the run; now every check fails
        # with a FAIL line through to the summary, each envelope ending in
        # no_reply at once instead of running out its 15 s.  The slot route
        # answers a new value after the first read, and the reset reason moves
        # from 'power-on' to 'software' -- the reboot's proof the boot wait
        # now requires next to the slot change -- so the wait for the other
        # slot ends at its first poll instead of running out its 120 s; the
        # resetReason route answers on the healthy HTTP side so the reason's
        # bounded retry does not wait out its 60 s on the default null.
        slot = [(200, 'application/json', b'"1"'), (200, 'application/json', b'"2"')]
        reason = [(200, 'application/json', b'"power-on"'), (200, 'application/json', b'"software"')]
        s = WsServer({'/peers/x/sys/status/state': JSON, '/peers/x/sys/firmware/slot': slot,
                      '/peers/x/sys/status/resetReason': reason}, ws='garble')
        with tempfile.TemporaryDirectory(prefix='e2e-transfers-') as tmp:
            image = os.path.join(tmp, 'fw.bin')
            with open(image, 'wb') as f:
                f.write(b'\x00' * 16)
            try:
                rc, out = self.run_script('e2e_transfers.py', '--http', s.url, '--peer', 'x', '--image', image)
            finally:
                s.stop()
        self.assertNotEqual(rc, 0, out)
        self.assertNotIn('Traceback', out)
        self.assertIn('E2E pass=', out)  # it went on to the end
        # The Files upload check names what happened like the firmware one
        # (card files-roundtrip-wording): the drop's no_reply, not a
        # throughput quoted over the failed transfer.
        self.assertIn('FAIL relay: upload failed: no_reply', out)
        self.assertIn('FAIL relay: firmware upload failed: no_reply', out)

    def test_transfers_relay_ws_drop(self):
        # The relay against a gateway that answers the WebSocket handshake and
        # then stays open but never answers -- a silent drop, which partial
        # (it answers) and garble (it drops the connection, so later envelopes
        # fail at once) do not cover: here every envelope must wait its
        # timeout and end in no_reply through to the summary.  At the default
        # 15 s per envelope the run took 60 s (measured for this card,
        # repro_ws_drop.py in the task directory), too slow for the suite;
        # --envelope-timeout 0.2 keeps it seconds -- the drop answers nothing
        # at any timeout, so a small one is deterministic and keeps the suite
        # fast -- and the bound below is what makes the mode testable
        # in-suite.  The slot route answers a new
        # value after the first read, and the reset reason moves from
        # 'power-on' to 'software' -- the reboot's proof the boot wait now
        # requires next to the slot change -- so on a healthy machine the
        # wait for the other slot ends at its first poll instead of running
        # out its 120 s; the resetReason route answers on the healthy HTTP
        # side (the ws line is what is silent here) so the reason's bounded
        # retry does not wait out its 60 s on the default null.  A loaded
        # machine makes every read miss instead (2026-12-08), and then both
        # waits ride out their bounds -- which is what the bound below keeps
        # room for (the reason is at the assert).
        slot = [(200, 'application/json', b'"1"'), (200, 'application/json', b'"2"')]
        reason = [(200, 'application/json', b'"power-on"'), (200, 'application/json', b'"software"')]
        s = WsServer({'/peers/x/sys/status/state': JSON, '/peers/x/sys/firmware/slot': slot,
                      '/peers/x/sys/status/resetReason': reason}, ws='drop')
        with tempfile.TemporaryDirectory(prefix='e2e-transfers-') as tmp:
            image = os.path.join(tmp, 'fw.bin')
            with open(image, 'wb') as f:
                f.write(b'\x00' * 16)
            try:
                t0 = time.time()
                # Room for a loaded machine's reads missing: see the bound's
                # reason below (the run's worst case is the script's three
                # wall-clock waits, 90 + 120 + 60 s, plus startup).
                rc, out = self.run_script('e2e_transfers.py', '--http', s.url, '--peer', 'x',
                                          '--image', image, '--envelope-timeout', '0.2',
                                          timeout=400)
                took = time.time() - t0
            finally:
                s.stop()
        self.assertNotEqual(rc, 0, out)
        self.assertNotIn('Traceback', out)
        self.assertIn('E2E pass=', out)  # it went on to the end
        # The Files upload check names what happened like the firmware one
        # (card files-roundtrip-wording): the drop's no_reply, not a
        # throughput quoted over the failed transfer.
        self.assertIn('FAIL relay: upload failed: no_reply', out)
        self.assertIn('FAIL relay: firmware upload failed: no_reply', out)
        # The drop's proof: the line stayed open and never answered, so the
        # timeout ended each envelope -- no_reply, not partial's (None, None).
        # No load can hide those lines; the bound is the runaway guard.
        # Card relay-leg-in-fail-line: hil echoes only FAIL lines, so the
        # attribution evidence rides the line itself, not only the printed one
        # beside it -- the firmware check's FAIL line names the envelope's
        # no_reply and carries the 'relay: leg host<->gateway' summary.
        fail = [l for l in out.splitlines() if l.startswith('FAIL relay: firmware upload failed')]
        self.assertEqual(len(fail), 1, out)
        self.assertIn('no_reply', fail[0])
        self.assertIn('relay: leg host<->gateway', fail[0])
        # The download check fails the same way: the timeout's no_reply in the
        # name, no throughput quoted over the transfer that never answered.
        self.assertIn('FAIL relay: download failed: no_reply', out)
        # Room, with the reason: on 2026-12-08 (load average 4-5) every read
        # to the fake missed -- over the 5 s read timeout, so None -- and the
        # script's three wall-clock waits rode out their bounds: peer online
        # 90 s, the boot wait 120 s, the reason's 60 s. The run took 297 s,
        # over this bound's old 20 s (and over run_script's old 120 s, which
        # today's code would have died on instead); the case failed at
        # assertLess(took, 20). 360 s covers the worst case (90 + 120 + 60 s
        # of waits plus a loaded machine's startup and the envelopes) with
        # margin; the drop itself is proved by the no_reply lines above, and
        # a healthy run still takes seconds (measured 1.3 s at 0.2).
        self.assertLess(took, 360, out)

    def test_transfers_relay_ws_working(self):
        # The relay against a gateway that answers the WebSocket handshake and
        # then works like a device for the file round trip and the upload (the
        # 'working' mode: the upload's opening with a chunk size and each data
        # chunk with what it has received, the bytes kept per file so the
        # download answers with them, the delete answered ok).  The run ends
        # clean (rc 0); what this covers is the success side of the wording: a
        # successful upload and download keep their bytes and throughput in
        # the check name, which a failed one no longer quotes (cards
        # upload-fail-message and files-roundtrip-wording).
        slot = [(200, 'application/json', b'"1"'), (200, 'application/json', b'"2"')]
        reason = [(200, 'application/json', b'"power-on"'), (200, 'application/json', b'"software"')]
        s = WsServer({'/peers/x/sys/status/state': JSON, '/peers/x/sys/firmware/slot': slot,
                      '/peers/x/sys/status/resetReason': reason}, ws='working')
        with tempfile.TemporaryDirectory(prefix='e2e-transfers-') as tmp:
            image = os.path.join(tmp, 'fw.bin')
            with open(image, 'wb') as f:
                f.write(b'\x00' * 16)
            try:
                rc, out = self.run_script('e2e_transfers.py', '--http', s.url, '--peer', 'x',
                                          '--image', image)
            finally:
                s.stop()
        self.assertNotIn('Traceback', out)
        self.assertEqual(rc, 0, out)  # the run ends clean
        self.assertIn('PASS relay: the peer boots the other slot', out)
        # The file round trip's success side: the upload and the download keep
        # their throughput in the PASS name (card files-roundtrip-wording),
        # and the delete passes.
        uploaded = [l for l in out.splitlines()
                    if l.startswith('PASS relay: upload 20000 bytes to Files')]
        self.assertEqual(len(uploaded), 1, out)
        self.assertRegex(uploaded[0], r'^PASS relay: upload 20000 bytes to Files '
                                      r'\(\d+\.\d KB/s\)')
        downloaded = [l for l in out.splitlines() if l.startswith('PASS relay: download it back')]
        self.assertEqual(len(downloaded), 1, out)
        self.assertRegex(downloaded[0], r'^PASS relay: download it back \(\d+\.\d KB/s\)')
        self.assertIn('PASS relay: delete it', out)
        passed = [l for l in out.splitlines() if l.startswith('PASS relay: firmware uploaded')]
        self.assertEqual(len(passed), 1, out)
        self.assertRegex(passed[0], r'^PASS relay: firmware uploaded, 16 bytes in \d+ s '
                                    r'\(\d+\.\d KB/s\)')
        self.assertIn('slowest chunk', passed[0])  # the success name's chunk times
        self.assertNotIn('FAIL relay: firmware', out)

    def test_transfers_relay_large_page_pass(self):
        # A peer page over the 8192-byte relayed-reply limit: subscribed
        # through the gateway with snapshot: false, a change on the peer
        # arrives in the stream; with a snapshot it is refused too_large.
        # The fake's /sys payload is 9000+ bytes, its stream writes the
        # restartAfter change only once the script's POST drives it, and
        # snapshot asks are refused with the too_large body.
        changed = threading.Event()

        def on_write(path, method, body):
            if path.endswith('/sys/backup/restartAfter'):
                changed.set()

        def page_stream(server, h):
            changed.wait(5)
            h.chunk(json.dumps({'op': 'change', 'path': '/peers/x/sys',
                                'body': {'backup': {'restartAfter': True}}}).encode() + b'\n')

        big = json.dumps({'pad': 'x' * 9000}).encode()
        s = Server({'/peers/x/sys/status/state': JSON,
                    '/peers/x/sys': (200, 'application/json', big),
                    '/peers/x/sys/backup/restartAfter': (200, 'application/json', b'false')},
                   on_write=on_write, streams={'/peers/x/sys': page_stream},
                   stream_refusals={'/peers/x/sys': (413, {'error': 'too_large', 'path': '/peers/x/sys',
                                                           'message': 'response too large'})})
        try:
            rc, out = self.run_script('e2e_transfers.py', '--http', s.url, '--peer', 'x',
                                      '--relay-large-page', '--envelope-timeout', '5')
        finally:
            s.stop()
        self.assertEqual(rc, 0, out)
        self.assertNotIn('Traceback', out)
        self.assertIn('PASS relay large page: change arrives without snapshot (/sys', out)
        self.assertIn('PASS relay large page: snapshot refused naming too_large', out)
        self.assertNotIn('FAIL relay large page', out)

    def test_transfers_relay_large_page_full_profile(self):
        # Full-profile peer (every service on, unlike classic whose /sys
        # measured 6164 bytes and SKIPped): its /sys value page is
        # expected to exceed the 8192-byte relayed-reply limit, so a
        # subscription through the classic-gledopto gateway without a
        # snapshot must deliver the restartAfter change, a snapshot
        # subscription must be refused naming too_large, and the case
        # must not write any sequencer steps to pad the page.  Copied
        # from test_transfers_relay_large_page_pass above; the fake
        # /sys payload stands in for the full profile's larger page
        # until the hardware run measures the real sizes.
        changed = threading.Event()
        writes = []

        def on_write(path, method, body):
            writes.append((method, path))
            if path.endswith('/sys/backup/restartAfter'):
                changed.set()

        def page_stream(server, h):
            changed.wait(5)
            h.chunk(json.dumps({'op': 'change', 'path': '/peers/x/sys',
                                'body': {'backup': {'restartAfter': True}}}).encode() + b'\n')

        big = json.dumps({'pad': 'x' * 12000}).encode()
        s = Server({'/peers/x/sys/status/state': JSON,
                    '/peers/x/sys': (200, 'application/json', big),
                    '/peers/x/sys/backup/restartAfter': (200, 'application/json', b'false')},
                   on_write=on_write, streams={'/peers/x/sys': page_stream},
                   stream_refusals={'/peers/x/sys': (413, {'error': 'too_large', 'path': '/peers/x/sys',
                                                           'message': 'response too large'})})
        try:
            rc, out = self.run_script('e2e_transfers.py', '--http', s.url, '--peer', 'x',
                                      '--relay-large-page', '--envelope-timeout', '5')
        finally:
            s.stop()
        self.assertEqual(rc, 0, out)
        self.assertNotIn('Traceback', out)
        self.assertIn(f'PASS relay large page: change arrives without snapshot '
                      f'(/sys {len(big)} bytes > 8192)', out)
        self.assertIn('PASS relay large page: snapshot refused naming too_large', out)
        self.assertNotIn('FAIL relay large page', out)
        self.assertNotIn('sequencer/steps', [path for _, path in writes])

    def test_transfers_relay_large_page_depth_schema(self):
        # /sys and the root fit a relayed reply, and so do the
        # subscribable ?depth= views, but the schema view of /sys
        # does not.  Subscriptions are on values, so the large
        # schema view can never be subscribed to: the case must
        # SKIP, record its size in the SKIP line, and write
        # nothing -- no subscription, no sequencer-step padding.
        # (Measured on the bench: both schema views answer 413
        # too_large while /sys is 6165 bytes and ?depth=3 is 5946.)
        writes = []

        def on_write(path, method, body):
            writes.append((method, path))

        big = json.dumps({'pad': 'x' * 9000}).encode()
        small = b'{"a": 1}'
        s = Server({'/peers/x/sys/status/state': JSON,
                    '/peers/x/sys': (200, 'application/json', small),
                    '/peers/x/': (200, 'application/json', small),
                    '/peers/x/sys?view=schema': (200, 'application/json', big)},
                   on_write=on_write)
        try:
            rc, out = self.run_script('e2e_transfers.py', '--http', s.url, '--peer', 'x',
                                      '--relay-large-page', '--envelope-timeout', '5')
        finally:
            s.stop()
        self.assertEqual(rc, 0, out)
        self.assertNotIn('Traceback', out)
        self.assertIn(f'/sys?view=schema {len(big)} bytes, /?view=schema 4 bytes (not subscribable)', out)
        self.assertIn('SKIP relay large page: /sys 8 bytes, root 8 bytes,', out)
        self.assertNotIn('FAIL relay large page', out)
        self.assertEqual(writes, [])

    def test_transfers_relay_large_page_depth_only(self):
        # Plain pages and both schema views fit, but the ?depth=2 view
        # of /sys does not.  The case must measure the depth views
        # after the schema views, pick /sys?depth=2, and subscribe to
        # it without a snapshot (snapshot refused too_large), without
        # writing any sequencer steps.
        changed = threading.Event()
        writes = []

        def on_write(path, method, body):
            writes.append((method, path))
            if path.endswith('/sys/backup/restartAfter'):
                changed.set()

        def page_stream(server, h):
            changed.wait(5)
            h.chunk(json.dumps({'op': 'change', 'path': '/peers/x/sys',
                                'body': {'backup': {'restartAfter': True}}}).encode() + b'\n')

        big = json.dumps({'pad': 'x' * 9000}).encode()
        small = b'{"a": 1}'
        s = Server({'/peers/x/sys/status/state': JSON,
                    '/peers/x/sys': (200, 'application/json', small),
                    '/peers/x/': (200, 'application/json', small),
                    '/peers/x/sys?view=schema': (200, 'application/json', small),
                    '/peers/x/?view=schema': (200, 'application/json', small),
                    '/peers/x/sys?depth=2': (200, 'application/json', big),
                    '/peers/x/sys/backup/restartAfter': (200, 'application/json', b'false')},
                   on_write=on_write, streams={'/peers/x/sys': page_stream},
                   stream_refusals={'/peers/x/sys': (413, {'error': 'too_large', 'path': '/peers/x/sys',
                                                           'message': 'response too large'})})
        try:
            rc, out = self.run_script('e2e_transfers.py', '--http', s.url, '--peer', 'x',
                                      '--relay-large-page', '--envelope-timeout', '5')
        finally:
            s.stop()
        self.assertEqual(rc, 0, out)
        self.assertNotIn('Traceback', out)
        self.assertIn(f'PASS relay large page: change arrives without snapshot (/sys?depth=2 {len(big)} bytes > 8192)', out)
        self.assertIn('PASS relay large page: snapshot refused naming too_large', out)
        self.assertNotIn('FAIL relay large page', out)
        self.assertNotIn('sequencer/steps', [path for _, path in writes])

    def test_transfers_relay_large_page_all_fit(self):
        # Every measured page -- /sys, the root, both schema views
        # and the depth 2/3 views -- fits a relayed reply.  The case
        # must SKIP, recording each depth/schema size in the SKIP
        # line, and must not pad sequencer steps.  Distinct sizes per
        # view prove each one was actually measured.
        writes = []

        def on_write(path, method, body):
            writes.append((method, path))

        views = {'/sys?view=schema': b'{"s": 1}',
                 '/?view=schema': b'{"s": 12}',
                 '/sys?depth=2': b'{"d": 2}',
                 '/?depth=2': b'{"d": 2}',
                 '/sys?depth=3': b'{"d": 33}',
                 '/?depth=3': b'{"d": 33}'}
        routes = {'/peers/x/sys/status/state': JSON,
                  '/peers/x/sys': (200, 'application/json', b'{"a": 1}'),
                  '/peers/x/': (200, 'application/json', b'{"a": 1}')}
        for view, payload in views.items():
            routes['/peers/x' + view] = (200, 'application/json', payload)
        s = Server(routes, on_write=on_write)
        try:
            rc, out = self.run_script('e2e_transfers.py', '--http', s.url, '--peer', 'x',
                                      '--relay-large-page', '--envelope-timeout', '5')
        finally:
            s.stop()
        self.assertEqual(rc, 0, out)
        self.assertNotIn('Traceback', out)
        depth_views = {k: v for k, v in views.items() if 'depth=' in k}
        schema_views = {k: v for k, v in views.items() if 'view=' in k}
        expected = ('SKIP relay large page: /sys 8 bytes, root 8 bytes, '
                    + ', '.join(f'{view} {len(payload)} bytes' for view, payload in depth_views.items())
                    + ' fit a 8192-byte relayed reply; schema: '
                    + ', '.join(f'{view} {len(payload)} bytes' for view, payload in schema_views.items())
                    + ' (not subscribable)')
        self.assertIn(expected, out)
        self.assertNotIn('FAIL relay large page', out)
        self.assertEqual(writes, [])

    def test_transfers_relay_large_page_fail(self):
        # The same large page, but the stream ends without the change: the
        # snapshot: false check must FAIL with a line, not pass on silence.
        def empty_stream(server, h):
            pass

        big = json.dumps({'pad': 'x' * 9000}).encode()
        s = Server({'/peers/x/sys/status/state': JSON,
                    '/peers/x/sys': (200, 'application/json', big),
                    '/peers/x/sys/backup/restartAfter': (200, 'application/json', b'false')},
                   streams={'/peers/x/sys': empty_stream},
                   stream_refusals={'/peers/x/sys': (413, {'error': 'too_large', 'path': '/peers/x/sys',
                                                           'message': 'response too large'})})
        try:
            rc, out = self.run_script('e2e_transfers.py', '--http', s.url, '--peer', 'x',
                                      '--relay-large-page', '--envelope-timeout', '5')
        finally:
            s.stop()
        self.assertNotEqual(rc, 0, out)
        self.assertNotIn('Traceback', out)
        self.assertIn('E2E pass=', out)
        self.assertIn('FAIL relay large page: change arrives without snapshot', out)

    def test_transfers_relay_large_page_skip(self):
        # Both candidate pages fit a relayed reply: the case SKIPps with
        # the measured sizes and no check fails.
        small = b'{"a": 1}'
        s = Server({'/peers/x/sys/status/state': JSON,
                    '/peers/x/sys': (200, 'application/json', small),
                    '/peers/x/': (200, 'application/json', small)})
        try:
            rc, out = self.run_script('e2e_transfers.py', '--http', s.url, '--peer', 'x',
                                      '--relay-large-page', '--envelope-timeout', '5')
        finally:
            s.stop()
        self.assertEqual(rc, 0, out)
        self.assertNotIn('Traceback', out)
        self.assertIn(f'SKIP relay large page: /sys {len(small)} bytes, root {len(small)} bytes', out)
        self.assertNotIn('FAIL relay large page', out)

    def test_transfers_relay_leg_probe_reported(self):
        # Card relay-e2e-leg-attribution: the relay checks report one wall-clock
        # budget per envelope, so a no_reply cannot say which leg stalled.  The
        # per-run leg probe samples the host<->gateway leg before and after the
        # relay checks and prints the samples with the chunk timings: here the
        # gateway answers every probe, so the line names both probes with no
        # loss, next to the successful upload's chunk times.
        slot = [(200, 'application/json', b'"1"'), (200, 'application/json', b'"2"')]
        reason = [(200, 'application/json', b'"power-on"'), (200, 'application/json', b'"software"')]
        s = WsServer({'/peers/x/sys/status/state': JSON, '/peers/x/sys/firmware/slot': slot,
                      '/peers/x/sys/status/resetReason': reason}, ws='working')
        with tempfile.TemporaryDirectory(prefix='e2e-transfers-') as tmp:
            image = os.path.join(tmp, 'fw.bin')
            with open(image, 'wb') as f:
                f.write(b'\x00' * 16)
            try:
                rc, out = self.run_script('e2e_transfers.py', '--http', s.url, '--peer', 'x',
                                          '--image', image)
            finally:
                s.stop()
        self.assertNotIn('Traceback', out)
        passed = [l for l in out.splitlines() if l.startswith('PASS relay: firmware uploaded')]
        self.assertEqual(len(passed), 1, out)
        self.assertIn('slowest chunk', passed[0])  # the chunk timings the leg line sits with
        self.assertRegex(out, r'relay: leg host<->gateway before: avg \d+\.\d ms, '
                              r'max \d+\.\d ms, 0 of 4 lost; '
                              r'after: avg \d+\.\d ms, max \d+\.\d ms, 0 of 4 lost')

    def test_transfers_relay_leg_probe_loss(self):
        # The gateway's own HTTP stops answering while the peer route (under
        # /peers) still does: the relay checks run (the peer is online) and
        # every probe sample loses, so the leg summary says so for both
        # probes -- the attribution the relay checks lacked: with this leg
        # lost, a relay envelope's no_reply is the host<->gateway leg, not
        # the gateway<->peer one.  Card relay-leg-in-fail-line: the summary
        # rides the firmware check's FAIL detail, so the case runs with
        # --image to reach that check; the slot and reason routes answer
        # like the drop case's, so the boot wait ends at once (the ws line
        # is partial here, so every envelope half-answers at once).
        slot = [(200, 'application/json', b'"1"'), (200, 'application/json', b'"2"')]
        reason = [(200, 'application/json', b'"power-on"'), (200, 'application/json', b'"software"')]
        s = WsServer({'/peers/x/sys/status/state': JSON, '/sys/status/state': 'close',
                      '/peers/x/sys/firmware/slot': slot, '/peers/x/sys/status/resetReason': reason})
        with tempfile.TemporaryDirectory(prefix='e2e-transfers-') as tmp:
            image = os.path.join(tmp, 'fw.bin')
            with open(image, 'wb') as f:
                f.write(b'\x00' * 16)
            try:
                # The bound is the drop case's runaway guard: a loaded
                # machine's missed reads could ride the boot wait out.
                rc, out = self.run_script('e2e_transfers.py', '--http', s.url, '--peer', 'x',
                                          '--image', image, timeout=400)
            finally:
                s.stop()
        self.assertNotEqual(rc, 0, out)
        self.assertNotIn('Traceback', out)
        # The partial line's half-answer: the Files upload check names the
        # missing status (card files-roundtrip-wording), like the firmware one.
        self.assertIn('FAIL relay: upload failed: None', out)
        # The leg summary inside the firmware check's FAIL detail: hil echoes
        # only FAIL lines, so the attribution reaches the summary from the
        # line itself, not only from the printed one beside it.
        fail = [l for l in out.splitlines() if l.startswith('FAIL relay: firmware upload failed')]
        self.assertEqual(len(fail), 1, out)
        self.assertIn('relay: leg host<->gateway before: 4 of 4 lost; after: 4 of 4 lost', fail[0])


class SlotWait(unittest.TestCase):
    """wait_boot behind 'the device boots the other slot': a reboot has to
    show -- /sys/status/resetReason moving, or /sys/status/state going away
    and coming back 'online' -- not just the slot answering a different value
    twice."""

    SLOT = [(200, 'application/json', b'"ota_1"')]
    SOFTWARE = [(200, 'application/json', b'"software"')]

    def boot(self, routes, timeout):
        # Host-only: scale the wait like run_script does, so the polling
        # fallback's 1 s gap and the timeout shrink together (0.1x).
        old = os.environ.get('E2E_WAIT_SCALE')
        os.environ['E2E_WAIT_SCALE'] = '0.1'
        s = Server(routes)
        try:
            dev = e2e_transfers.Http(s.url)
            t0 = time.time()
            got = e2e_transfers.wait_boot(dev, '', 'ota_0', timeout, 'the device')
            return got, time.time() - t0
        finally:
            s.stop()
            if old is None:
                del os.environ['E2E_WAIT_SCALE']
            else:
                os.environ['E2E_WAIT_SCALE'] = old

    def test_spurious_flip_without_reboot(self):
        # The card's case: the slot changes, but nothing rebooted -- the
        # reason never moves and the state never goes away.  The wait must
        # not pass on the flip alone; before the fix the predicate did, and
        # the script PASSed 'the device boots the other slot' against this
        # fake (the card's task directory has the repro, repro-before.txt).
        got, _ = self.boot({'/sys/firmware/slot': self.SLOT, '/sys/status/state': ONLINE,
                            '/sys/status/resetReason': self.SOFTWARE}, 2)
        self.assertFalse(got)

    def test_reset_reason_moving(self):
        # The reason moves from 'power-on' to 'software': the device rebooted.
        # The wait passes at once, not by its timeout.
        routes = {'/sys/firmware/slot': self.SLOT, '/sys/status/state': ONLINE,
                  '/sys/status/resetReason': [(200, 'application/json', b'"power-on"')] + self.SOFTWARE}
        got, took = self.boot(routes, 5)
        self.assertTrue(got)
        self.assertLess(took, 2)

    def test_state_gone_and_back(self):
        # The reason was 'software' before and after (a serial-open reset it,
        # say), so it never moves; the state going away -- the device down --
        # and coming back 'online' is the reboot's proof.
        #
        # The bounds have room for a loaded machine, with the reason: the
        # wait polls every 1 s and needs three polls for the three-read
        # state sequence; on 2026-12-08 (load average 4-5) every request to
        # this fake took seconds and the 8 s ran out before the third poll --
        # the case failed at assertTrue(got).  30 s leaves the wait room for
        # that pace (SlotWaitUnderLoad below measures it at ~12 s) while a
        # device that never boots still fails it.
        routes = {'/sys/firmware/slot': self.SLOT,
                  '/sys/status/state': [ONLINE, (200, 'application/json', b'null'), ONLINE],
                  '/sys/status/resetReason': self.SOFTWARE}
        got, took = self.boot(routes, 30)
        self.assertTrue(got)
        self.assertLess(took, 25)

    def test_boots_on_the_slot_change_event(self):
        # The card's mechanism: the reboot's proof arrives as a change event
        # on the slot node while the wait could still ride out its bound.
        # The fake's stream flips the slot and the reason as it writes the
        # line -- after the first read, so the line's pred() is the one that
        # sees the reboot -- and the wait answers at the line, not at the
        # 10 s bound and not by polling.
        def boot_stream(server, h):
            time.sleep(0.2)
            server.routes['/sys/firmware/slot'] = (200, 'application/json', b'"ota_1"')
            server.routes['/sys/status/resetReason'] = (200, 'application/json', b'"software"')
            h.chunk(json.dumps({'op': 'change', 'path': '/sys/firmware/slot',
                                'body': 'ota_1'}).encode() + b'\n')

        routes = {'/sys/firmware/slot': [(200, 'application/json', b'"ota_0"')],
                  '/sys/status/state': ONLINE,
                  '/sys/status/resetReason': [(200, 'application/json', b'"power-on"')]}
        s = Server(routes, streams={'/sys/firmware/slot': boot_stream})
        try:
            dev = e2e_transfers.Http(s.url)
            t0 = time.time()
            got = e2e_transfers.wait_boot(dev, '', 'ota_0', 10, 'the device')
            took = time.time() - t0
            self.assertTrue(got)
            self.assertLess(took, 5)  # the event, not the bound
            self.assertEqual(s.stream_hits, ['/sys/firmware/slot'])
        finally:
            s.stop()


class SlotWaitUnderLoad(unittest.TestCase):
    """wait_boot when the machine is loaded: on 2026-12-08 (load average 4-5,
    the clang ctest run taking 106 min) every request to a fake took seconds
    and SlotWait.test_state_gone_and_back failed at assertTrue(got): the wait
    ran out its wall-clock bound before the reboot's proof -- the state going
    away and coming back -- could be read."""

    SLOT = [(200, 'application/json', b'"ota_1"')]
    SOFTWARE = [(200, 'application/json', b'"software"')]

    # The loaded bench's pace: every read took seconds there.  SLOW stands in
    # for the load without needing it: Http.wait polls every 1 s and the
    # state sequence is three reads long, so at this pace the three polls
    # the wait needs take ~3 * (3 * SLOW + 1) s.
    SLOW = 1.0

    class LoadedDevice:
        """wait_boot's view of a device at a loaded machine's pace: every
        read takes `delay` s, as each request did on the loaded bench.  The
        wait is the real one (e2e_http.wait_event) -- only the reads are
        slow, and this fake has no change stream, so the polling fallback is
        what runs."""

        def __init__(self, base, delay):
            self.base = base.rstrip('/')
            self.dev = e2e_transfers.Http(base)
            self.delay = delay

        def value(self, path, timeout=5):
            time.sleep(self.delay)
            return self.dev.value(path, timeout)

        def headers(self):
            return {}

    def boot(self, routes, timeout):
        # Host-only: scale like run_script, and scale the simulated read
        # pace with the timeout, so the 30 s bound keeps its ~2.5x headroom
        # over the ~12 s the three polls need at SLOW (3 s vs ~1.2 s at
        # 0.1x) instead of sitting out the unscaled pace in the suite.
        old = os.environ.get('E2E_WAIT_SCALE')
        os.environ['E2E_WAIT_SCALE'] = '0.1'
        s = Server(routes)
        try:
            dev = self.LoadedDevice(s.url, self.SLOW * e2e_transfers._wait_scale())
            t0 = time.time()
            got = e2e_transfers.wait_boot(dev, '', 'ota_0', timeout, 'the device')
            return got, time.time() - t0
        finally:
            s.stop()
            if old is None:
                del os.environ['E2E_WAIT_SCALE']
            else:
                os.environ['E2E_WAIT_SCALE'] = old

    def test_state_gone_and_back_slow(self):
        # Scenario: as SlotWait.test_state_gone_and_back -- the reason was
        # 'software' before and after (a serial-open reset it, say), so it
        # never moves; the state going away -- the device down -- and coming
        # back 'online' is the reboot's proof -- but every read arrives at a
        # loaded machine's pace (SLOW s each).
        routes = {'/sys/firmware/slot': self.SLOT,
                  '/sys/status/state': [ONLINE, (200, 'application/json', b'null'), ONLINE],
                  '/sys/status/resetReason': self.SOFTWARE}
        # Room, with the reason: the three polls this wait needs take
        # ~3 * (3 * SLOW + 1) = 12 s at this pace, and a loaded machine adds
        # its own delay on every read; the original 8 s (and the 6 s bound
        # below) left none -- on 2026-12-08 the wait ran out before the third
        # poll and the case failed at assertTrue(got).  30 s is ~2.5x the
        # pace above, so a device that never boots still fails it.
        got, took = self.boot(routes, 30)
        self.assertTrue(got)
        self.assertLess(took, 25)


if __name__ == '__main__':
    unittest.main()
