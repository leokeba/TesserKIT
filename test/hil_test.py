#!/usr/bin/env python3
"""Host tests of test/hil.py's environment checks: hil must not hand a suite
a --broker that doesn't answer (services/mqtt and power/discovery would fail
on reconnect loops, so hil prints a SKIP for them instead), and must not run
the services suite's Art-Net part when UDP 6454 is held on this machine
(e2e_services.py reports artnet_port_busy and exits 1: an environment
condition, so hil narrows or skips the suite with a SKIP line instead).
No board, no paho: the broker probe speaks MQTT CONNECT/CONNACK on a raw
socket, the Art-Net probe a UDP bind.

  python3 test/hil_test.py [-v]
"""
import contextlib
import errno
import http.server
import io
import json
import os
import select
import socket
import stat
import struct
import sys
import tempfile
import threading
import time
import unittest

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
import hil  # noqa: E402
from tk_test import make_dump, write_file  # noqa: E402  the fake dump builder (IDF 6.1's layout) and the ELF writer, shared with tk_test


class TcpServer:
    """A threaded TCP server on a free port of 127.0.0.1; `handle(conn)` per
    connection. Subclasses set their own attributes before calling
    super().__init__ (a connection can't arrive before addr is read)."""

    def __init__(self, handle):
        self.handle = handle
        self.sock = socket.socket()
        self.sock.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
        self.sock.bind(('127.0.0.1', 0))
        self.sock.listen(8)
        self.port = self.sock.getsockname()[1]
        self.stopped = False
        threading.Thread(target=self._serve, daemon=True).start()

    def _serve(self):
        while not self.stopped:
            try:
                conn, _ = self.sock.accept()
            except OSError:
                return
            threading.Thread(target=self.handle, args=(conn,), daemon=True).start()

    @property
    def addr(self):
        return f'127.0.0.1:{self.port}'

    def stop(self):
        self.stopped = True
        try:
            self.sock.close()
        except OSError:
            pass


class MqttBroker(TcpServer):
    """Answers an MQTT CONNECT with a CONNACK, like a broker does."""

    def __init__(self, return_code=0):
        self.return_code = return_code
        self.seen = []
        self.lock = threading.Lock()
        super().__init__(self._conn)

    def _conn(self, conn):
        try:
            data = conn.recv(256)
            with self.lock:
                self.seen.append(data)
            if data[:1] == b'\x10':  # a CONNECT
                conn.sendall(b'\x20\x02\x00' + bytes([self.return_code]))
        except OSError:
            pass
        finally:
            try:
                conn.close()
            except OSError:
                pass


class ResetServer(TcpServer):
    """Accepts and resets at once. A TCP connection alone would say it is
    reachable; only a CONNECT that gets no CONNACK sees through it."""

    def __init__(self):
        super().__init__(self._conn)

    def _conn(self, conn):
        try:
            conn.setsockopt(socket.SOL_SOCKET, socket.SO_LINGER, struct.pack('ii', 1, 0))
        except OSError:
            pass
        try:
            conn.close()
        except OSError:
            pass


class HangServer(TcpServer):
    """Accepts and reads the CONNECT, then says nothing (no CONNACK)."""

    def __init__(self):
        super().__init__(self._conn)

    def _conn(self, conn):
        try:
            conn.recv(256)
            time.sleep(30)  # longer than any timeout the tests use
        except OSError:
            pass
        finally:
            try:
                conn.close()
            except OSError:
                pass


def dead_port():
    """A port where nothing listens: connections are refused at once."""
    s = socket.socket()
    s.bind(('127.0.0.1', 0))
    port = s.getsockname()[1]
    s.close()
    return port


class BrokerProbe(unittest.TestCase):
    """hil.broker_reachable: a CONNECT that gets its CONNACK, nothing less."""

    def setUp(self):
        self.servers = []

    def tearDown(self):
        for s in self.servers:
            s.stop()

    def server(self, cls, *args):
        s = cls(*args)
        self.servers.append(s)
        return s

    def test_reachable_broker(self):
        b = self.server(MqttBroker)
        ok, why = hil.broker_reachable(b.addr)
        self.assertTrue(ok, why)
        self.assertEqual(why, '')
        end = time.time() + 2
        while not b.seen and time.time() < end:
            time.sleep(0.01)
        self.assertEqual(len(b.seen), 1, b.seen)
        c = b.seen[0]
        self.assertEqual(c[:1], b'\x10')           # a CONNECT
        self.assertEqual(c[2:8], b'\x00\x04MQTT')  # protocol name
        self.assertEqual(c[8], 4)                  # MQTT 3.1.1
        self.assertEqual(c[9] & 0x02, 0x02)        # clean session
        # The lengths say what was sent: a strict broker reads exactly the
        # remaining length, and the client ID by its own length.
        self.assertEqual(c[1], len(c) - 2)         # remaining length (one byte)
        cid = int.from_bytes(c[12:14], 'big')
        self.assertEqual(c[14:14 + cid], b'tesserkit-probe')
        self.assertEqual(len(c), 14 + cid)

    def test_refused_broker(self):
        # A broker that answers CONNACK but refuses (not anonymous here).
        b = self.server(MqttBroker, 4)
        ok, why = hil.broker_reachable(b.addr)
        self.assertFalse(ok)
        self.assertIn('refused', why)

    def test_nothing_listening(self):
        ok, why = hil.broker_reachable(f'127.0.0.1:{dead_port()}')
        self.assertFalse(ok)
        self.assertIn('ConnectionRefusedError', why)

    def test_accept_then_reset(self):
        # The TCP connection goes through, then the server resets it. Unreachable, whatever the reset looks like.
        r = self.server(ResetServer)
        ok, why = hil.broker_reachable(r.addr)
        self.assertFalse(ok, why)
        self.assertTrue(why)

    def test_no_conack_is_bounded(self):
        h = self.server(HangServer)
        t0 = time.time()
        ok, why = hil.broker_reachable(h.addr, timeout=1)
        self.assertFalse(ok)
        self.assertLess(time.time() - t0, 4)  # the timeout ends it, not a retry loop


class HilBuild(unittest.TestCase):
    """hil.build() hands every pinned sibling's checkout to idf.py, tsesp
    included (fetch_siblings fetches every deps.lock pin; the directory is
    named tsesp, the component's name)."""

    def test_build_passes_tsesp_path(self):
        seen = {}
        saved = hil.run

        def fake_run(cmd, cwd=hil.ROOT, env=None, timeout=None, out=None):
            seen['env'] = env
            if out:
                with open(out, 'w') as f:
                    f.write('binary size 0x1000 bytes. Smallest app partition is 0x2000 bytes\n')
            return 0

        with tempfile.TemporaryDirectory() as d:
            hil.run = fake_run
            try:
                image = hil.build(d, {'TesserAPI': '/deps/TesserAPI', 'TesserUI': '/deps/TesserUI',
                                      'NowTP': '/deps/NowTP', 'tsesp': '/deps/tsesp'}, 'full', [])
            finally:
                hil.run = saved
            self.assertEqual(seen['env']['TSESP_PATH'], '/deps/tsesp')
            self.assertEqual(image, os.path.join(d, 'build-full', 'tesserkit_full.bin'))


