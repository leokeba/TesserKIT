#!/usr/bin/env python3
"""The restart loop the card of 2026-12-14 (mdns-linklocal-over-wifi) asked
for, made durable: BOOT_S-second windows of per-second polling across BOOTS
restarts of a cabled board, to catch <hostname>.local answering over Wi-Fi
with a 169.254/16 (AutoIP) address -- against DESIGN.md 5.2 ("mDNS answers on
each interface with its own") -- or to show the bug gone.

It caught the bug on boot 3 of 50 (2026-12-14, gledopto-d, origin/main):
tesserkit-ce48.local answered 169.254.73.206, a stray AutoIP address the
cable held for a while, at t=12.4 s of the window (loop/result.json and
loop.log in that task's directory). The answer path that produced it is
espressif__mdns's: while any interface's PCB is in its duplicate state, an A
answer carries the other interface's address as a second record
(mdns_send.c's MDNS_TYPE_A branch, mdns_priv_pcb_set_duplicate in mdns_pcb.c).

Each boot: POST /api/sys/restart (auth is open on these boards; the e2e
scripts restart the same way), then the window: getent <hostname>.local every
second -- the card's polling, and what the catch depends on -- and the
Ethernet status over HTTP. The bench's Wi-Fi drops replies to some boards in
stretches (66% ping loss while the board answers): the status read gets one
short try per poll, and the uptime and the cable's record fall back to the
wired serial console (tk get --serial), which is deterministic.

Run it from inside a nightly task directory (its boards file says which
boards may be reached); tk checks the board's MAC before anything touches it.

    python test/mdns_boot_loop.py gledopto-d tesserkit-ce48 [--boots 50] [--window 100]

Writes mdns_boot_loop.log (one line per second, plus event lines) and
mdns_boot_loop_result.json in the working directory. Exit: 0 = every boot
done without a catch, 2 = a catch, 1 = the board was not reachable to start.
"""
import argparse
import json
import os
import subprocess
import sys
import time
import urllib.error
import urllib.request

LOG_NAME = "mdns_boot_loop.log"
RESULT_NAME = "mdns_boot_loop_result.json"


