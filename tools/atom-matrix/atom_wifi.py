"""Paired Wi-Fi transport. Only the USB provisioning path sees a Wi-Fi password."""

from __future__ import annotations

import binascii
import getpass
import ipaddress
import json
import os
import queue
import re
import secrets
import socket
import ssl
import stat
import struct
import sys
import tempfile
import threading
import time
from pathlib import Path

CONFIG = Path.home() / ".config/side2-atom"
SAVED = CONFIG / "wifi.json"
MODE = CONFIG / "transport"
IDENTITY = "side2-atom-v1"
CIPHER = "PSK-AES128-GCM-SHA256"
NETWORKS = tuple(ipaddress.ip_network(n) for n in ("10.0.0.0/8", "172.16.0.0/12", "192.168.0.0/16"))


def private_address(value):
    addr = ipaddress.IPv4Address(value)
    if not any(addr in subnet for subnet in NETWORKS):
        raise ValueError("Choose a private LAN IPv4 address for the bridge")
    return addr


def write_setting(path, value):
    path.parent.mkdir(mode=0o700, parents=True, exist_ok=True)
    with tempfile.NamedTemporaryFile(mode="w", dir=path.parent, delete=False) as f:
        f.write(value)
    os.replace(f.name, path)


def usb_message(bind, port, key, ssid, password):
    ip = private_address(bind)
    if not 1024 <= port <= 65535 or len(key) != 32 or not any(key):
        raise ValueError("Invalid private connection settings")
    if not 1 <= len(ssid) <= 32 or not 8 <= len(password) <= 63 or b"\0" in ssid + password:
        raise ValueError("Expected a 1–32 byte SSID and an 8–63 byte passphrase")
    record = struct.pack("!4sH33s64s32s", ip.packed, port, ssid, password, key)
    raw = b"P1" + binascii.hexlify(record).upper()
    return raw + b"*%04X\n" % binascii.crc_hqx(raw, 0xFFFF)


def server_context(key):
    if not getattr(ssl, "HAS_PSK", False):
        raise ValueError("Wi-Fi requires Python 3.13+ with OpenSSL PSK support")
    context = ssl.SSLContext(ssl.PROTOCOL_TLS_SERVER)
    context.minimum_version = context.maximum_version = ssl.TLSVersion.TLSv1_2
    context.options |= ssl.OP_NO_TICKET
    context.set_ciphers(CIPHER)
    context.set_psk_server_callback(lambda identity: key if identity == IDENTITY else b"")
    return context


def config():
    with SAVED.open() as f:
        st = os.fstat(f.fileno())
        if not stat.S_ISREG(st.st_mode) or st.st_uid != os.getuid() or st.st_mode & 0o077:
            raise ValueError("The Wi-Fi pairing file must be private")
        obj = json.load(f)
    bind = str(private_address(obj["bind"]))
    port = int(obj["port"])
    key = bytes.fromhex(obj["key"])
    if len(key) != 32 or not any(key) or not 1024 <= port <= 65535:
        raise ValueError("Invalid pairing")
    return bind, port, server_context(key)


def listen(bind, port):
    sock = socket.socket(socket.AF_INET, socket.SOCK_STREAM)
    try:
        sock.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
        sock.bind((str(private_address(bind)), port))
        sock.listen(2)
        sock.settimeout(0.5)
        return sock
    except BaseException:
        sock.close()
        raise


class Link:
    """Match the board's serial interface over a single authenticated TLS session."""

    def __init__(self, sock):
        self.sock = sock
        self.sock.settimeout(1.2)
        self.sock.setsockopt(socket.IPPROTO_TCP, socket.TCP_NODELAY, 1)

    def write(self, data):
        self.sock.sendall(data)

    def read_until(self, delimiter, limit):
        line = bytearray()
        end = time.monotonic() + 1.2
        while len(line) < limit and time.monotonic() < end:
            block = self.sock.recv(limit - len(line))
            if not block:
                raise ConnectionError("Wi-Fi disconnected")
            line.extend(block)
            if delimiter in line:
                return bytes(line)
        raise ValueError("Invalid board reply")

    def close(self):
        self.sock.close()


