#!/usr/bin/env python3
"""End-to-end checks of TesserKIT's ArtNet and Mqtt services on a device.

Usage:
  uv run --with paho-mqtt python test/e2e_services.py http://<ip> [--broker <host>[:port]] [--only artnet|mqtt]
      [--user e2e --password e2e-pass]

The device runs examples/idf/full (or examples/idf/minimal built with
-DWITH_ARTNET=1 -DWITH_MQTT=1): Art-Net universe 0, channel 1 mapped to
/led/brightness and channel 2 gating /led/on; Mqtt publishing /led and
taking commands. Without --broker only the Art-Net checks run; a --broker
that doesn't answer an MQTT CONNECT skips the MQTT part with a line instead
of failing it (the same probe hil uses). The broker must accept anonymous
clients (for instance `uvx --from amqtt amqtt`) and be
reachable at the same address from this machine and from the device: a
device not already connected to it (MQTT_URI in the example's secrets.h) is
pointed at it, and its MQTT settings are put back after - or left off when
they were unreadable or an interrupted run had already pointed the device
here, since the broker is gone between runs. The LED's values are captured
before the Art-Net and MQTT command cases and put back after them: /led is
persisted, so they would survive the run. The device restarts once. A
device with an admin account (as test/e2e_device.py leaves it) is signed in
to with --user and --password.
"""
import argparse
import os
import socket
import struct
import sys
import threading
import time

import e2e_http as e2e
from e2e_http import check, field, json_field, mqtt_begin, mqtt_end


def _wait_scale():
    # E2E_WAIT_SCALE shortens the waits for host runs against fake devices
    # that never answer (test/e2e_services_test.py sets it to 0.1); a board
    # run leaves it unset, so the waits stay as written.
    try:
        return float(os.environ.get('E2E_WAIT_SCALE', '1.0'))
    except ValueError:
        return 1.0


def wait_for(fn, timeout=5.0, step=0.1):
    end = time.time() + timeout * _wait_scale()
    while time.time() < end:
        v = fn()
        if v:
            return v
        time.sleep(step)
    return fn()


def sleep(seconds):
    time.sleep(seconds * _wait_scale())


# ---- Art-Net ---------------------------------------------------------------

def art_dmx(universe, channels, sequence=1):
    data = bytes(channels) + (b'\0' if len(channels) % 2 else b'')
    return (b'Art-Net\0' + struct.pack('<H', 0x5000) + struct.pack('>H', 14) +
            bytes([sequence, 0]) + struct.pack('<H', universe) + struct.pack('>H', len(data)) + data)


def art_poll():
    return b'Art-Net\0' + struct.pack('<H', 0x2000) + struct.pack('>H', 14) + bytes([0, 0])