class HilMain(unittest.TestCase):
    """hil.main()'s --broker decision, with every board step stubbed out."""

    def setUp(self):
        hil.FAILURES.clear()
        self.tmp = tempfile.TemporaryDirectory()
        self.suites = []
        self._saved = {}
        for name in ('suite', 'wait_up', 'check_heap', 'fetch_siblings'):
            self._saved[name] = getattr(hil, name)
        hil.suite = lambda name, cmd, boards, floors, work, restart_after=None: \
            self.suites.append((name, list(cmd), restart_after))
        hil.wait_up = lambda boards, settle: None
        hil.check_heap = lambda boards, floors, after: None
        hil.fetch_siblings = lambda work: {}

    def tearDown(self):
        for name, fn in self._saved.items():
            setattr(hil, name, fn)
        hil.FAILURES.clear()
        self.tmp.cleanup()

    def run_hil(self, broker):
        cfg = {
            'work': self.tmp.name,
            'boards': [{'name': 'B', 'role': 'gateway', 'mac': 'aa:bb:cc:dd:ee:ff',
                        'port': '/dev/null', 'url': 'http://127.0.0.1:9',
                        'hostname': 'tesserkit-eeff', 'build': 'full'}],
            'broker': broker,
        }
        path = os.path.join(self.tmp.name, 'boards.json')
        with open(path, 'w') as f:
            json.dump(cfg, f)
        out = io.StringIO()
        argv = sys.argv
        try:
            sys.argv = ['hil.py', path, '--skip-build', '--skip-flash']
            with contextlib.redirect_stdout(out):
                rc = hil.main()
        finally:
            sys.argv = argv
        return rc, out.getvalue()

    def test_broker_down_skips_mqtt_parts(self):
        broker = f'127.0.0.1:{dead_port()}'
        rc, out = self.run_hil(broker)
        by_name = {t[0]: t[1] for t in self.suites}
        self.assertEqual(rc, 0, out)  # a dead broker is not a firmware failure
        self.assertNotIn('--broker', by_name['services'])
        self.assertNotIn('--broker', by_name['power'])
        self.assertIn('SKIP services/mqtt:', out)
        self.assertIn('SKIP power/discovery:', out)
        self.assertIn(broker, out)  # the SKIP names the broker it probed

    def test_broker_up_passes_it_on(self):
        b = MqttBroker()
        self.servers = [b]
        try:
            rc, out = self.run_hil(b.addr)
        finally:
            b.stop()
        by_name = {t[0]: t[1] for t in self.suites}
        self.assertEqual(rc, 0, out)
        self.assertIn('--broker', by_name['services'])
        self.assertIn(b.addr, by_name['services'])
        self.assertIn('--broker', by_name['power'])
        self.assertNotIn('SKIP services/mqtt:', out)
        self.assertNotIn('SKIP power/discovery:', out)

    def test_no_broker_still_skips(self):
        rc, out = self.run_hil(None)
        by_name = {t[0]: t[1] for t in self.suites}
        self.assertEqual(rc, 0, out)
        self.assertNotIn('--broker', by_name['services'])
        self.assertIn('no "broker" in the boards file', out)

    def hold_artnet_port(self):
        """Holds UDP 6454 on every address, as a show tool does. The wildcard
        address, not 127.0.0.1: on macOS (BSD sockets) the probe's
        SO_REUSEADDR wildcard bind succeeds beside a holder of one address,
        while Linux refuses it. A port another program already holds
        (TouchDesigner on Leo's Mac) is busy already: nothing to hold then."""
        holder = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
        try:
            holder.bind(('', hil.ARTNET_PORT))
        except OSError as e:
            holder.close()
            if e.errno != errno.EADDRINUSE:
                raise
            if not hil.artnet_port_busy():
                # A holder with SO_REUSEADDR shares the port: the probe
                # binds beside it, so the port does not read as busy and
                # this case cannot hold it. Skip, don't assume busy.
                self.skipTest(f'UDP {hil.ARTNET_PORT} is shared by another program')
            return
        self.addCleanup(holder.close)

    def test_hold_artnet_port_shared_reuseaddr_skips(self):
        # Scenario: another program already holds UDP 6454 on 127.0.0.1
        # with SO_REUSEADDR (as e2e_fakes.py's ArtNetServer._udp does).
        # hold_artnet_port's wildcard bind then fails with EADDRINUSE, but
        # hil.artnet_port_busy()'s SO_REUSEADDR probe binds beside it and
        # reads not busy, so returning silently would let the port-busy
        # cases run against a port they do not actually hold. The helper
        # must skip the case instead of assuming the port reads as busy.
        holder = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
        holder.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
        try:
            holder.bind(('127.0.0.1', hil.ARTNET_PORT))
        except OSError:
            holder.close()
            self.skipTest(f'UDP {hil.ARTNET_PORT} is not free to set up a shared holder')
        self.addCleanup(holder.close)
        with self.assertRaises(unittest.SkipTest) as caught:
            self.hold_artnet_port()
        self.assertIn(f'UDP {hil.ARTNET_PORT} is shared by another program',
                      str(caught.exception))

    def test_artnet_port_busy_with_broker_narrows_services(self):
        # Scenario: the controlling machine's UDP 6454 is held (a show
        # machine running TouchDesigner/QLC+), and the boards file has a
        # broker. e2e_services.py reports FAIL artnet_port_busy and exits 1
        # there, so hil's services suite fails over an environment condition,
        # not a device one. hil must probe 6454 before the suite and, busy,
        # run e2e_services with --only mqtt (the broker is there) and a
        # SKIP services/artnet line, mirroring the broker skip: rc 0.
        # A plain holder, as a show machine's Art-Net tool is: the probe's
        # SO_REUSEADDR bind against it fails (measured 2026-12-07 in
        # e2e_services.py), which is what "busy" means there.
        self.hold_artnet_port()
        b = MqttBroker()
        self.servers = [b]
        try:
            rc, out = self.run_hil(b.addr)
        finally:
            b.stop()
        by_name = {t[0]: t[1] for t in self.suites}
        self.assertEqual(rc, 0, out)  # a busy port is not a firmware failure
        self.assertIn('--only', by_name['services'])
        self.assertIn('mqtt', by_name['services'])  # the Art-Net part is left out
        self.assertIn('--broker', by_name['services'])  # the broker still goes on
        self.assertIn(b.addr, by_name['services'])
        self.assertIn('SKIP services/artnet:', out)
        self.assertIn(str(hil.ARTNET_PORT), out)  # the SKIP names the port it probed

    def test_artnet_port_busy_without_broker_skips_services(self):
        # Scenario: the controlling machine's UDP 6454 is held (a show
        # machine running TouchDesigner/QLC+), and the boards file has no
        # broker: without one the services suite is Art-Net only, and it
        # would fail artnet_port_busy — an environment condition, not a
        # device one. hil must skip the whole suite with a line saying the
        # local Art-Net port is busy, mirroring the broker's no-broker skip:
        # rc 0, no services suite recorded.
        self.hold_artnet_port()  # a plain holder
        rc, out = self.run_hil(None)
        by_name = {t[0]: t[1] for t in self.suites}
        self.assertEqual(rc, 0, out)
        self.assertNotIn('services', by_name)  # Art-Net needs the port, MQTT a broker: nothing left
        self.assertIn('SKIP services:', out)
        self.assertIn(str(hil.ARTNET_PORT), out)  # the line says the local port is busy
        self.assertIn('no "broker" in the boards file', out)  # and why MQTT can't go on

    def test_artnet_port_free_runs_services_as_before(self):
        # Scenario: UDP 6454 is free on the controlling machine and the
        # boards file has a broker. The services suite must run exactly as
        # before the probe: e2e_services.py with the gateway's URL and the
        # broker, no --only, no SKIP services line — the probe must not
        # narrow a healthy run.
        if hil.artnet_port_busy():
            self.skipTest(f'UDP {hil.ARTNET_PORT} is held on this machine')  # the case needs it free
        b = MqttBroker()
        self.servers = [b]
        try:
            rc, out = self.run_hil(b.addr)
        finally:
            b.stop()
        by_name = {t[0]: t[1] for t in self.suites}
        self.assertEqual(rc, 0, out)
        self.assertEqual(by_name['services'],
                         ['test/e2e_services.py', 'http://127.0.0.1:9', '--broker', b.addr])
        self.assertNotIn('SKIP services', out)

    def test_ota_gated_by_only(self):
        # Scenario: the boards file holds a gateway and a peer (devkit-2's
        # role here), and hil runs with --only ota. hil must then build
        # examples/idf/minimal with -DCRASH_AT_BOOT=1 into its own build dir
        # beside the per-board images, and run an 'ota' suite against the
        # peer: e2e_device.py <peer url> --image <the peer build's bin>
        # --crash-image <work>/build-minimal-crash/tesserkit_minimal.bin.
        # With --skip-build no image is built or flashed, but the suite's
        # command is still recorded (the images' paths come from the work
        # dir, as the transfers suite's do).
        cfg = {
            'work': self.tmp.name,
            'boards': [
                {'name': 'G', 'role': 'gateway', 'mac': 'aa:bb:cc:dd:ee:01',
                 'port': '/dev/null', 'url': 'http://127.0.0.1:9',
                 'hostname': 'tesserkit-ee01', 'build': 'classic'},
                {'name': 'P', 'role': 'peer', 'mac': 'aa:bb:cc:dd:ee:02',
                 'port': '/dev/null', 'url': 'http://127.0.0.1:9',
                 'hostname': 'tesserkit-ee02', 'build': 'classic'},
            ],
        }
        path = os.path.join(self.tmp.name, 'boards.json')
        with open(path, 'w') as f:
            json.dump(cfg, f)
        out = io.StringIO()
        argv = sys.argv
        try:
            sys.argv = ['hil.py', path, '--skip-build', '--skip-flash', '--only', 'ota']
            with contextlib.redirect_stdout(out):
                rc = hil.main()
        finally:
            sys.argv = argv
        by_name = {t[0]: t[1] for t in self.suites}
        self.assertEqual(rc, 0, out.getvalue())
        self.assertIn('ota', by_name, out.getvalue())
        self.assertEqual(by_name['ota'], ['test/e2e_device.py', 'http://127.0.0.1:9',
                                          '--image', os.path.join(self.tmp.name, 'build-classic',
                                                                  'tesserkit_full.bin'),
                                          '--crash-image', os.path.join(self.tmp.name, 'build-minimal-crash',
                                                                        'tesserkit_minimal.bin')])

    def test_ota_restarts_the_peer_after_the_suite(self):
        # Scenario: the ota suite ends with test_crash_rollback, whose crash
        # is the board's last reset: /sys/status/resetReason stays "panic"
        # until the next restart, and hil's check_heap after the suite reads
        # that as a failure (2026-12-17: hil --only ota exited 1 on
        # devkit-2's 59/59 ota checks). After the suite hil restarts the peer
        # once (POST /api/sys/restart) and waits for it, so the run ends on a
        # clean reset reason and on the state of the image it was flashed.
        cfg = {
            'work': self.tmp.name,
            'boards': [
                {'name': 'G', 'role': 'gateway', 'mac': 'aa:bb:cc:dd:ee:01',
                 'port': '/dev/null', 'url': 'http://127.0.0.1:9',
                 'hostname': 'tesserkit-ee01', 'build': 'classic'},
                {'name': 'P', 'role': 'peer', 'mac': 'aa:bb:cc:dd:ee:02',
                 'port': '/dev/null', 'url': 'http://127.0.0.1:9',
                 'hostname': 'tesserkit-ee02', 'build': 'classic'},
            ],
        }
        path = os.path.join(self.tmp.name, 'boards.json')
        with open(path, 'w') as f:
            json.dump(cfg, f)
        out = io.StringIO()
        argv = sys.argv
        try:
            sys.argv = ['hil.py', path, '--skip-build', '--skip-flash', '--only', 'ota']
            with contextlib.redirect_stdout(out):
                rc = hil.main()
        finally:
            sys.argv = argv
        self.assertEqual(rc, 0, out.getvalue())
        ota = next(t for t in self.suites if t[0] == 'ota')
        # The suite's restart_after is the peer board: suite() restarts it
        # after the script and before its heap check, so the crash's reset
        # reason is not what the heap check reads (test below).
        self.assertEqual(ota[2], cfg['boards'][1])

    def test_suite_restart_after_precedes_the_heap_check(self):
        # Scenario: the ota suite's crash rollback leaves the board's last
        # reset reason "panic" (the crash the test wants and the bootloader's
        # rollback after it), and the heap check hil runs after every suite
        # reads that as a failure (2026-12-17: hil --only ota exited 1 on
        # devkit-2's 59/59). suite()'s restart_after hook restarts that board
        # after the script and before the heap check, so the check sees a
        # clean boot; a board that does not answer the restart is logged, not
        # failed (the check then reads the crash's reason, as it should).
        self.order = []
        saved = {name: getattr(hil, name) for name in ('run', 'check_heap', 'post', 'wait_up', 'status')}

        def fake_run(cmd, out=None, **kw):
            with open(out, 'w') as f:
                f.write('PASS x\n')
            return 0

        hil.run = fake_run
        hil.check_heap = lambda boards, floors, after: self.order.append(('check_heap', after))
        hil.post = lambda url, value, timeout=10: self.order.append(('post', url)) or 200
        hil.wait_up = lambda boards, settle: self.order.append(('wait_up', [b['name'] for b in boards]))
        hil.status = lambda board, timeout=3: self.order.append(('status', board['name'])) or None
        try:
            hil.suite = self._saved['suite']  # the real one, not setUp's stub
            board = {'name': 'P', 'url': 'http://127.0.0.1:9', 'build': 'classic'}
            hil.suite('ota', ['true'], [board], lambda b: 8192, self.tmp.name, restart_after=board)
        finally:
            for name, fn in saved.items():
                setattr(hil, name, fn)
        # The restart takes a second or two to take: the board is waited for
        # to go down before wait_up, so the heap check after it reads the new
        # boot and not the old one's reset reason (2026-12-17: check_heap read
        # the crash's rollback boot, "panic", after the restart was asked for).
        self.assertEqual(self.order[:1], [('post', 'http://127.0.0.1:9/api/sys/restart')])
        self.assertIn(('status', 'P'), self.order)
        self.assertLess(self.order.index(('status', 'P')), self.order.index(('wait_up', ['P'])))
        self.assertEqual(self.order[-1], ('check_heap', 'ota'))

    def test_suite_echoes_a_long_fail_line_whole(self):
        # Scenario: a suite's log holds a FAIL line longer than 200 chars,
        # carrying a relay leg's (status, body, leg) detail, with the
        # `after:` probe past the 200-char mark (the relay firmware FAIL line
        # since ef77cb3 measures ~191 chars on a loaded run, so the `after`
        # probe can be clipped from the summary that exists to carry the
        # attribution). suite()'s summary echo must carry the whole line,
        # `after:` probe included, not a 200-char truncation of it.
        fail_line = ('FAIL relay: upload to peer took 1234.5 ms (avg 123.4 ms) '
                     + 'x' * 220 +
                     ' (status 500, body "boom", leg before: 1234.5 ms, '
                     'after: peer probe 1234.5 ms, 2 of 4 lost on both probes)')
        self.assertGreater(len(fail_line), 200)  # the scenario: past the old cut
        saved = {name: getattr(hil, name) for name in ('run', 'check_heap')}

        def fake_run(cmd, out=None, **kw):
            with open(out, 'w') as f:
                f.write('PASS x\n')
                f.write(fail_line + '\n')
            return 1

        hil.run = fake_run
        hil.check_heap = lambda boards, floors, after: None
        out = io.StringIO()
        try:
            hil.suite = self._saved['suite']  # the real one, not setUp's stub
            board = {'name': 'P', 'url': 'http://127.0.0.1:9', 'build': 'classic'}
            with contextlib.redirect_stdout(out):
                hil.suite('transfers', ['true'], [board], lambda b: 8192, self.tmp.name)
        finally:
            for name, fn in saved.items():
                setattr(hil, name, fn)
        self.assertIn('  ' + fail_line, out.getvalue())  # the whole line, `after:` probe included

    def test_suite_counts_lost_replies(self):
        # Scenario: a suite's log holds one lost reply of each kind
        # e2e_http prints — a set_value() POST timed out and was asked again,
        # and a restart() POST with no reply that still restarted the board.
        # suite()'s summary must count them in one line, `  2 replies lost`,
        # right after the `== <suite>: exit ...` line, so a board that starts
        # dropping replies is visible in the run's output, not only in the
        # suite log.
        saved = {name: getattr(hil, name) for name in ('run', 'check_heap')}

        def fake_run(cmd, out=None, **kw):
            with open(out, 'w') as f:
                f.write('PASS x\n')
                f.write('  POST /led/on: timed out, asked again\n')
                f.write('  POST /sys/restart: no reply, but it restarted (timed out; 3.0 s after the request: uptime 1 s, reset software)\n')
            return 0

        hil.run = fake_run
        hil.check_heap = lambda boards, floors, after: None
        out = io.StringIO()
        try:
            hil.suite = self._saved['suite']  # the real one, not setUp's stub
            board = {'name': 'P', 'url': 'http://127.0.0.1:9', 'build': 'classic'}
            with contextlib.redirect_stdout(out):
                hil.suite('device', ['true'], [board], lambda b: 8192, self.tmp.name)
        finally:
            for name, fn in saved.items():
                setattr(hil, name, fn)
        text = out.getvalue()
        self.assertIn('== device: exit 0, 1 passed, 0 failed', text)
        self.assertIn('  2 replies lost', text)  # one of each kind, counted once each
        self.assertLess(text.index('== device:'), text.index('  2 replies lost'))

    def test_suite_counts_no_lost_replies_when_none(self):
        # Scenario: a suite's log holds no lost-reply lines — its POSTs all
        # answered (including a POST line without either marker). suite()'s
        # summary must print no `replies lost` line: the count is only
        # reported when there is something to notice.
        saved = {name: getattr(hil, name) for name in ('run', 'check_heap')}

        def fake_run(cmd, out=None, **kw):
            with open(out, 'w') as f:
                f.write('PASS x\n')
                f.write('  POST /led/on: 200\n')
            return 0

        hil.run = fake_run
        hil.check_heap = lambda boards, floors, after: None
        out = io.StringIO()
        try:
            hil.suite = self._saved['suite']  # the real one, not setUp's stub
            board = {'name': 'P', 'url': 'http://127.0.0.1:9', 'build': 'classic'}
            with contextlib.redirect_stdout(out):
                hil.suite('device', ['true'], [board], lambda b: 8192, self.tmp.name)
        finally:
            for name, fn in saved.items():
                setattr(hil, name, fn)
        self.assertIn('== device: exit 0, 1 passed, 0 failed', out.getvalue())
        self.assertNotIn('replies lost', out.getvalue())

    def test_ota_without_a_peer_skips(self):
        # Scenario: the boards file holds a gateway but no peer (the ota
        # suite runs against the peer board), and hil runs with --only ota.
        # There is no board to upload to: hil prints a SKIP line saying the
        # boards file has no "peer", and records no suite.
        cfg = {
            'work': self.tmp.name,
            'boards': [{'name': 'G', 'role': 'gateway', 'mac': 'aa:bb:cc:dd:ee:01',
                        'port': '/dev/null', 'url': 'http://127.0.0.1:9',
                        'hostname': 'tesserkit-ee01', 'build': 'classic'}],
        }
        path = os.path.join(self.tmp.name, 'boards.json')
        with open(path, 'w') as f:
            json.dump(cfg, f)
        out = io.StringIO()
        argv = sys.argv
        try:
            sys.argv = ['hil.py', path, '--skip-build', '--skip-flash', '--only', 'ota']
            with contextlib.redirect_stdout(out):
                rc = hil.main()
        finally:
            sys.argv = argv
        by_name = {t[0]: t[1] for t in self.suites}
        self.assertEqual(rc, 0, out.getvalue())
        self.assertNotIn('ota', by_name)
        self.assertIn('SKIP ota:', out.getvalue())

    def test_default_run_has_no_ota(self):
        # Scenario: the boards file holds a gateway and a peer, and hil runs
        # without --only. The default run is unchanged: no ota suite (and no
        # crash build), while the device suite runs with its --only list that
        # leaves test_update and test_crash_rollback out.
        cfg = {
            'work': self.tmp.name,
            'boards': [
                {'name': 'G', 'role': 'gateway', 'mac': 'aa:bb:cc:dd:ee:01',
                 'port': '/dev/null', 'url': 'http://127.0.0.1:9',
                 'hostname': 'tesserkit-ee01', 'build': 'classic'},
                {'name': 'P', 'role': 'peer', 'mac': 'aa:bb:cc:dd:ee:02',
                 'port': '/dev/null', 'url': 'http://127.0.0.1:9',
                 'hostname': 'tesserkit-ee02', 'build': 'classic'},
            ],
        }
        path = os.path.join(self.tmp.name, 'boards.json')
        with open(path, 'w') as f:
            json.dump(cfg, f)
        out = io.StringIO()
        argv = sys.argv
        try:
            sys.argv = ['hil.py', path, '--skip-build', '--skip-flash']
            with contextlib.redirect_stdout(out):
                rc = hil.main()
        finally:
            sys.argv = argv
        by_name = {t[0]: t[1] for t in self.suites}
        self.assertEqual(rc, 0, out.getvalue())
        self.assertNotIn('ota', by_name)
        self.assertNotIn('SKIP ota:', out.getvalue())
        self.assertIn('device', by_name)
        self.assertNotIn('test_update', by_name['device'])
        self.assertNotIn('test_crash_rollback', by_name['device'])

    def test_missing_mac_is_a_boards_file_error(self):
        # A board without a "mac": hil can't verify after a port reset that
        # it is still talking to that board, so the boards file is wrong
        # before any build. main() must print one line naming the board and
        # the missing key and exit 2, before fetch_siblings or any build.
        cfg = {
            'work': self.tmp.name,
            'builds': {'full': []},
            'boards': [{'name': 'B', 'role': 'gateway',
                        'port': '/dev/null', 'url': 'http://127.0.0.1:9',
                        'hostname': 'tesserkit-eeff', 'build': 'full'}],
        }
        path = os.path.join(self.tmp.name, 'boards.json')
        with open(path, 'w') as f:
            json.dump(cfg, f)
        out = io.StringIO()
        argv = sys.argv
        try:
            sys.argv = ['hil.py', path, '--skip-build', '--skip-flash']
            with contextlib.redirect_stdout(out):
                with self.assertRaises(SystemExit) as e:
                    hil.main()
        finally:
            sys.argv = argv
        self.assertEqual(e.exception.code, 2)  # a boards file error, not a suite failure
        out = out.getvalue()
        self.assertIn('B: missing "mac"', out)
        self.assertNotIn('== siblings', out)  # no sibling fetch or build was started
        self.assertEqual(self.suites, [])

    def test_missing_port_is_a_boards_file_error(self):
        # A board without a "port": hil can't read its MAC before flashing,
        # pin its network over serial, or reset it when it is off the
        # network, so the boards file is wrong before any build. main() must
        # print one line naming the board and the missing key and exit 2,
        # before fetch_siblings or any build.
        cfg = {
            'work': self.tmp.name,
            'builds': {'full': []},
            'boards': [{'name': 'B', 'role': 'gateway',
                        'mac': 'aa:bb:cc:dd:ee:ff', 'url': 'http://127.0.0.1:9',
                        'hostname': 'tesserkit-eeff', 'build': 'full'}],
        }
        path = os.path.join(self.tmp.name, 'boards.json')
        with open(path, 'w') as f:
            json.dump(cfg, f)
        out = io.StringIO()
        argv = sys.argv
        try:
            sys.argv = ['hil.py', path, '--skip-build', '--skip-flash']
            with contextlib.redirect_stdout(out):
                with self.assertRaises(SystemExit) as e:
                    hil.main()
        finally:
            sys.argv = argv
        self.assertEqual(e.exception.code, 2)  # a boards file error, not a suite failure
        out = out.getvalue()
        self.assertIn('B: missing "port"', out)
        self.assertNotIn('== siblings', out)  # no sibling fetch or build was started
        self.assertEqual(self.suites, [])

    def test_missing_url_is_a_boards_file_error(self):
        # A board without a "url": wait_up's status() and sweep_coredumps
        # index board['url'], so the boards file is wrong before any build —
        # otherwise a KeyError traceback arrives after the 10-minute build,
        # exactly what validate_boards exists to prevent. main() must print
        # one line naming the board and the missing key and exit 2, before
        # fetch_siblings or any build.
        cfg = {
            'work': self.tmp.name,
            'builds': {'full': []},
            'boards': [{'name': 'B', 'role': 'gateway',
                        'mac': 'aa:bb:cc:dd:ee:ff', 'port': '/dev/null',
                        'hostname': 'tesserkit-eeff', 'build': 'full'}],
        }
        path = os.path.join(self.tmp.name, 'boards.json')
        with open(path, 'w') as f:
            json.dump(cfg, f)
        out = io.StringIO()
        argv = sys.argv
        try:
            sys.argv = ['hil.py', path, '--skip-build', '--skip-flash']
            with contextlib.redirect_stdout(out):
                with self.assertRaises(SystemExit) as e:
                    hil.main()
        finally:
            sys.argv = argv
        self.assertEqual(e.exception.code, 2)  # a boards file error, not a suite failure
        out = out.getvalue()
        self.assertIn('B: missing "url"', out)
        self.assertNotIn('== siblings', out)  # no sibling fetch or build was started
        self.assertEqual(self.suites, [])

    def test_build_only_needs_no_url(self):
        # --build-only reaches no board, so a boards file without addresses
        # is sound for it: the nightly bench builds from one and finds each
        # board's URL by its MAC only after flashing. Requiring "url" here
        # stopped its 2026-12-17 HIL before the build.
        cfg = {
            'work': self.tmp.name,
            'builds': {'full': []},
            'boards': [{'name': 'B', 'role': 'gateway',
                        'mac': 'aa:bb:cc:dd:ee:ff', 'port': '/dev/null',
                        'hostname': 'tesserkit-eeff', 'build': 'full'}],
        }
        path = os.path.join(self.tmp.name, 'boards.json')
        with open(path, 'w') as f:
            json.dump(cfg, f)
        out = io.StringIO()
        argv = sys.argv
        try:
            sys.argv = ['hil.py', path, '--build-only', '--skip-build']
            with contextlib.redirect_stdout(out):
                rc = hil.main()
        finally:
            sys.argv = argv
        self.assertEqual(rc, 0, out.getvalue())
        self.assertNotIn('missing "url"', out.getvalue())
        self.assertEqual(self.suites, [])

    def test_wrong_role_is_a_boards_file_error(self):
        # A role spelled wrong is silently ignored by main()'s by_role: the
        # gateway/peer/ethernet/power pick finds nothing and suites are
        # skipped or die later, so the misspelling is a boards file error.
        # The list form (one board, several roles) must be checked too.
        cfg = {
            'work': self.tmp.name,
            'builds': {'full': []},
            'boards': [{'name': 'B', 'role': ['gateway', 'gatewy'], 'mac': 'aa:bb:cc:dd:ee:ff',
                        'port': '/dev/null', 'url': 'http://127.0.0.1:9',
                        'hostname': 'tesserkit-eeff', 'build': 'full'}],
        }
        path = os.path.join(self.tmp.name, 'boards.json')
        with open(path, 'w') as f:
            json.dump(cfg, f)
        out = io.StringIO()
        argv = sys.argv
        try:
            sys.argv = ['hil.py', path, '--skip-build', '--skip-flash']
            with contextlib.redirect_stdout(out):
                with self.assertRaises(SystemExit) as e:
                    hil.main()
        finally:
            sys.argv = argv
        self.assertEqual(e.exception.code, 2)  # a boards file error, not a suite failure
        out = out.getvalue()
        self.assertIn("B: role 'gatewy' is not one of gateway, peer, ethernet, power", out)
        self.assertNotIn('== siblings', out)  # no sibling fetch or build was started
        self.assertEqual(self.suites, [])

    def test_role_less_board_is_tolerated(self):
        # A board without a "role" — an observer that exists only as a
        # linkLocal target (lto-hil's Gledopto D on the bench during a run,
        # 2026-12-05): main()'s by_role used to KeyError on it mid-run,
        # after the build and the flash. Leo: tolerate it (no roles), so
        # udp-only boards stay legal. It gets wait_up, the heap checks and
        # e2e_udp's URL list, and the ethernet suite's --peer, but no
        # role-targeted suite.
        cfg = {
            'work': self.tmp.name,
            'builds': {'full': []},
            'boards': [
                {'name': 'B', 'role': 'gateway', 'mac': 'aa:bb:cc:dd:ee:ff',
                 'port': '/dev/null', 'url': 'http://127.0.0.1:9',
                 'hostname': 'tesserkit-eeff', 'build': 'full'},
                {'name': 'E', 'role': 'ethernet', 'mac': 'aa:bb:cc:dd:ee:00',
                 'port': '/dev/null2', 'url': 'http://127.0.0.1:10',
                 'hostname': 'tesserkit-ee00', 'build': 'full', 'linkLocal': 'O'},
                {'name': 'O', 'mac': 'aa:bb:cc:dd:ee:11',
                 'port': '/dev/null3', 'url': 'http://127.0.0.1:11',
                 'hostname': 'tesserkit-ee11', 'build': 'full'},
            ],
        }
        path = os.path.join(self.tmp.name, 'boards.json')
        with open(path, 'w') as f:
            json.dump(cfg, f)
        out = io.StringIO()
        argv = sys.argv
        try:
            sys.argv = ['hil.py', path, '--skip-build', '--skip-flash']
            with contextlib.redirect_stdout(out):
                rc = hil.main()
        finally:
            sys.argv = argv
        self.assertEqual(rc, 0, out.getvalue())  # no KeyError, no suite failure
        by_name = {t[0]: t[1] for t in self.suites}
        # The role-less board is in e2e_udp's URL list and the ethernet
        # suite's --peer, and picks no role-targeted suite of its own.
        self.assertIn('http://127.0.0.1:11', by_name['udp'])
        self.assertEqual(len([u for u in by_name['udp'] if u.startswith('http://')]), 3)
        self.assertIn('--link-local', by_name['ethernet'])
        self.assertIn('http://127.0.0.1:11', by_name['ethernet'])
        # Its own url reaches no suite keyed by role: device/files/secure/
        # power run on the gateway's, ethernet on E's.
        for name in ('device', 'files', 'secure', 'power'):
            self.assertIn('http://127.0.0.1:9', by_name[name])
            self.assertNotIn('http://127.0.0.1:11', by_name[name])

    def test_duplicate_name_is_a_boards_file_error(self):
        # Two boards with one name: a "linkLocal" naming it is ambiguous and
        # hil's own lines can't say which board they mean, so the boards
        # file is wrong before any build. One line for the extra board.
        cfg = {
            'work': self.tmp.name,
            'builds': {'full': []},
            'boards': [
                {'name': 'B', 'role': 'gateway', 'mac': 'aa:bb:cc:dd:ee:ff',
                 'port': '/dev/null', 'url': 'http://127.0.0.1:9',
                 'hostname': 'tesserkit-eeff', 'build': 'full'},
                {'name': 'B', 'role': 'peer', 'mac': 'aa:bb:cc:dd:ee:00',
                 'port': '/dev/null2', 'url': 'http://127.0.0.1:10',
                 'hostname': 'tesserkit-ee00', 'build': 'full'},
            ],
        }
        path = os.path.join(self.tmp.name, 'boards.json')
        with open(path, 'w') as f:
            json.dump(cfg, f)
        out = io.StringIO()
        argv = sys.argv
        try:
            sys.argv = ['hil.py', path, '--skip-build', '--skip-flash']
            with contextlib.redirect_stdout(out):
                with self.assertRaises(SystemExit) as e:
                    hil.main()
        finally:
            sys.argv = argv
        self.assertEqual(e.exception.code, 2)  # a boards file error, not a suite failure
        out = out.getvalue()
        self.assertIn("duplicate board name 'B'", out)
        self.assertEqual(out.count("duplicate board name 'B'"), 1)  # one line for the extra board
        self.assertNotIn('missing', out)  # nothing else in this file is wrong
        self.assertEqual(self.suites, [])

    def test_build_not_in_builds_is_a_boards_file_error(self):
        # A "build" naming no profile of the boards file's "builds": hil
        # would build it with empty args (the wrong image) and flash that,
        # so the misspelling is a boards file error before any build.
        cfg = {
            'work': self.tmp.name,
            'builds': {'full': [], 'classic': ['-DPROFILE=classic']},
            'boards': [{'name': 'B', 'role': 'gateway', 'mac': 'aa:bb:cc:dd:ee:ff',
                        'port': '/dev/null', 'url': 'http://127.0.0.1:9',
                        'hostname': 'tesserkit-eeff', 'build': 'clas'}],
        }
        path = os.path.join(self.tmp.name, 'boards.json')
        with open(path, 'w') as f:
            json.dump(cfg, f)
        out = io.StringIO()
        argv = sys.argv
        try:
            sys.argv = ['hil.py', path, '--skip-build', '--skip-flash']
            with contextlib.redirect_stdout(out):
                with self.assertRaises(SystemExit) as e:
                    hil.main()
        finally:
            sys.argv = argv
        self.assertEqual(e.exception.code, 2)  # a boards file error, not a suite failure
        out = out.getvalue()
        self.assertIn('B: build \'clas\' names no profile in the boards file\'s "builds"', out)
        self.assertNotIn('== siblings', out)  # no sibling fetch or build was started
        self.assertEqual(self.suites, [])

    def test_linklocal_naming_no_board_is_an_error(self):
        # A "linkLocal" naming a board that is not in the boards file: the
        # ethernet suite would look it up by name and die with a
        # StopIteration mid-run, so it is a boards file error before any
        # build. It must exit 2 like the other kinds, not a string exit.
        cfg = {
            'work': self.tmp.name,
            'builds': {'full': []},
            'boards': [{'name': 'B', 'role': 'ethernet', 'mac': 'aa:bb:cc:dd:ee:ff',
                        'port': '/dev/null', 'url': 'http://127.0.0.1:9',
                        'hostname': 'tesserkit-eeff', 'build': 'full',
                        'linkLocal': 'R1'}],
        }
        path = os.path.join(self.tmp.name, 'boards.json')
        with open(path, 'w') as f:
            json.dump(cfg, f)
        out = io.StringIO()
        argv = sys.argv
        try:
            sys.argv = ['hil.py', path, '--skip-build', '--skip-flash']
            with contextlib.redirect_stdout(out):
                with self.assertRaises(SystemExit) as e:
                    hil.main()
        finally:
            sys.argv = argv
        self.assertEqual(e.exception.code, 2)  # a boards file error, not a string exit
        out = out.getvalue()
        self.assertIn("B: linkLocal names 'R1', not another board of the boards file", out)
        self.assertNotIn('== siblings', out)  # no sibling fetch or build was started
        self.assertEqual(self.suites, [])

    def test_several_problems_get_one_line_each(self):
        # One file with several mistakes must report every one, not stop at
        # the first: each problem gets its own line and main() still exits
        # 2, so the file can be fixed in one pass.
        cfg = {
            'work': self.tmp.name,
            'builds': {'full': []},
            'boards': [
                {'name': 'A', 'role': 'gateway',
                 'url': 'http://127.0.0.1:9', 'hostname': 'tesserkit-eeff', 'build': 'full'},
                {'name': 'B', 'role': 'gatewy', 'mac': 'aa:bb:cc:dd:ee:00',
                 'port': '/dev/null2', 'url': 'http://127.0.0.1:10',
                 'hostname': 'tesserkit-ee00', 'build': 'full'},
            ],
        }
        path = os.path.join(self.tmp.name, 'boards.json')
        with open(path, 'w') as f:
            json.dump(cfg, f)
        out = io.StringIO()
        argv = sys.argv
        try:
            sys.argv = ['hil.py', path, '--skip-build', '--skip-flash']
            with contextlib.redirect_stdout(out):
                with self.assertRaises(SystemExit) as e:
                    hil.main()
        finally:
            sys.argv = argv
        self.assertEqual(e.exception.code, 2)  # a boards file error, not a suite failure
        out = out.getvalue()
        for line in ('A: missing "mac"', 'A: missing "port"',
                     "B: role 'gatewy' is not one of gateway, peer, ethernet, power"):
            self.assertIn(line, out)
        # Exactly the three problems and nothing else: no build was started.
        self.assertEqual([l for l in out.splitlines() if l],
                         ['A: missing "mac"', 'A: missing "port"',
                          "B: role 'gatewy' is not one of gateway, peer, ethernet, power"])
        self.assertEqual(self.suites, [])

    def test_example_file_passes_validation(self):
        # The example boards file is the documented contract for the keys:
        # it must pass validation cleanly and main() must proceed to the
        # run (rc 0 with every board step stubbed out).
        path = os.path.join(HERE, 'hil_boards.example.json')
        out = io.StringIO()
        argv = sys.argv
        try:
            sys.argv = ['hil.py', path, '--skip-build', '--skip-flash']
            with contextlib.redirect_stdout(out):
                rc = hil.main()
        finally:
            sys.argv = argv
        self.assertEqual(rc, 0, out)  # no boards file error, no suite failure
        out = out.getvalue()
        for fragment in ('missing', 'duplicate board name', 'is not one of',
                         'names no profile', 'linkLocal names'):
            self.assertNotIn(fragment, out)
        self.assertGreaterEqual(len(self.suites), 5)  # it reached the run (device, files, ...)

    def test_valueless_only_is_a_usage_error(self):
        # --only last, with no value: main() reads
        # args[args.index('--only') + 1] (test/hil.py:553), which indexes past
        # the end and dies with 'IndexError: list index out of range' and a
        # traceback instead of the usage and a non-zero exit (checked 2026-12-14
        # with a valid boards file: python3 test/hil.py <boards> --only).
        # The guard e2e_device.py got in 582a212 (value_of: a flag that is last
        # has no value -> the usage and a non-zero exit, before anything is
        # touched): here the guard must fire before any board step, with a
        # valid boards config and every board step stubbed (this fixture), so
        # nothing is fetched, built, flashed or run.
        cfg = {
            'work': self.tmp.name,
            'boards': [{'name': 'B', 'role': 'gateway', 'mac': 'aa:bb:cc:dd:ee:ff',
                        'port': '/dev/null', 'url': 'http://127.0.0.1:9',
                        'hostname': 'tesserkit-eeff', 'build': 'full'}],
        }
        path = os.path.join(self.tmp.name, 'boards.json')
        with open(path, 'w') as f:
            json.dump(cfg, f)
        out = io.StringIO()
        argv = sys.argv
        try:
            sys.argv = ['hil.py', path, '--only']
            with contextlib.redirect_stdout(out):
                with self.assertRaises(SystemExit) as e:
                    hil.main()
        finally:
            sys.argv = argv
        # The guard is sys.exit(__doc__), as the no-args case's: in process the
        # usage is the exit's text -- the interpreter prints it to stderr and
        # exits 1 (checked with the CLI: python3 test/hil.py <boards> --only,
        # rc=1, the usage block, no traceback) -- not something printed here.
        code = e.exception.code
        self.assertNotEqual(code, 0)  # a text exit code: the process exits 1, not 0
        self.assertEqual(code, hil.__doc__)  # the usage block, hil's docstring
        self.assertIn('--only udp,device', code)  # the usage line naming --only
        self.assertNotIn('Traceback', code)
        self.assertEqual(self.suites, [])  # no suite was started
        self.assertNotIn('== siblings', out.getvalue())  # no board step ran

    def test_only_with_a_value_filters_the_suites(self):
        # The other side of test_valueless_only_is_a_usage_error's parse:
        # --only with its value still filters the run to the named suites
        # (want() gates every suite call in main()), the docstring's own
        # example. The guard for the valueless flag only adds a branch for a
        # missing value, so this passes before and after it: it is the parse's
        # coverage, not a bug case -- it would fail if the guard broke the
        # path that worked (e.g. a guard that dropped or mis-parsed the value).
        cfg = {
            'work': self.tmp.name,
            'boards': [{'name': 'B', 'role': 'gateway', 'mac': 'aa:bb:cc:dd:ee:ff',
                        'port': '/dev/null', 'url': 'http://127.0.0.1:9',
                        'hostname': 'tesserkit-eeff', 'build': 'full'},
                       {'name': 'P', 'role': 'peer', 'mac': 'aa:bb:cc:dd:ee:00',
                        'port': '/dev/null', 'url': 'http://127.0.0.1:10',
                        'hostname': 'tesserkit-ee00', 'build': 'full'}],
        }
        path = os.path.join(self.tmp.name, 'boards.json')
        with open(path, 'w') as f:
            json.dump(cfg, f)
        out = io.StringIO()
        argv = sys.argv
        try:
            sys.argv = ['hil.py', path, '--skip-build', '--skip-flash',
                        '--only', 'udp,device']
            with contextlib.redirect_stdout(out):
                rc = hil.main()
        finally:
            sys.argv = argv
        self.assertEqual(rc, 0, out)
        by_name = {t[0]: t[1] for t in self.suites}
        self.assertEqual(set(by_name), {'device', 'udp'})  # the named suites only
        self.assertIn('http://127.0.0.1:9', by_name['device'])  # the gateway's URL
        for url in ('http://127.0.0.1:9', 'http://127.0.0.1:10'):
            self.assertIn(url, by_name['udp'])  # udp gets every board's URL


