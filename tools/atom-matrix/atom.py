#!/usr/bin/env python3
"""SIDE2 agent lights over USB or paired Wi-Fi. Only state codes and group numbers leave the host."""

from __future__ import annotations

import argparse
import binascii
import collections
import json
import os
import re
import socket
import sys
import time
from pathlib import Path

import serial

import atom_wifi as wifi

RUNTIME = Path(os.environ.get("XDG_RUNTIME_DIR", f"/run/user/{os.getuid()}"))
LEVEL = Path.home() / ".config/side2-atom/brightness"
ROOT = RUNTIME / "side2-atom"
SOCKET = os.environ.get("SIDE2_SOCKET", str(RUNTIME / "side2/side2d.sock")) + ".activity"
HOSTS = "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789-_"
CODES = {"working": "w", "blocked": "a", "idle": "i", "unknown": "u"}
NAMES = {"w": "working", "a": "needs input", "i": "idle", "u": "unknown", "g": "just idle"}
MAX_BYTES = 128 * 1024
ACK = re.compile(
    rb"A2 ([0-9A-F]{4}) (.) ([01]) ([01]) ([012]) (-?\d+) (\d+) ([.wiaugx]{25}) ([0-9A-F]{150}) (\d{1,3})\r?\n"
)


def validate(obj):
    if not isinstance(obj, dict) or "hosts" not in obj:
        raise ValueError("invalid feed")
    hosts, agents, offline = (obj.get(k) for k in ("hosts", "agents", "offline"))

    def label(v):
        return isinstance(v, str) and 0 < len(v) <= 64 and v.isprintable()

    if (
        not isinstance(hosts, list)
        or not 1 <= len(hosts) <= 64
        or not all(map(label, hosts))
        or not isinstance(agents, list)
        or len(agents) > 256
        or type(offline) is not int
        or offline < 0
    ):
        raise ValueError("invalid inventory")
    for a in agents:
        if (
            not isinstance(a, dict)
            or a.get("host") not in hosts
            or not label(a.get("project"))
            or not label(a.get("task"))
            or not isinstance(a.get("state"), str)
            or a["state"] not in CODES
            or type(a.get("needs_input")) is not bool
        ):
            raise ValueError("invalid agent")
    return obj


def read_activity(path):
    with socket.socket(socket.AF_UNIX, socket.SOCK_STREAM) as sock:
        sock.settimeout(0.6)
        sock.connect(path)
        with sock.makefile("rb") as fh:
            raw = fh.readline(MAX_BYTES + 1)
    if len(raw) > MAX_BYTES or not raw.endswith(b"\n"):
        raise ValueError("truncated activity")
    return validate(json.loads(raw))


def demo():
    # Agent 26 deliberately asks for input just outside the initial grid.
    states = "wwiawiwuwwiiwiwwiwiiwwwwwawii"
    return {
        "hosts": ["Example", "Second"],
        "offline": 0,
        "agents": [
            {
                "host": "Example" if i < 15 else "Second",
                "project": "Demo",
                "task": f"Agent {i + 1}",
                "state": {"w": "working", "i": "idle", "u": "unknown", "a": "blocked"}[s],
                "needs_input": s == "a",
            }
            for i, s in enumerate(states)
        ],
    }


class Transitions:
    """Only report working -> idle when both snapshots identify one unique pane."""

    def __init__(self):
        self.previous = {}

    def rows(self, feed, now):
        items = feed["agents"]
        keys = [(a["host"], a["project"], a["task"]) for a in items]
        counts = collections.Counter(keys)
        current = {}
        rows = []
        for key, item in zip(keys, items):
            state = "a" if item["needs_input"] else CODES[item["state"]]
            if counts[key] == 1:
                before, until = self.previous.get(key, (None, 0))
                if state == "i" and before == "w":
                    until = now + 2.4
                if state != "i":
                    until = 0
                current[key] = (state, until)
                if until > now:
                    state = "g"
            group = HOSTS[feed["hosts"].index(key[0])]
            rows.append((group, state, *key))
        self.previous = current
        return rows


def brightness():
    try:
        level = int(LEVEL.read_text())
        if 10 <= level <= 100:
            return level
    except (OSError, ValueError):
        pass
    return 100


def packet(seq, rows, partial, level=100):
    if not 10 <= level <= 100:
        raise ValueError("brightness should be 10 to 100")
    body = f"S2{seq:04X}{level:02X}{'P' if partial else 'L'}" + "".join(
        row[0] + row[1] for row in rows
    )
    raw = body.encode("ascii")
    return raw + b"*%04X\n" % binascii.crc_hqx(raw, 0xFFFF)


def visible(rows, mode):
    return [r for r in rows if mode == "*" or mode == r[0] or (mode == "?" and r[1] == "a")][:25]


def hidden_requests(rows, shown):
    # A pair of panes may share every visible label. Subtract occurrences.
    remaining = collections.Counter(tuple(r) for r in shown)
    for row in rows:
        if remaining[tuple(row)]:
            remaining[tuple(row)] -= 1
        elif row[1] == "a":
            yield row


