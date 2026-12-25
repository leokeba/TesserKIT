#!/usr/bin/env python3
"""Host cases for test/e2e_services.py against a device that isn't there or answers garbage: no board needed. Also of mqtt_begin/mqtt_end against a fake /sys/mqtt."""
import contextlib
import gc
import io
import json
import importlib.util
import os
import shutil
import socket
import subprocess
import sys
import time
import unittest
import warnings

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
from e2e_fakes import ArtNetServer, HTML_PAGE, MqttBroker, MqttFake, Server, dead_port, dead_url  # noqa: E402
import e2e_http  # noqa: E402
import e2e_services  # noqa: E402


class Scripts(unittest.TestCase):
    def run_script(self, *args, timeout=120, prefix=None):
        # Host runs sit out wait_for's timeouts against fake devices that
        # never answer: scale them to a tenth; board runs keep the defaults.
        env = os.environ.copy()
        env['E2E_WAIT_SCALE'] = '0.1'
        cmd = (prefix or [sys.executable]) + [os.path.join(HERE, args[0])] + list(args[1:])
        p = subprocess.run(cmd, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True,
                           timeout=timeout, env=env)
        return p.returncode, p.stdout

    def test_wait_for_scales_with_env(self):
        # wait_for honours E2E_WAIT_SCALE: a never-true check with a 5 s
        # timeout at 0.1 gives up after about half a second, not 5 s.
        old = os.environ.get('E2E_WAIT_SCALE')
        os.environ['E2E_WAIT_SCALE'] = '0.1'
        try:
            start = time.time()
            self.assertIsNone(e2e_services.wait_for(lambda: None, timeout=5.0))
            self.assertLess(time.time() - start, 2.0)
            start = time.time()
            e2e_services.sleep(1.0)
            self.assertLess(time.time() - start, 0.5)
        finally:
            if old is None:
                del os.environ['E2E_WAIT_SCALE']
            else:
                os.environ['E2E_WAIT_SCALE'] = old

    def assert_clean_failure(self, rc, out):
        """A broken device: non-zero exit, FAIL lines naming what broke, no traceback."""
        self.assertNotEqual(rc, 0, out)
        self.assertNotIn('Traceback', out)
        self.assertTrue(any(line.startswith('FAIL ') for line in out.splitlines()), out)

    def skip_if_artnet_port_busy(self):
        # e2e_services.py binds the Art-Net port on every address.
        probe = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
        probe.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
        try:
            probe.bind(('127.0.0.1', 6454))
        except OSError:
            self.skipTest('port 6454 is in use')
        finally:
            probe.close()

    def test_services_artnet_url_with_port(self):
        # A URL with an explicit port: Device.host kept it, and the Art-Net
        # sends died on a gaierror before any check ran.
        probe = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
        probe.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
        try:
            probe.bind(('127.0.0.1', 6454))
        except OSError:
            self.skipTest('port 6454 is in use')
        finally:
            probe.close()
        s = ArtNetServer()
        try:
            rc, out = self.run_script('e2e_services.py', s.url, '--only', 'artnet')
        finally:
            s.stop()
        self.assertEqual(rc, 0, out)
        self.assertNotIn('Traceback', out)
        self.assertIn('DONE pass=9 fail=0', out)

    def test_services_artnet_stream_lost_last_frame(self):
        # Scenario: the stream's last datagram is lost on the way (the bench
        # Wi-Fi loses some in bursts: the 2026-12-15 gledopto-c run and the
        # 11-28 and 12-08 nightlies failed artnet_stream_last_value that
        # way). The check sends 80 frames, then waits once for /led to show
        # the last frame's brightness, so a lost last datagram leaves the
        # earlier value (79) and fails the check. A console streams
        # continuously: the check re-sends the last frame while it waits
        # (as a7d8891 did for the poll), and the fake loses that datagram
        # to show it.
        # Copied from test_services_artnet_url_with_port; the drop is the
        # fake's, the re-send the script's.
        self.skip_if_artnet_port_busy()
        # The stream's last datagram is lost on the way: the fake drops the
        # first DMX frame with the last frame's brightness (80).
        s = ArtNetServer(drop_dmx_brightness=80, drop_dmx_left=1)
        try:
            rc, out = self.run_script('e2e_services.py', s.url, '--only', 'artnet')
        finally:
            s.stop()
        # The re-send gets the lost frame to the device again: the run ends
        # with every check passing, as against a device that lost nothing.
        self.assertEqual(rc, 0, out)
        self.assertNotIn('Traceback', out)
        self.assertIn('DONE pass=9 fail=0', out)

    def test_services_artnet_first_frame_lost(self):
        # Scenario: the first single-datagram check's frame is lost on the way
        # (the bench Wi-Fi loses some in bursts: the losses that failed
        # artnet_stream_last_value on 2026-12-15 and in the 11-28 and 12-08
        # runs). artnet_channel_to_brightness sends one DMX frame (brightness
        # 100, channel 2 at 200: /led on) and waits once for /led, so the lost
        # frame leaves the LED at its start value and fails the check. The
        # fake drops the first brightness-100 frame before applying or
        # counting it, as one the Wi-Fi lost never reaches the device;
        # test_artnet must re-send the frame while it waits (as aa5bbcc did
        # for the stream, its sequence counting on) so the run ends every
        # check passing.
        # Copied from test_services_artnet_stream_lost_last_frame; the drop is
        # the fake's, the re-send the script's.
        self.skip_if_artnet_port_busy()
        s = ArtNetServer(drop_dmx_brightness=100, drop_dmx_left=1)
        try:
            rc, out = self.run_script('e2e_services.py', s.url, '--only', 'artnet')
        finally:
            s.stop()
        # The re-send gets the lost frame to the device again: the run ends
        # with every check passing, as against a device that lost nothing.
        self.assertEqual(rc, 0, out)
        self.assertNotIn('Traceback', out)
        self.assertIn('DONE pass=9 fail=0', out)

    def test_services_artnet_first_poll_lost(self):
        # Scenario: the first Art-Poll is lost on the way, so no PollReply
        # comes back. test_artnet re-sends the Poll inside its window as a
        # console does, but a single recvfrom wait that runs to the end of
        # the (scaled) window leaves no time for the re-send, so the run
        # failed artnet_poll_reply with no reply. The fake drops the first
        # Poll before replying, as one the Wi-Fi lost never reaches the
        # device; the wait must stop at the next Poll, not the window's end.
        # Copied from test_services_artnet_first_frame_lost; the drop is
        # the fake's, the re-send the script's.
        self.skip_if_artnet_port_busy()
        s = ArtNetServer(drop_poll_left=1)
        try:
            rc, out = self.run_script('e2e_services.py', s.url, '--only', 'artnet')
        finally:
            s.stop()
        # The re-poll gets a reply: the run ends with every check passing,
        # as against a device that lost nothing.
        self.assertEqual(rc, 0, out)
        self.assertNotIn('Traceback', out)
        self.assertIn('DONE pass=9 fail=0', out)

    def test_services_artnet_gate_frame_lost(self):
        # Scenario: the gate-off check's frame is lost on the way (the bench
        # Wi-Fi loses some in bursts: the losses that failed
        # artnet_stream_last_value on 2026-12-15 and in the 11-28 and 12-08
        # runs). artnet_gate_off sends one DMX frame (brightness 37, channel
        # 2 at 10: /led off) and waits once for /led to turn off, so the lost
        # frame leaves the LED on at the previous brightness and fails the
        # check. The fake drops the first brightness-37 frame before applying
        # or counting it, as one the Wi-Fi lost never reaches the device;
        # test_artnet must re-send the frame while it waits (as aa5bbcc did
        # for the stream, its sequence counting on) so the run ends every
        # check passing.
        # Copied from test_services_artnet_first_frame_lost; the drop is the
        # fake's, the re-send the script's.
        self.skip_if_artnet_port_busy()
        s = ArtNetServer(drop_dmx_brightness=37, drop_dmx_left=1)
        try:
            rc, out = self.run_script('e2e_services.py', s.url, '--only', 'artnet')
        finally:
            s.stop()
        # The re-send gets the lost frame to the device again: the run ends
        # with every check passing, as against a device that lost nothing.
        self.assertEqual(rc, 0, out)
        self.assertNotIn('Traceback', out)
        self.assertIn('DONE pass=9 fail=0', out)

    def test_services_artnet_port_busy(self):
        # Another program holds UDP 6454 (TouchDesigner, QLC+, any Art-Net
        # tool): test_artnet's bind for the replies raises OSError 48/98 and
        # the script dies there — "FAIL e2e_services.py: stopped by OSError"
        # followed by a Traceback — failing the artnet host cases whatever the
        # change under test. The run must end with a FAIL line naming the port
        # and the reason, no traceback, and go on with its other checks.
        # Copied from test_services_artnet_url_with_port and inverted: the
        # port socket stays bound through the whole run instead of probing
        # and letting go.
        holder = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
        try:
            holder.bind(('', 6454))  # the way an Art-Net tool holds the port
        except OSError:
            pass  # something else holds it already: the scenario holds either way
        s = ArtNetServer()
        try:
            rc, out = self.run_script('e2e_services.py', s.url, '--only', 'artnet')
        finally:
            holder.close()
            s.stop()
        # The bind failure is reported, not raised: a FAIL line naming the
        # port (the OSError carries the reason), no traceback, and the script
        # goes on to its summary instead of dying at the bind.
        self.assertNotEqual(rc, 0, out)
        self.assertNotIn('Traceback', out)
        self.assertTrue(any(l.startswith('FAIL ') and '6454' in l
                            for l in out.splitlines()), out)
        self.assertIn('DONE pass=0 fail=1', out)

    def test_services_artnet_led_restored(self):
        # Scenario: test_artnet drives /led over Art-Net (channel 1 to
        # /led/brightness 100, 37, 80; channel 2 gating /led/on) and never
        # restores it; /led is persisted (examples/idf/full/main/main.cpp:100-104),
        # so a full run leaves the board at {"on": True, "brightness": 80} --
        # the same bug class as the mqtt section, out of de2767f's scope.
        # Copied from test_services_mqtt_led_restored: run
        # `e2e_services.py --only artnet` against ArtNetServer, whose DMX
        # writes dirty its /led, and done when, after the run, GET /led on
        # the fake device equals its pre-run value {'brightness': 128,
        # 'on': False}. test_artnet must capture /led before its first DMX
        # send and restore it in a finally, with a check saying so.
        self.skip_if_artnet_port_busy()
        initial = {'brightness': 128, 'on': False}  # ArtNetServer's start
        s = ArtNetServer()
        try:
            rc, out = self.run_script('e2e_services.py', s.url, '--only', 'artnet')
            final = e2e_http.Device(s.url).value('/led')
        finally:
            s.stop()
        self.assertEqual(rc, 0, out)
        self.assertNotIn('Traceback', out)
        self.assertIn('DONE pass=9 fail=0', out)
        # The DMX cases ran (they leave brightness 80 / on true), so this is
        # not vacuous: the run left the LED as it found it.
        self.assertEqual(final, initial)

    def test_fakes_artnet_bind_failure_closes_socket(self):
        # Scenario: another program holds UDP 6454 (TouchDesigner, QLC+, any
        # Art-Net tool), so ArtNetServer's bind for the Art-Net port raises
        # OSError and _udp (test/e2e_fakes.py) sets udp_failed and returns
        # without closing the socket: Python prints
        # `ResourceWarning: unclosed <socket...>` when GC collects it.
        # Copied from test_services_artnet_port_busy and narrowed to the fake
        # itself, in-process: hold 6454, start the server under
        # warnings.catch_warnings(record=True), wait for the UDP thread, and
        # the run must record no ResourceWarning for the unclosed socket.
        holder = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
        # The fake's own address, not the wildcard: on macOS (BSD) the fake's
        # SO_REUSEADDR bind to 127.0.0.1 succeeds beside a wildcard holder,
        # so only an exact holder makes its bind fail on every system.
        try:
            holder.bind(('127.0.0.1', 6454))
        except OSError:
            holder.close()
            self.skipTest('port 6454 is in use: whether the fake bind fails depends on how it is held')
        with warnings.catch_warnings(record=True) as caught:
            warnings.simplefilter('always')  # ResourceWarning is ignored by default
            s = ArtNetServer()
            try:
                s.udp_thread.join(2)  # the thread ends when the bind fails
                self.assertTrue(s.udp_failed,
                                'the fake did not report the Art-Net bind failure')
                gc.collect()
            finally:
                s.stop()
                holder.close()
        # The warning comes from the fake's UDP thread when the unclosed
        # socket is collected; the capture above is what makes it visible.
        leaked = [str(w.message) for w in caught
                  if issubclass(w.category, ResourceWarning)
                  and 'unclosed' in str(w.message)]
        self.assertEqual(leaked, [],
                         'the fake leaked its socket when the Art-Net bind failed')

    # e2e_services.py against a dead device, one that answers HTML on every route,
    # and one that closes every connection: each run must end with FAIL lines,
    # never a traceback (a missing value fails its check and the script goes
    # on to the next one).

    def test_services_dead(self):
        self.skip_if_artnet_port_busy()
        rc, out = self.run_script('e2e_services.py', dead_url(), '--only', 'artnet')
        self.assert_clean_failure(rc, out)
        self.assertIn('DONE pass=0 fail=8', out)

    def test_services_html(self):
        self.skip_if_artnet_port_busy()
        s = Server(default=(200, 'text/html', b'<html>Internal error</html>'))
        try:
            rc, out = self.run_script('e2e_services.py', s.url, '--only', 'artnet')
        finally:
            s.stop()
        self.assert_clean_failure(rc, out)
        # The restore check passes against the HTML page's 200 reply.
        self.assertIn('DONE pass=1 fail=7', out)

    def test_services_close(self):
        self.skip_if_artnet_port_busy()
        s = Server(default='close')
        try:
            rc, out = self.run_script('e2e_services.py', s.url, '--only', 'artnet')
        finally:
            s.stop()
        self.assert_clean_failure(rc, out)
        self.assertIn('DONE pass=0 fail=8', out)

    def test_services_mqtt_broker_down(self):
        # --broker at an address where nothing listens: the script must not
        # hand it to paho (which would sit in its reconnect loop and fail
        # every MQTT check), but skip the part with a line instead.
        broker = f'127.0.0.1:{dead_port()}'
        s = Server({'/sys/auth/open': (200, 'application/json', b'true')})
        try:
            rc, out = self.run_script('e2e_services.py', s.url, '--only', 'mqtt', '--broker', broker)
        finally:
            s.stop()
        self.assertEqual(rc, 0, out)
        self.assertNotIn('Traceback', out)
        self.assertIn(f'SKIP mqtt: broker {broker} unreachable (', out)
        self.assertNotIn('FAIL ', out)
        self.assertIn('DONE pass=0 fail=0', out)

    def paho_python(self):
        """A Python that has paho-mqtt (e2e_services' MQTT part needs it):
        this one, else one uv provides; the case skips without either."""
        if importlib.util.find_spec('paho') is not None:
            return [sys.executable]
        if shutil.which('uv'):
            return ['uv', 'run', '--no-project', '--with', 'paho-mqtt', 'python']
        self.skipTest('no paho-mqtt and no uv to provide it')

    def test_services_mqtt_garbled_result(self):
        # A broker that answers its /result topics with an HTML error page
        # instead of JSON (a gateway serving its error page, say): the two
        # mqtt checks that read a result must fail with a line, not a
        # traceback — json.loads on a non-JSON payload used to raise and kill
        # the run. The device answers HTML_PAGE on every route it reads except
        # the ones the waits need (/sys/mqtt/status, /led): an all-HTML run
        # would wait out ~100 s of script timeouts and fail the slowdown gate.
        python = self.paho_python()

        def on_state(state):
            s.routes['/led'] = (200, 'application/json', json.dumps(state).encode())

        broker = MqttBroker(on_state=on_state)

        def on_write(path, method, body):
            if path == '/led/brightness':
                broker.set_brightness(body)
            elif path == '/sys/mqtt/prefix':
                broker.set_prefix(json.loads(body))
            elif path == '/sys/restart':
                broker.restart()

        s = Server({'/sys/auth/open': (200, 'application/json', b'true'),
                    '/sys/mqtt/status': (200, 'application/json', b'{"connected": true}'),
                    '/led': (200, 'application/json', json.dumps(broker.state).encode())},
                   default=HTML_PAGE, on_write=on_write)
        try:
            rc, out = self.run_script('e2e_services.py', s.url, '--only', 'mqtt',
                                      '--broker', f'127.0.0.1:{broker.port}',
                                      prefix=python)
        finally:
            broker.stop()
            s.stop()
        self.assert_clean_failure(rc, out)
        for name in ('mqtt_command_result', 'mqtt_command_user_access'):
            self.assertIn(f'FAIL {name}', out)
            self.assertNotIn(f'PASS {name}', out)
        self.assertIn('DONE pass=16 fail=3', out)

    def test_services_mqtt_led_restored(self):
        # e2e_services' mqtt command cases leave /led at test values (set
        # brightness 77 over HTTP, then 42 and on=false by MQTT command,
        # e2e_services.py:183-195) and never restore them; /led is persisted
        # (examples/idf/full/main/main.cpp:84-85), so the values survive reboot
        # and reflash (verified on gledopto-c: GET /led {"on":false,
        # "brightness":42}). Scenario, copied from test_services_mqtt_garbled_result:
        # run `e2e_services.py --only mqtt --broker` against the MqttBroker and
        # Server fakes, /led served from one dict the commands dirty (the fake
        # broker's state ends at {'on': False, 'brightness': 42}); done when,
        # after the run, GET /led on the fake device equals its pre-run value
        # {'on': True, 'brightness': 128}.
        # The fake broker answers every /result with an HTML page, so some
        # checks FAIL by design (as in test_services_mqtt_garbled_result):
        # what this case pins is that the run still puts /led back before it
        # ends, the way mqtt_end puts the MQTT settings back.
        python = self.paho_python()
        initial = {'on': True, 'brightness': 128}  # broker.state's start; no command case writes it
        led = dict(initial)

        def serve():
            s.routes['/led'] = (200, 'application/json', json.dumps(led).encode())

        def on_state(state):
            led.update(state)
            serve()

        broker = MqttBroker(on_state=on_state)

        def on_write(path, method, body):
            if path == '/led':
                led.update(json.loads(body))  # the device applying a write
                serve()
            elif path == '/led/brightness':
                broker.set_brightness(body)
            elif path == '/sys/mqtt/prefix':
                broker.set_prefix(json.loads(body))
            elif path == '/sys/restart':
                broker.restart()

        s = Server({'/sys/auth/open': (200, 'application/json', b'true'),
                    '/sys/mqtt/status': (200, 'application/json', b'{"connected": true}'),
                    '/led': (200, 'application/json', json.dumps(led).encode())},
                   default=HTML_PAGE, on_write=on_write)
        try:
            rc, out = self.run_script('e2e_services.py', s.url, '--only', 'mqtt',
                                      '--broker', f'127.0.0.1:{broker.port}',
                                      prefix=python)
            final = e2e_http.Device(s.url).value('/led')
        finally:
            broker.stop()
            s.stop()
        self.assertNotIn('Traceback', out)
        # The command cases ran: the fake broker's view of the LED ended at
        # the test values, so the check below is not vacuous.
        self.assertEqual(broker.state, {'on': False, 'brightness': 42}, broker.state)
        # The run left the board as it found it: GET /led is the pre-run value.
        self.assertEqual(final, initial)