class StationFake(http.server.ThreadingHTTPServer):
    """A board's station: /sys/network/wifi/status answers its access point,
    and POST .../networks/<ssid>/bssid pins the network, after which it
    reconnects there `reconnect_s` later (never, when None). The password is
    never part of it. A GET with ?sub gets the wifi status as a change stream
    (TesserAPI DESIGN §10.2): the connection is held, and push() writes the
    change line when the board reconnects."""

    daemon_threads = True

    def __init__(self, ssid='LE SAMPLE', bssid='44:d1:fa:9d:d4:b1', reconnect_s=0.5, http_ok=True,
                 mac='aa:bb:cc:00:00:01'):
        super().__init__(('127.0.0.1', 0), self.Handler)
        self.ssid, self.bssid, self.reconnect_s = ssid, bssid, reconnect_s
        self.http_ok, self.mac = http_ok, mac  # http_ok False: a backhaul that froze
        self.pins = []  # (path, body) of each pin, over HTTP or the line
        self.stream_handlers = []  # the Handler of every open ?sub, while it is open
        self.stream_stop = threading.Event()  # close_streams() ends them
        self.lock = threading.Lock()
        threading.Thread(target=self.serve_forever, kwargs={'poll_interval': 0.05}, daemon=True).start()

    @property
    def board(self):
        return {'name': f'fake-{self.server_address[1]}', 'url': f'http://127.0.0.1:{self.server_address[1]}'}

    def pinned(self, bssid):
        with self.lock:
            self.bssid = None  # away while it reconnects
        if self.reconnect_s is not None:
            def back():
                time.sleep(self.reconnect_s)
                with self.lock:
                    self.bssid = bssid
                    line = json.dumps({'op': 'change', 'path': '/sys/network/wifi/status',
                                       'body': {'connected': True, 'ssid': self.ssid, 'bssid': bssid}}).encode()
                self.push(line + b'\n')
            threading.Thread(target=back, daemon=True).start()

    def push(self, line):
        """A change line to every open stream, as the device sends it."""
        with self.lock:
            handlers = list(self.stream_handlers)
        for h in handlers:
            try:
                h.chunk(line)
            except OSError:
                pass  # the client went away

    def close_streams(self):
        self.stream_stop.set()
        with self.lock:
            self.stream_handlers.clear()

    class Handler(http.server.BaseHTTPRequestHandler):
        protocol_version = 'HTTP/1.1'  # as the device: an HTTP/1.0 reply leaves http.client without a socket

        def log_message(self, *a):
            pass

        def chunk(self, data):
            self.wfile.write(f'{len(data):x}\r\n'.encode() + data + b'\r\n')
            self.wfile.flush()

        def answer_stream(self, dev):
            """The wifi status as a held ndjson stream; dev.push() writes the
            lines, and the connection ends when close_streams() is called."""
            self.send_response(200)
            self.send_header('Content-Type', 'application/x-ndjson')
            self.send_header('Transfer-Encoding', 'chunked')
            self.send_header('Cache-Control', 'no-store')
            self.end_headers()
            with dev.lock:
                dev.stream_handlers.append(self)
            try:
                while not dev.stream_stop.wait(0.05):
                    pass  # hold the connection open while the board reconnects
            finally:
                with dev.lock:
                    if self in dev.stream_handlers:
                        dev.stream_handlers.remove(self)
                try:
                    self.wfile.write(b'0\r\n\r\n')
                except OSError:
                    pass
                self.close_connection = True

        def do_GET(self):
            dev = self.server
            if not dev.http_ok:
                self.reply(503, {'error': 'busy'})
                return
            path, sep, query = self.path.partition('?')
            if sep and path == '/api/sys/network/wifi/status' and query:
                self.answer_stream(dev)
            elif path == '/api/sys/network/wifi/status':
                with dev.lock:
                    st = {'connected': bool(dev.ssid), 'ssid': dev.ssid, 'bssid': dev.bssid} if dev.ssid else \
                        {'connected': False}
                self.reply(200, st)
            else:
                self.reply(404, {'error': 'not_found'})

        def do_POST(self):
            dev = self.server
            body = json.loads(self.rfile.read(int(self.headers.get('Content-Length') or 0)) or b'null')
            prefix = '/api/sys/network/wifi/networks/'
            if self.path.startswith(prefix) and self.path.endswith('/bssid'):
                dev.pins.append((self.path, body))
                self.reply(200, body)
                dev.pinned(body)
            else:
                self.reply(404, {'error': 'not_found'})

        def reply(self, status, body):
            data = json.dumps(body).encode()
            self.send_response(status)
            self.send_header('Content-Type', 'application/json')
            self.send_header('Content-Length', str(len(data)))
            self.end_headers()
            self.wfile.write(data)


