#!/usr/bin/env python3
"""End-to-end checks of TesserKIT's UDP service (/sys/udp) between devices.

Usage:
  python3 test/e2e_udp.py http://<a> http://<b> [http://<c> ...]

Each device runs examples/idf/full (its LED at /led, the blink sequence,
UdpApi on port 8484), all on one LAN: Wi-Fi, Ethernet or both. The devices
are open (no admin account). Each one in turn broadcasts writes to the
others with /sys/udp/send, and writes to one of them; the first one reads
the others through /peers. The LEDs are left off.
"""
import json
import os
import sys
import time

import e2e_http as e2e
from e2e_http import check


def _wait_scale():
    # E2E_WAIT_SCALE shortens the waits for host runs against fake devices
    # that never answer (test/e2e_udp_test.py sets it to 0.1); a board run
    # leaves it unset, so the waits stay as written.
    try:
        return float(os.environ.get('E2E_WAIT_SCALE', '1.0'))
    except ValueError:
        return 1.0


class Device(e2e.Device):
    def __init__(self, base):
        super().__init__(base)
        self.name = None

    def send(self, path, value, to=''):
        return self.request('POST', '/sys/udp/send', {'path': path, 'value': json.dumps(value), 'to': to})


def wait_for(fn, timeout=5.0, step=0.05):
    end = time.time() + timeout * _wait_scale()
    while time.time() < end:
        v = fn()
        if v:
            return v
        time.sleep(step)
    return fn()


def _dict(v):
    """v when it is a dict from the device, else {}: a failed read (None) or
    a garbled one (an HTML page comes back as a string) fails the check that
    used it, instead of raising."""
    return v if isinstance(v, dict) else {}


def read_led(dev, timeout=0.25):
    """The device's /led in one retried read: a failed poll (None) is not a
    state, so the check that uses it can't be contradicted by its own detail
    (a board's HTTP server occasionally closes a reply; the next read shows
    the LED as it really is)."""
    end = time.time() + timeout * _wait_scale()
    v = dev.value('/led')
    while not isinstance(v, dict) and time.time() < end:
        time.sleep(0.05)
        v = dev.value('/led')
    return v


def read_name(dev, timeout=1.0):
    """The device's /sys/network/host, else its hostname setting, in retried
    reads: a board's hostname in use is never empty (device.h: it ends in the
    label made one with the MAC's end), so an empty answer is a failed read,
    not a state. Soak 2026-11-29-2018 run 17: a board's host route answered
    an empty body once, the name fell to the empty hostname setting, and its
    broadcasts were recorded under an empty sender. A board whose reply stays
    empty for the whole window (2026-12-14's gledopto-d; board-side under
    backlog sys-network-host-empty-reply) gets the empty value back: the
    checks that need a name leave that board out and name it by the URL's
    host instead (main)."""
    end = time.time() + timeout * _wait_scale()
    while True:
        v = dev.value('/sys/network/host') or dev.value('/sys/network/hostname')
        if (isinstance(v, str) and v) or time.time() >= end:
            return v
        time.sleep(0.05)


def preset(dev, want):
    """dev's LED set to `want` and read back. The reply of a set only says it
    was sent: a device that restarts after answering (its /led/on isn't
    persisted) leaves the LED stale, and an unchecked pre-set would let
    broadcast_applied pass on that state even though the broadcast never
    reached the device."""
    dev.set('/led/on', want)
    return read_led(dev)