class MqttCleanup(unittest.TestCase):
    """mqtt_begin/mqtt_end against a fake device: the test broker only runs
    during the check, so a run must leave MQTT off unless it found settings
    that point somewhere else."""

    URI = 'mqtt://127.0.0.1:1883'
    OURS = (URI,)

    def setUp(self):
        e2e_http.PASS = e2e_http.FAIL = 0
        self.out = io.StringIO()
        self.fakes = []

    def tearDown(self):
        for s in self.fakes:
            s.stop()

    def fake(self, **kw):
        s = MqttFake(**kw)
        self.fakes.append(s)
        return s

    def begin_end(self, s, extra=None, name='mqtt'):
        dev = e2e_http.Device(s.url)
        with contextlib.redirect_stdout(self.out):
            token = e2e_http.mqtt_begin(dev, self.URI, ours=self.OURS, extra=extra, name=name)
            e2e_http.mqtt_end(dev, token, name=name)

    def lines(self):
        return self.out.getvalue().splitlines()

    def test_already_pointed_at_broker_ends_off(self):
        # An interrupted run left it pointed at the test broker.
        s = self.fake(settings={'uri': self.URI, 'enabled': True, 'prefix': ''})
        self.begin_end(s)
        self.assertFalse(s.settings['enabled'], s.settings)
        self.assertEqual(e2e_http.FAIL, 0, self.lines())

    def test_failed_first_read_ends_off(self):
        # The first read fails: what it was before is unknown, so off.
        s = self.fake(settings={'uri': 'mqtt://elsewhere:1883', 'enabled': True}, read_ok=False)
        self.begin_end(s)
        self.assertFalse(s.settings['enabled'], s.settings)
        self.assertEqual(e2e_http.FAIL, 0, self.lines())

    def test_users_settings_are_put_back(self):
        found = {'uri': 'mqtt://mine.example:1883', 'enabled': True, 'prefix': 'home'}
        s = self.fake(settings=dict(found))
        self.begin_end(s)
        for k, v in found.items():
            self.assertEqual(s.settings.get(k), v, (k, s.settings))
        self.assertEqual(e2e_http.FAIL, 0, self.lines())

    def test_off_stays_off(self):
        # It was off: the run turned it on, so it goes back off.
        found = {'uri': 'mqtt://mine.example:1883', 'enabled': False}
        s = self.fake(settings=dict(found))
        self.begin_end(s)
        for k, v in found.items():
            self.assertEqual(s.settings.get(k), v, (k, s.settings))
        self.assertEqual(e2e_http.FAIL, 0, self.lines())

if __name__ == '__main__':
    unittest.main()