class FakeLine:
    """hil.Line's envelopes, answered by a StationFake's state."""

    def __init__(self, dev):
        self.dev, self.closed = dev, False

    def call(self, fields, timeout=5):
        dev, path = self.dev, fields.get('path')
        if fields.get('op') == 'get' and path == '/sys/status/mac':
            return 'ok', dev.mac
        if fields.get('op') == 'get' and path == '/sys/network/wifi/status':
            with dev.lock:
                return 'ok', ({'connected': True, 'ssid': dev.ssid, 'bssid': dev.bssid or ''} if dev.ssid else
                              {'connected': False, 'ssid': '', 'bssid': ''})
        if fields.get('op') == 'set' and path.startswith('/sys/network/wifi/networks/') and path.endswith('/bssid'):
            dev.pins.append((path, fields['body']))
            dev.pinned(fields['body'])
            return 'ok', fields['body']
        return 'not_found', None

    def close(self):
        self.closed = True


class JoinNode(unittest.TestCase):
    """hil.join_node(): every board on the boards file's access point."""

    NODE = '44:d1:fa:9d:d7:f3'

    def setUp(self):
        self.fakes = []
        self.lines = {}  # port -> FakeLine
        self.waited = []
        self.poll, hil.JOIN_POLL_S = hil.JOIN_POLL_S, 0.1
        self.saved = hil.open_line, hil.wait_up
        hil.open_line = lambda port, mode='keep': self.lines[port]
        hil.wait_up = lambda boards, settle: self.waited.append([b['name'] for b in boards])

    def tearDown(self):
        hil.JOIN_POLL_S = self.poll
        hil.open_line, hil.wait_up = self.saved
        for f in self.fakes:
            f.close_streams()
            f.shutdown()
            f.server_close()

    def fake(self, **kw):
        f = StationFake(**kw)
        self.fakes.append(f)
        return f

    def with_port(self, f, mac=None):
        """f's board with a serial port (a FakeLine) and the MAC the boards file expects."""
        port = f'/dev/fake{len(self.lines)}'
        self.lines[port] = FakeLine(f)
        return dict(f.board, port=port, mac=mac or f.mac)

    def join(self, boards, **kw):
        out = io.StringIO()
        with contextlib.redirect_stdout(out):
            moved = hil.join_node(boards, **kw)
        return moved, out.getvalue()

    def join_with_room(self, boards, **kw):
        """join_node with the bound given room, and the reason: what these
        cases wait on is the fake reconnecting (its back() thread, 0.5 s),
        which join_node sees over the board's change stream -- or over
        polls, the stream's fallback and the serial path's only way -- but
        bounds by a wall clock (`wait`, 120 s by default), and the reads on
        the way can stall on a loaded machine. On 2026-12-08 (load average
        4-5) every status read to the fake missed -- over urlopen's 5 s
        timeout -- and the bound ran out before one read could see the
        restored bssid: join_node's sys.exit 'not on <bssid> after 120 s'
        took test_quiet_says_only_what_it_moved down. 600 s is 5x the
        default, room for a loaded machine to answer one read again; on a
        healthy machine the first read sees the reconnect and the run takes
        seconds."""
        kw.setdefault('wait', 600)
        return self.join(boards, **kw)

    def test_already_there_is_left_alone(self):
        f = self.fake(bssid=self.NODE)
        moved, out = self.join([f.board], bssid=self.NODE.upper())  # case doesn't matter
        self.assertEqual(moved, 0)
        self.assertEqual(f.pins, [])
        self.assertIn(f'on {self.NODE}', out)

    def test_elsewhere_is_pinned_and_waited_for(self):
        here, there = self.fake(bssid=self.NODE), self.fake()
        moved, out = self.join_with_room([here.board, there.board], bssid=self.NODE)
        self.assertEqual(moved, 1)
        self.assertEqual(here.pins, [])
        # The network it is on, by its SSID (quoted), its BSSID only.
        self.assertEqual(there.pins, [('/api/sys/network/wifi/networks/LE%20SAMPLE/bssid', self.NODE)])
        self.assertEqual(there.bssid, self.NODE)
        self.assertIn('pinned to', out)

    def test_one_that_never_gets_there_stops_the_run(self):
        f = self.fake(reconnect_s=None)
        t0 = time.time()
        with self.assertRaises(SystemExit) as e:
            self.join([f.board], bssid=self.NODE, wait=1)
        self.assertIn(f.board['name'], str(e.exception.code))
        self.assertLess(time.time() - t0, 5)  # bounded by `wait`

    def test_no_station_is_not_checked(self):
        f = self.fake(ssid='')
        moved, out = self.join([f.board], bssid=self.NODE)
        self.assertEqual(moved, 0)
        self.assertEqual(f.pins, [])
        self.assertIn('not checked', out)

    def test_quiet_says_only_what_it_moved(self):
        here, there = self.fake(bssid=self.NODE), self.fake()
        moved, out = self.join_with_room([here.board, there.board], bssid=self.NODE, quiet=True)
        self.assertEqual(moved, 1)
        self.assertNotIn(here.board['name'], out)
        self.assertIn(there.board['name'], out)


    def test_a_stream_answers_without_polling(self):
        # The card's mechanism, as the 2026-12-08 load failure: with the poll
        # slower than the bound (JOIN_POLL_S 5 s against wait 3 s), the loop
        # this replaces slept past its bound before one poll could see the
        # board back on the access point. The board's change stream answers
        # at the reconnect (~0.3 s): one event round trip, not the bound --
        # the elapsed time is what tells the two apart here.
        f = self.fake(reconnect_s=0.3)
        hil.JOIN_POLL_S = 5
        t0 = time.time()
        moved, out = self.join([f.board], bssid=self.NODE, wait=3)
        self.assertEqual(moved, 1)
        self.assertLess(time.time() - t0, 2)
        self.assertIn(f'on {self.NODE}', out)

    def test_with_a_port_the_pin_goes_over_serial(self):
        f = self.fake()
        b = self.with_port(f)
        moved, out = self.join_with_room([b], bssid=self.NODE)
        self.assertEqual(moved, 1)
        # The keyed path as is: an envelope carries it in JSON, not in a URL.
        self.assertEqual(f.pins, [('/sys/network/wifi/networks/LE SAMPLE/bssid', self.NODE)])
        self.assertTrue(self.lines[b['port']].closed)
        self.assertEqual(self.waited, [[b['name']]])  # then back on HTTP, after the port's restart
        self.assertIn(f"over {b['port']}", out)

    def test_not_answering_over_http_is_reached_over_serial(self):
        # A freeze: three HTTP tries fail, the line still answers (it was there already).
        f = self.fake(bssid=self.NODE, http_ok=False)
        b = self.with_port(f)
        moved, out = self.join([b], bssid=self.NODE)
        self.assertEqual(moved, 0)
        self.assertEqual(f.pins, [])
        self.assertIn(f'on {self.NODE}', out)

    def test_not_answering_without_a_port_stops_the_run(self):
        f = self.fake(http_ok=False)
        with self.assertRaises(SystemExit) as e:
            self.join([f.board], bssid=self.NODE)
        self.assertIn('no serial port', str(e.exception.code))

    def test_a_port_with_another_board_on_it_stops_the_run(self):
        f = self.fake()
        b = self.with_port(f, mac='aa:bb:cc:00:00:99')
        with self.assertRaises(SystemExit) as e:
            self.join([b], bssid=self.NODE)
        self.assertIn('aa:bb:cc:00:00:01', str(e.exception.code))
        self.assertEqual(f.pins, [])  # nothing written to the wrong board