def test_artnet(dev):
    sock = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    sock.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
    try:
        sock.bind(('', 6454))  # replies come to the Art-Net port
    except OSError as e:
        # Another program holds the port (TouchDesigner, QLC+, any Art-Net
        # tool). SO_REUSEADDR is already set, but it only lets this bind
        # coexist with a holder that set it too (measured 2026-12-07: against
        # a plain holder the bind fails), so report the port and the reason
        # and let the run go on with its other checks instead of dying with
        # a traceback.
        check('artnet_port_busy', False, f'UDP 6454 is in use: {e}')
        sock.close()
        return
    sock.settimeout(2)
    target = (dev.host, 6454)
    # The DMX cases below leave /led at test values (brightness 80, on), and
    # /led is persisted: capture it before the first send and put it back in
    # the teardown, the way test_mqtt does, so a --only artnet run leaves the
    # board as it found it.
    led_before = dev.value('/led')
    try:
        raw = dev.value('/sys/artnet/status/packets')
        before = raw if isinstance(raw, (int, float)) else 0

        # One frame is one datagram, and the bench Wi-Fi loses some in bursts
        # (the losses that failed artnet_stream_last_value on 2026-12-15 and in
        # the 11-28 and 12-08 runs): waiting once reads a lost frame as a wrong
        # value. Re-send it inside the 5 s window instead, its sequence counting
        # on as a console's does (the device counts a repeated one as a sequence
        # error), stopping as soon as /led shows it; a genuinely wrong value
        # still fails, the re-send carrying the same frame.
        seq = 1

        def send_until(channels, shown):
            nonlocal seq
            led = None
            end = time.time() + 5.0 * _wait_scale()
            while time.time() < end and led is None:
                sock.sendto(art_dmx(0, channels, sequence=seq), target)
                sleep(0.025)
                seq = seq % 255 + 1
                led = (lambda v: v if shown(v) else None)(dev.value('/led'))
            return led

        led = send_until([100, 200], lambda v: field(v, 'brightness') == 100)
        check('artnet_channel_to_brightness', field(led, 'brightness') == 100, led)
        check('artnet_gate_on', field(led, 'on') is True, led)

        led = send_until([37, 10], lambda v: v and not field(v, 'on'))
        check('artnet_gate_off', field(led, 'on') is False and field(led, 'brightness') == 37, led)

        sock.sendto(art_dmx(5, [250, 250]), target)  # another universe
        sleep(0.5)
        led = dev.value('/led')
        check('artnet_other_universe_ignored', field(led, 'brightness') == 37, led)
        st = dev.value('/sys/artnet/status')
        pkts, uni, age = field(st, 'packets'), field(st, 'universe'), field(st, 'age')
        check('artnet_status', isinstance(pkts, (int, float)) and pkts >= before + 3 and uni == 5
              and isinstance(age, (int, float)) and age >= 0, st)

        # A stream at 40 frames a second, as a console sends.
        t0 = time.time()
        for i in range(80):
            sock.sendto(art_dmx(0, [i + 1, 255], sequence=i % 255 + 1), target)
            sleep(0.025)
        rate = 80 / (time.time() - t0)
        # A console keeps streaming while the value is waited for, so a datagram
        # lost on the way is re-sent by the next frame: a console never stops.
        # Waiting once for the last frame read one loss as a wrong brightness
        # (the 2026-12-15 gledopto-c run and the 11-28 and 12-08 nightlies
        # failed this check that way). Keep the last frame going inside the
        # window, its sequence counting on as a console's does: the device
        # counts a repeated one as a sequence error.
        led = None
        end = time.time() + 5.0 * _wait_scale()
        k = 0
        while time.time() < end and led is None:
            sock.sendto(art_dmx(0, [80, 255], sequence=(80 + k) % 255 + 1), target)
            sleep(0.025)
            k += 1
            led = (lambda v: v if field(v, 'brightness') == 80 else None)(dev.value('/led'))
        check('artnet_stream_last_value', field(led, 'brightness') == 80 and field(led, 'on'), led)
        print(f'     ({rate:.0f} frames/s sent)')

        # A console polls again when a reply goes missing: one lost datagram is
        # the link, not the device (the bench Wi-Fi loses some in bursts: the
        # 2026-12-15 soak missed 14 of 2256 polls, each within a ping loss).
        # Poll every second inside the window; the checks below stay on the
        # reply itself. The wait stops at the next Poll, not the window's end:
        # a wait that ran to the end would eat the whole (scaled) window and
        # the re-send would never happen.
        reply = None
        end = time.time() + 3 * _wait_scale()
        next_poll = 0.0
        while time.time() < end:
            now = time.time()
            if now >= next_poll:
                sock.sendto(art_poll(), target)
                next_poll = now + 1.0 * _wait_scale()
            sock.settimeout(max(0.05, min(0.5, end - now, next_poll - now)))
            try:
                data, addr = sock.recvfrom(1024)
            except socket.timeout:
                continue
            if addr[0] == dev.host and data[8:10] == struct.pack('<H', 0x2100):
                reply = data
                break
        if check('artnet_poll_reply', reply is not None and len(reply) == 239,
                 'no PollReply within 3 s' if reply is None else len(reply)):
            ip = '.'.join(str(b) for b in reply[10:14])
            short = reply[26:44].split(b'\0')[0].decode()
            long_ = reply[44:108].split(b'\0')[0].decode()
            # The short name is the device's name (/sys/name, else its label and
            # MAC end), cut to 17 characters; the long one its hostname.
            name = dev.value('/sys/name') or ''
            host = dev.value('/sys/network/host') or dev.value('/sys/network/hostname')
            check('artnet_poll_reply_fields', ip == dev.host and short and (not name or short == name[:17]) and
                  long_ == host, (ip, short, long_, name, host))
    finally:
        # /led is persisted: put it back even when a check failed or the run
        # was interrupted, and say so when it could not be restored.
        check('artnet_led_restored', led_before is not None
              and dev.request('PATCH', '/led', led_before)[0] == 200, led_before)
        sock.close()