class Receiver:
    """Process handshakes separately so an unpaired peer cannot stall USB."""

    def __init__(self):
        self.ready = queue.Queue(maxsize=1)
        self.done = threading.Event()
        self.state = "starting"
        self.thread = threading.Thread(target=self._run, daemon=True, name="atom-tls")
        self.thread.start()

    def take(self):
        try:
            return self.ready.get_nowait()
        except queue.Empty:
            return None

    def close(self):
        self.done.set()
        self.thread.join(timeout=3.5)
        pending = self.take()
        if pending is not None:
            pending.close()

    def _run(self):
        while not self.done.is_set():
            try:
                bind, port, context = config()
                with listen(bind, port) as listener:
                    self.state = "listening"
                    while not self.done.is_set():
                        try:
                            conn, peer = listener.accept()
                        except TimeoutError:
                            continue
                        try:
                            with conn:
                                private_address(peer[0])
                                conn.settimeout(2.5)
                                secure = context.wrap_socket(conn, server_side=True)
                            if self.ready.full() or self.done.is_set():
                                secure.close()
                            else:
                                self.ready.put_nowait(Link(secure))
                        except (OSError, ValueError):
                            # Reject invalid clients without logging handshake data.
                            continue
            except (OSError, ValueError, KeyError, TypeError) as exc:
                self.state = "unavailable (" + type(exc).__name__ + ")"
                self.done.wait(5)


def control(board, wire):
    board.write(wire)
    deadline = time.monotonic() + 2
    while time.monotonic() < deadline:
        line = board.read_until(b"\n", 96)
        if re.fullmatch(rb"ATOM1 [a-z]+\n", line):
            return line[6:-1]
    raise TimeoutError("Missing ATOM1 reply")


def provision(board, bind, port, ssid, password):
    # Keep a per-device key, never the Wi-Fi passphrase, in the host config.
    key = secrets.token_bytes(32)
    wire = usb_message(bind, port, key, ssid, password)
    server_context(key)
    with listen(bind, port):
        pass
    if control(board, b"\nI1\n") not in (
        b"joining",
        b"retry",
        b"unpaired",
        b"connecting",
        b"connected",
        b"unavailable",
    ):
        raise ValueError("Unsupported board")
    if control(board, wire) != b"saved":
        raise ValueError("Board did not save the pairing")
    write_setting(SAVED, json.dumps({"bind": bind, "port": port, "key": key.hex()}) + "\n")
    write_setting(MODE, "auto\n")


def usb_action(args, open_board):
    path = args.port or os.environ.get("ATOM_PORT")
    if not path:
        path = next(
            (
                s[10:]
                for s in (CONFIG / "usb.env").read_text().splitlines()
                if s.startswith("ATOM_PORT=")
            ),
            None,
        )
    if not path:
        raise ValueError("Specify --port with the board's USB path")
    if args.cmd == "pair":
        if not sys.stdin.isatty():
            raise ValueError("Run pair from a terminal")
        ssid = input("2.4 GHz Wi-Fi name: ").encode()
        password = getpass.getpass("Wi-Fi password: ").encode()
    with open_board(path) as board:
        time.sleep(0.8)
        board.reset_input_buffer()
        if args.cmd == "pair":
            provision(board, args.bind, args.listen_port, ssid, password)
            print("Saved on the Atom. The display will reconnect after reboot.")
        else:
            control(board, b"\nI1\n")
            if control(board, b"FORGET1\n") != b"saved":
                raise ValueError("Board did not clear the pairing")
            SAVED.unlink(missing_ok=True)
            write_setting(MODE, "usb\n")
            print("Pairing cleared. USB selected.")