_ABSENT = object()


class PyserialPreflight(unittest.TestCase):
    """hil.main() needs pyserial in its own process when the boards file names
    an access point (it pins a board's network over the board's serial port),
    and says so with one line before any build or flash, not a traceback
    mid-run (2026-12-07 nightly: plain python3 died in join_node after the
    flash). Without a "bssid" hil does not pin over serial: the console logs
    (SerialCapture) are the only port users then, and a board whose port will
    not open is said with a line and left out, so the run goes on without
    pyserial (2026-12-15: hil gained a console log per board)."""

    def setUp(self):
        hil.FAILURES.clear()
        self.tmp = tempfile.TemporaryDirectory()
        self.calls = []
        self._saved = {}
        for name in ('suite', 'wait_up', 'check_heap', 'fetch_siblings'):
            self._saved[name] = getattr(hil, name)
        hil.suite = lambda name, cmd, boards, floors, work: self.calls.append('suite:' + name)
        hil.wait_up = lambda boards, settle: self.calls.append('wait_up')
        hil.check_heap = lambda boards, floors, after: self.calls.append('heap:' + after)
        hil.fetch_siblings = lambda work: (self.calls.append('siblings'), {})[1]
        self._node = hil.NODE
        self._serial = sys.modules.get('serial', _ABSENT)
        sys.modules['serial'] = None  # import serial then fails, installed or not

    def tearDown(self):
        for name, fn in self._saved.items():
            setattr(hil, name, fn)
        hil.FAILURES.clear()
        hil.NODE = self._node
        if self._serial is _ABSENT:
            del sys.modules['serial']
        else:
            sys.modules['serial'] = self._serial
        self.tmp.cleanup()

    def run_hil(self, cfg):
        path = os.path.join(self.tmp.name, 'boards.json')
        with open(path, 'w') as f:
            json.dump(cfg, f)
        out = io.StringIO()
        argv = sys.argv
        try:
            sys.argv = ['hil.py', path, '--skip-build', '--skip-flash']
            with contextlib.redirect_stdout(out):
                rc = hil.main()
        finally:
            sys.argv = argv
        return rc, out.getvalue()

    def cfg(self, bssid=None):
        c = {
            'work': self.tmp.name,
            'boards': [{'name': 'B', 'role': 'gateway', 'mac': 'aa:bb:cc:dd:ee:ff',
                        'port': '/dev/null', 'url': 'http://127.0.0.1:9',
                        'hostname': 'tesserkit-eeff', 'build': 'full'}],
        }
        if bssid:
            c['bssid'] = bssid
        return c

    def test_missing_pyserial_exits_before_anything(self):
        with self.assertRaises(SystemExit) as e:
            self.run_hil(self.cfg(bssid='44:d1:fa:9d:d7:f3'))
        msg = str(e.exception.code)
        self.assertIn('pyserial', msg)  # names the missing module
        self.assertIn('uv run --with pyserial', msg)  # and how to get it
        self.assertEqual(self.calls, [])  # no siblings fetch, no wait, no suite

    def test_without_a_bssid_the_run_proceeds_without_pyserial(self):
        rc, out = self.run_hil(self.cfg())
        self.assertEqual(rc, 0, out)  # the run proceeds to the suites …
        self.assertIn('suite:device', self.calls)
        # … with a line per board whose port will not open: the console logs
        # are the only port users without a "bssid", and evidence is not a gate.
        self.assertIn('no console log', out)


