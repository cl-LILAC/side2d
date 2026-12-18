#!/usr/bin/env python3
"""Run with the bridge stopped. Exercise the real board, finish on a real snapshot."""

import argparse
import time
from contextlib import closing

import atom
import atom_wifi


def send(port, seq, rows, partial=False):
    reply = atom.exchange(port, atom.packet(seq, rows, partial), seq)
    wanted = "".join(x[1] for x in rows[:25]).ljust(25, ".")
    assert reply["lights"] == wanted, (reply["lights"], wanted)
    assert not reply["blank"], "turn the board face up for the test"
    return reply


def query(port):
    return atom.exchange(port, b"?\n")


def exercise(port, wireless=False):
    send(port, 1, [])
    half = atom.exchange(port, atom.packet(88, [("A", "i")], False, 50), 88)
    assert half["brightness"] == 50 and half["rgb"][4:6] == "0A"
    rows = [("A", c) for c in "wiaug"]
    report = send(port, 2, rows)
    levels, pulse = set(), set()
    for i in range(42):
        time.sleep(0.09)
        report = send(port, 100 + i, rows) if wireless else query(port)
        p = bytes.fromhex(report["rgb"])
        assert report["lights"] == "wiaug" + "." * 20
        assert p[0] == 0 and p[1] > 0 and p[2] > 0
        assert p[3:6] == bytes((1, 3, 20)) and not any(p[15:])
        assert p[9:15] == bytes((18, 1, 20, 0, 20, 3))
        levels.add(p[2])
        pulse.add(p[6])
    assert len(levels) >= 10 and len(pulse) == 2
    print("Observed cyan levels", sorted(levels), "amber levels", sorted(pulse), flush=True)
    rows = [("A", "i")] * 25 + [("B", "a")] * 231
    reply = send(port, 3, rows)
    assert reply["lights"] == "i" * 25
    edge = False
    for i in range(89):
        time.sleep(0.075)
        rgb = bytes.fromhex(send(port, 4 + i, rows)["rgb"])
        if rgb[:3] == bytes((16, 6, 0)):
            assert rgb[6 * 3 : 7 * 3] == bytes((1, 3, 20))
            edge = True
            break
    assert edge
    print("256 agents, first 25 and hidden input signal passed", flush=True)
    if wireless:
        return
    port.write(b"S2000164LAw*FFFF\n" + b"Z" * 535 + b"\n")
    time.sleep(0.1)
    assert query(port)["lights"] == "i" * 25
    time.sleep(5.1)
    lost = query(port)
    assert lost["lights"] == "x...x.x.x...x...x.x.x...x"
    assert lost["rgb"].count("0A0000") == 9
    print("Invalid frames ignored and stale red X passed", flush=True)


def run(port, wireless=False):
    try:
        exercise(port, wireless)
    finally:
        feed = atom.read_activity(atom.SOCKET)
        live = atom.Transitions().rows(feed, time.monotonic())
        print("Live grid", send(port, 1000, live, feed["offline"])["lights"])


def wireless_test():
    with closing(atom_wifi.Receiver()) as receiver:
        deadline = time.monotonic() + 25
        while time.monotonic() < deadline:
            link = receiver.take()
            if link is not None:
                with closing(link):
                    print("Paired link", link.sock.version(), link.sock.cipher()[0], flush=True)
                    run(link, True)
                return
            time.sleep(0.2)
        raise SystemExit("No Wi-Fi connection. Receiver state: " + receiver.state)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    device = parser.add_mutually_exclusive_group(required=True)
    device.add_argument("port", nargs="?", help="stable serial path")
    device.add_argument("--wifi", action="store_true", help="wait for the paired board over TLS")
    args = parser.parse_args()
    if args.wifi:
        wireless_test()
    else:
        with atom.open_board(args.port) as port:
            time.sleep(1)
            port.reset_input_buffer()
            run(port)