def colored(code, text):
    if not sys.stdout.isatty() or "NO_COLOR" in os.environ or os.environ.get("TERM") == "dumb":
        return text
    color = {"w": 96, "a": 93, "g": 92, "i": 94, "u": 95, ".": 90}[code]
    return f"\033[{color}m{text}\033[0m"


def open_board(path):
    port = serial.Serial(baudrate=115200, timeout=0.15, write_timeout=0.4, exclusive=True)
    port.dtr = False
    port.rts = False
    port.port = path
    port.open()
    return port


def exchange(port, wire, seq=None):
    port.write(wire)
    deadline = time.monotonic() + 0.60
    while time.monotonic() < deadline:
        m = ACK.fullmatch(port.read_until(b"\n", 300))
        if m is None or (seq is not None and int(m[1], 16) != seq):
            continue
        mode = m[2].decode("ascii")
        if mode not in HOSTS + "*?" or max(bytes.fromhex(m[9].decode())) > 20:
            raise ValueError("bad display report")
        return {
            "mode": mode,
            "dim": bool(int(m[3])),
            "blank": bool(int(m[4])),
            "imu": ("none", "MPU6886", "BMI270")[int(m[5])],
            "z": int(m[6]),
            "frame": int(m[7]),
            "lights": m[8].decode(),
            "rgb": m[9].decode(),
            "brightness": int(m[10]),
        }
    raise TimeoutError("missing board acknowledgement")


def report(snapshot):
    path = ROOT / "current.json"
    tmp = path.with_suffix(".tmp")
    tmp.write_text(json.dumps(dict(time=time.monotonic(), **snapshot)))
    tmp.replace(path)


def preference():
    try:
        mode = wifi.MODE.read_text().strip()
    except FileNotFoundError:
        return "auto"
    return mode if mode in ("auto", "wifi", "usb") else "usb"


class Display:
    def __init__(self, path):
        self.path = path
        self.receiver = self.board = None
        self.transport = None
        self.policy = ""

    def disconnect(self):
        if self.board is not None:
            self.board.close()
            self.board = None
            self.transport = None

    def close(self):
        self.disconnect()
        if self.receiver is not None:
            self.receiver.close()
            self.receiver = None

    def connect(self):
        mode = preference()
        self.policy = mode
        use_wifi = mode != "usb" and wifi.SAVED.exists()
        if self.transport == "wifi" and not use_wifi:
            self.disconnect()
        if self.transport == "usb" and mode == "wifi":
            self.disconnect()
        if not use_wifi and self.receiver is not None:
            self.receiver.close()
            self.receiver = None
        if use_wifi and self.receiver is None:
            self.receiver = wifi.Receiver()
        if self.receiver is not None:
            link = self.receiver.take()
            if link is not None:
                self.disconnect()
                self.board = link
                self.transport = "wifi"
        if self.board is None and mode != "wifi" and self.path:
            self.board = open_board(self.path)
            self.transport = "usb"
            # A fresh USB attach may reset the ESP32.
            time.sleep(0.6)
            exchange(self.board, b"\n?\n")
        if self.board is None:
            raise ConnectionError("Awaiting connection")

    def network_state(self):
        if self.receiver is None:
            return "disabled" if self.policy == "usb" else "unpaired"
        return self.receiver.state


def serving(args):
    ROOT.mkdir(mode=0o700, exist_ok=True)
    seq = 0
    display = Display(args.port)
    previous = None
    was_demo = False
    transitions = Transitions()
    try:
        while True:
            start = time.monotonic()
            try:
                display.connect()
                try:
                    playing = 0 <= time.time() - (ROOT / "demo").stat().st_mtime < 15
                except FileNotFoundError:
                    playing = False
                if playing != was_demo:
                    transitions = Transitions()
                    was_demo = playing
                try:
                    feed = demo() if playing else read_activity(args.socket)
                except (OSError, ValueError, RecursionError):
                    transitions = Transitions()
                    report({"problem": "SIDE2 activity unavailable"})
                    state = "awaiting SIDE2 activity"
                    # No valid packets means the display will time out on its own.
                else:
                    rows = transitions.rows(feed, start)
                    seq = (seq + 1) & 0xFFFF
                    level = brightness()
                    reply = exchange(display.board, packet(seq, rows, feed["offline"], level), seq)
                    shown = visible(rows, reply["mode"])
                    wanted = "".join(row[1] for row in shown).ljust(25, ".")
                    if reply["lights"] != wanted or reply["brightness"] != level:
                        raise ValueError("display mismatch")
                    report(
                        dict(
                            reply,
                            rows=rows,
                            offline=feed["offline"],
                            demo=playing,
                            transport=display.transport,
                            policy=display.policy,
                            network=display.network_state(),
                        )
                    )
                    state = ("demo" if playing else "live") + " via " + display.transport
            except (OSError, ValueError) as problem:
                display.disconnect()
                transitions = Transitions()
                state = f"awaiting display ({display.policy}, Wi-Fi {display.network_state()}, {type(problem).__name__})"
                report({"problem": state})
            if state != previous:
                print(state, flush=True)
                previous = state
            time.sleep(max(0, 1 - (time.monotonic() - start)))
    finally:
        display.close()