class CoredumpFake(http.server.ThreadingHTTPServer):
    """A board with a stored core dump, in the shapes test/e2e_device.py's
    crash_coredump checks: GET /api/sys/coredumpPresent a JSON true, the dump
    bytes under GET /api/sys/coredump, POST /api/sys/clearCoredump 200 and the
    dump gone."""

    daemon_threads = True

    def __init__(self, dump, present=True):
        super().__init__(('127.0.0.1', 0), self.Handler)
        self.dump, self.present, self.cleared = dump, present, False
        threading.Thread(target=self.serve_forever, kwargs={'poll_interval': 0.05}, daemon=True).start()

    class Handler(http.server.BaseHTTPRequestHandler):
        def log_message(self, *a):
            pass

        def do_GET(self):
            dev = self.server
            if self.path == '/api/sys/coredumpPresent':
                self.reply(200, json.dumps(dev.present).encode(), 'application/json')
            elif self.path == '/api/sys/coredump' and dev.present:
                self.reply(200, dev.dump, 'application/octet-stream')
            else:
                self.reply(404, b'{"error":"not_found"}', 'application/json')

        def do_POST(self):
            dev = self.server
            self.rfile.read(int(self.headers.get('Content-Length') or 0))
            if self.path == '/api/sys/clearCoredump':
                dev.cleared, dev.present = True, False
                self.reply(200, b'{"ok":true}', 'application/json')
            else:
                self.reply(404, b'{"error":"not_found"}', 'application/json')

        def reply(self, status, body, ctype):
            self.send_response(status)
            self.send_header('Content-Type', ctype)
            self.send_header('Content-Length', str(len(body)))
            self.end_headers()
            self.wfile.write(body)


class CoredumpSweep(unittest.TestCase):
    """hil.main()'s stored-core-dump sweep, with every board step stubbed out
    (as in PyserialPreflight). 2026-12-06-2200: the transfers suite failed
    "serial: no core dump, refused" on gledopto-c, whose stored dump came from
    ram-census's heap-trace probe build of the afternoon (ELF sha 6e051628b),
    not from the image under test: flashing the full set doesn't erase the
    coredump partition, so a dump outlives the image that wrote it. After
    flashing and before the suites hil must read each board's
    /sys/coredumpPresent and, when a dump is stored, save it into the work dir
    (the report dir), print its ELF hash, decode it into the report when an ELF
    of the run's builds matches the dump's hash, call clearCoredump, and note
    "board X had a stored core dump from an earlier image (sha …)" in the
    summary without failing the run."""

    def setUp(self):
        hil.FAILURES.clear()
        hil.NOTES.clear()
        self.tmp = tempfile.TemporaryDirectory()
        self.calls = []
        self._saved = {}
        for name in ('suite', 'wait_up', 'check_heap', 'fetch_siblings'):
            self._saved[name] = getattr(hil, name)
        hil.suite = lambda name, cmd, boards, floors, work: self.calls.append('suite:' + name)
        hil.wait_up = lambda boards, settle: self.calls.append('wait_up')
        hil.check_heap = lambda boards, floors, after: self.calls.append('heap:' + after)
        hil.fetch_siblings = lambda work: (self.calls.append('siblings'), {})[1]

    def tearDown(self):
        for name, fn in self._saved.items():
            setattr(hil, name, fn)
        hil.FAILURES.clear()
        hil.NOTES.clear()
        self.tmp.cleanup()

    def run_hil(self, cfg):
        path = os.path.join(self.tmp.name, 'boards.json')
        with open(path, 'w') as f:
            json.dump(cfg, f)
        out = io.StringIO()
        argv = sys.argv
        try:
            sys.argv = ['hil.py', path, '--skip-build', '--skip-flash']
            with contextlib.redirect_stdout(out):
                rc = hil.main()
        finally:
            sys.argv = argv
        return rc, out.getvalue()

    def cfg(self, url):
        return {
            'work': self.tmp.name,
            'boards': [{'name': 'B', 'role': 'gateway', 'mac': 'aa:bb:cc:dd:ee:ff',
                        'port': '/dev/null', 'url': url,
                        'hostname': 'tesserkit-eeff', 'build': 'full'}],
        }

    def test_stored_dump_saved_cleared_before_the_suites(self):
        # Scenario: a fake board that stores a core dump — an earlier image's,
        # the flash not erasing the coredump partition (2026-12-06-2200:
        # gledopto-c's transfers suite met ram-census's heap-trace dump, ELF
        # sha 6e051628b). hil.main() must, before the suites: save the dump
        # under work (the report dir), print its ELF hash, clear it on the
        # board, note "board B had a stored core dump from an earlier image
        # (sha …)" in the summary, and return 0 with every suite still run.
        dump = make_dump('6e051628b')  # the sha gledopto-c's stored dump held
        fake = CoredumpFake(dump)

        def stop():
            fake.shutdown()
            fake.server_close()

        self.addCleanup(stop)
        rc, out = self.run_hil(self.cfg(f'http://127.0.0.1:{fake.server_address[1]}'))
        self.assertEqual(rc, 0, out)  # an earlier image's dump is not this run's failure
        self.assertIn('suite:device', self.calls)  # the suites still run
        saved = sorted(f for f in os.listdir(self.tmp.name) if f.startswith('B-coredump-'))
        self.assertEqual(len(saved), 1, out)  # the dump is saved into the work dir
        with open(os.path.join(self.tmp.name, saved[0]), 'rb') as f:
            self.assertEqual(f.read(), dump)
        self.assertIn('6e051628b', out)  # the dump's ELF hash is printed
        self.assertTrue(fake.cleared)  # clearCoredump was called …
        self.assertFalse(fake.present)  # … and the dump is gone from the board
        self.assertIn('board B had a stored core dump from an earlier image (sha 6e051628b)', out)

    def test_stored_dump_decoded_against_a_matching_build_elf(self):
        # Scenario: the stored dump's ELF hash matches an ELF of this run's
        # builds — the image that crashed is still under work/build-* — so
        # hil's sweep must decode it into the report: tk coredump --file DUMP
        # --elf ELF, the backtrace written to work/<name>-coredump-<stamp>.
        # backtrace.txt, and "decoding against" in the log. Under ctest no
        # ESP-IDF could decode a fake dump (as in tk_test.run_tk, a bogus
        # IDF_PATH fails the decode at once), so the case checks the wiring —
        # the branch ran and the backtrace file opened — not the backtrace.
        build = os.path.join(self.tmp.name, 'build-full')
        os.makedirs(build)
        _elf, sha = write_file(build, 'tesserkit_full.elf', b'the build that crashed')
        fake = CoredumpFake(make_dump(sha[:9]))  # the dump's stored hash matches this ELF
        saved_idf = os.environ.get('IDF_PATH')
        os.environ['IDF_PATH'] = '/nonexistent-esp-idf'  # the decode fails at once, as in tk_test.run_tk

        def stop():
            fake.shutdown()
            fake.server_close()

        def restore_idf():
            if saved_idf is None:
                os.environ.pop('IDF_PATH', None)
            else:
                os.environ['IDF_PATH'] = saved_idf

        self.addCleanup(stop)
        self.addCleanup(restore_idf)
        rc, out = self.run_hil(self.cfg(f'http://127.0.0.1:{fake.server_address[1]}'))
        self.assertEqual(rc, 0, out)  # a dump that fails to decode is not this run's failure
        self.assertIn('decoding against', out)  # the matching ELF was found and used
        backs = [f for f in os.listdir(self.tmp.name)
                 if f.startswith('B-coredump-') and f.endswith('.backtrace.txt')]
        self.assertEqual(len(backs), 1, out)  # the backtrace was opened into the work dir

    def test_a_dump_during_a_suite_still_fails(self):
        # Scenario: the board holds no dump when hil sweeps (the flash left it
        # clean), and a dump is stored during a suite — the board crashed
        # mid-run, and the dump is the run's own. hil must not sweep it: the
        # suite fails on it as before (2026-12-06-2200: the transfers suite's
        # "serial: no core dump, refused" check failed when a stored dump
        # answered the download the suite expected refused), so the run fails.
        fake = CoredumpFake(make_dump('deadbee12'), present=False)  # clean at the sweep

        def stop():
            fake.shutdown()
            fake.server_close()

        self.addCleanup(stop)

        def suite_failing(name, cmd, boards, floors, work):
            # What a real suite does when the board crashes under it: it fails
            # (its exit code lands in hil.FAILURES), and the board now stores
            # the run's own dump.
            self.calls.append('suite:' + name)
            fake.present = True
            hil.FAILURES.append(f'{name}: exit 1')

        hil.suite = suite_failing
        rc, out = self.run_hil(self.cfg(f'http://127.0.0.1:{fake.server_address[1]}'))
        self.assertEqual(rc, 1, out)  # the run's own dump does not pass it off
        self.assertIn('FAIL device: exit 1', out)  # the suite's failure is the run's
        self.assertFalse(fake.cleared)  # hil left the run's own dump stored …
        self.assertTrue(fake.present)  # … and noted nothing: it is not an earlier image's
        self.assertNotIn('had a stored core dump', out)
        self.assertEqual([f for f in os.listdir(self.tmp.name) if f.startswith('B-coredump-')], [])