# ---- MQTT ------------------------------------------------------------------

class Broker:
    """A client of the broker, recording every message on the device's topics."""

    def __init__(self, host, port):
        import paho.mqtt.client as mqtt
        self.messages = []
        self.lock = threading.Lock()
        self.client = mqtt.Client(mqtt.CallbackAPIVersion.VERSION2)
        self.client.on_message = self.on_message
        self.client.connect(host, port)
        self.client.loop_start()

    def on_message(self, client, userdata, msg):
        with self.lock:
            self.messages.append((msg.topic, msg.payload.decode(errors='replace'), msg.retain, time.time()))

    def subscribe(self, topic):
        self.client.subscribe(topic, qos=1)

    def publish(self, topic, payload):
        self.client.publish(topic, payload, qos=1)

    def last(self, topic, since=0):
        with self.lock:
            for t, p, _, at in reversed(self.messages):
                if t == topic and at >= since:
                    return p
        return None

    def wait(self, topic, payload=None, since=0, timeout=5.0):
        return wait_for(lambda: (lambda v: v if v is not None and (payload is None or v == payload) else None)(
            self.last(topic, since)), timeout)


def test_mqtt(dev, host, port):
    hostname = dev.value('/sys/network/host') or dev.value('/sys/network/hostname')
    pre = f'tesser/{hostname}'
    # Pointed at the broker unless it already is (MQTT_URI); put back after,
    # or left off when it was unreadable or an interrupted run left it here.
    ip = socket.gethostbyname(host)
    uri = f'mqtt://{ip}:{port}'
    token = mqtt_begin(dev, uri, ours=(uri, f'mqtt://{host}:{port}', f'mqtt://{host}'))
    st = wait_for(lambda: (lambda v: v if field(v, 'connected') else None)(dev.value('/sys/mqtt/status')), 15)
    check('mqtt_connected', field(st, 'connected'), st)

    b = Broker(host, port)
    b.subscribe(pre + '/#')
    check('mqtt_online_retained', b.wait(pre + '/status', 'online') == 'online', b.last(pre + '/status'))
    led = dev.value('/led')
    check('mqtt_leaves_retained', b.wait(pre + '/led/brightness') == str(field(led, 'brightness')),
          (b.last(pre + '/led/brightness'), led))
    check('mqtt_status_published', b.wait(pre + '/sys/status/state') == '"online"', b.last(pre + '/sys/status/state'))

    # The command cases below leave the LED at test values, and /led is
    # persisted: the values survive a reboot and a reflash. Capture it here
    # and put it back in the teardown, the way mqtt_end puts the MQTT
    # settings back, so a --only mqtt run leaves the board as it found it.
    led_before = dev.value('/led')
    try:
        t = time.time()
        dev.set_value('/led/brightness', 77)
        check('mqtt_change_published', b.wait(pre + '/led/brightness', '77', since=t) == '77', b.last(pre + '/led/brightness'))

        t = time.time()
        b.publish(pre + '/led/brightness/set', '42')
        result = b.wait(pre + '/led/brightness/result', since=t)
        check('mqtt_command_result', result and json_field(result, 'status') == 'ok', result)
        check('mqtt_command_applied', wait_for(lambda: field(dev.value('/led'), 'brightness') == 42), dev.value('/led'))

        t = time.time()
        b.publish(pre + '/led/on/set', 'false')
        b.wait(pre + '/led/on/result', since=t)
        check('mqtt_command_boolean', field(dev.value('/led'), 'on') is False, dev.value('/led'))

        t = time.time()
        b.publish(pre + '/sys/mqtt/enabled/set', 'false')
        result = b.wait(pre + '/sys/mqtt/enabled/result', since=t)
        check('mqtt_command_user_access', result and json_field(result, 'status') == 'unauthorized', result)
        check('mqtt_still_enabled', dev.value('/sys/mqtt/enabled') is True)

        # New prefix: the session restarts, the old one says offline.
        t = time.time()
        b.subscribe('e2e/lamp/#')
        check('mqtt_prefix_set', dev.set_value('/sys/mqtt/prefix', 'e2e/lamp') == 200)
        check('mqtt_old_session_offline', b.wait(pre + '/status', 'offline', since=t, timeout=10) == 'offline',
              b.last(pre + '/status'))
        check('mqtt_new_prefix_online', b.wait('e2e/lamp/status', 'online', since=t, timeout=15) == 'online',
              b.last('e2e/lamp/status'))
        check('mqtt_new_prefix_leaves', b.wait('e2e/lamp/led/brightness', since=t) == '42', b.last('e2e/lamp/led/brightness'))
        dev.set_value('/sys/mqtt/prefix', '')
        check('mqtt_prefix_back', b.wait(pre + '/status', 'online', since=time.time(), timeout=15) == 'online')

        # A restart: the device comes back online. It reconnects with the same
        # client ID before the broker misses it, so whether the will shows in
        # between is the broker's choice (a session taken over).
        t = time.time()
        e2e.restart(dev)  # a FAIL line if it didn't
        sleep(5)
        check('mqtt_online_after_restart', b.wait(pre + '/status', 'online', since=t, timeout=60) == 'online',
              b.last(pre + '/status'))
        mqtt_end(dev, token)
    finally:
        # /led is persisted: put it back even when a check failed or the run
        # was interrupted, and say so when it could not be restored.
        check('mqtt_led_restored', led_before is not None
              and dev.request('PATCH', '/led', led_before)[0] == 200, led_before)
    b.client.loop_stop()


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('url')
    ap.add_argument('--broker', help='host[:port] of an anonymous MQTT broker; without it, MQTT is skipped')
    ap.add_argument('--only', choices=['artnet', 'mqtt'])
    ap.add_argument('--user', default='e2e')
    ap.add_argument('--password', default='e2e-pass')
    args = ap.parse_args()
    dev = e2e.Device(args.url)
    if dev.value('/sys/auth/open') is False:
        status, body = dev.request('POST', '/sys/auth/login', {'name': args.user, 'password': args.password})
        if not check('login', status == 200, body):
            sys.exit(1)
        dev.token = body['token']
    if args.only == 'mqtt' and not args.broker:
        sys.exit('--only mqtt needs --broker')
    if args.only in (None, 'artnet'):
        test_artnet(dev)
    if args.only in (None, 'mqtt'):
        if args.broker:
            ok, why = e2e.broker_reachable(args.broker)
            if not ok:
                # Without a CONNACK paho would sit in its reconnect loop and
                # fail every check: skip the part instead.
                print(f'SKIP mqtt: broker {args.broker} unreachable ({why})')
            else:
                host, _, port = args.broker.partition(':')
                test_mqtt(dev, host, int(port or 1883))
        else:
            print('SKIP mqtt: no --broker')
    print(f'DONE pass={e2e.PASS} fail={e2e.FAIL}')
    sys.exit(1 if e2e.FAIL else 0)


if __name__ == '__main__':
    main()
