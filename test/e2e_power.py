#!/usr/bin/env python3
"""End-to-end checks of Log, Sleep, Battery and Home Assistant discovery.

Usage:
  uv run --with paho-mqtt python test/e2e_power.py http://<ip> --broker <host>[:port]
      [--only log|discovery|sleep|battery] [--battery] [--user e2e --password e2e-pass]

The device runs examples/idf/full (Log, Sleep woken by GPIO 0, Mqtt with
Home Assistant discovery), built with -DBATTERY_GPIO=<n> for the battery
checks: they run when the device has /sys/battery, and --battery makes its
absence a failure. A --broker that doesn't answer an MQTT CONNECT skips the
discovery part with a line instead of failing it (the same probe hil uses).
The broker must accept anonymous clients (`uvx --from amqtt amqtt`); the
device is pointed at it for the log and discovery checks and its MQTT
settings are put back after - or left off when they were unreadable or an
interrupted run had already pointed the device here, since the broker is
gone between runs. The device sleeps once, for a few seconds.
"""
import argparse
import json
import os
import socket
import sys
import threading
import time
import urllib.request

import e2e_http as e2e
from e2e_http import check, field, mqtt_begin, mqtt_end


def _wait_scale():
    # E2E_WAIT_SCALE shortens the waits for host runs against fake devices
    # that never stream (test/e2e_power_test.py sets it to 0.1); a board run
    # leaves it unset, so the waits stay as written.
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


class Stream:
    """The device's streamed subscription to `path` (GET ?sub): its events."""

    def __init__(self, dev, path):
        self.events = []
        self.lock = threading.Lock()
        url = dev.base + '/api' + path + '?sub&changes=false&snapshot=false&interval=60000'
        req = urllib.request.Request(url, headers=dev.headers())
        try:
            self.resp = urllib.request.urlopen(req, timeout=30)
        except OSError as e:  # HTTPError and URLError too: no events, the checks fail
            self.resp = None
            e2e.failed('GET', path + '?sub', e2e.describe(e))
            return
        threading.Thread(target=self.read, daemon=True).start()

    def read(self):
        try:
            for line in self.resp:
                line = line.strip()
                if not line:
                    continue
                msg = json.loads(line)
                if msg.get('op') == 'event':
                    with self.lock:
                        self.events.append(msg.get('body'))
        except (OSError, ValueError, AttributeError):  # closed under it
            pass

    def take(self):
        with self.lock:
            out, self.events = self.events, []
        return out

    def close(self):
        try:
            if self.resp:
                self.resp.close()
        except OSError:
            pass


class Broker:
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
            self.messages.append((msg.topic, msg.payload.decode(errors='replace'), time.time()))

    def subscribe(self, topic):
        self.client.subscribe(topic, qos=1)

    def publish(self, topic, payload):
        self.client.publish(topic, payload, qos=1)

    def last(self, topic, since=0):
        with self.lock:
            for t, p, at in reversed(self.messages):
                if t == topic and at >= since:
                    return p
        return None

    def wait(self, topic, payload=None, since=0, timeout=10.0):
        return wait_for(lambda: (lambda v: v if v is not None and (payload is None or v == payload) else None)(
            self.last(topic, since)), timeout)


# ---- Log -------------------------------------------------------------------

def test_log(dev):
    log = dev.value('/sys/log')
    check('log_level', field(log, 'level') in ('error', 'warn', 'info', 'debug', 'verbose'), log)
    status, recent = dev.request('GET', '/sys/log/recent')
    check('log_recent_download', status == 200 and isinstance(recent, str) and '\n' in recent, (status, recent))
    check('log_recent_without_colours', isinstance(recent, str) and '\x1b' not in recent, repr(recent)[:200])
    first = recent.splitlines()[0] if isinstance(recent, str) and recent else ''
    check('log_recent_lines', first[:3] in ('E (', 'W (', 'I (', 'D (', 'V ('), first)

    # Above what the build keeps: refused (the example logs warnings).
    if field(log, 'level') == 'warn':
        check('log_level_above_build_refused', dev.set_value('/sys/log/level', 'verbose') == 422)
    check('log_level_set', dev.set_value('/sys/log/level', 'error') == 200 and dev.value('/sys/log/level') == 'error')
    check('log_level_back', dev.set_value('/sys/log/level', field(log, 'level') or 'warn') == 200)

    # Lines as events: an MQTT broker that can't be resolved logs errors.
    # The switch and the put-back go through mqtt_begin/mqtt_end, like
    # discovery's: unreadable settings, or a run left pointing here, mean
    # off at the end; found uri, enabled and prefix come back.
    s = Stream(dev, '/sys/log')
    sleep(0.5)
    token = mqtt_begin(dev, 'mqtt://nowhere.invalid:1883',
                       ours=('mqtt://nowhere.invalid:1883', 'mqtt://nowhere.invalid'), name='log')
    got = wait_for(lambda: [e for e in s.take() if isinstance(e, str)] or None, timeout=20)
    check('log_lines_as_events', got and any('mqtt' in e.lower() or 'tls' in e.lower() for e in got), got)
    first = got[0] if got else None
    check('log_event_shape', first is not None and first[:3] in ('E (', 'W (', 'I (') and not first.endswith('\n'),
          first)
    s.close()
    mqtt_end(dev, token, name='log')
    dropped = dev.value('/sys/log/dropped')
    check('log_nothing_dropped', dropped == 0, dropped)  # None (no /sys/log, or no answer) fails