class FakePort:
    """A serial port that says what it is fed: read() hands out the queued
    bytes and, when empty, waits a moment and returns b'' — like a real port
    with a timeout, which is what open_serial gives (0.1 s). write() records
    what a console shared with a suite (SerialCapture.share) puts on it."""

    def __init__(self):
        self.q = b''
        self.closed = False
        self.written = []

    def feed(self, text):
        self.q += text.encode() if isinstance(text, str) else text

    @property
    def in_waiting(self):
        return len(self.q)

    def read(self, n=1):
        if self.q:
            data, self.q = self.q[:n], self.q[n:]
            return data
        time.sleep(0.02)
        return b''

    def write(self, data):
        self.written.append(bytes(data))
        return len(data)

    def close(self):
        self.closed = True


class SerialCapture(unittest.TestCase):
    """One timestamped console log per board during a HIL run, in the work
    (report) dir: serial-<board>.log. HIL keeps no console capture, so the
    2026-12-02 restart_back failure could not name its reason code
    afterwards; the board says it on its console when a join fails
    (`tesserkit: couldn't join "<ssid>": handshake failed (reason N)`,
    network.cpp's failed() and joinFailure()). The capture is read-only —
    opening these CH340 ports does not reset the board — and keeps the log
    on passes as well as failures, like task 2026-12-06-2047's
    repro/serial_log.py. Shaped like JoinNode's cases: hil's open_console
    hook (like open_line, hil.py:294) is replaced with a fake port, saved
    and restored in setUp/tearDown."""

    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        self.saved = hil.open_console

    def tearDown(self):
        hil.open_console = self.saved
        self.tmp.cleanup()

    def test_join_failure_reason_is_kept(self):
        # Scenario: a board whose console says what the firmware prints when
        # a join fails — `W (291380 wifi) tesserkit: couldn't join "LE
        # SAMPLE": handshake failed (reason 202)`, network.cpp's failed()
        # with joinFailure()'s code (wifi_esp.cpp's "reason N") — while hil
        # captures its port read-only into <work>/serial-<board>.log. The
        # log must hold the line, timestamped (HH:MM:SS per line, lines held
        # until their newline, \r stripped: repro/serial_log.py's pattern),
        # so the reason code can be named after the run — the 2026-12-02
        # restart_back failure could not, HIL keeping no console capture.
        port = FakePort()
        port.feed("tesserkit: couldn't join \"LE SAMPLE\": handshake failed (reason 202)\r\n")
        hil.open_console = lambda p, mode='keep': port
        cap = hil.SerialCapture({'name': 'B', 'port': '/dev/fake-b'}, self.tmp.name)
        cap.start()
        port.feed("tesserkit: a later line\r\n")  # what the pump reads after the start
        cap.stop()
        with open(os.path.join(self.tmp.name, 'serial-B.log')) as f:
            text = f.read()
        self.assertIn("tesserkit: couldn't join \"LE SAMPLE\": handshake failed (reason 202)", text)
        self.assertIn("tesserkit: a later line", text)
        self.assertRegex(text, r"(?m)^\d\d:\d\d:\d\d tesserkit: couldn't join")  # timestamped
        self.assertNotIn('\r', text)  # \r stripped, as serial_log.py does
        self.assertTrue(port.closed)  # the port is closed with the capture

    def test_share_keeps_the_log_whole_and_relays_both_ways(self):
        # Scenario: the transfers suite shares the gateway's console
        # (SerialCapture.share, card hil-transfers-console-fd): hil stays the
        # port's one reader and relays it over two FIFOs, so the log goes on
        # through the suite — no pause marker, and the suite's window holds
        # what the board said (an upload's failure names its reason code
        # there). The board's lines must reach the suite's reader and the
        # suite's requests the port. Before, the capture paused and the log
        # marked the gap (2193e2a).
        port = FakePort()
        hil.open_console = lambda p, mode='keep': port
        cap = hil.SerialCapture({'name': 'B', 'port': '/dev/fake-b'}, self.tmp.name)
        cap.start()
        fin, fout = cap.share(self.tmp.name)
        self.assertTrue(stat.S_ISFIFO(os.stat(fin).st_mode))
        self.assertTrue(stat.S_ISFIFO(os.stat(fout).st_mode))
        reader = os.open(fin, os.O_RDONLY | os.O_NONBLOCK)
        got = b''

        def console_line():
            nonlocal got
            r, _, _ = select.select([reader], [], [], 0.05)
            if r:
                chunk = os.read(reader, 65536)
                if chunk:
                    got += chunk
            return b'a line during the transfer' in got

        port.feed("tesserkit: a line during the transfer\r\n")
        end = time.time() + 5
        while not console_line() and time.time() < end:
            time.sleep(0.02)
        self.assertIn(b'a line during the transfer', got)  # the console's bytes reach the suite's reader
        # The relay's read side of the requests FIFO stays open once the pump
        # has had a round: the suite's write-open succeeds whenever it comes.
        # Before the fix hil closed it every round (b'' meant "no writer yet"),
        # and this open raced a microsecond window — the 2026-12-18 hardware
        # run's transfers died ENXIO on it. One open after the pump's rounds,
        # no retry storm: it fails before the fix, passes after.
        time.sleep(0.3)  # the pump's rounds run at ~20 ms on a quiet port
        w = os.open(fout, os.O_WRONLY | os.O_NONBLOCK)
        req = b'{"id": 1, "op": "get", "path": "/sys/status/mac"}\n'
        end = time.time() + 5
        while time.time() < end:
            try:
                os.write(w, req)
            except (BrokenPipeError, BlockingIOError):
                pass  # hil's relay is not reading yet
            if any(req in d for d in port.written):
                break
            time.sleep(0.02)
        self.assertTrue(any(req in d for d in port.written), str(port.written))
        os.close(reader)
        os.close(w)
        port.feed("tesserkit: a line after the suite\r\n")
        cap.unshare()
        cap.stop()
        with open(cap.path) as f:
            text = f.read()
        self.assertNotIn('--- paused', text)  # no gap: the log went on through the suite
        self.assertIn('a line during the transfer', text)
        self.assertIn('a line after the suite', text)
        self.assertIn('--- ended', text)
        self.assertFalse(os.path.exists(fin))  # the FIFOs are removed with the share
        self.assertFalse(os.path.exists(fout))