class Loop:
    def __init__(self, board, name, boots, window, base):
        self.board = board
        self.name = name            # <hostname>.local
        self.boots = boots
        self.window = window
        self.base = base            # None: derived from the first station answer
        self.log = open(LOG_NAME, "a", buffering=1)

    def say(self, line):
        self.log.write(line + "\n")

    def resolve(self):
        # getent, as the card says: the same nsswitch path the bench's mDNS
        # resolution goes through (avahi-daemon answers it here).
        try:
            p = subprocess.run(["getent", "hosts", self.name],
                               capture_output=True, text=True, timeout=4)
        except subprocess.TimeoutExpired:
            return None
        if p.returncode != 0 or not p.stdout.strip():
            return None
        return p.stdout.split()[0]

    @staticmethod
    def linklocal(ip):
        return bool(ip) and ip.startswith("169.254.")

    def http(self, path, method="GET", timeout=3, retry=True):
        """One GET/POST: (status, parsed-or-None). retry=True: up to three
        tries, following a moved lease; retry=False: one try, for the
        per-second poll, whose stall would break the cadence."""
        for _ in range(3 if retry else 1):
            if not self.base:
                return None, None
            try:
                req = urllib.request.Request(self.base + path, method=method)
                with urllib.request.urlopen(req, timeout=timeout) as r:
                    body = r.read().decode("utf-8", "replace")
                    try:
                        return r.status, json.loads(body)
                    except ValueError:
                        return r.status, body
            except (OSError, urllib.error.URLError):
                pass
            if retry:
                ip = self.resolve()
                if ip and not self.linklocal(ip) and self.base != "http://" + ip:
                    self.say(f"  base-change: {self.base} -> http://{ip} (the lease moved)")
                    self.base = "http://" + ip
        return None, None

    def tk_get(self, path):
        """A tree value over the serial console: deterministic when the
        bench's Wi-Fi drops HTTP replies. tk must run from a task directory;
        opening the port does not reset the board."""
        p = subprocess.run(["tk", "get", self.board, path, "--serial"],
                           capture_output=True, text=True, timeout=30, cwd=os.getcwd())
        if p.returncode != 0:
            return None
        try:
            return json.loads(p.stdout)
        except ValueError:
            return None

    def uptime_s(self):
        v = self.tk_get("/sys/status/uptime")
        return v if isinstance(v, int) else None

    def eth_status(self):
        """The cable's status: HTTP, falling back to the serial console."""
        status, st = self.http("/api/sys/network/ethernet/status", timeout=2, retry=False)
        if status == 200 and isinstance(st, dict):
            return st
        st = self.tk_get("/sys/network/ethernet/status")
        return st if isinstance(st, dict) else None

    def restart(self):
        """POST /api/sys/restart; a timeout after it usually means the board
        went down before answering. Verified 5 s later: a board still
        answering with a long uptime did not restart -- reset it over the
        serial port (tk checks the MAC; --reset resets the CH340 board)."""
        t = time.time()
        status, _ = self.http("/api/sys/restart", method="POST", timeout=10)
        how = "posted" if status == 200 else f"post-status={status}"
        time.sleep(5)  # it goes down 2 s after its reply
        up = self.uptime_s()
        if up is not None and up > 60:
            self.say(f"  restart did not take (uptime {up} s, {how}): serial reset")
            subprocess.run(["tk", "monitor", self.board, "--reset", "--seconds", "3"],
                           capture_output=True, text=True, timeout=60, cwd=os.getcwd())
            how += ", serial-reset"
        self.say(f"restart at t+{time.time() - t:.1f} s: {how}")
        return how

    def run(self):
        st_ip = self.resolve()
        if not st_ip or self.linklocal(st_ip):
            print(f"pre-flight: {self.name} does not resolve to a station address: {st_ip!r}",
                  file=sys.stderr)
            return 1
        if not self.base:
            self.base = "http://" + st_ip
        eth0 = self.eth_status()
        if not isinstance(eth0, dict):
            print("pre-flight: ethernet status unreadable (HTTP and serial)", file=sys.stderr)
            return 1
        self.say(f"pre-flight: station {st_ip}, cable {eth0.get('ip')} ({eth0.get('state')}), base {self.base}")
        if not self.linklocal(eth0.get("ip")):
            self.say(f"pre-flight: warning -- the cable is not link-local: {eth0.get('state')!r}")

        result = {"started": time.strftime("%Y-%m-%dT%H:%M:%S"), "board": self.board,
                  "name": self.name, "boots_requested": self.boots, "window_s": self.window,
                  "catches": [], "boots": []}
        boot = 0
        while boot < self.boots:
            boot += 1
            how = self.restart()
            t0 = time.time()
            answers = {}        # ip -> [first_s, last_s, count]
            cable_changes = []  # [s, ip] when the cable's address changed
            cable0 = None
            first_answer_s = None
            caught = None
            for s in range(1, self.window + 1):
                tw = time.time() - t0
                ip = self.resolve()
                # retry=False: a dropped reply must not stall the per-second cadence.
                _, st = self.http("/api/sys/network/ethernet/status", timeout=1.5, retry=False)
                cip = st.get("ip") if isinstance(st, dict) else None
                state = st.get("state") if isinstance(st, dict) else None
                if ip:
                    if ip not in answers:
                        answers[ip] = [tw, tw, 1]
                        if first_answer_s is None:
                            first_answer_s = tw
                    else:
                        answers[ip][1], answers[ip][2] = tw, answers[ip][2] + 1
                    if self.linklocal(ip):
                        # What the cable held at the catch, over the wired console.
                        st_catch = self.eth_status()
                        caught = {"boot": boot, "s": s, "answer": ip,
                                  "cable": (st_catch or {}).get("ip"),
                                  "cable_state": (st_catch or {}).get("state")}
                if cip and cip != cable0:
                    cable_changes.append([round(tw, 1), cip])
                    cable0 = cip
                self.say(f"boot={boot} t={tw:5.1f}s resolve={ip or '-'} cable={cip or '-'} state={state or '-'}")
                if caught:
                    self.say(f"CATCH boot={boot} at t={tw:.1f}s: {self.name} answered {ip} over Wi-Fi "
                             f"(the cable holds {caught['cable']}, {caught['cable_state']})")
                    break
                time.sleep(max(0.0, s - (time.time() - t0)))
            up_end = self.uptime_s()
            st_end = self.eth_status()  # serial fallback: the cable's record even if HTTP stayed down
            b = {"boot": boot, "restart": how, "first_answer_s": first_answer_s,
                 "answers": {k: [round(v[0], 1), round(v[1], 1), v[2]] for k, v in answers.items()},
                 "cable_changes": cable_changes, "uptime_end": up_end,
                 "cable_end": st_end.get("ip") if isinstance(st_end, dict) else None,
                 "cable_state_end": st_end.get("state") if isinstance(st_end, dict) else None}
            if caught:
                b["catch"] = caught
                result["catches"].append(caught)
            result["boots"].append(b)
            self.say(f"boot={boot} done: answers={ {k: v[2] for k, v in answers.items()} } "
                     f"cable_changes={cable_changes} uptime_end={up_end} restart={how}")
            if caught:
                break

        result["finished"] = time.strftime("%Y-%m-%dT%H:%M:%S")
        result["boots_done"] = len(result["boots"])
        with open(RESULT_NAME, "w") as f:
            json.dump(result, f, indent=1)
        print(f"boots_done={result['boots_done']}/{self.boots} catches={len(result['catches'])} "
              f"uptime_end={result['boots'][-1]['uptime_end'] if result['boots'] else None}")
        for c in result["catches"]:
            print(f"CATCH: {c}")
        return 2 if result["catches"] else 0


def main():
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[1])
    ap.add_argument("board", help="the board's name in the task's boards file (tk reaches it)")
    ap.add_argument("hostname", help="the board's hostname: <hostname>.local is polled")
    ap.add_argument("--boots", type=int, default=50, help="restarts to run (default 50)")
    ap.add_argument("--window", type=int, default=100, help="per-second polling seconds per boot (default 100)")
    ap.add_argument("--base", help="the station's HTTP base (default: derived from the resolution)")
    a = ap.parse_args()
    return Loop(a.board, a.hostname + ".local", a.boots, a.window, a.base).run()


if __name__ == "__main__":
    sys.exit(main())