# ---- Home Assistant discovery ----------------------------------------------

def test_discovery(dev, host, port):
    hostname = dev.value('/sys/network/host') or dev.value('/sys/network/hostname')
    mac = (dev.value('/sys/status/mac') or '').replace(':', '')  # the device's identifier: the MAC's hex, no separators
    b = Broker(host, port)
    b.subscribe('homeassistant/#')
    pre = f'tesser/{hostname}'
    b.subscribe(pre + '/#')
    mac_ip = socket.gethostbyname(host) if not host[0].isdigit() else host
    uri = f'mqtt://{mac_ip}:{port}'
    t = time.time()
    token = mqtt_begin(dev, uri, ours=(uri, f'mqtt://{host}:{port}', f'mqtt://{host}'),
                       extra={'homeAssistant': True}, name='discovery')
    st = wait_for(lambda: (lambda v: v if field(v, 'connected') else None)(dev.value('/sys/mqtt/status')), 20)
    check('discovery_connected', field(st, 'connected'), st)

    def config(component, oid):
        raw = b.wait(f'homeassistant/{component}/{hostname}/{oid}/config', since=t, timeout=15)
        try:
            v = json.loads(raw) if raw else None
        except ValueError:
            return None
        return v if isinstance(v, dict) else None

    sw = config('switch', 'led_on')
    check('discovery_switch', field(sw, 'command_topic') == pre + '/led/on/set' and
          field(sw, 'state_topic') == pre + '/led/on' and field(sw, 'payload_on') == 'true', sw)
    sw_device = field(sw, 'device')
    check('discovery_device', isinstance(sw_device, dict) and sw_device.get('identifiers') == [mac] and
          str(sw_device.get('configuration_url', '')).startswith('http://'), sw and sw_device)
    num = config('number', 'led_brightness')
    check('discovery_number', field(num, 'min') == 0 and field(num, 'max') == 255 and field(num, 'step') == 5, num)
    heap = config('sensor', 'sys_status_heap')
    check('discovery_sensor', field(heap, 'unit_of_measurement') == 'B' and
          field(heap, 'entity_category') == 'diagnostic', heap)
    state = config('sensor', 'sys_status_state')
    check('discovery_enum_sensor', field(state, 'device_class') == 'enum' and
          'online' in (field(state, 'options') or []), state)
    count = field(dev.value('/sys/mqtt/status'), 'entities')
    check('discovery_entities', isinstance(count, int) and count >= 10, count)
    check('discovery_nothing_dropped', field(dev.value('/sys/mqtt/status'), 'dropped') == 0,
          dev.value('/sys/mqtt/status'))

    # Home Assistant switches the LED as it would: "true" on the command topic.
    t2 = time.time()
    b.publish(pre + '/led/on/set', 'true')
    check('discovery_command', wait_for(lambda: field(dev.value('/led'), 'on') is True, 5), dev.value('/led'))
    check('discovery_state_back', b.wait(pre + '/led/on', 'true', since=t2) == 'true', b.last(pre + '/led/on'))
    t3 = time.time()
    b.publish(pre + '/led/brightness/set', '100')  # what the config's command_template makes of 100.0
    check('discovery_number_command', wait_for(lambda: field(dev.value('/led'), 'brightness') == 100, 5),
          (dev.value('/led'), b.last(pre + '/led/brightness/result', since=t3)))

    # Off: every config emptied, which removes the entities.
    t4 = time.time()
    dev.set_value('/sys/mqtt/homeAssistant', False)
    check('discovery_removed', b.wait(f'homeassistant/switch/{hostname}/led_on/config', '', since=t4) == '',
          b.last(f'homeassistant/switch/{hostname}/led_on/config', since=t4))
    check('discovery_entities_zero', wait_for(lambda: field(dev.value('/sys/mqtt/status'), 'entities') == 0),
          dev.value('/sys/mqtt/status'))
    mqtt_end(dev, token, name='discovery')
    b.client.loop_stop()


# ---- Sleep -----------------------------------------------------------------