class ConsoleLogsInMain(unittest.TestCase):
    """main()'s console logs: every board with a port gets serial-<board>.log
    in the work (report) dir during the suites, on a passing run as well as a
    failing one — the 2026-12-02 restart_back failure could not name its
    reason code afterwards because HIL kept no console capture, and the
    evidence has to outlive the verdict. Harness as PyserialPreflight's and
    CoredumpSweep's: every board step stubbed, no board, no pyserial."""

    def setUp(self):
        hil.FAILURES.clear()
        self.tmp = tempfile.TemporaryDirectory()
        self.calls = []
        self._saved = {}
        for name in ('suite', 'wait_up', 'check_heap', 'fetch_siblings', 'flash'):
            self._saved[name] = getattr(hil, name)
        hil.suite = lambda name, cmd, boards, floors, work: self.calls.append('suite:' + name)
        hil.wait_up = lambda boards, settle: self.calls.append('wait_up')
        hil.check_heap = lambda boards, floors, after: self.calls.append('heap:' + after)
        hil.fetch_siblings = lambda work: (self.calls.append('siblings'), {})[1]
        hil.flash = lambda board, image: self.calls.append('flash:' + board['name'])
        self._console = hil.open_console
        self._node = hil.NODE
        hil.NODE = None

    def tearDown(self):
        for name, fn in self._saved.items():
            setattr(hil, name, fn)
        hil.open_console = self._console
        hil.NODE = self._node
        hil.stop_serial_logs()  # a test that failed mid-run must not leak its captures
        hil.FAILURES.clear()
        self.tmp.cleanup()

    def run_hil(self, cfg, args=('--skip-build', '--skip-flash')):
        path = os.path.join(self.tmp.name, 'boards.json')
        with open(path, 'w') as f:
            json.dump(cfg, f)
        out = io.StringIO()
        argv = sys.argv
        try:
            sys.argv = ['hil.py', path, *args]
            with contextlib.redirect_stdout(out):
                rc = hil.main()
        except SystemExit as e:  # wait_up stops the run when a board never answers
            rc = e.code
        finally:
            sys.argv = argv
        return rc, out.getvalue()

    def cfg(self):
        return {
            'work': self.tmp.name,
            'boards': [{'name': 'B', 'role': 'gateway', 'mac': 'aa:bb:cc:dd:ee:ff',
                        'port': '/dev/fake-b', 'url': 'http://127.0.0.1:9',
                        'hostname': 'tesserkit-eeff', 'build': 'full'},
                       {'name': 'C', 'role': 'peer', 'mac': 'bb:cc:dd:ee:ff:00',
                        'port': '/dev/fake-c', 'url': 'http://127.0.0.1:9',
                        'hostname': 'tesserkit-0000', 'build': 'full'}],
        }

    def test_every_board_gets_its_log_on_a_pass_and_a_failure(self):
        # Scenario: two boards, each with a port, and hil runs its suites.
        # Every board gets serial-<board>.log in the work dir; a board whose
        # console says what the firmware prints on a failed join — the
        # reason code the 2026-12-02 restart_back failure lost — keeps it in
        # its log, timestamped; and a failing run keeps its logs as well:
        # the evidence outlives the verdict.
        ports = {'/dev/fake-b': FakePort(), '/dev/fake-c': FakePort()}
        hil.open_console = lambda p, mode='keep': ports[p]
        ports['/dev/fake-b'].feed("tesserkit: couldn't join \"LE SAMPLE\": handshake failed (reason 202)\r\n")
        rc, out = self.run_hil(self.cfg())
        self.assertEqual(rc, 0, out)  # a passing run keeps its logs …
        self.assertIn('suite:device', self.calls)
        for name in ('B', 'C'):
            path = os.path.join(self.tmp.name, f'serial-{name}.log')
            self.assertTrue(os.path.exists(path), f'{name} has no console log: {out}')
        with open(os.path.join(self.tmp.name, 'serial-B.log')) as f:
            text = f.read()
        self.assertRegex(text,
                         r"(?m)^\d\d:\d\d:\d\d .*couldn't join \"LE SAMPLE\": handshake failed \(reason 202\)")

        def failing_suite(name, cmd, boards, floors, work):
            self.calls.append('suite:' + name)
            hil.FAILURES.append(f'{name}: exit 1')

        hil.suite = failing_suite
        rc, out = self.run_hil(self.cfg())
        self.assertEqual(rc, 1, out)  # … and a failing run keeps them too
        for name in ('B', 'C'):
            self.assertTrue(os.path.exists(os.path.join(self.tmp.name, f'serial-{name}.log')), out)

    def test_a_board_that_never_answers_leaves_its_log(self):
        # Scenario: the run flashes both boards and one never answers:
        # wait_up gives up and stops the run, as it does after 210 s. The
        # console log starts right after each board's flash — esptool owns
        # the port during the flash — and before wait_up, so the board's
        # boot output is in serial-<board>.log when the run stops there.
        # Before, the capture started after wait_up and a board that died
        # there left no log at all.
        ports = {'/dev/fake-b': FakePort(), '/dev/fake-c': FakePort()}

        def open_console(p, mode='keep'):
            self.calls.append('open:' + p)
            ports[p].feed(f'tesserkit: boot chatter on {p}\r\n')
            return ports[p]

        hil.open_console = open_console

        def dying_wait_up(boards, settle):
            self.calls.append('wait_up')
            # the capture must hold the board's output by now: wait for the
            # line, bounded, then stop the run as wait_up does
            path = os.path.join(self.tmp.name, 'serial-B.log')
            deadline = time.time() + 5
            while time.time() < deadline:
                try:
                    with open(path) as f:
                        if 'boot chatter on /dev/fake-b' in f.read():
                            break
                except OSError:
                    pass
                time.sleep(0.05)
            raise SystemExit('not on the network after 210 s: B, C')

        hil.wait_up = dying_wait_up
        rc, out = self.run_hil(self.cfg(), args=('--skip-build',))  # the flash path, hil.flash stubbed
        self.assertIn('open:/dev/fake-b', self.calls)  # the capture opened before the run stopped
        self.assertLess(self.calls.index('flash:B'), self.calls.index('open:/dev/fake-b'))
        self.assertLess(self.calls.index('open:/dev/fake-b'), self.calls.index('wait_up'))
        path = os.path.join(self.tmp.name, 'serial-B.log')
        self.assertTrue(os.path.exists(path), out)
        with open(path) as f:
            self.assertIn('boot chatter on /dev/fake-b', f.read())

    def test_the_transfers_suite_shares_the_gateway_port(self):
        # Scenario: the transfers suite shares the gateway's console
        # (SerialCapture.share, card hil-transfers-console-fd) instead of
        # taking the port over (2193e2a's pause): the suite's cmd carries the
        # two FIFOs hil relays through and never opens the port itself, the
        # capture never paused — the log has no gap where an upload's failure
        # would name its reason code — the board's line during the suite
        # reaches both the log and the suite's reader, and the FIFOs are gone
        # when the run ends. The other board's log is untouched by all this.
        ports = {'/dev/fake-b': FakePort(), '/dev/fake-c': FakePort()}
        hil.open_console = lambda p, mode='keep': ports[p]
        during = []
        seen = []
        fifo_paths = []

        def suite(name, cmd, boards, floors, work):
            self.calls.append('suite:' + name)
            if name == 'transfers':
                ins = [cmd[i + 1] for i, a in enumerate(cmd) if a == '--shared-in']
                outs = [cmd[i + 1] for i, a in enumerate(cmd) if a == '--shared-out']
                self.assertEqual(len(ins), 1, cmd)
                self.assertEqual(len(outs), 1, cmd)
                self.assertTrue(stat.S_ISFIFO(os.stat(ins[0]).st_mode))
                self.assertTrue(stat.S_ISFIFO(os.stat(outs[0]).st_mode))
                self.assertNotIn('--serial', cmd)  # the suite does not open the port
                fifo_paths.extend(ins + outs)
                with open(os.path.join(self.tmp.name, 'serial-B.log')) as f:
                    during.append(f.read())
                ports['/dev/fake-b'].feed("tesserkit: a line during the transfer\r\n")
                reader = os.open(ins[0], os.O_RDONLY | os.O_NONBLOCK)
                got = b''
                end = time.time() + 5
                while time.time() < end and b'a line during the transfer' not in got:
                    r, _, _ = select.select([reader], [], [], 0.05)
                    if r:
                        chunk = os.read(reader, 65536)
                        if chunk:
                            got += chunk
                seen.append(got)
                os.close(reader)

        hil.suite = suite
        rc, out = self.run_hil(self.cfg())
        self.assertEqual(rc, 0, out)
        self.assertIn('suite:transfers', self.calls)
        self.assertIn(b'a line during the transfer', seen[0])  # the relay fed the suite's reader
        self.assertNotIn('--- paused', during[0])  # no gap: the log went on through the suite
        with open(os.path.join(self.tmp.name, 'serial-B.log')) as f:
            text = f.read()
        self.assertIn("tesserkit: a line during the transfer", text)
        self.assertNotIn('--- paused', text)
        self.assertIn('--- ended', text)
        with open(os.path.join(self.tmp.name, 'serial-C.log')) as f:
            self.assertNotIn('--- paused', f.read())  # the peer's log was never touched
        for p in fifo_paths:
            self.assertFalse(os.path.exists(p), f'{p} outlived the share')


class PinYieldsThePort(unittest.TestCase):
    """serial_pin owns a board's port alone while the pin's envelopes are on
    it: a console capture running on that port pauses and goes on after, the
    log marking the gap. Two readers on one tty split its bytes, which would
    break the pin's protocol — or the capture's — mid-pin."""

    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        self.saved = hil.open_console, hil.open_line
        self.poll = hil.JOIN_POLL_S
        hil.JOIN_POLL_S = 0.05

    def tearDown(self):
        hil.open_console, hil.open_line = self.saved
        hil.JOIN_POLL_S = self.poll
        hil.stop_serial_logs()
        self.tmp.cleanup()

    def test_pin_pauses_the_console_log_and_it_goes_on(self):
        # Scenario: board B is elsewhere and hil pins it over its serial port
        # while its console log runs. The log must mark the pause and the
        # resume, keep what the console says after (a join failure's reason
        # code, say), and no envelope of the pin may meet the capture's
        # reader on the port.
        node = '44:d1:fa:9d:d7:f3'
        port = FakePort()
        hil.open_console = lambda p, mode='keep': port
        hil.start_serial_logs([{'name': 'B', 'port': '/dev/fake-b'}], self.tmp.name)
        cap = hil.SERIAL_LOGS['/dev/fake-b']
        state = {'ssid': 'LE SAMPLE', 'bssid': '11:22:33:44:55:66'}
        seen = []  # the port's state when each of the pin's envelopes arrives

        class PinLine:
            """The pin's envelopes over the serial port, like FakeLine's."""

            def call(self, fields, timeout=5):
                seen.append(port.closed)  # the capture must be off the port meanwhile
                path = fields.get('path')
                if path == '/sys/status/mac':
                    return 'ok', 'aa:bb:cc:dd:ee:ff'
                if fields.get('op') == 'set' and path.endswith('/bssid'):
                    state['bssid'] = node
                    return 'ok', node
                if path == '/sys/network/wifi/status':
                    return 'ok', dict(state)
                return 'not_found', None

            def close(self):
                pass

        hil.open_line = lambda p, mode='keep': PinLine()
        b = {'name': 'B', 'port': '/dev/fake-b', 'mac': 'aa:bb:cc:dd:ee:ff'}
        moved = hil.serial_pin(b, node, wait=5)
        self.assertTrue(moved)
        self.assertTrue(seen)
        self.assertTrue(all(seen), "the capture's reader was on the port during the pin: " + str(seen))
        port.feed("tesserkit: couldn't join \"LE SAMPLE\": handshake failed (reason 202)\r\n")
        cap.stop()
        with open(cap.path) as f:
            text = f.read()
        self.assertIn('--- paused', text)
        self.assertIn('--- resumed', text)
        self.assertIn('(reason 202)', text)  # the log went on after the pin


class CheckHeap(unittest.TestCase):
    """hil.check_heap(): a board away after a suite gets a minute to answer."""

    def setUp(self):
        hil.FAILURES.clear()
        self._saved = hil.status, hil.time
        self.clock = FakeClock()
        hil.time = self.clock

    def tearDown(self):
        hil.status, hil.time = self._saved
        hil.FAILURES.clear()

    def run_check_heap(self, status):
        hil.status = status
        out = io.StringIO()
        with contextlib.redirect_stdout(out):
            hil.check_heap([{'name': 'B'}], lambda b: 1000, 'boot')
        return out.getvalue()

    def test_retry_window_is_wall_time(self):
        # Scenario: the board never answers, and every status() read takes
        # its full 3 s timeout before returning None (a hung port, not a
        # refused one). check_heap must give up after ~60 s of wall time,
        # not after 60 s of 5 s sleeps plus 12 x 3 s of reads (~99 s).
        # The fake clock advances 3 s per read and 5 s per sleep, so the
        # window is measured without waiting it out.
        calls = []

        def slow_miss(board):
            calls.append(board['name'])
            self.clock.now += 3  # urlopen's timeout in hil.status
            return None

        self.run_check_heap(slow_miss)
        self.assertEqual(hil.FAILURES, ['boot: B not answering'])
        self.assertGreaterEqual(self.clock.now, 60)  # the full minute
        self.assertLess(self.clock.now, 80)  # ~67 s after the fix, 99 s before
        self.assertLessEqual(len(calls), 10)

    def test_board_answering_after_slow_misses_is_checked(self):
        # Scenario: the board comes back on the third read, each read
        # having taken its full 3 s timeout. check_heap must stop at
        # that answer, record no failure, and log the heap line.
        reads = []

        def comes_back(board):
            reads.append(board['name'])
            self.clock.now += 3  # urlopen's timeout on a miss
            if len(reads) < 3:
                return None
            return {'heap': 20000, 'minHeap': 15000, 'uptime': 12, 'resetReason': 'poweron'}

        out = self.run_check_heap(comes_back)
        self.assertEqual(hil.FAILURES, [])
        self.assertEqual(len(reads), 3)
        self.assertLess(self.clock.now, 60)  # stopped at the answer, not the bound
        self.assertIn('heap 20000, lowest 15000', out)


class FakeClock:
    """hil.time's stand-in: time() reads `now`, sleep() advances it."""

    def __init__(self):
        self.now = 0.0

    def time(self):
        return self.now

    def sleep(self, seconds):
        self.now += seconds


if __name__ == '__main__':
    unittest.main()