def main():
    if '--help' in sys.argv[1:]:
        print(__doc__)
        sys.exit(0)
    if len(sys.argv) < 3:
        sys.exit(__doc__)
    devs = [Device(u) for u in sys.argv[1:]]
    for d in devs:
        d.name = read_name(d)
        # A board whose name could not be read (its /sys/network/host reply
        # stays empty for the whole window) still takes part in every check
        # that does not need its name; the URL's host stands in for the
        # label/MAC suffix in check names, so no check is named "" or None.
        d.label = d.name or d.host
        st = d.value('/sys/udp/status')
        if st is None and d.name:
            # The device answered its name but not its status: soak run 14's
            # board was dead to one read and answered the next run — wait a
            # few seconds for it instead of ending the run with 0 broadcast
            # checks. A device whose name didn't answer is down: exit at once
            # (2026-11-27's stop, kept for the dead).
            st = wait_for(lambda: d.value('/sys/udp/status'), 5)
        check(f'running_{d.label}', _dict(st).get('running'), st)
        # The call-table fields on a running device: `calls`, `callsFull` and
        # `callsPeak` present as integers over HTTP, as UdpApi::describe
        # registers them (src/tesserkit/udp_api.cpp:160-180); the `advanced`
        # marking is a UI concern, not an HTTP one. `type(...) is int`, not
        # isinstance: JSON `true` parses to a bool, which is an int subclass
        # but is not a call count.
        st_dict = _dict(st)
        check(f'udp_status_call_table_{d.label}',
              all(type(st_dict.get(name)) is int for name in ('calls', 'callsFull', 'callsPeak')), st)
        # Failures before this run (a peer restarted by another test) don't count.
        d.failed_before = _dict(st).get('failed', 0)
        d.answered = isinstance(st, dict)
    # A device that doesn't answer (or has no UDP) can't take part: every
    # check below would only wait out its timeouts.
    if not all(d.answered for d in devs):
        print(f'DONE pass={e2e.PASS} fail={e2e.FAIL}')
        sys.exit(1)

    # Every device shows the others under /peers (by UDP, or NowTP first).
    # A board whose name could not be read cannot be looked for under /peers
    # (its entries are keyed by hostname), so it is left out of `others`:
    # the others' checks demand only the named boards and stay passable,
    # instead of waiting out 30 s for a peer named "" (2026-12-14's run:
    # peers_test1, peers_tesserkit-bde4).
    for d in devs:
        others = [o.name for o in devs if o is not d and o.name]
        peers = wait_for(lambda: (lambda p: p if p and all(n in p for n in others) else None)(
            d.value('/peers?depth=1')), 30, step=1)
        check(f'peers_{d.label}', peers and all(n in peers for n in others), peers)

    # Through /peers, the first device reads each other one's state.
    a = devs[0]
    for o in devs[1:]:
        if not o.name:
            # The path is built from the peer's hostname; a board whose name
            # could not be read has none to build it with, and the check
            # would only wait out its 10 s (2026-12-14's
            # read_through_peers_None_test1).
            print(f'      read_through_peers_{a.label}_{o.label}: skipped, '
                  f"{o.label}'s name did not answer")
            continue
        t = time.time()
        state = wait_for(lambda: a.value(f'/peers/{o.name}/sys/status/state'), 10, step=0.5)
        check(f'read_through_peers_{a.label}_{o.name}', state == 'online', state)
        print(f'      {(time.time() - t) * 1000:.0f} ms')

    # Broadcasts: each device in turn switches the others' LEDs, not its own.
    for d in devs:
        others = [o for o in devs if o is not d]
        for lit in (True, False):
            led = preset(d, not lit)
            check(f'preset_{d.label}_{not lit}', _dict(led).get('on') is not lit, led)
            for o in others:
                led = preset(o, not lit)
                check(f'preset_{o.label}_{not lit}', _dict(led).get('on') is not lit, led)
            t = time.time()
            status, body = d.send('/led/on', lit)
            check(f'broadcast_sent_{d.label}_{lit}', status == 200, (status, body))
            got = wait_for(lambda: all(_dict(o.value('/led')).get('on') is lit for o in others), 5)
            took = time.time() - t
            check(f'broadcast_applied_{d.label}_{lit}', got, [(o.label, o.value('/led')) for o in others])
            led = read_led(d)
            check(f'broadcast_not_self_{d.label}_{lit}', _dict(led).get('on') is (not lit), led)
            print(f'      every other LED {"on" if lit else "off"} within {took * 1000:.0f} ms (HTTP polling)')

    # One node: the write's reply comes back.
    b = devs[1]
    status, body = a.send('/led/brightness', 77, to=b.host)
    check('unicast_reply', status == 200 and body == 77, (status, body))
    led = read_led(b)
    check('unicast_applied', _dict(led).get('brightness') == 77, led)
    status, body = a.send('/nope', 1, to=b.host)
    check('unicast_error', status == 404 and body and body.get('error') == 'not_found', (status, body))
    status, body = a.send('/led/on', True, to='not-an-address')
    check('bad_address', status == 422, (status, body))

    # A sequence started on every other node at once, then stopped.
    status, _ = a.send('/sequencer/play', 'on')
    running = wait_for(lambda: all(_dict(o.value('/sequencer/status')).get('running') for o in devs[1:]), 5)
    check('sequence_started_everywhere', running,
          [(o.label, _dict(o.value('/sequencer/status')).get('running')) for o in devs[1:]])
    a.send('/sequencer/stop', None)
    stopped = wait_for(lambda: all(not _dict(o.value('/sequencer/status')).get('running') for o in devs[1:]), 5)
    check('sequence_stopped_everywhere', stopped)

    for d in devs:
        d.set('/led/on', False)
        # The same transient as the start read: a dropped /sys/udp/status read
        # made _dict(st).get('failed') None and false-FAILed nothing_failed
        # even when the counter never moved. Every device's name answered by
        # now, so the wait is unconditional; a device that died mid-run costs
        # the bounded 5 s.
        st = wait_for(lambda: d.value('/sys/udp/status'), 5)
        check(f'nothing_failed_{d.label}', _dict(st).get('failed') == d.failed_before, st)
    print(f'DONE pass={e2e.PASS} fail={e2e.FAIL}')
    sys.exit(1 if e2e.FAIL else 0)


if __name__ == '__main__':
    main()