def test_sleep(dev):
    sl = dev.value('/sys/sleep')
    check('sleep_tree', sl and 'wakePin' in sl and 'wakeCause' in sl, sl)
    pin = field(sl, 'wakePin') or 0
    dev.set_value('/sys/sleep/wakePin', -1)
    check('sleep_needs_a_wake', dev.set('/sys/sleep/sleep', 0) == 422)
    check('sleep_bad_pin', dev.set_value('/sys/sleep/wakePin', 6) == 422)  # flash pins can't wake it
    dev.set_value('/sys/sleep/wakePin', pin)
    dev.set_value('/led/on', True)
    sleep(2.5)  # saved
    t = time.time()
    accepted = dev.set('/sys/sleep/sleep', 8) == 200
    check('sleep_accepted', accepted)
    # Only meaningful if it actually slept: an unreachable (or missing) uptime
    # passes at once, and the wait_for timeout below inflates took into a pass.
    gone = wait_for(lambda: dev.value('/sys/status/uptime') is None, 5) if accepted else False
    check('sleep_unreachable', accepted and gone, gone)
    asleep = time.time() - t
    # Back only after it went away: a device that never slept is "back" at
    # once, and a dead one would cost the whole wait for nothing.
    back = wait_for(lambda: dev.value('/sys/status'), 90, step=1) if gone else None
    took = time.time() - t
    check('sleep_back', back is not None, f'after {took:.0f} s')
    print(f'      asleep after {asleep:.1f} s, back after {took:.0f} s, uptime {field(back, "uptime")} s')
    check('sleep_reset_reason', field(back, 'resetReason') == 'deep-sleep', back)
    check('sleep_woken_by_timer', dev.value('/sys/sleep/wakeCause') == 'timer', dev.value('/sys/sleep/wakeCause'))
    # From the request to the boot: `took` alone counts the boot and the
    # network too (33 s for a chip that woke after 3 s, 2026-11-27).
    uptime = field(back, 'uptime')
    slept = took - uptime if isinstance(uptime, (int, float)) else None
    check('sleep_long_enough', slept is not None and slept >= 8, (took, uptime))
    check('sleep_parked_the_led', field(dev.value('/led'), 'on') is False, dev.value('/led'))

    # Woken by the pin: a devkit's BOOT button (GPIO 0) has a pull-up, so
    # waking on high wakes it at once.
    if pin == 0 and sl:
        dev.set_value('/sys/sleep/wakeLevel', 'high')
        t = time.time()
        check('sleep_until_pin', dev.set('/sys/sleep/sleep', 0) == 200)
        gone = wait_for(lambda: dev.value('/sys/status/uptime') is None, 5)
        back = wait_for(lambda: dev.value('/sys/status'), 90, step=1) if gone else None
        print(f'      back after {time.time() - t:.0f} s')
        check('sleep_woken_by_pin', field(back, 'resetReason') == 'deep-sleep' and
              dev.value('/sys/sleep/wakeCause') == 'pin', (back, dev.value('/sys/sleep/wakeCause')))
        dev.set_value('/sys/sleep/wakeLevel', 'low')


# ---- Battery ---------------------------------------------------------------

def test_battery(dev):
    bat = dev.value('/sys/battery')
    check('battery_tree', bat and 'soc' in bat and 'voltage' in bat, bat)
    soc, voltage = field(bat, 'soc'), field(bat, 'voltage')
    check('battery_soc_range', isinstance(soc, (int, float)) and 0 <= soc <= 100, bat)
    check('battery_voltage', isinstance(voltage, (int, float)) and voltage >= 0, bat)
    samples = []
    for _ in range(5):
        sleep(1.1)
        v = dev.value('/sys/battery/voltage')
        if v is not None:
            samples.append(v)
    check('battery_sampled', len(samples) == 5, samples)
    print(f'      voltage samples: {samples}')


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('base')
    ap.add_argument('--broker', default=None)
    ap.add_argument('--only', choices=['log', 'discovery', 'sleep', 'battery'])
    ap.add_argument('--battery', action='store_true', help='the build has a battery pin: fail without /sys/battery')
    ap.add_argument('--user')
    ap.add_argument('--password')
    args = ap.parse_args()
    dev = e2e.Device(args.base)
    if args.user:
        status, body = dev.request('POST', '/sys/auth/login', {'name': args.user, 'password': args.password})
        if status != 200:
            check('sign-in', False, (status, body))
            sys.exit(1)
        dev.token = body if isinstance(body, str) else body.get('token')
    if not dev.value('/sys/status'):
        check('device answers', False, f'no device at {args.base}')
        sys.exit(1)
    if args.only in (None, 'log'):
        test_log(dev)
    if args.only in (None, 'discovery'):
        if args.broker:
            ok, why = e2e.broker_reachable(args.broker)
            if not ok:
                # Without a CONNACK paho would sit in its reconnect loop and
                # fail every check: skip the part instead.
                print(f'SKIP mqtt: broker {args.broker} unreachable ({why})')
            else:
                host, _, port = args.broker.partition(':')
                test_discovery(dev, host, int(port or 1883))
        else:
            print('SKIP discovery: no --broker')
    if args.only == 'battery' or (args.only is None and (args.battery or dev.value('/sys/battery'))):
        test_battery(dev)
    elif args.only is None:
        print('SKIP battery: no /sys/battery (build with -DBATTERY_GPIO=<n>)')
    if args.only in (None, 'sleep'):
        test_sleep(dev)
    print(f'DONE pass={e2e.PASS} fail={e2e.FAIL}')
    sys.exit(1 if e2e.FAIL else 0)


if __name__ == '__main__':
    main()