def status():
    try:
        snap = json.loads((ROOT / "current.json").read_text())
    except FileNotFoundError:
        sys.exit("No status. Check systemctl --user status side2-atom.")
    if not 0 <= time.monotonic() - snap["time"] < 5:
        sys.exit("Stale status. Check systemctl --user status side2-atom.")
    if "problem" in snap:
        sys.exit(snap["problem"])
    mode, rows = snap["mode"], snap["rows"]
    shown = visible(rows, mode)
    title = {"*": "fleet", "?": "requests"}.get(mode, f"host {mode}")
    light = "face down" if snap["blank"] else "dim" if snap["dim"] else "normal"
    link = "Wi-Fi" if snap.get("transport") == "wifi" else "USB"
    if link == "USB" and snap.get("network") not in (None, "unpaired", "disabled"):
        link += " (Wi-Fi " + snap["network"] + ")"
    print(
        "DEMO" if snap["demo"] else "LIVE",
        "·",
        link,
        "·",
        title,
        "·",
        light,
        f"· {snap['brightness']}% · {len(shown)}/{len(rows)} agents · {snap['offline']} offline hosts",
    )
    for i in range(0, 25, 5):
        print(" ".join(colored(c, c.upper()) for c in snap["lights"][i : i + 5]))
    for i, (_, state, host, project, task) in enumerate(shown):
        pos = f"{i // 5 + 1},{i % 5 + 1}"
        print(colored(state, f"{pos}  {NAMES[state]:11}"), f" {host} / {project} / {task}")
    extra = list(hidden_requests(rows, shown))
    if extra:
        print(f"{len(extra)} more requests outside this view")
        for row in extra:
            print("     needs input  " + " / ".join(row[2:]))


if __name__ == "__main__":
    parser = argparse.ArgumentParser(prog="side2-atom", description=__doc__)
    subs = parser.add_subparsers(dest="cmd")
    serve = subs.add_parser("serve", help="run the activity bridge")
    serve.add_argument("--port", help="stable /dev/serial/by-id path")
    serve.add_argument("--socket", default=SOCKET, help="read-only .activity socket")
    subs.add_parser("status", help="show the last acknowledged grid and local labels")
    level = subs.add_parser("brightness", help="set persistent brightness, 10 to 100 percent")
    level.add_argument("level", type=int, nargs="?")
    subs.add_parser("demo", help="show synthetic data on the board for 15 seconds")
    subs.add_parser("live", help="end the demo immediately")
    pair = subs.add_parser("pair", help="set up a new Wi-Fi pairing over USB")
    pair.add_argument("--bind", required=True, help="private LAN IPv4 address of this PC")
    pair.add_argument("--listen-port", type=int, default=8789)
    forget = subs.add_parser("forget", help="clear both host and device pairing over USB")
    for command in (pair, forget):
        command.add_argument("--port", help="USB path, defaults to the installed path")
    trans = subs.add_parser("transport", help="prefer Wi-Fi with USB fallback, or force one link")
    trans.add_argument("mode", choices=["auto", "usb", "wifi"], nargs="?")
    opts = parser.parse_args()
    os.umask(0o077)
    if opts.cmd == "serve":
        serving(opts)
    elif opts.cmd in ("pair", "forget"):
        try:
            wifi.usb_action(opts, open_board)
        except (ValueError, OSError, EOFError) as error:
            sys.exit(
                f"USB setup failed ({type(error).__name__}). Check the board, LAN address and USB path."
            )
    elif opts.cmd == "transport":
        if opts.mode:
            if opts.mode == "wifi" and not wifi.SAVED.exists():
                sys.exit("Pair the board before selecting Wi-Fi only.")
            wifi.write_setting(wifi.MODE, opts.mode + "\n")
        print("Transport preference", preference())
    elif opts.cmd == "demo":
        if not ROOT.is_dir():
            sys.exit("Start the display bridge with side2-atom start.")
        (ROOT / "demo").touch()
        print("Showing a 15-second sample. Press the face to isolate both requests.")
    elif opts.cmd == "brightness":
        if opts.level is not None:
            if not 10 <= opts.level <= 100:
                parser.error("brightness must be 10 to 100")
            LEVEL.parent.mkdir(mode=0o700, parents=True, exist_ok=True)
            temp = LEVEL.with_suffix(f".{os.getpid()}")
            temp.write_text(str(opts.level))
            temp.replace(LEVEL)
        print(f"Brightness {brightness()}% of the capped range")
    elif opts.cmd == "live":
        (ROOT / "demo").unlink(missing_ok=True)
    else:
        status()
