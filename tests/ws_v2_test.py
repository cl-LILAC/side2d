"""Phase 2.1 integration tests for local-only side2.v2 WS-over-UDS,
CallerContext scope enforcement, lifecycle events, S2F2 binary frames,
cursor/epoch resume, and FleetBind replay_gap continuity.

    python3 tests/ws_v2_test.py build/side2d
"""
import base64
from contextlib import closing, ExitStack
import hashlib
import json
import os
from pathlib import Path
import select
import shutil
import signal
import socket
import stat
import struct
import subprocess
import sys
import tempfile
import threading
import time


WS_GUID = "258EAFA5-E914-47DA-95CA-C5AB0DC85B11"


def decode_s2f2(payload: bytes) -> dict:
    assert len(payload) >= 32, f"S2F2 frame too short: {len(payload)}"
    magic, flags, cursor_style, cols, rows, cx, cy, dirty_cnt, sid, gen = struct.unpack_from(
        "<4sBBHHHHHQQ", payload, 0
    )
    assert magic == b"S2F2", f"bad S2F2 magic: {magic!r}"
    off = 32
    decoded_rows = {}
    for _ in range(dirty_cnt):
        row_y, run_count = struct.unpack_from("<HH", payload, off)
        off += 4
        parts = []
        for _ in range(run_count):
            (
                fg_tag, fg_r, fg_g, fg_b,
                bg_tag, bg_r, bg_g, bg_b,
                attrs, underline, wide, reserved,
                repeat_or_len, text_bytes,
            ) = struct.unpack_from("<12BHH", payload, off)
            off += 16
            assert reserved == 0, f"non-zero reserved byte: {reserved}"
            if text_bytes == 0:
                if wide != 2:
                    parts.append(" " * repeat_or_len)
            else:
                chunk = payload[off : off + text_bytes]
                assert len(chunk) == text_bytes
                off += text_bytes
                parts.append(chunk.decode("utf-8"))
        decoded_rows[row_y] = "".join(parts)
    assert off == len(payload), f"trailing S2F2 bytes: {off} != {len(payload)}"
    return {
        "flags": flags,
        "is_snapshot": bool(flags & 1),
        "alt_screen": bool(flags & 2),
        "cursor_visible": bool(flags & 4),
        "cursor_style": cursor_style,
        "cols": cols,
        "rows": rows,
        "cursor_x": cx,
        "cursor_y": cy,
        "session_id": sid,
        "generation": gen,
        "dirty_rows": decoded_rows,
    }


class UnixWsClient:
    """Minimal stdlib RFC 6455 client over AF_UNIX."""

    def __init__(self, sock_path: str, protocol="side2.v2", timeout=5.0, extra_headers=None, initial_bytes=b""):
        self.sock = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
        self.sock.settimeout(timeout)
        self.sock.connect(sock_path)
        key = base64.b64encode(os.urandom(16)).decode()
        headers = [
            "GET /v2 HTTP/1.1",
            "Host: localhost",
            "Upgrade: websocket",
            "Connection: Upgrade",
            f"Sec-WebSocket-Key: {key}",
            "Sec-WebSocket-Version: 13",
        ]
        if protocol is not None:
            headers.append(f"Sec-WebSocket-Protocol: {protocol}")
        if extra_headers:
            for k, v in extra_headers.items():
                headers.append(f"{k}: {v}")
        self.sock.sendall(("\r\n".join(headers) + "\r\n\r\n").encode() + initial_bytes)
        head = b""
        while b"\r\n\r\n" not in head:
            part = self.sock.recv(4096)
            if not part:
                raise EOFError("closed during HTTP handshake")
            head += part
        head, self.buf = head.split(b"\r\n\r\n", 1)
        lines = head.decode().split("\r\n")
        self.status = int(lines[0].split()[1])
        self.headers = {
            l.split(":", 1)[0].lower(): l.split(":", 1)[1].strip()
            for l in lines[1:]
            if ":" in l
        }
        if self.status == 101:
            want = base64.b64encode(
                hashlib.sha1((key + WS_GUID).encode()).digest()
            ).decode()
            assert self.headers.get("sec-websocket-accept") == want, self.headers
            assert self.headers.get("sec-websocket-protocol") == "side2.v2", self.headers
        self.events = []
        self.binary_frames = []
        self.pongs = []
        self._req_id = 0

    def close(self):
        try:
            self.sock.close()
        except Exception:
            pass

    def send_frame(self, opcode: int, payload: bytes, fin: bool = True, masked: bool = True):
        n = len(payload)
        hdr = bytes([(0x80 if fin else 0) | opcode])
        mbit = 0x80 if masked else 0
        if n < 126:
            hdr += bytes([mbit | n])
        elif n < 65536:
            hdr += bytes([mbit | 126]) + struct.pack(">H", n)
        else:
            hdr += bytes([mbit | 127]) + struct.pack(">Q", n)
        if masked:
            mask = os.urandom(4)
            body = mask + bytes(b ^ mask[i % 4] for i, b in enumerate(payload))
        else:
            body = payload
        self.sock.sendall(hdr + body)

    def _exact(self, n: int, deadline: float) -> bytes:
        while len(self.buf) < n:
            left = deadline - time.time()
            if left <= 0 or not select.select([self.sock], [], [], left)[0]:
                raise TimeoutError("websocket read timed out")
            part = self.sock.recv(65536)
            if not part:
                raise EOFError("websocket closed")
            self.buf += part
        out, self.buf = self.buf[:n], self.buf[n:]
        return out

    def recv_frame(self, timeout: float = 5.0):
        deadline = time.time() + timeout
        b0, b1 = self._exact(2, deadline)
        fin = bool(b0 & 0x80)
        opcode = b0 & 0x0F
        masked = bool(b1 & 0x80)
        assert not masked, "server frames must not be masked"
        plen = b1 & 0x7F
        if plen == 126:
            (plen,) = struct.unpack(">H", self._exact(2, deadline))
        elif plen == 127:
            (plen,) = struct.unpack(">Q", self._exact(8, deadline))
        payload = self._exact(plen, deadline)
        assert fin, "unexpected fragmented server frame"
        return opcode, payload

    def recv_json(self, timeout: float = 5.0):
        deadline = time.time() + timeout
        while True:
            op, payload = self.recv_frame(max(0.05, deadline - time.time()))
            if op == 0x1:
                return json.loads(payload.decode("utf-8"))
            if op == 0x2:
                self.binary_frames.append(payload)
            elif op == 0xA:
                self.pongs.append(payload)
            elif op == 0x9:
                self.send_frame(0xA, payload)
            elif op == 0x8:
                code = struct.unpack(">H", payload[:2])[0] if len(payload) >= 2 else 1005
                raise ConnectionError(f"ws closed with code {code}")

    def call(self, method: str, params=None, timeout: float = 5.0):
        self._req_id += 1
        rid = str(self._req_id)
        req = {"type": method, "id": rid}
        if params:
            req.update(params)
        self.send_frame(0x1, json.dumps(req).encode("utf-8"))
        deadline = time.time() + timeout
        while True:
            msg = self.recv_json(max(0.05, deadline - time.time()))
            if msg.get("type") == "response" and msg.get("id") == rid:
                return msg
            if msg.get("type") == "event":
                self.events.append(msg)

    def wait_event(self, predicate, timeout: float = 5.0):
        for i, ev in enumerate(self.events):
            if predicate(ev):
                return self.events.pop(i)
        deadline = time.time() + timeout
        while True:
            msg = self.recv_json(max(0.05, deadline - time.time()))
            if msg.get("type") == "event":
                if predicate(msg):
                    return msg
                self.events.append(msg)

    def wait_binary(self, predicate, timeout: float = 5.0):
        for i, raw in enumerate(self.binary_frames):
            dec = decode_s2f2(raw)
            if predicate(dec):
                self.binary_frames.pop(i)
                return dec
        deadline = time.time() + timeout
        while True:
            op, payload = self.recv_frame(max(0.05, deadline - time.time()))
            if op == 0x2:
                dec = decode_s2f2(payload)
                if predicate(dec):
                    return dec
                self.binary_frames.append(payload)
            elif op == 0x1:
                msg = json.loads(payload.decode("utf-8"))
                if msg.get("type") == "event":
                    self.events.append(msg)
            elif op == 0xA:
                self.pongs.append(payload)


def start_daemon(exe: str, root: Path, env_extra=None, extra_args=None,
                 explicit_ws_unix=True, expect_ws_sock=True):
    sock = root / "run" / "side2.sock"
    ws_sock = root / "run" / "ws.sock"
    state = root / "state"
    env = os.environ.copy()
    env["HOME"] = str(root / "home")
    (root / "home").mkdir(parents=True, exist_ok=True)
    for k in list(env.keys()):
        if k.startswith("SIDE2_"):
            env.pop(k, None)
    env["SIDE2_FLEET_FILE"] = "/dev/null"
    if env_extra:
        env.update(env_extra)
    cmd = [
        exe,
        "--socket", str(sock),
        "--state-dir", str(state),
        "--no-holders",
    ]
    if explicit_ws_unix:
        cmd.extend(["--ws-unix", str(ws_sock)])
    if extra_args:
        cmd.extend(extra_args)
    proc = subprocess.Popen(
        cmd, env=env, stdout=subprocess.PIPE, stderr=subprocess.PIPE
    )
    deadline = time.time() + 8.0
    while time.time() < deadline:
        if proc.poll() is not None:
            out, err = proc.communicate()
            raise RuntimeError(
                f"side2d exited early ({proc.returncode}): {err.decode(errors='replace')}"
            )
        if sock.exists() and (not expect_ws_sock or ws_sock.exists()):
            return proc, str(sock), str(ws_sock)
        time.sleep(0.05)
    proc.terminate()
    raise TimeoutError("side2d did not create sockets in time")


def stop_daemon(proc):
    if proc.poll() is None:
        proc.terminate()
        try:
            proc.wait(timeout=5)
        except subprocess.TimeoutExpired:
            proc.kill()
            proc.wait(timeout=3)


def fixture_holder_pidfd(root: Path, sid: str):
    # Match only the unique socket of this fixture. A pidfd keeps cleanup
    # safe if the child has already exited and its PID is recycled.
    path = os.fsencode(root / "state" / "holders" / f"term-{sid}.sock")
    for entry in Path("/proc").glob("[0-9]*/cmdline"):
        try:
            if entry.read_bytes().split(b"\0")[1:4] != [b"hold", b"--socket", path]:
                continue
            pidfd = os.pidfd_open(int(entry.parent.name))
            if entry.read_bytes().split(b"\0")[1:4] == [b"hold", b"--socket", path]:
                return pidfd
            os.close(pidfd)
        except (FileNotFoundError, PermissionError, ProcessLookupError):
            continue
    raise AssertionError("test holder not found")


def track_fixture_holder(stack: ExitStack, root: Path, sid: str):
    """Retire only this fixture's detached process, including on assertion failure."""
    pidfd = fixture_holder_pidfd(root, sid)
    stack.callback(os.close, pidfd)

    @stack.callback
    def finish():
        poll = select.poll()
        poll.register(pidfd, select.POLLIN)
        # A holder deliberately survives a gateway exit. Do not abandon it
        # when the temporary state and its only control socket are removed.
        if poll.poll(100):
            return
        try:
            signal.pidfd_send_signal(pidfd, signal.SIGCONT)
            signal.pidfd_send_signal(pidfd, signal.SIGTERM)
        except ProcessLookupError:
            return
        if not poll.poll(3000):
            raise AssertionError("fixture holder did not stop")

    return pidfd


def close_fixture_terminal(client, sid, signum="SIGKILL"):
    # Closing a running terminal signals its process. Closing the exited
    # terminal releases its retained scrollback and detached holder.
    stopped = client.call("terminal.close", {"session_id": sid, "signal": signum})
    assert stopped["ok"], stopped
    client.wait_event(lambda e: e["event"] == "terminal.exited" and e["payload"]["session_id"] == sid)
    removed = client.call("terminal.close", {"session_id": sid})
    assert removed["ok"], removed


def test_holder_progress(exe: str, root: Path):
    """A slow detached holder must not pause the gateway or unrelated PTYs."""
    proc, _, ws = start_daemon(exe, root, extra_args=["--holders"])
    with ExitStack() as cleanup:
        cleanup.callback(stop_daemon, proc)
        c = cleanup.enter_context(closing(UnixWsClient(ws)))
        c.recv_json()
        sid = c.call("terminal.create", dict(cwd=str(root), argv=["/bin/cat"]))["payload"]["session_id"]
        pidfd = track_fixture_holder(cleanup, root, sid)
        for operation, args in (("terminal.scrollback", {}),
                                ("terminal.resize", {"cols": 72, "rows": 24}),
                                ("terminal.attach", {"cols": 75, "rows": 20})):
            signal.pidfd_send_signal(pidfd, signal.SIGSTOP)
            try:
                c.send_frame(1, json.dumps(dict(type=operation, id="pending", session_id=sid, **args)).encode())
                start = time.monotonic()
                assert c.call("ping", timeout=.7)["ok"]
                assert time.monotonic() - start < .7, operation
            finally:
                signal.pidfd_send_signal(pidfd, signal.SIGCONT)
            while True:
                response = c.recv_json()
                if response.get("id") == "pending":
                    assert response["ok"], response
                    if operation == "terminal.attach":
                        assert response["payload"]["cols"] == args["cols"]
                    break
        # Detaching while a resize is in flight must cancel the pending
        # attachment. A late resize reply cannot re-open the stream.
        assert c.call("terminal.detach", dict(session_id=sid))["ok"]
        signal.pidfd_send_signal(pidfd, signal.SIGSTOP)
        try:
            c.send_frame(1, json.dumps(dict(type="terminal.attach", id="a", session_id=sid,
                                            cols=70, rows=21, binary_frames=True)).encode())
            c.send_frame(1, json.dumps(dict(type="terminal.detach", id="d", session_id=sid)).encode())
            cancelled = {}
            while len(cancelled) < 2:
                response = c.recv_json(timeout=.7)
                if response.get("id") in ("a", "d"):
                    cancelled[response["id"]] = response
            assert cancelled["a"]["error"]["code"] == "cancelled"
            assert cancelled["d"]["ok"]
        finally:
            signal.pidfd_send_signal(pidfd, signal.SIGCONT)
        assert c.call("terminal.scrollback", dict(session_id=sid))["ok"]
        assert not c.binary_frames
        close_fixture_terminal(c, sid, signum=0)


def test_holder_reconnect_retry(exe: str, root: Path):
    """A holder that misses one reconnect must be retried without a client request."""
    proc, _, ws = start_daemon(exe, root, extra_args=["--holders"])
    with ExitStack() as cleanup:
        cleanup.callback(stop_daemon, proc)
        c = cleanup.enter_context(closing(UnixWsClient(ws)))
        c.recv_json()
        ticker = ["/bin/sh", "-c", "i=0; while :; do i=$((i+1)); echo tick-$i; sleep 0.1; done"]
        sid = c.call("terminal.create", dict(cwd=str(root), argv=ticker))["payload"]["session_id"]
        pidfd = track_fixture_holder(cleanup, root, sid)
        assert c.call("terminal.attach", dict(session_id=sid))["ok"]
        is_frame = lambda e: e["event"] == "terminal.frame" and e["payload"]["session_id"] == sid
        c.wait_event(is_frame)
        holder_sock = str(root / "state" / "holders" / f"term-{sid}.sock")

        def quiet(seconds):
            """True if the terminal publishes nothing for this long."""
            c.events.clear()
            try:
                c.wait_event(is_frame, timeout=seconds)
            except TimeoutError:
                return True
            return False

        # A holder serves one connection, so connecting to it evicts the
        # daemon. Stop the holder as soon as it has accepted us: the daemon's
        # reconnect attempt then cannot complete its handshake. If the daemon
        # won the race and is connected again, let the holder run and retry.
        for attempt in range(40):
            with closing(socket.socket(socket.AF_UNIX)) as intruder:
                intruder.settimeout(5)
                intruder.connect(holder_sock)
                intruder.sendall(ipc_encode(4, 1, b""))
                assert ipc_recv(intruder)[:2] == (5, 1)
                signal.pidfd_send_signal(pidfd, signal.SIGSTOP)
                # Long enough for the reconnect attempt to give up.
                time.sleep(1.5)
            signal.pidfd_send_signal(pidfd, signal.SIGCONT)
            listed = c.call("terminal.list")["payload"]["terminals"]
            assert any(t["session_id"] == sid and t["alive"] for t in listed), listed
            if quiet(0.25):
                break
        else:
            raise AssertionError("could not interrupt a holder reconnect")
        # The holder is running and the daemon is not connected to it. No
        # request names this terminal: only a timed retry brings it back.
        try:
            c.wait_event(is_frame, timeout=10)
        except TimeoutError:
            raise AssertionError("holder was not reconnected after a failed attempt")
        close_fixture_terminal(c, sid)


def test_mesh_progress(exe: str, root: Path):
    """An outbound mesh wait must not pause other requests or terminal output."""
    conf = root / "side2"
    conf.mkdir(mode=0o700, parents=True)
    env = dict(XDG_CONFIG_HOME=str(root), HOME=str(root))
    subprocess.run([exe, "ctl", "release", "keygen", "--out-key", root / "key",
                    "--out-pub", conf / "trusted_release_keys.pub",
                    "--key-id", "test", "--json"], env={**os.environ, **env},
                   capture_output=True, check=True, timeout=8)
    with ExitStack() as cleanup:
        p, _, path = start_daemon(exe, root, env_extra=env)
        cleanup.callback(stop_daemon, p)

        def open_client():
            c = cleanup.enter_context(closing(UnixWsClient(path)))
            assert c.recv_json()["type"] == "welcome"
            return c

        control = open_client()
        shell = "stty -echo; echo READY; while read x; do echo OK-$x; done"
        sid = control.call("terminal.create", dict(cwd=str(root), cols=80, rows=10,
                           argv=["/bin/sh", "-c", shell]))["payload"]["session_id"]
        assert control.call("terminal.attach", dict(session_id=sid, binary_frames=True))["ok"]
        control.wait_binary(lambda f: "READY" in str(f))
        with socket.socket() as listener:
            listener.bind(("127.0.0.1", 0))
            listener.listen(1)
            listener.settimeout(2)
            addr = "127.0.0.1:" + str(listener.getsockname()[1])
            params = dict(addr=addr, fingerprint="ab" * 32)
            for i, op in enumerate(("mesh.sync_release", "mesh.config_sync", "mesh.ping", "mesh.join")):
                owner = open_client()
                request = dict(params, type=op, id="pending", invite_id="test", secret="test")
                owner.send_frame(1, json.dumps(request).encode())
                with listener.accept()[0] as waiting:
                    # Leave the test endpoint paused without a TLS reply.
                    assert control.call("ping", timeout=1)["ok"]
                    busy = control.call("mesh.ping", params, timeout=1)
                    assert not busy["ok"] and "busy" in busy["error"]["message"], busy
                    assert control.call("terminal.input", dict(session_id=sid, data=f"{i}\n"),
                                        timeout=1)["ok"]
                    control.wait_binary(lambda f: f"OK-{i}" in str(f), timeout=1)
                    owner.close()
                    other = open_client()
                    waiting.settimeout(1)
                    try:
                        while waiting.recv(8192):
                            pass
                    except ConnectionResetError:
                        pass
                # A replacement connection must never receive the old reply.
                end = time.monotonic() + 1
                while True:
                    other.send_frame(1, b'{"type":"mesh.ping","id":"new","addr":"bad","fingerprint":"bad"}')
                    reply = other.recv_json(timeout=1)
                    assert reply["id"] == "new" and not reply["ok"], reply
                    if "busy" not in reply["error"]["message"]:
                        break
                    assert time.monotonic() < end
                    time.sleep(.02)
                other.close()
        assert control.call("terminal.close", dict(session_id=sid, signal="SIGTERM"))["ok"]


def test_gateway_capacity(exe: str, root: Path):
    """Outstanding upgrades consume capacity but leave four local UI slots."""
    with socket.socket() as reserved:
        reserved.bind(("127.0.0.1", 0))
        addr = reserved.getsockname()
    proc, _, ws = start_daemon(exe, root, extra_args=["--ws-v2-listen", f"{addr[0]}:{addr[1]}"])
    with ExitStack() as cleanup:
        cleanup.callback(stop_daemon, proc)
        pending = [cleanup.enter_context(closing(socket.create_connection(addr, timeout=2)))
                   for _ in range(60)]
        with closing(socket.create_connection(addr, timeout=2)) as extra:
            assert extra.recv(1) == b""
        local = []
        for _ in range(4):
            ui = cleanup.enter_context(closing(UnixWsClient(ws)))
            assert ui.recv_json()["type"] == "welcome"
            local.append(ui)
        with socket.socket(socket.AF_UNIX) as extra:
            extra.settimeout(2)
            extra.connect(ws)
            assert extra.recv(1) == b""
        # Incoming bytes cannot reset the five-second deadline.
        time.sleep(2)
        pending[0].sendall(b"GET /v2")
        pending[0].settimeout(4)
        assert pending[0].recv(1) == b""
        for ui in local:
            assert ui.call("ping")["ok"]
        with closing(UnixWsClient(ws)) as reopened:
            assert reopened.recv_json()["type"] == "welcome"
            # The reactor latency report covers this request and names its sections.
            stats = reopened.call("daemon.stats")
            assert stats["ok"], stats
            report = stats["payload"]
            assert report["slow_threshold_ms"] == 20 and report["loop"]["iterations"] > 0, report
            names = {section["name"] for section in report["sections"]}
            assert {"ws_v2", "ws_v2.request", "housekeeping"} <= names, names
            assert report["ws_clients"] >= 1 and report["uptime_ms"] > 0, report


def test_request_turns(exe: str, root: Path):
    """A client that sends many requests at once is served in turns, and
    every request is still answered exactly once and in order."""
    proc, sock, ws = start_daemon(exe, root)
    with ExitStack() as cleanup:
        cleanup.callback(stop_daemon, proc)
        ipc = cleanup.enter_context(closing(socket.socket(socket.AF_UNIX)))
        ipc.settimeout(10)
        ipc.connect(sock)
        ipc.sendall(ipc_encode(0, 1, struct.pack(">H", 8) + ipc_str("turns")))
        assert ipc_recv(ipc)[1] == 1
        busy = cleanup.enter_context(closing(UnixWsClient(ws)))
        assert busy.recv_json()["type"] == "welcome"
        other = cleanup.enter_context(closing(UnixWsClient(ws)))
        assert other.recv_json()["type"] == "welcome"

        # Far more than one turn's worth, and more than one read's worth.
        count = 5000
        ipc.sendall(b"".join(ipc_encode(4, 100 + i, b"") for i in range(count)))
        for i in range(600):
            busy.send_frame(0x1, json.dumps({"type": "terminal.list", "id": f"b{i}"}).encode())
        # A second client is answered while the first still has work queued.
        assert other.call("ping")["ok"]
        for i in range(count):
            op, rid, _ = ipc_recv(ipc)
            assert (op, rid) == (5, 100 + i), (i, op, rid)
        seen = []
        while len(seen) < 600:
            msg = busy.recv_json(timeout=10)
            if msg.get("type") == "response":
                assert msg["ok"], msg
                seen.append(msg["id"])
        assert seen == [f"b{i}" for i in range(600)]
        # Nothing is left queued for either client.
        assert busy.call("ping")["ok"]
        ipc.sendall(ipc_encode(4, 9, b""))
        assert ipc_recv(ipc)[:2] == (5, 9)
        # The work really was split into turns.
        stats = other.call("daemon.stats")["payload"]
        assert "request_backlog" in {sec["name"] for sec in stats["sections"]}, stats["sections"]


def test_handshake_and_framing(ws_sock: str):
    # Socket permissions must be 0600
    st = os.stat(ws_sock)
    assert stat.S_ISSOCK(st.st_mode), "ws-unix is not a socket"
    assert (st.st_mode & 0o777) == 0o600, f"expected 0600, got {oct(st.st_mode)}"

    # Missing Sec-WebSocket-Protocol -> HTTP 400
    c_missing = UnixWsClient(ws_sock, protocol=None)
    assert c_missing.status == 400, f"expected 400 on missing proto, got {c_missing.status}"
    c_missing.close()

    # Wrong Sec-WebSocket-Protocol -> HTTP 400
    c_wrong = UnixWsClient(ws_sock, protocol="side2.phone.v1")
    assert c_wrong.status == 400, f"expected 400 on wrong proto, got {c_wrong.status}"
    c_wrong.close()

    # A single read can include bytes after the upgrade. A masked Ping with
    # a long payload catches erasing the header while still parsing its views.
    ping = bytes([0x89, 0x80 | 100]) + b"abcd" + bytes(100)
    pipelined = UnixWsClient(ws_sock, initial_bytes=ping)
    assert pipelined.status == 101
    assert pipelined.recv_json()["type"] == "welcome"
    assert pipelined.recv_frame() == (0xA, b"abcd" * 25)
    pipelined.close()

    # Reject a malformed UTF-8 bearer prefix and a complete oversized header.
    for key, value, expected in [("Authorization", "Beareréinvalid", 401),
                                  ("X-Padding", "x" * 17000, 400)]:
        with closing(UnixWsClient(ws_sock, extra_headers={key: value})) as invalid:
            assert invalid.status == expected, invalid.status
    for opcode, payload, fin in [(9, b"bad", False), (9, b"x" * 126, True)]:
        with closing(UnixWsClient(ws_sock)) as invalid:
            invalid.recv_json()
            invalid.send_frame(opcode, payload, fin=fin)
            op, data = invalid.recv_frame()
            assert op == 8 and struct.unpack(">H", data[:2])[0] == 1002
    with closing(UnixWsClient(ws_sock)) as invalid:
        invalid.recv_json()
        invalid.send_frame(1, b"x" * (2 * 1024 * 1024), fin=False)
        invalid.send_frame(0, b"y" * (2 * 1024 * 1024 + 1))
        op, data = invalid.recv_frame()
        assert op == 8 and struct.unpack(">H", data[:2])[0] == 1009

    with closing(UnixWsClient(ws_sock, extra_headers={"X-Padding": "a" * 8192})) as large:
        assert large.status == 400
    # Valid handshake + Welcome
    c = UnixWsClient(ws_sock, protocol="side2.v2")
    assert c.status == 101
    welcome = c.recv_json()
    assert welcome["type"] == "welcome", welcome
    assert welcome["protocol"] == "side2.v2"
    assert isinstance(welcome["peer_id"], str) and welcome["peer_id"]
    assert isinstance(welcome["daemon_id"], str) and welcome["daemon_id"].isdigit()
    assert isinstance(welcome["boot_id"], str) and len(welcome["boot_id"]) == 32
    assert isinstance(welcome["epoch"], str) and welcome["epoch"].isdigit()
    assert isinstance(welcome["cursor"], str) and welcome["cursor"].isdigit()
    for cap in ("binary_frames", "stream_id", "lifecycle_events", "transcript_stream", "scrollback", "rename"):
        assert cap in welcome["capabilities"], welcome["capabilities"]
    assert isinstance(welcome["workspace"]["workspace_rev"], str)
    assert isinstance(welcome["terminals"], list)
    assert isinstance(welcome["hosts"], list) and len(welcome["hosts"]) >= 1

    # Fragmented masked client text frame + interleaved Ping/Pong control frame
    frag_req = json.dumps({"type": "ping", "id": "frag-1", "nonce": 42}).encode("utf-8")
    mid = len(frag_req) // 2
    c.send_frame(0x1, frag_req[:mid], fin=False, masked=True)
    c.send_frame(0x9, b"ping-interleave", fin=True, masked=True)
    c.send_frame(0x0, frag_req[mid:], fin=True, masked=True)

    got_pong = False
    got_resp = None
    deadline = time.time() + 5.0
    while (not got_pong or got_resp is None) and time.time() < deadline:
        op, payload = c.recv_frame(max(0.05, deadline - time.time()))
        if op == 0xA:
            assert payload == b"ping-interleave", payload
            got_pong = True
        elif op == 0x1:
            msg = json.loads(payload.decode("utf-8"))
            if msg.get("type") == "response" and msg.get("id") == "frag-1":
                got_resp = msg
    assert got_pong, "did not receive Pong for interleaved Ping"
    assert got_resp and got_resp["ok"] is True and got_resp["payload"]["nonce"] == 42, got_resp

    # Invalid UTF-8 text frame -> close code 1007
    c_utf8 = UnixWsClient(ws_sock, protocol="side2.v2")
    assert c_utf8.status == 101
    _ = c_utf8.recv_json()  # welcome
    c_utf8.send_frame(0x1, b"\xff\xfe\xfd", fin=True, masked=True)
    op, payload = c_utf8.recv_frame()
    assert op == 0x8 and struct.unpack(">H", payload[:2])[0] == 1007, (op, payload)
    c_utf8.close()

    # Unmasked client frame -> close code 1002
    c_unmasked = UnixWsClient(ws_sock, protocol="side2.v2")
    assert c_unmasked.status == 101
    _ = c_unmasked.recv_json()
    c_unmasked.send_frame(0x1, b'{"type":"ping","id":1}', fin=True, masked=False)
    op, payload = c_unmasked.recv_frame()
    assert op == 0x8 and struct.unpack(">H", payload[:2])[0] == 1002, (op, payload)
    c_unmasked.close()

    for body, expected in ((b"\x03", 1002), (struct.pack(">H", 1006), 1002),
                           (struct.pack(">H", 1000) + b"\xff", 1007),
                           (struct.pack(">H", 1001) + b"away", 1001)):
        peer = UnixWsClient(ws_sock)
        peer.recv_json()
        peer.send_frame(8, body)
        op, payload = peer.recv_frame()
        assert op == 8 and struct.unpack(">H", payload[:2])[0] == expected, (op, payload)
        peer.close()

    return c, welcome


def test_full_lifecycle_and_s2f2(c: UnixWsClient, tmpdir: str):
    # Space create + rename
    sp = c.call("space.create", {"name": "alpha", "cwd": tmpdir})
    assert sp["ok"] is True, sp
    space_id = sp["payload"]["space_id"]
    assert isinstance(space_id, str) and space_id.isdigit()

    sp2 = c.call("space.rename", {"space_id": space_id, "name": "alpha-renamed"})
    assert sp2["ok"] is True and sp2["payload"]["name"] == "alpha-renamed", sp2

    # Workbench passes peer_id alongside the request id. Do not connect
    # to a real network endpoint in this fixture.
    peer = {"peer_id": "workbench-test", "ssh": "test.invalid", "auto_connect": False}
    reply = c.call("fleet.peer.upsert", peer)
    assert reply["ok"] and reply["payload"]["id"] == peer["peer_id"], reply
    assert not c.call("fleet.peer.remove")["ok"]
    assert any(p["id"] == peer["peer_id"] for p in c.call("fleet.status")["payload"]["hosts"])
    assert c.call("fleet.peer.remove", {"peer_id": peer["peer_id"]})["ok"]
    assert all(p["id"] != peer["peer_id"] for p in c.call("fleet.status")["payload"]["hosts"])

    # Terminal create -> terminal.created event
    tc = c.call(
        "terminal.create",
        {
            "cols": 80,
            "rows": 24,
            "cwd": tmpdir,
            "argv": [
                "/bin/sh",
                "-c",
                "stty -echo; printf 'READY_PROMPT\\n'; IFS= read -r line; printf 'ECHO:%s\\n' \"$line\"; sleep 30",
            ],
        },
    )
    assert tc["ok"] is True, tc
    sid = tc["payload"]["session_id"]
    assert isinstance(sid, str) and sid.isdigit()
    ev_created = c.wait_event(
        lambda e: e["event"] == "terminal.created" and e["payload"]["session_id"] == sid
    )
    assert ev_created["payload"]["cause"] == "created", ev_created
    assert isinstance(ev_created["cursor"], str) and isinstance(ev_created["epoch"], str)

    assert c.call("space.select", {"space_id": space_id})["ok"]
    assert c.call("agent.list")["ok"]
    # Built-in text editor/LSP was retired in the Rust port: buffer.list is empty and buffer.open is rejected.
    assert c.call("buffer.list")["payload"]["buffers"] == []
    assert not c.call("buffer.open", {"path": str(Path(tmpdir) / "review.txt")})["ok"]
    # Tab create + rename + terminal rename
    tab = c.call("tab.create", {"space_id": space_id, "title": "term-tab", "session_id": sid})
    assert tab["ok"] is True, tab
    tab_id = tab["payload"]["tab_id"]
    assert isinstance(tab_id, str) and tab_id.isdigit()

    assert c.call("tab.select", {"space_id": space_id, "tab_id": tab_id})["ok"]
    rev = c.call("workspace.get")["payload"]["workspace_rev"]
    edit = {"tab_id": tab_id, "workspace_rev": rev, "nodes": [{"origin": 0}],
            "active_leaf": 0, "pinned": True}
    assert not c.call("tab.update", dict(edit, nodes=[{"origin": 5}]))["ok"]
    assert c.call("tab.update", edit)["payload"]["pinned"]
    assert not c.call("tab.update", edit)["ok"], "stale workspace revision must fail"
    tab_ren = c.call("tab.rename", {"tab_id": tab_id, "title": "term-tab-2"})
    assert tab_ren["ok"] is True and tab_ren["payload"]["title"] == "term-tab-2", tab_ren

    term_ren = c.call("terminal.rename", {"session_id": sid, "name": "my-shell"})
    assert term_ren["ok"] is True, term_ren

    ws_get = c.call("workspace.get")
    assert ws_get["ok"] is True
    found_pane = False
    for t in ws_get["payload"]["tabs"]:
        if t["tab_id"] == tab_id:
            assert t["active_shell_index"] == 0, t
            assert t["active_session_id"] == sid, t
            assert isinstance(t["shells"], list) and len(t["shells"]) == 1, t
            assert t["shells"] == t["panes"], t
            assert t["shells"][0]["session_id"] == sid and t["shells"][0]["pane_name"] == "my-shell", t
            for n in t["nodes"]:
                if n["session_id"] == sid and n["pane_name"] == "my-shell":
                    found_pane = True
    assert found_pane, ws_get

    # First-class flat shell APIs: tab.add_shell + tab.select_shell
    add_sh = c.call(
        "tab.add_shell",
        {
            "tab_id": tab_id,
            "name": "worker-2",
            "cwd": tmpdir,
            "command": "printf 'FLAT_SHELL_OK\\n'; sleep 30",
        },
    )
    assert add_sh["ok"] is True, add_sh
    sid2 = add_sh["payload"]["session_id"]
    assert isinstance(sid2, str) and sid2.isdigit() and sid2 != sid, add_sh
    assert add_sh["payload"]["tab_id"] == tab_id, add_sh
    assert add_sh["payload"]["pane_name"] == "worker-2", add_sh
    assert add_sh["payload"]["active_leaf"] == 1, add_sh

    # Verify workspace.get reflects 2 flat shells with active_shell_index=1
    ws_two = c.call("workspace.get")
    assert ws_two["ok"] is True, ws_two
    tab_two = next(t for t in ws_two["payload"]["tabs"] if t["tab_id"] == tab_id)
    assert len(tab_two["shells"]) == 2 and tab_two["shells"] == tab_two["panes"], tab_two
    assert tab_two["active_shell_index"] == 1 and tab_two["active_session_id"] == sid2, tab_two
    assert tab_two["shells"][1]["session_id"] == sid2 and tab_two["shells"][1]["pane_name"] == "worker-2", tab_two

    # Select first shell by session_id
    sel1 = c.call("tab.select_shell", {"tab_id": tab_id, "session_id": sid})
    assert sel1["ok"] is True and sel1["payload"]["active_leaf"] == 0 and sel1["payload"]["session_id"] == sid, sel1

    # A session-scoped view renumbers the second shell to zero. Mutating
    # that selection must retain the other shell and the owner's indices.
    scoped = c.call("token.issue", dict(label="second shell", session_ids=[sid2],
                                        scopes="workspace:read,workspace:write"))
    assert scoped["ok"]
    with closing(UnixWsClient(c.sock.getpeername(), extra_headers={
        "Authorization": "Bearer " + scoped["payload"]["token"]
    })) as second:
        views = second.recv_json()["workspace"]["tabs"]
        view = next(t for t in views if t["tab_id"] == tab_id)
        assert [n["session_id"] for n in view["nodes"]] == [sid2], view
        selected = second.call("tab.select_shell", {"tab_id": tab_id, "index": 0})
        assert selected["ok"] and selected["payload"]["active_leaf"] == 0, selected
        assert selected["payload"]["session_id"] == sid2
        assert not second.call("tab.rename", dict(tab_id=tab_id, title="hidden"))["ok"]
        assert not second.call("tab.close", dict(tab_id=tab_id))["ok"]
        assert not second.call("space.delete", dict(space_id=space_id))["ok"]
    assert c.call("token.revoke", {"token_id": scoped["payload"]["token_id"]})["ok"]
    tabs = c.call("workspace.get")["payload"]["tabs"]
    owner_tab = next(t for t in tabs if t["tab_id"] == tab_id)
    assert owner_tab["active_leaf"] == 1 and len(owner_tab["nodes"]) == 2, owner_tab

    # Select second shell by flat index
    sel2 = c.call("tab.select_shell", {"tab_id": tab_id, "index": 1})
    assert sel2["ok"] is True and sel2["payload"]["active_leaf"] == 1 and sel2["payload"]["session_id"] == sid2, sel2

    # Clean up extra shell terminal before proceeding
    assert c.call("terminal.close", {"session_id": sid2, "signal": "SIGKILL"})["ok"] is True

    # Attach with binary_frames: true -> S2F2 snapshot & live PTY diff
    att = c.call("terminal.attach", {"session_id": sid, "binary_frames": True})
    assert att["ok"] is True and att["payload"]["binary_frames"] is True, att
    snap = c.wait_binary(lambda f: f["session_id"] == int(sid) and f["is_snapshot"])
    assert snap["cols"] == 80 and snap["rows"] == 24, snap

    # Wait until READY_PROMPT appears in S2F2 frames
    def screen_contains(frame_dict, needle):
        return any(needle in txt for txt in frame_dict["dirty_rows"].values())

    if not screen_contains(snap, "READY_PROMPT"):
        c.wait_binary(lambda f: f["session_id"] == int(sid) and screen_contains(f, "READY_PROMPT"))

    # Send terminal input and verify live S2F2 output decoding
    inp = c.call("terminal.input", {"session_id": sid, "data": "S2F2_LIVE_42\n"})
    assert inp["ok"] is True, inp
    live_f = c.wait_binary(
        lambda f: f["session_id"] == int(sid) and screen_contains(f, "ECHO:S2F2_LIVE_42")
    )
    assert live_f["session_id"] == int(sid)
    assert not live_f["is_snapshot"] and 0 < len(live_f["dirty_rows"]) < live_f["rows"], live_f

    # A second viewer with a size request must update the first observer
    # even when the program is asleep and produces no further PTY output.
    other = UnixWsClient(c.sock.getpeername())
    try:
        assert other.recv_json()["buffer_review"] is False
        for params in (dict(cols=513, rows=1), dict(cols=400, rows=400),
                       dict(cols=80, rows=24, cell_w_px=65536)):
            assert not other.call("terminal.attach", dict(session_id=sid, **params))["ok"]
        assert other.call("terminal.attach", dict(session_id=sid, cols=91, rows=27,
                                                  cell_w_px=8, cell_h_px=16))["ok"]
        resized = c.wait_binary(lambda f: f["session_id"] == int(sid) and f["cols"] == 91)
        assert resized["rows"] == 27 and resized["is_snapshot"], resized
    finally:
        other.close()

    # Scrollback read
    sb = c.call("terminal.scrollback", {"session_id": sid, "start_row": 0, "max_rows": 50})
    assert sb["ok"] is True, sb
    assert sb["payload"]["session_id"] == sid
    assert sb["payload"]["start_row"] == 0, sb
    assert isinstance(sb["payload"]["total"], str) and sb["payload"]["total"].isdigit()

    # Additional methods: resize, paste, clear_flags, prompt.list, fleet.status, transcript.subscribe stub
    assert c.call("terminal.resize", {"session_id": sid, "cols": 90, "rows": 28})["ok"] is True
    assert c.call("terminal.paste", {"session_id": sid, "text": ""})["ok"] is True
    assert c.call("terminal.clear_flags", {"session_id": sid})["ok"] is True
    pl = c.call("prompt.list")
    assert pl["ok"] is True and isinstance(pl["payload"]["prompts"], list), pl
    fs = c.call("fleet.status")
    assert fs["ok"] is True and isinstance(fs["payload"]["hosts"], list), fs
    ts = c.call("transcript.subscribe", {"session_id": sid})
    assert ts["ok"] is False and ts["error"]["code"] == "not_found", ts
    assert c.call("terminal.detach", {"session_id": sid})["ok"] is True

    # Closing the tab while terminal is retained emits terminal.detached (NOT removed!)
    tclose = c.call("tab.close", {"tab_id": tab_id})
    assert tclose["ok"] is True, tclose
    ev_det = c.wait_event(
        lambda e: e["event"] == "terminal.detached" and e["payload"]["session_id"] == sid
    )
    assert ev_det["payload"]["cause"] == "tab_closed", ev_det

    # First terminal.close on live terminal sends SIGHUP/SIGTERM -> emits terminal.exited, NOT terminal.removed
    c.events.clear()
    cl1 = c.call("terminal.close", {"session_id": sid, "signal": "SIGKILL"})
    assert cl1["ok"] is True, cl1
    ev_exit = c.wait_event(
        lambda e: e["event"] == "terminal.exited" and e["payload"]["session_id"] == sid
    )
    assert ev_exit["payload"]["session_id"] == sid
    # Confirm terminal is still retained (not removed yet)
    tlist = c.call("terminal.list")
    assert any(t["session_id"] == sid and not t["alive"] for t in tlist["payload"]["terminals"]), tlist
    assert not any(
        e["event"] == "terminal.removed" and e["payload"]["session_id"] == sid
        for e in c.events
    ), "terminal.removed must NOT be emitted on first TerminalClose of live terminal"

    # Second terminal.close destroys the exited terminal and emits terminal.removed
    cl2 = c.call("terminal.close", {"session_id": sid, "signal": 0})
    assert cl2["ok"] is True, cl2
    ev_rem = c.wait_event(
        lambda e: e["event"] == "terminal.removed" and e["payload"]["session_id"] == sid
    )
    assert ev_rem["payload"]["cause"] == "closed", ev_rem
    tlist2 = c.call("terminal.list")
    assert not any(t["session_id"] == sid for t in tlist2["payload"]["terminals"]), tlist2

    # Space delete
    sdel = c.call("space.delete", {"space_id": space_id})
    assert sdel["ok"] is True, sdel


def test_resume_contract(ws_sock: str, c: UnixWsClient, tmpdir: str):
    ping1 = c.call("ping", {"nonce": 1})
    assert ping1["ok"] is True
    epoch = ping1["payload"]["epoch"]
    start_cursor = ping1["payload"]["cursor"]

    sp = c.call("space.create", {"name": "resume-space", "cwd": tmpdir})
    assert sp["ok"] is True
    sp_id = sp["payload"]["space_id"]
    sp_ren = c.call("space.rename", {"space_id": sp_id, "name": "resume-space-2"})
    assert sp_ren["ok"] is True

    # Resume from a fresh connection with (epoch, start_cursor) -> gets missed events
    c2 = UnixWsClient(ws_sock, protocol="side2.v2")
    assert c2.status == 101
    _ = c2.recv_json()  # welcome
    res = c2.call("resume", {"epoch": epoch, "cursor": start_cursor})
    assert res["ok"] is True, res
    assert res["payload"]["resync_required"] is False, res
    assert res["payload"]["epoch"] == epoch
    evs = res["payload"]["events"]
    assert len(evs) >= 2, res
    ws_names = [
        s["name"]
        for e in evs
        if e["event"] == "workspace.updated"
        for s in e["payload"]["spaces"]
        if s["space_id"] == sp_id
    ]
    assert "resume-space" in ws_names and "resume-space-2" in ws_names, evs

    # Wrong epoch -> resync_required: true
    res_bad_epoch = c2.call("resume", {"epoch": "99999999999999999", "cursor": start_cursor})
    assert res_bad_epoch["ok"] is True and res_bad_epoch["payload"]["resync_required"] is True, res_bad_epoch

    # Future cursor -> resync_required: true
    cur_now = int(res["payload"]["cursor"])
    res_future = c2.call("resume", {"epoch": epoch, "cursor": str(cur_now + 50)})
    assert res_future["ok"] is True and res_future["payload"]["resync_required"] is True, res_future

    # Overflow 512-entry event ring -> old cursor requires resync
    for i in range(525):
        r = c.call("space.rename", {"space_id": sp_id, "name": f"r-{i}"})
        assert r["ok"] is True, r
        c.events.clear()
    res_old = c2.call("resume", {"epoch": epoch, "cursor": start_cursor})
    assert res_old["ok"] is True and res_old["payload"]["resync_required"] is True, res_old
    c2.close()


def test_scope_attenuation(exe: str, root: Path):
    proc, _, ws_sock = start_daemon(
        exe,
        root,
        env_extra={"SIDE2_WS_V2_DEFAULT_SCOPES": "workspace:read,term:read"},
    )
    try:
        c = UnixWsClient(ws_sock, protocol="side2.v2")
        assert c.status == 101
        w = c.recv_json()
        assert w["type"] == "welcome"

        # Allowed reads
        assert c.call("ping")["ok"] is True
        assert c.call("workspace.get")["ok"] is True
        assert c.call("terminal.list")["ok"] is True

        # Denied writes / lifecycle / unknown methods
        for method, params in [
            ("terminal.input", {"session_id": "1", "data": "hi"}),
            ("space.create", {"name": "blocked", "cwd": str(root)}),
            ("tab.close", {"tab_id": "1"}),
            ("terminal.close", {"session_id": "1"}),
            ("nonexistent.method", {}),
        ]:
            resp = c.call(method, params)
            assert resp["ok"] is False, f"{method} should be denied: {resp}"
            assert resp["error"]["code"] == "permission_denied", (method, resp)
        c.close()
    finally:
        stop_daemon(proc)


# --- Minimal binary IPC helpers to verify FleetBind ClientNegotiate replay_gap ---
def ipc_encode(op: int, req_id: int, body: bytes) -> bytes:
    payload = struct.pack(">HQ", op, req_id) + body
    return struct.pack(">I", len(payload)) + payload


def ipc_str(s: str) -> bytes:
    b = s.encode("utf-8")
    return struct.pack(">I", len(b)) + b


def ipc_recv(sock: socket.socket):
    def exact(n):
        buf = b""
        while len(buf) < n:
            part = sock.recv(n - len(buf))
            if not part:
                raise EOFError("ipc closed")
            buf += part
        return buf
    (plen,) = struct.unpack(">I", exact(4))
    data = exact(plen)
    op, req_id = struct.unpack_from(">HQ", data, 0)
    return op, req_id, data[10:]


def test_fleet_replay_gap(exe: str, root: Path):
    p1, sock1, _ = start_daemon(exe, root / "d1")
    p2, sock2, _ = start_daemon(exe, root / "d2")
    try:
        s = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
        s.settimeout(5.0)
        s.connect(sock1)
        # Hello(v8, "fleet-test") -> op 0
        s.sendall(ipc_encode(0, 1, struct.pack(">H", 8) + ipc_str("fleet-test")))
        op, rid, _ = ipc_recv(s)
        assert op == 1 and rid == 1, (op, rid)

        # FleetPeerUpsert (op 123): FleetPeerSpec{id, label, ssh, ssh_fallbacks[], cmd[], auto_connect}
        cmd_list = [exe, "ctl", "--socket", sock2, "connect"]
        spec_body = (
            ipc_str("peer2")
            + ipc_str("Peer Two")
            + ipc_str("")
            + struct.pack(">I", 0)
            + struct.pack(">I", len(cmd_list))
            + b"".join(ipc_str(x) for x in cmd_list)
            + struct.pack(">B", 1)
        )
        s.sendall(ipc_encode(123, 2, spec_body))
        op, rid, _ = ipc_recv(s)
        assert op == 31 and rid == 2, (op, rid)  # Ack

        # Wait for peer2 to connect by polling FleetBind
        bound = None
        deadline = time.time() + 6.0
        while time.time() < deadline:
            b = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
            b.settimeout(5.0)
            b.connect(sock1)
            b.sendall(ipc_encode(127, 1, ipc_str("peer2")))  # FleetBind
            op, rid, _ = ipc_recv(b)
            if op == 31:
                bound = b
                break
            b.close()
            time.sleep(0.05)
        assert bound is not None, "peer2 did not connect in time"

        # Hello on bound socket
        bound.sendall(ipc_encode(0, 2, struct.pack(">H", 8) + ipc_str("bound-client")))
        op, rid, _ = ipc_recv(bound)
        assert op == 1 and rid == 2

        # ClientNegotiate (op 112) with resume_event_seq = 5 -> MUST return replay_gap == True!
        # caps = WireCapEventReplay | WireCapLifecycleEvents
        want_caps = (1 << 1) | (1 << 7)
        bound.sendall(ipc_encode(112, 3, struct.pack(">QHIQ", want_caps, 16, 1024 * 1024, 5)))
        op, rid, body = ipc_recv(bound)
        assert op == 113 and rid == 3, (op, rid)  # ServerCapabilities
        caps, cur_seq, old_seq, replay_gap = struct.unpack(">QQQB", body)
        assert replay_gap == 1, f"FleetBind ClientNegotiate MUST set replay_gap=true when resume_event_seq>0, got {replay_gap}"

        # Fresh ClientNegotiate with resume_event_seq = 0 -> replay_gap == False
        bound.sendall(ipc_encode(112, 4, struct.pack(">QHIQ", want_caps, 16, 1024 * 1024, 0)))
        op, rid, body = ipc_recv(bound)
        assert op == 113 and rid == 4
        _, _, _, replay_gap0 = struct.unpack(">QQQB", body)
        assert replay_gap0 == 0, f"expected replay_gap=false for seq 0, got {replay_gap0}"

        # Open a second bound client WITHOUT WireCapLifecycleEvents and verify push filtering!
        bound_no_lc = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
        bound_no_lc.settimeout(5.0)
        bound_no_lc.connect(sock1)
        bound_no_lc.sendall(ipc_encode(127, 1, ipc_str("peer2")))
        assert ipc_recv(bound_no_lc)[0] == 31
        bound_no_lc.sendall(ipc_encode(0, 2, struct.pack(">H", 8) + ipc_str("bound-no-lc")))
        assert ipc_recv(bound_no_lc)[0] == 1
        bound_no_lc.sendall(ipc_encode(112, 3, struct.pack(">QHIQ", (1 << 1), 16, 1024 * 1024, 0)))
        assert ipc_recv(bound_no_lc)[0] == 113

        # Create a terminal on peer2 via bound client; op 2 = TerminalCreate
        tc_body = struct.pack(">HH", 80, 24) + ipc_str("/tmp") + struct.pack(">I", 2) + ipc_str("/bin/sh") + ipc_str("-c")
        tc_body = (
            struct.pack(">HH", 80, 24)
            + ipc_str("/tmp")
            + struct.pack(">I", 3)
            + ipc_str("/bin/sh")
            + ipc_str("-c")
            + ipc_str("sleep 5")
        )
        bound.sendall(ipc_encode(2, 5, tc_body))
        saw_lc_on_capable = False
        got_created = False
        created_sid = 0
        deadline = time.time() + 5.0
        while (not saw_lc_on_capable or not got_created) and time.time() < deadline:
            op, rid, body = ipc_recv(bound)
            if op == 3 and rid == 5:
                (created_sid,) = struct.unpack_from(">Q", body, 0)
                got_created = True
            elif op == 131 and rid == 0:  # TerminalLifecycleEvent
                saw_lc_on_capable = True
        assert got_created and saw_lc_on_capable, (got_created, saw_lc_on_capable)

        # Verify bound_no_lc receives Workspace/TerminalStatus/etc but NEVER op 131 (TerminalLifecycleEvent)
        bound_no_lc.sendall(ipc_encode(4, 4, b""))  # TerminalList -> op 5
        saw_lc_on_incapable = False
        while True:
            op, rid, _ = ipc_recv(bound_no_lc)
            if op == 131:
                saw_lc_on_incapable = True
            if op == 5 and rid == 4:
                break
        assert not saw_lc_on_incapable, "bound client without WireCapLifecycleEvents must NOT receive TerminalLifecycleEvent"

        # Clean up terminal on peer2
        bound.sendall(ipc_encode(13, 6, struct.pack(">Qi", created_sid, 9)))  # TerminalClose SIGKILL
        bound_no_lc.close()
        bound.close()
        s.close()
    finally:
        stop_daemon(p1)
        stop_daemon(p2)


def test_default_and_disabled_ws_unix(exe: str, root: Path):
    # Default: sibling ws.sock created automatically next to --socket
    p_def, _, ws_def = start_daemon(
        exe, root / "default_ws", explicit_ws_unix=False, expect_ws_sock=True
    )
    try:
        c = UnixWsClient(ws_def, protocol="side2.v2")
        assert c.status == 101
        w = c.recv_json()
        assert w["type"] == "welcome"
        c.close()
    finally:
        stop_daemon(p_def)

    # --no-ws-unix: ws.sock must NOT be created
    p_off, _, ws_off = start_daemon(
        exe,
        root / "no_ws",
        explicit_ws_unix=False,
        expect_ws_sock=False,
        extra_args=["--no-ws-unix"],
    )
    try:
        assert not os.path.exists(ws_off), f"ws.sock must not exist with --no-ws-unix: {ws_off}"
    finally:
        stop_daemon(p_off)


def test_local_transcript_pending(proc, c: UnixWsClient, root: Path):
    """Queue two complete requests before the loop can begin discovery."""
    key = "".join(ch if ch.isalnum() else "-" for ch in str(root))
    path = root / "home" / ".claude" / "projects" / key / "pending.jsonl"
    path.parent.mkdir(parents=True)
    path.write_text(json.dumps({"type": "user", "uuid": "first",
        "message": {"role": "user", "content": "local marker"}}) + "\n")
    sid = c.call("terminal.create", {"cwd": str(root), "cols": 60, "rows": 8,
                 "argv": ["/bin/cat"]})["payload"]["session_id"]
    args = {"session_id": sid, "harness": "claude"}
    proc.send_signal(signal.SIGSTOP)
    try:
        _, status = os.waitpid(proc.pid, os.WUNTRACED)
        assert os.WIFSTOPPED(status)
        c.send_frame(1, json.dumps(dict(args, type="transcript.subscribe", id="early")).encode())
        c.send_frame(1, json.dumps(dict(session_id=sid, type="transcript.unsubscribe",
                                       id="cancel")).encode())
    finally:
        proc.send_signal(signal.SIGCONT)
    replies = {}
    while len(replies) < 2:
        msg = c.recv_json(timeout=2)
        if msg.get("type") == "response":
            replies[msg["id"]] = msg
    assert replies["early"]["error"]["code"] == "cancelled", replies
    assert replies["cancel"]["payload"]["removed"] == 0, replies
    sub = c.call("transcript.subscribe", args)
    assert sub["ok"] and len(sub["payload"]["entries"]) == 1, sub
    removed = c.call("transcript.unsubscribe", {"session_id": sid})
    assert removed["payload"]["removed"] == 1, removed
    assert c.call("terminal.close", {"session_id": sid, "signal": "SIGTERM"})["ok"]


def test_ambiguous_codex_transcript_guard(exe: str, sock: str, c: UnixWsClient, root: Path):
    """WS v2 transcript.subscribe must not silently attach another agent's rollout when cwd is shared."""
    shared_cwd = root / "shared-codex-cwd"
    shared_cwd.mkdir(parents=True, exist_ok=True)
    day_dir = root / "home" / ".codex" / "sessions" / "2026" / "12" / "20"
    day_dir.mkdir(parents=True, exist_ok=True)

    def write_rollout(stamp: str, cid: str, text: str, mtime: float):
        p = day_dir / f"rollout-2026-12-20T{stamp}-{cid}.jsonl"
        lines = [
            json.dumps({"timestamp": "2026-12-20T19:00:00Z", "type": "session_meta",
                        "payload": {"id": cid, "cwd": str(shared_cwd)}}),
            json.dumps({"timestamp": "2026-12-20T19:00:01Z", "type": "response_item",
                        "payload": {"type": "message", "id": "u1", "role": "user",
                                    "content": [{"type": "input_text", "text": text}]}}),
        ]
        p.write_text("\n".join(lines) + "\n", encoding="utf-8")
        os.utime(p, (mtime, mtime))

    id_a = "01a295ff-0000-7000-8000-00000000000a"
    id_b = "01a29600-0000-7000-8000-00000000000b"
    now = time.time()
    write_rollout("19-28-03", id_a, "esp32 tracker prompt", now - 60)
    write_rollout("19-28-50", id_b, "nightly review prompt", now - 30)

    sid_a = c.call("terminal.create", {"cwd": str(shared_cwd), "cols": 60, "rows": 8,
                   "argv": ["/bin/cat"]})["payload"]["session_id"]
    sid_b = c.call("terminal.create", {"cwd": str(shared_cwd), "cols": 60, "rows": 8,
                   "argv": ["/bin/cat"]})["payload"]["session_id"]
    try:
        for sid in (sid_a, sid_b):
            subprocess.run([exe, "ctl", "--socket", sock, "report-agent", sid,
                            "--state", "idle", "--source", "hook", "--harness", "codex"],
                           check=True, timeout=5)
        # Both are unidentified in the same cwd: neither may silently receive rollout B.
        for sid in (sid_a, sid_b):
            res = c.call("transcript.subscribe", {"session_id": sid, "harness": "codex"})
            assert res["ok"] is False and res["error"]["code"] == "not_found", (sid, res)

        # Registering explicit IDs disambiguates each session cleanly.
        subprocess.run([exe, "ctl", "--socket", sock, "register-session", sid_a,
                        "--harness", "codex", "--external-id", id_a, "--cwd", str(shared_cwd)],
                       check=True, timeout=5)
        subprocess.run([exe, "ctl", "--socket", sock, "register-session", sid_b,
                        "--harness", "codex", "--external-id", id_b, "--cwd", str(shared_cwd)],
                       check=True, timeout=5)

        sub_a = c.call("transcript.subscribe", {"session_id": sid_a, "harness": "codex"})
        sub_b = c.call("transcript.subscribe", {"session_id": sid_b, "harness": "codex"})
        assert sub_a["ok"] and any("esp32 tracker prompt" in e.get("markdown", "")
                                   for e in sub_a["payload"]["entries"]), sub_a
        assert sub_b["ok"] and any("nightly review prompt" in e.get("markdown", "")
                                   for e in sub_b["payload"]["entries"]), sub_b

        # A third unidentified session in the same cwd must still not steal sid_b's newest rollout.
        sid_c = c.call("terminal.create", {"cwd": str(shared_cwd), "cols": 60, "rows": 8,
                       "argv": ["/bin/cat"]})["payload"]["session_id"]
        try:
            subprocess.run([exe, "ctl", "--socket", sock, "report-agent", sid_c,
                            "--state", "idle", "--source", "hook", "--harness", "codex"],
                           check=True, timeout=5)
            sub_c = c.call("transcript.subscribe", {"session_id": sid_c, "harness": "codex"})
            assert sub_c["ok"] is False and sub_c["error"]["code"] == "not_found", sub_c
        finally:
            c.call("terminal.close", {"session_id": sid_c, "signal": "SIGTERM"})

        # Start-time disambiguation: a real `codex`-named foreground process sharing the same
        # cwd matches an unowned rollout whose session_meta.timestamp matches its start time,
        # even when an older unowned rollout in the same cwd has a newer file mtime.
        fake_bin = root / "fake-codex-bin"
        fake_bin.mkdir(parents=True, exist_ok=True)
        fake_codex = fake_bin / "codex"
        if not fake_codex.exists():
            fake_codex.symlink_to("/bin/sh")

        def launch(suffix):
            marker = "ready-" + suffix
            sid = c.call("terminal.create", {"cwd": str(shared_cwd), "cols": 60, "rows": 8,
                         "argv": [str(fake_codex), "-c", f": > {marker}; read -r line"]})["payload"]["session_id"]
            # The command name alone can be reported before exec and chdir.
            deadline = time.monotonic() + 3
            while not (shared_cwd / marker).exists() and time.monotonic() < deadline:
                time.sleep(.01)
            assert (shared_cwd / marker).exists()
            return sid

        import datetime
        now_dt = datetime.datetime.now(datetime.timezone.utc)
        id_old = "01a29600-0000-7000-8000-00000000000e"
        ts_old = (now_dt - datetime.timedelta(seconds=120)).strftime("%Y-%m-%dT%H:%M:%S.%f")[:-3] + "Z"
        p_old = day_dir / f"rollout-2026-12-20T22-58-00-{id_old}.jsonl"
        p_old.write_text("\n".join([
            json.dumps({"timestamp": ts_old, "type": "session_meta",
                        "payload": {"id": id_old, "timestamp": ts_old, "cwd": str(shared_cwd)}}),
            json.dumps({"timestamp": ts_old, "type": "response_item",
                        "payload": {"type": "message", "id": "uo1", "role": "user",
                                    "content": [{"type": "input_text", "text": "older conversation newer mtime"}]}}),
        ]) + "\n", encoding="utf-8")

        # The terminal knows the launcher's name before /proc necessarily
        # identifies a Codex process. Keep the probe in this state by using a
        # wrapper whose executable never becomes Codex. Neither discovery nor
        # an explicit request may fall back to an unrelated recent write.
        wrapper = fake_bin / "codex-wrapper"
        wrapper.symlink_to("/bin/cat")
        wrapped = c.call("terminal.create", {"cwd": str(shared_cwd), "cols": 60, "rows": 8,
                         "argv": [str(wrapper)]})["payload"]["session_id"]
        try:
            sub = c.call("transcript.subscribe", {"session_id": wrapped, "harness": "codex"})
            assert not sub["ok"] and sub["error"]["code"] == "not_found", sub
            terms = {t["session_id"]: t for t in c.call("terminal.list")["payload"]["terminals"]}
            assert not terms[wrapped].get("external_session_id"), terms[wrapped]
        finally:
            c.call("terminal.close", {"session_id": wrapped, "signal": "SIGTERM"})

        id_d = "01a296ff-0000-7000-8000-00000000000d"
        ts_d = datetime.datetime.now(datetime.timezone.utc).strftime("%Y-%m-%dT%H:%M:%S.%f")[:-3] + "Z"
        p_d = day_dir / f"rollout-2026-12-20T23-00-00-{id_d}.jsonl"
        p_d.write_text("\n".join([
            json.dumps({"timestamp": ts_d, "type": "session_meta",
                        "payload": {"id": id_d, "timestamp": ts_d, "cwd": str(shared_cwd)}}),
            json.dumps({"timestamp": ts_d, "type": "response_item",
                        "payload": {"type": "message", "id": "ud1", "role": "user",
                                    "content": [{"type": "input_text", "text": "start-time matched prompt"}]}}),
        ]) + "\n", encoding="utf-8")
        # Set mtimes before discovery starts. Otherwise the newer file can
        # win the first process probe by accident, masking mtime-only matching.
        os.utime(p_d, (time.time() - 1, time.time() - 1))
        os.utime(p_old, (time.time() + 10, time.time() + 10))
        sid_d = launch("d")
        try:
            sub_d = c.call("transcript.subscribe", {"session_id": sid_d, "harness": "codex"})
            assert sub_d and sub_d["ok"] and any(
                "start-time matched prompt" in e.get("markdown", "")
                for e in sub_d["payload"]["entries"]), sub_d
            assert sub_d["payload"]["meta"]["session_id"] == id_d, sub_d
        finally:
            c.call("transcript.unsubscribe", {"session_id": sid_d})
            c.call("terminal.close", {"session_id": sid_d, "signal": "SIGTERM"})

        # Two distinct conversations in the same process launch window
        # cannot safely be resolved by file modification time.
        possible = []
        for suffix in ("e", "f"):
            ts = datetime.datetime.now(datetime.timezone.utc).isoformat()
            cid = "ambiguous-" + suffix
            path = day_dir / f"rollout-2026-12-20T23-01-00-{cid}.jsonl"
            possible.append((path, cid))
            path.write_text(json.dumps({"type": "session_meta",
                "payload": {"id": cid, "timestamp": ts, "cwd": str(shared_cwd)}}) + "\n")
        sid_e = launch("e")
        try:
            ambiguous = c.call("transcript.subscribe", {"session_id": sid_e})
            assert not ambiguous["ok"] and ambiguous["error"]["code"] == "not_found", ambiguous
        finally:
            c.call("terminal.close", {"session_id": sid_e, "signal": "SIGTERM"})

        # Even legacy logs without timestamps need to be unambiguous.
        p_d.unlink()
        for path, cid in possible:
            path.write_text(json.dumps({"type": "session_meta",
                "payload": {"id": cid, "cwd": str(shared_cwd)}}) + "\n")
        legacy = launch("legacy")
        try:
            ambiguous = c.call("transcript.subscribe", {"session_id": legacy})
            assert not ambiguous["ok"] and ambiguous["error"]["code"] == "not_found", ambiguous
            possible[1][0].unlink()
            unique = c.call("transcript.subscribe", {"session_id": legacy})
            assert unique["ok"] and unique["payload"]["meta"]["session_id"] == possible[0][1], unique
        finally:
            c.call("transcript.unsubscribe", {"session_id": legacy})
            c.call("terminal.close", {"session_id": legacy, "signal": "SIGTERM"})
    finally:
        for sid in (sid_a, sid_b):
            c.call("transcript.unsubscribe", {"session_id": sid})
            c.call("terminal.close", {"session_id": sid, "signal": "SIGTERM"})


def test_transcript_stream_live(c: UnixWsClient, home_dir: Path):
    tdir = home_dir / ".claude" / "projects" / "demo"
    tdir.mkdir(parents=True, exist_ok=True)
    tfile = tdir / "live_session.jsonl"
    line1 = json.dumps({
        "type": "assistant",
        "uuid": "u1",
        "message": {
            "role": "assistant",
            "content": [
                {"type": "tool_use", "id": "call_1", "name": "Bash", "input": {"command": "echo hi"}}
            ],
        },
    }) + "\n"
    tfile.write_text(line1, encoding="utf-8")

    sub = c.call("transcript.subscribe", {
        "session_id": "999",
        "harness": "claude",
        "path": str(tfile),
    })
    assert sub["ok"] is True, sub
    p = sub["payload"]
    sub_id = p["subscription_id"]
    assert isinstance(sub_id, str) and sub_id.isdigit(), p
    assert isinstance(p["epoch"], str) and p["epoch"] == "1", p
    assert len(p["entries"]) == 1, p
    e0 = p["entries"][0]
    assert e0["role"] == "tool" and e0["status"] == "running" and e0["rev"] == 1, e0
    uid = e0["uid"]

    for _ in range(4):
        refresh = c.call("transcript.subscribe", {"session_id": "999", "harness": "claude",
                         "path": str(tfile), "epoch": p["epoch"], "cursor": p["cursor"]})
        assert refresh["payload"]["subscription_id"] == sub_id, refresh
        assert not refresh["payload"]["entries"] and not refresh["payload"]["reset"]
    shared = c.call("transcript.subscribe", {"session_id": "998", "path": str(tfile)})
    other = shared["payload"]["subscription_id"]
    assert other != sub_id

    # Append matching tool_result live and assert in-place rev=2 running->complete push!
    c.events.clear()
    line2 = json.dumps({
        "type": "user",
        "uuid": "u2",
        "message": {
            "role": "user",
            "content": [
                {"type": "tool_result", "tool_use_id": "call_1", "content": "hi\n", "is_error": False}
            ],
        },
    }) + "\n"
    with tfile.open("a", encoding="utf-8") as f:
        f.write(line2)
        f.flush()

    ev = c.wait_event(
        lambda e: e["event"] == "transcript.entries"
        and e["payload"].get("subscription_id") == sub_id
    )
    ep = ev["payload"]
    assert ep["session_id"] == "999" and ep["harness"] == "claude", ep
    assert len(ep["entries"]) == 1, ep
    e1 = ep["entries"][0]
    assert e1["uid"] == uid and e1["rev"] == 2 and e1["status"] == "complete", e1
    assert "hi" in e1["tool_result"], e1

    shared_update = c.wait_event(lambda e: e["event"] == "transcript.entries"
                                 and e["payload"]["subscription_id"] == other)
    assert shared_update["payload"]["entries"] == ep["entries"]
    unsub = c.call("transcript.unsubscribe", {"session_id": "999"})
    assert unsub["ok"] is True and unsub["payload"]["removed"] == 1, unsub
    assert not any(e.get("event") == "transcript.entries" for e in c.events)
    with tfile.open("a") as out:
        out.write(line1)
    assert c.wait_event(lambda e: e["event"] == "transcript.entries")["payload"]["subscription_id"] == other
    assert c.call("transcript.unsubscribe", {"session_id": "998"})["payload"]["removed"] == 1
    # Skip history without parsing the middle of a JSONL line, and force a
    # new snapshot even if an old cursor could fit the rebuilt stream.
    def entry(n):
        return json.dumps({"type": "assistant", "uuid": str(n), "message": {
            "role": "assistant", "content": [{"type": "text", "text": "record-" + str(n)}]}}) + "\n"
    tfile.write_text("a" * (3 * 1024 * 1024) + "\n" + "".join(entry(n) for n in range(1001)))
    fresh = c.call("transcript.subscribe", {"path": str(tfile), "session_id": "999",
                   "epoch": p["epoch"], "cursor": p["cursor"]})["payload"]
    assert fresh["reset"] and fresh["resync_required"] and fresh["meta"]["history_truncated"]
    assert fresh["meta"]["bad_lines"] == 0 and fresh["meta"]["dropped_entries"] == 401
    assert len(fresh["entries"]) == 600 and fresh["entries"][0]["markdown"] == "record-401"
    assert fresh["entries"][-1]["markdown"] == "record-1000"
    with tfile.open("a") as out:
        out.write(entry(1001))
    delta = c.wait_event(lambda e: e["event"] == "transcript.entries")["payload"]
    assert delta["meta"]["first_display_pos"] == 402 and len(delta["entries"]) == 1
    assert c.call("transcript.unsubscribe", {"session_id": "999"})["payload"]["removed"] == 1


def register_peer(exe, sock_hub, sock_peer):
    with socket.socket(socket.AF_UNIX, socket.SOCK_STREAM) as ipc:
        ipc.settimeout(5.0)
        ipc.connect(sock_hub)
        ipc.sendall(ipc_encode(0, 1, struct.pack(">H", 8) + ipc_str("fleet-wsv2-setup")))
        op, rid, _ = ipc_recv(ipc)
        assert op == 1 and rid == 1, (op, rid)

        cmd_list = [exe, "ctl", "--socket", sock_peer, "connect"]
        spec_body = (
            ipc_str("peer2")
            + ipc_str("Peer Two")
            + ipc_str("")
            + struct.pack(">I", 0)
            + struct.pack(">I", len(cmd_list))
            + b"".join(ipc_str(x) for x in cmd_list)
            + struct.pack(">B", 1)
        )
        ipc.sendall(ipc_encode(123, 2, spec_body))
        op, rid, _ = ipc_recv(ipc)
        assert op == 31 and rid == 2, (op, rid)


def test_owner_revision(exe: str, root: Path, legacy=False):
    # Hold back WorkspaceStateUpdated pushes after the initial snapshot.
    # The stale request then passes the hub check and reaches the real owner.
    hub, ipc, ws_hub = start_daemon(exe, root / "hub")
    peer, ipc_peer, ws_peer = start_daemon(exe, root / "peer")
    listener = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
    listener.settimeout(6)
    relay_path = str(root / "relay")
    listener.bind(relay_path)
    listener.listen(1)
    forwarded = []

    def relay():
        with listener.accept()[0] as front, socket.socket(socket.AF_UNIX) as back:
            back.connect(ipc_peer)
            try:
                while True:
                    readable, _, _ = select.select([front, back], [], [], 8)
                    if not readable:
                        return
                    for src in readable:
                        op, rid, body = ipc_recv(src)
                        if src is front:
                            forwarded.append(op)
                            if op == 135:  # mutate after WorkspaceGet, before the shell starts
                                assert owner.call("tab.rename", {"tab_id": tid, "title": "race-winner"})["ok"]
                            back.sendall(ipc_encode(op, rid, body))
                        elif op != 76:  # Suppress only workspace pushes.
                            if legacy and op == 113:  # ServerCapabilities
                                caps, = struct.unpack_from(">Q", body)
                                body = struct.pack(">Q", caps & ~((1 << 8) | (1 << 9) | (1 << 10) | (1 << 11))) + body[8:]
                            front.sendall(ipc_encode(op, rid, body))
            except (EOFError, ConnectionError):
                return

    thread = threading.Thread(target=relay, daemon=True)
    try:
        owner = UnixWsClient(ws_peer)
        assert owner.recv_json()["type"] == "welcome"
        space = owner.call("space.create", {"name": "own", "cwd": str(root)})["payload"]
        tab = owner.call("tab.create", {"space_id": space["space_id"], "title": "base"})["payload"]
        tid = tab["tab_id"]
        thread.start()
        register_peer(exe, ipc, relay_path)
        c = UnixWsClient(ws_hub)
        assert c.recv_json()["type"] == "welcome"
        deadline = time.monotonic() + 6
        while True:
            hosts = c.call("fleet.status")["payload"]["hosts"]
            if any(h["id"] == "peer2" and h["state"] == "connected" for h in hosts):
                break
            assert time.monotonic() < deadline, hosts
            time.sleep(0.03)
        remote = {"host": "peer2", "tab_id": tid}
        rev = c.call("workspace.get", {"host": "peer2"})["payload"]["workspace_rev"]
        assert owner.call("tab.rename", {"tab_id": tid, "title": "winner"})["ok"]
        winner = owner.call("workspace.get")["payload"]
        assert winner["workspace_rev"] != rev
        reply = c.call("tab.update", dict(remote, workspace_rev=rev, active_leaf=0,
                                         nodes=[{"origin": 0}], title="late"))
        assert not reply["ok"], reply
        if legacy:
            assert "peer lacks" in reply["error"]["message"], reply
            assert not c.call("tab.add_shell", remote)["ok"]
            assert 133 not in forwarded and 135 not in forwarded and 2 not in forwarded, forwarded
            sig = c.call("terminal.signal", {"host": "peer2", "session_id": "1", "signal": "INT"})
            assert not sig["ok"] and "peer lacks" in sig["error"]["message"], sig
            assert 134 not in forwarded and 13 not in forwarded, forwarded
            image = c.call("image.upload", {"host": "peer2", "session_id": "1",
                                           "mime_type": "image/png", "data_base64": "YQ=="})
            assert not image["ok"] and image["error"]["code"] == "image_unsupported", image
            assert 138 not in forwarded, "upload must never reach an old peer"
        else:
            assert 133 in forwarded and reply["error"]["code"] == "revision_conflict", reply
        assert 82 not in forwarded, "unexpected downgrade to unconditional TabUpdate"
        assert owner.call("workspace.get")["payload"] == winner
        assert c.call("workspace.get", {"host": "peer2"})["payload"] == dict(winner, host="peer2")
        if not legacy:
            marker = root / "must-not-start"
            rejected = c.call("tab.add_shell", dict(remote, cwd=str(root),
                              argv=["/bin/sh", "-c", "touch must-not-start"]))
            assert not rejected["ok"] and rejected["error"]["code"] == "revision_conflict", rejected
            assert 135 in forwarded and 2 not in forwarded and 13 not in forwarded, forwarded
            assert not owner.call("terminal.list")["payload"]["terminals"]
            assert owner.call("workspace.get")["payload"]["tabs"][0]["title"] == "race-winner"
            assert not marker.exists()
        c.close()
        owner.close()
    finally:
        stop_daemon(hub)
        stop_daemon(peer)
        listener.close()
        if thread.ident is not None:
            thread.join(timeout=2)


def test_forked_peer_fd_reuse(exe: str, root: Path):
    # Race the peer child's exec against immediate reuse of its inherited IPC
    # descriptor. A stale EPOLLHUP must never close the new WebSocket.
    peer, sock_peer, _ = start_daemon(exe, root / "peer")
    try:
        for i in range(16):
            hub, ipc, ws = start_daemon(exe, root / str(i))
            try:
                register_peer(exe, ipc, sock_peer)
                c = UnixWsClient(ws)
                assert c.status == 101 and c.recv_json()["type"] == "welcome"
                c.close()
            finally:
                stop_daemon(hub)
    finally:
        stop_daemon(peer)


def test_agent_indicators(exe: str, root: Path):
    """Check the hooks and native question screens with inert PTYs, no agent accounts."""
    profiles = {
        "agy": ("PreInvocation", "> 1. Foo\n  2. Bar\n↑/↓ Navigate · enter Select · esc Skip\nesc to cancel"),
        "codex": ("UserPromptSubmit", "› 1. Foo\n  2. Bar\ntab to add notes | enter to submit answer | esc to interrupt"),
        "claude": ("UserPromptSubmit", "❯ 1. Foo\n  2. Bar\nEnter to select · ↑/↓ to navigate · Esc to cancel"),
    }
    with ExitStack() as stack:
        proc, ipc, ws = start_daemon(exe, root)
        stack.callback(stop_daemon, proc)
        viewer = stack.enter_context(closing(UnixWsClient(ws)))
        assert viewer.recv_json()["type"] == "welcome"
        ctl = Path(exe).absolute().with_name("side2ctl")
        for harness, (submit, choices) in profiles.items():
            cfg = root / (harness + ".json")
            subprocess.run([ctl, "--socket", ipc, "hook-install", harness, "--config-path", cfg],
                           check=True, capture_output=True, timeout=5)
            hooks = json.loads(cfg.read_text())["side2" if harness == "agy" else "hooks"]
            argv = ["/bin/sh", "-c", "stty -echo; echo READY; exec /bin/cat"]
            sid = viewer.call("terminal.create", {"argv": argv, "cwd": str(root),
                                                  "cols": 100, "rows": 24})["payload"]["session_id"]
            assert viewer.call("terminal.attach", {"session_id": sid, "binary_frames": True})["ok"]
            viewer.wait_binary(lambda frame: "READY" in str(frame))
            env = dict(os.environ, SIDE2_SOCKET=ipc, SIDE2_SESSION_ID=sid,
                       PATH=str(ctl.parent) + os.pathsep + os.environ["PATH"])

            def hook(event, **extra):
                command = hooks[event][0]
                if harness != "agy":
                    command = command["hooks"][0]
                identity = "conversationId" if harness == "agy" else "session_id"
                payload = {identity: harness + "-test", "hook_event_name": event, **extra}
                subprocess.run(["sh", "-c", command["command"]], env=env, text=True,
                               input=json.dumps(payload), check=True, capture_output=True, timeout=5)

            # One redraw can repeat the same state. A previously queued
            # "working" sample must never satisfy the post-question check.
            cursor = 0

            def expect(state, source):
                nonlocal cursor
                event = viewer.wait_event(lambda e: e["event"] == "terminal.status"
                                          and int(e["cursor"]) > cursor
                                          and e["payload"].get("session_id") == sid
                                          and e["payload"].get("agent_state") == state
                                          and e["payload"].get("source") == source, timeout=3)
                cursor = int(event["cursor"])
                rows = viewer.call("terminal.list")["payload"]["terminals"]
                row = next(t for t in rows if t["session_id"] == sid)
                assert (row["harness"], row["agent_state"]) == (harness, state), row

            def render(body):
                assert viewer.call("terminal.input", {"session_id": sid, "data": "\x1b[2J\x1b[H" + body + "\n"})["ok"]

            hook(submit)
            expect("working", "hook")
            render("Question 1/2\nChoose foobar?\n" + choices)
            expect("blocked", "screen:question")
            render("Continuing")
            expect("working", "hook")
            if harness == "codex":
                hook("PermissionRequest")
                expect("blocked", "hook")
                hook("SessionStart", source="compact")
                assert subprocess.check_output([ctl, "--socket", ipc, "wait", sid, "--timeout", "0"],
                                               timeout=5, text=True).split()[0] == "blocked"
            elif harness == "claude":
                hook("Notification", notification_type="permission_prompt")
                expect("blocked", "hook")
                hook("PreToolUse")
                expect("working", "hook")
            hook("Stop")
            expect("idle", "hook")


def test_nanocoder(exe: str, root: Path, held: bool):
    """Simulate a Node package launcher and a shell using only inert local PTYs."""
    with ExitStack() as stack:
        proc, ipc, path = start_daemon(exe, root, {"PATH": str(root)},
                                       extra_args=["--holders"] if held else [])
        stack.callback(stop_daemon, proc)
        ws = stack.enter_context(closing(UnixWsClient(path)))
        assert ws.recv_json()["type"] == "welcome"

        def call(op, **params):
            r = ws.call(op, params)
            assert r["ok"], (op, r)
            return r["payload"]

        missing = ws.call("terminal.create", {"argv": ["nanocoder"], "cwd": str(root)})
        assert not missing["ok"] and "nanocoder" in str(missing["error"]), missing
        node = root / "node"
        shutil.copy("/bin/sh", node)
        script = root / "node_modules/@nanocollective/nanocoder/dist/cli.js"
        script.parent.mkdir(parents=True)
        # The fake Node is sh. No external npm, command file, or provider is run.
        script.write_text(r"""
        show() { printf '\033[2J\033[H'; printf '%s\n' "$@"; }
        prompt() { show 'Allow once' '╭────────────╮' '│ > Ask anything... │' "$@" '╰────────────╯' '▶ normal mode on'; }
        prompt
        while read -r action; do
            case "$action" in
              work) prompt '│ ⠋ Press Esc to cancel · ctrl-o expand │' ;;
              wait) show '╭────╮' '│ Yes, execute │' '│ No, cancel execution │' '│ Press Escape to cancel │' '╰────╯' ;;
              ask) show '╭────╮' '│ Alpha │' '│ ↑/↓ to move · Enter to select · Esc to │' '│ cancel │' '╰────╯' ;;
              ready) prompt ;;
              pause) kill -STOP "$$"; prompt ;;
              quit) exit 0 ;;
            esac
        done
        """)
        (root / "nanocoder").symlink_to(script)
        shutil.copy(script, root / "cli.js")
        sid = call("terminal.create", cwd=str(root), cols=84, rows=26,
                   argv=["/bin/sh", "-c", "set -m; node cli.js; node nanocoder --resume short; "
                         "read -r resume; fg; exec /bin/cat"])["session_id"]
        if held:
            track_fixture_holder(stack, root, sid)
        stack.callback(close_fixture_terminal, ws, sid)

        def send(action):
            call("terminal.input", session_id=sid, data=action + "\n")

        def expect(state, harness="nanocoder", question=False):
            until = time.monotonic() + 4
            while time.monotonic() < until:
                row = next(r for r in call("terminal.list")["terminals"] if r["session_id"] == sid)
                meta = next(r for r in call("agent.snapshot")["sessions"] if r["session_id"] == sid)
                if ((row["harness"], row["agent_state"], row["question_pending"]) ==
                        (harness, state, question) and (meta["harness"] or "") == harness
                        and meta["state"] == state):
                    assert not row["external_session_id"] and not meta["can_message"]
                    assert not call("prompt.list")["prompts"]
                    return meta
                time.sleep(.05)
            raise AssertionError((state, row, meta))

        # The exact same screen in an unrelated cli.js cannot select this harness.
        time.sleep(.45)
        assert not call("terminal.list")["terminals"][0]["harness"]
        send("quit")
        expect("idle")
        # Job control can return the PTY to the shell without killing the agent.
        send("pause")
        expect("unknown", harness="")
        send("resume")
        expect("idle")
        # An instantaneous reply need never draw a spinner. The hook must
        # create a distinct, bounded round even on a completely static PTY.
        def report():
            return subprocess.check_output(
                [exe, "ctl", "--socket", ipc, "report-agent", sid, "--state", "working",
                 "--source", "hook", "--harness", "nanocoder"], text=True, timeout=5)

        fast = set()
        for _ in range(2):
            assert report().startswith("working")
            done = expect("idle")
            assert done["round_state"] == "ended"
            fast.add(done["round_id"])
        assert len(fast) == 2
        # An explicit operator status (no harness argument) takes precedence.
        for state, expected in (("blocked", "blocked"), ("unknown", "idle")):
            subprocess.check_call(
                [exe, "ctl", "--socket", ipc, "report-agent", sid, "--state", state,
                 "--source", "report"], stdout=subprocess.DEVNULL, timeout=5)
            expect(expected)
        send("work")
        first = expect("working")["round_id"]
        assert first not in fast
        report()
        send("wait")
        assert expect("blocked")["needs_input"]
        send("ask")
        assert expect("blocked", question=True)["round_id"] == first
        send("ready")
        done = expect("idle")
        assert done["round_state"] == "ended" and done["outcome"] is None
        send("work")
        assert expect("working")["round_id"] != first
        send("quit")
        assert expect("unknown", harness="")["round_id"] is None


def test_fleet_metadata_before_attach(exe: str, root: Path):
    """A desktop monitoring a peer must see turns before opening any pane."""
    with ExitStack() as stack:
        hub, ipc, ws = start_daemon(exe, root / "h", env_extra={
            "SIDE2_WS_V2_DEFAULT_SCOPES": "term:meta,fleet:read,fleet:route"})
        stack.callback(stop_daemon, hub)
        peer, remote, peer_ws = start_daemon(exe, root / "p")
        stack.callback(stop_daemon, peer)
        register_peer(exe, ipc, remote)

        def connect(path):
            c = stack.enter_context(closing(UnixWsClient(path)))
            assert c.recv_json()["type"] == "welcome"
            return c

        owner = connect(peer_ws)
        viewer = connect(ws)
        local = connect(ws)
        deadline = time.monotonic() + 6
        while not any(h["id"] == "peer2" and h["state"] == "connected"
                      for h in viewer.call("fleet.status")["payload"]["hosts"]):
            assert time.monotonic() < deadline
            time.sleep(0.05)
        assert local.call("terminal.list")["ok"]
        for _ in range(2):  # Repeated snapshots must not duplicate delivery.
            assert viewer.call("terminal.list", {"host": "peer2"})["payload"]["terminals"] == []

        created = owner.call("terminal.create", {"argv": ["/bin/cat"], "cwd": str(root),
                                                 "cols": 80, "rows": 24})
        sid = created["payload"]["session_id"]

        def event(client, name, **fields):
            client.wait_event(lambda e: e["event"] == name and e.get("host") == "peer2"
                              and e["payload"].get("session_id") == sid
                              and all(e["payload"].get(k) == v for k, v in fields.items()), timeout=3)

        event(viewer, "terminal.created")
        assert owner.call("space.create", {"name": "private", "cwd": str(root)})["ok"]
        for state in ("working", "idle"):
            subprocess.run([exe, "ctl", "--socket", remote, "report-agent", sid,
                            "--harness", "codex", "--state", state, "--source", "hook"],
                           check=True, capture_output=True, timeout=5)
            event(viewer, "terminal.status", agent_state=state)
            if state == "working":
                # Drive the inert local cat fixture only. The routed observer
                # never attaches, reads cells or types into the session.
                def render(text):
                    data = "\x1b[2J\x1b[H" + text + "\n"
                    assert owner.call("terminal.input", {"session_id": sid, "data": data})["ok"]

                render("• Working (1s • esc to interrupt)\n• Queued follow-up inputs\n"
                       "? 1 question\n⇧← to answer\n› Ask Codex to do anything")
                event(viewer, "terminal.status", question_pending=True,
                      agent_state="working", source="hook")
                fresh = connect(ws)
                pending, = fresh.call("terminal.list", {"host": "peer2"})["payload"]["terminals"]
                assert pending["question_pending"] is True and pending["agent_state"] == "working"
                welcome = stack.enter_context(closing(UnixWsClient(peer_ws))).recv_json()
                assert welcome["terminals"][0]["question_pending"] is True
                render("• Working (2s • esc to interrupt)\n› Ask Codex to do anything")
                for c in (viewer, fresh):
                    event(c, "terminal.status", question_pending=False, agent_state="working")
        event(viewer, "terminal.status", unread=True)
        target = {"host": "peer2", "session_id": sid}
        for op in ("terminal.attach", "terminal.clear_flags", "transcript.subscribe"):
            assert viewer.call(op, target)["error"]["code"] == "permission_denied"

        # A second desktop can join after the transition. Reading metadata
        # must not consume the result on either connection.
        late = connect(ws)
        snapshot = late.call("terminal.list", {"host": "peer2"})
        row, = snapshot["payload"]["terminals"]
        assert row["session_id"] == sid and row["agent_state"] == "idle"
        assert row.get("unread") is True
        assert owner.call("terminal.clear_flags", {"session_id": sid})["ok"]
        for client in (late, viewer):
            event(client, "terminal.status", unread=False)
            rows = client.call("terminal.list", {"host": "peer2"})["payload"]["terminals"]
            assert rows[0]["unread"] is False
        assert owner.call("terminal.close", {"session_id": sid, "signal": "SIGTERM"})["ok"]
        event(viewer, "terminal.exited")
        event(late, "terminal.exited")
        for c in (viewer, late, local):
            assert c.call("ping", {"nonce": 1})["ok"]
            assert not c.binary_frames
            assert not any(e["event"] in ("workspace.updated", "terminal.frame", "transcript.entries",
                                          "terminal.created", "terminal.exited") for e in c.events)
        assert not any(e.get("host") == "peer2" for e in local.events)


def test_fleet_remote_attach_and_streaming(exe: str, root: Path):
    p_hub, sock_hub, ws_hub = start_daemon(exe, root / "hub")
    p_peer, sock_peer, _ = start_daemon(exe, root / "peer")
    try:
        register_peer(exe, sock_hub, sock_peer)
        c = UnixWsClient(ws_hub, protocol="side2.v2")
        assert c.status == 101
        welcome = c.recv_json()
        assert welcome["type"] == "welcome", welcome
        hub_host = welcome["peer_id"]

        # Wait until peer2 is connected in fleet.status
        deadline = time.time() + 6.0
        peer_connected = False
        while time.time() < deadline:
            fs = c.call("fleet.status")
            assert fs["ok"] is True, fs
            for h in fs["payload"]["hosts"]:
                if h["id"] == "peer2" and h["state"] == "connected":
                    peer_connected = True
                    break
            if peer_connected:
                break
            time.sleep(0.05)
        assert peer_connected, "peer2 did not reach connected state in time"

        # Create session_id=1 on BOTH Hub A and Peer B
        tc_hub = c.call(
            "terminal.create",
            {
                "cols": 80,
                "rows": 24,
                "cwd": str(root),
                "argv": ["/bin/sh", "-c", "printf 'HUB_A_LOCAL_ONLY\\n'; sleep 30"],
            },
        )
        assert tc_hub["ok"] is True, tc_hub
        sid_hub = tc_hub["payload"]["session_id"]
        assert sid_hub == "1", tc_hub

        peer_script = (
            "stty -echo; "
            "i=1; while [ $i -le 30 ]; do printf 'SCROLL_LINE_%02d\\n' $i; i=$((i+1)); done; "
            "printf 'PEER_B_READY\\n'; "
            "IFS= read -r line1; printf 'PEER_B_ECHO:%s\\n' \"$line1\"; "
            "IFS= read -r line2; printf 'PEER_B_KEY:%s\\n' \"$line2\"; "
            "sleep 30"
        )
        tc_peer = c.call(
            "terminal.create",
            {
                "host": "peer2",
                "cols": 80,
                "rows": 24,
                "cwd": str(root),
                "argv": ["/bin/sh", "-c", peer_script],
            },
        )
        assert tc_peer["ok"] is True, tc_peer
        sid_peer = tc_peer["payload"]["session_id"]
        assert sid_peer == "1", tc_peer

        # 1. Verify workspace.get & terminal.list host tags on both Hub A and Peer B
        ws_a = c.call("workspace.get")
        assert ws_a["ok"] is True and ws_a["payload"]["host"] == hub_host, ws_a
        ws_b = c.call("workspace.get", {"host": "peer2"})
        assert ws_b["ok"] is True and ws_b["payload"]["host"] == "peer2", ws_b

        tl_a = c.call("terminal.list")
        assert tl_a["ok"] is True and tl_a["payload"]["host"] == hub_host, tl_a
        assert any(
            t["session_id"] == sid_hub and t["host"] == hub_host
            for t in tl_a["payload"]["terminals"]
        ), tl_a

        tl_b = c.call("terminal.list", {"host": "peer2"})
        assert tl_b["ok"] is True and tl_b["payload"]["host"] == "peer2", tl_b
        assert any(
            t["session_id"] == sid_peer and t["host"] == "peer2"
            for t in tl_b["payload"]["terminals"]
        ), tl_b

        missing = c.call("terminal.attach", {"host": "peer2", "session_id": "10001"})
        assert not missing["ok"] and missing["error"]["code"] == "not_found", missing

        # Pipeline changes while only the private owner is stopped. The hub
        # must keep serving local traffic and reply once to every request.
        def submit(rid, method="terminal.attach"):
            req = {"type": method, "host": "peer2", "id": rid, "session_id": sid_peer}
            c.send_frame(1, json.dumps(req).encode())

        def response(timeout=2):
            deadline = time.monotonic() + timeout
            while time.monotonic() < deadline:
                msg = c.recv_json(max(.05, deadline - time.monotonic()))
                if msg.get("type") == "response":
                    return msg
            raise AssertionError("expected correlated response")

        p_peer.send_signal(signal.SIGSTOP)
        try:
            submit("first")
            submit("second")
            submit("detach", "terminal.detach")
            for rid in ("first", "second"):
                err = response()
                assert err["id"] == rid and err["error"]["code"] == "cancelled", err
            detached = response()
            assert detached["id"] == "detach" and detached["ok"], detached
            submit("stalled")
            c.send_frame(1, b'{"type":"ping","id":"progress"}')
            pong = response()
            assert pong["ok"] and pong["id"] == "progress", pong
            timeout = response(6)
            assert timeout["id"] == "stalled" and "timed out" in timeout["error"]["message"], timeout
        finally:
            p_peer.send_signal(signal.SIGCONT)
        # Fresh owner RPC is a barrier for stale frames from all three snapshots.
        submit("fresh")
        fresh = response()
        assert fresh["id"] == "fresh" and fresh["ok"] and "generation" in fresh["payload"], fresh

        # 2. Remote terminal.attach with binary_frames: true + follow-active resize on Peer B
        att = c.call(
            "terminal.attach",
            {
                "host": "peer2",
                "session_id": sid_peer,
                "binary_frames": True,
                "cols": 92,
                "rows": 26,
                "sizing_policy": "follow-active",
            },
        )
        assert att["ok"] is True, att
        assert att["payload"]["session_id"] == sid_peer, att
        assert att["payload"]["host"] == "peer2", att
        assert att["payload"]["attached"] is True, att
        assert att["payload"]["binary_frames"] is True, att
        assert (att["payload"]["cols"], att["payload"]["rows"]) == (92, 26), att

        def screen_contains(frame_dict, needle):
            return any(needle in txt for txt in frame_dict["dirty_rows"].values())

        ready_f = c.wait_binary(
            lambda f: f["session_id"] == int(sid_peer) and screen_contains(f, "PEER_B_READY")
        )
        assert ready_f["cols"] == 92 and ready_f["rows"] == 26, ready_f
        assert not screen_contains(ready_f, "HUB_A_LOCAL_ONLY"), ready_f

        # Workbench sends printable keys as text. All three input fields must
        # reach the same peer PTY, in order, before the separate Enter event.
        for field, chunk in (("text", "REMOTE_"), ("bytes", "STREAM_"), ("data", "99")):
            reply = c.call(
                "terminal.input",
                {"host": "peer2", "session_id": sid_peer, field: chunk},
            )
            assert reply["ok"] is True, reply
        assert c.call(
            "terminal.key",
            {"host": "peer2", "session_id": sid_peer, "key": "Enter"},
        )["ok"] is True
        echo_f = c.wait_binary(
            lambda f: f["session_id"] == int(sid_peer)
            and screen_contains(f, "PEER_B_ECHO:REMOTE_STREAM_99")
        )
        assert echo_f["session_id"] == int(sid_peer)

        # Send string keys with mods (array & string), numeric key compatibility, + invalid key check
        assert c.call(
            "terminal.key",
            {"host": "peer2", "session_id": sid_peer, "key": "x"},
        )["ok"] is True
        assert c.call(
            "terminal.key",
            {"host": "peer2", "session_id": sid_peer, "key": "y", "mods": ["shift"]},
        )["ok"] is True
        assert c.call(
            "terminal.key",
            {"host": "peer2", "session_id": sid_peer, "key": "z", "mods": "shift"},
        )["ok"] is True
        assert c.call(
            "terminal.key",
            {"host": "peer2", "session_id": sid_peer, "key": 0, "mods": 0, "utf8": "7"},
        )["ok"] is True
        assert c.call(
            "terminal.key",
            {"host": "peer2", "session_id": sid_peer, "key": "return"},
        )["ok"] is True
        key_f = c.wait_binary(
            lambda f: f["session_id"] == int(sid_peer)
            and screen_contains(f, "PEER_B_KEY:xYZ7")
        )
        assert key_f["session_id"] == int(sid_peer)

        bad_key = c.call(
            "terminal.key",
            {"host": "peer2", "session_id": sid_peer, "key": "NoSuchKeyName"},
        )
        assert bad_key["ok"] is False and bad_key["error"]["code"] == "invalid", bad_key

        # Scrollback read on Peer B checking start_row
        sb = c.call(
            "terminal.scrollback",
            {"host": "peer2", "session_id": sid_peer, "start_row": 2, "max_rows": 10},
        )
        assert sb["ok"] is True, sb
        assert sb["payload"]["session_id"] == sid_peer, sb
        assert sb["payload"]["start_row"] == 2, sb
        assert int(sb["payload"]["total"]) >= 4, sb
        assert len(sb["payload"]["rows"]) > 0, sb

        # Verify peer event forwarding tagged with "host": "peer2"
        c.events.clear()
        sp_remote = c.call(
            "space.create",
            {"host": "peer2", "name": "remote-ev-space", "cwd": str(root),
             "labels": [{"key": "test", "value": "preserved"}]},
        )
        assert sp_remote["ok"] is True, sp_remote
        ev_ws = c.wait_event(
            lambda e: e["event"] == "workspace.updated"
            and e["host"] == "peer2"
            and any(s["name"] == "remote-ev-space" for s in e["payload"]["spaces"])
        )
        assert ev_ws["host"] == "peer2", ev_ws
        sp_id = sp_remote["payload"]["space_id"]
        assert c.call("space.select", {"host": "peer2", "space_id": sp_id})["ok"]
        changed = c.call("space.rename", {"host": "peer2", "space_id": sp_id, "name": "remote-edited"})
        assert changed["ok"], changed
        assert changed["payload"]["labels"] == [{"key": "test", "value": "preserved"}], changed
        tab = c.call("tab.create", {"host": "peer2", "space_id": sp_id, "session_id": sid_peer, "title": "peer"})
        assert tab["ok"], tab
        tab_id = tab["payload"]["tab_id"]
        assert c.call("tab.select", {"host": "peer2", "space_id": sp_id, "tab_id": tab_id})["ok"]
        renamed = c.call("tab.rename", {"host": "peer2", "tab_id": tab_id, "title": "peer-renamed"})
        assert renamed["ok"] and renamed["payload"]["title"] == "peer-renamed", renamed
        added = c.call(
            "tab.add_shell",
            {
                "host": "peer2",
                "tab_id": tab_id,
                "name": "extra-shell",
                "cwd": str(root),
                "argv": ["/bin/sh", "-c", "sleep 30"],
            },
        )
        assert added["ok"] and added["payload"]["pane_name"] == "extra-shell", added
        sid_extra = added["payload"]["session_id"]
        assert added["payload"]["active_shell_index"] == 1, added
        sel0 = c.call("tab.select_shell", {"host": "peer2", "tab_id": tab_id, "session_id": sid_peer})
        assert sel0["ok"] and sel0["payload"]["active_shell_index"] == 0, sel0
        sel1 = c.call("tab.select_shell", {"host": "peer2", "tab_id": tab_id, "index": 1})
        assert sel1["ok"] and sel1["payload"]["active_shell_index"] == 1 and sel1["payload"]["session_id"] == sid_extra, sel1
        ag_list = c.call("agent.list", {"host": "peer2"})
        assert ag_list["ok"] and isinstance(ag_list["payload"]["agents"], list), ag_list
        buf_list = c.call("buffer.list", {"host": "peer2"})
        assert buf_list["ok"] and buf_list["payload"]["buffers"] == [], buf_list
        # Restore single-shell tab before tab.update revision check
        rev = c.call("workspace.get", {"host": "peer2"})["payload"]["workspace_rev"]
        missing_rev = c.call("tab.update", {"host": "peer2", "tab_id": tab_id,
                                           "nodes": [{"origin": 0}], "active_leaf": 0})
        assert not missing_rev["ok"], missing_rev
        edited = c.call("tab.update", {"host": "peer2", "tab_id": tab_id,
                                        "workspace_rev": rev, "nodes": [{"origin": 0}],
                                        "active_leaf": 0, "title": "changed"})
        assert edited["ok"] and edited["payload"]["title"] == "changed", edited
        assert c.call("terminal.close", {"host": "peer2", "session_id": sid_extra, "signal": 0})["ok"]
        assert not c.call("transcript.subscribe", {"host": "peer2", "session_id": sid_peer,
                                                   "path": "/tmp/not-a-remote-path"})["ok"]

        # Look up a peer transcript by session, without touching the hub's files.
        key = "".join(ch if ch.isalnum() else "-" for ch in str(root))
        path = root / "peer" / "home" / ".claude" / "projects" / key / "peer.jsonl"
        path.parent.mkdir(parents=True)
        def entry(uid):
            return json.dumps({"type": "assistant", "uuid": uid, "message": {
                "role": "assistant", "content": [{"type": "text", "text": uid}]}}) + "\n"
        path.write_text(entry("remote-a"))
        sub = c.call("transcript.subscribe", {"host": "peer2", "session_id": sid_peer, "harness": "claude"})
        assert sub["ok"] and sub["payload"]["entries"], sub
        refresh = c.call("transcript.subscribe", {"host": "peer2", "session_id": sid_peer, "harness": "claude"})
        assert sub["payload"]["subscription_id"] == refresh["payload"]["subscription_id"]
        with path.open("a") as out:
            out.write(entry("remote-b"))
        ev = c.wait_event(lambda e: e["event"] == "transcript.entries" and e["host"] == "peer2")
        assert "remote-b" in json.dumps(ev["payload"]["entries"]), ev
        assert c.call("transcript.unsubscribe", {"host": "peer2", "session_id": sid_peer})["payload"]["removed"] == 1
        assert not any(e.get("event") == "transcript.entries" for e in c.events)

        # Remote transcript.subscribe over bearer token (Android Remote Chat via hub)
        # must succeed with transcript:read+fleet:route and still reject path overrides.
        chat_tok = c.call("token.issue", {"label": "remote-chat", "scopes": "transcript:read,fleet:route"})
        assert chat_tok["ok"], chat_tok
        c_chat = UnixWsClient(ws_hub, protocol="side2.v2",
                              extra_headers={"Authorization": "Bearer " + chat_tok["payload"]["token"]})
        assert c_chat.status == 101 and c_chat.recv_json()["type"] == "welcome"
        assert not c_chat.call("transcript.subscribe", {"host": "peer2", "session_id": sid_peer,
                                                        "path": str(path)})["ok"]
        rsub = c_chat.call("transcript.subscribe", {"host": "peer2", "session_id": sid_peer, "limit": 250})
        assert rsub["ok"] and any("remote-b" in e.get("markdown", "") for e in rsub["payload"]["entries"]), rsub
        with path.open("a") as out:
            out.write(entry("remote-c-bearer"))
        rev_chat = c_chat.wait_event(lambda e: e["event"] == "transcript.entries" and e["host"] == "peer2")
        assert "remote-c-bearer" in json.dumps(rev_chat["payload"]["entries"]), rev_chat
        assert c_chat.call("transcript.unsubscribe", {"host": "peer2", "session_id": sid_peer})["payload"]["removed"] == 1
        c_chat.close()
        p_peer.send_signal(signal.SIGSTOP)
        try:
            submit("waiting", "transcript.subscribe")
            submit("release", "transcript.unsubscribe")
            err = response()
            assert err["id"] == "waiting" and err["error"]["code"] == "cancelled", err
            assert response()["id"] == "release"
        finally:
            p_peer.send_signal(signal.SIGCONT)
        assert c.call("workspace.get", {"host": "peer2"})["ok"]
        assert c.call("transcript.unsubscribe", {"host": "peer2", "session_id": sid_peer})["payload"]["removed"] == 0

        # Test JSON terminal.frame event mode (binary_frames: false) on Peer B
        att_json = c.call(
            "terminal.attach",
            {"host": "peer2", "session_id": sid_peer, "binary_frames": False},
        )
        assert att_json["ok"] is True and att_json["payload"]["binary_frames"] is False, att_json
        ev_frame = c.wait_event(
            lambda e: e["event"] == "terminal.frame"
            and e["host"] == "peer2"
            and e["payload"]["session_id"] == sid_peer
        )
        assert ev_frame["host"] == "peer2", ev_frame

        # Clean remote terminal.detach
        det = c.call("terminal.detach", {"host": "peer2", "session_id": sid_peer})
        assert det["ok"] is True and det["payload"]["detached"] is True and det["payload"]["host"] == "peer2", det

        # A bare numeric grant cannot be carried to another daemon.
        unbound = c.call("token.issue", {"label": "local-only",
                          "scopes": "fleet:route,term:read", "session_ids": [sid_peer]})
        denied = UnixWsClient(ws_hub, protocol="side2.v2",
                              extra_headers={"Authorization": "Bearer " + unbound["payload"]["token"]})
        denied.recv_json()
        assert sid_hub == sid_peer
        local = denied.call("terminal.attach", {"session_id": sid_hub, "binary_frames": True})
        assert local["ok"] and local["payload"]["attached"]
        snap = denied.wait_binary(lambda f: f["session_id"] == int(sid_hub))
        assert "HUB_A_LOCAL_ONLY" in str(snap) and "PEER_B_READY" not in str(snap)
        result = denied.call("terminal.attach", {"host": "peer2", "session_id": sid_peer})
        assert not result["ok"] and result["error"]["code"] == "permission_denied"
        denied.close()

        # Scope & resource enforcement on remote terminal.attach
        tok = c.call(
            "token.issue",
            {
                "label": "remote-ro",
                "scopes": "fleet:route,term:read",
                "hosts": ["peer2"],
                "session_ids": [sid_peer],
            },
        )
        assert tok["ok"] is True, tok
        c_scoped = UnixWsClient(
            ws_hub,
            protocol="side2.v2",
            extra_headers={"Authorization": f"Bearer {tok['payload']['token']}"},
        )
        assert c_scoped.status == 101
        _ = c_scoped.recv_json()
        assert not c_scoped.call("buffer.list")["ok"]
        assert not c_scoped.call("space.select", {"space_id": "1"})["ok"]
        assert not c_scoped.call("fleet.peer.remove", {"peer_id": "peer2"})["ok"]
        # Resize requires term:write
        deny_resize = c_scoped.call(
            "terminal.attach",
            {
                "host": "peer2",
                "session_id": sid_peer,
                "cols": 80,
                "rows": 24,
                "sizing_policy": "follow-active",
            },
        )
        assert deny_resize["ok"] is False and deny_resize["error"]["code"] == "permission_denied", deny_resize
        # Disallowed session_id
        deny_sid = c_scoped.call(
            "terminal.attach",
            {"host": "peer2", "session_id": "999", "binary_frames": True},
        )
        assert deny_sid["ok"] is False and deny_sid["error"]["code"] == "permission_denied", deny_sid
        # Disallowed host (local Hub A is not in allowed_hosts=["peer2"])
        deny_host = c_scoped.call(
            "terminal.attach",
            {"session_id": sid_hub, "binary_frames": True},
        )
        assert deny_host["ok"] is False and deny_host["error"]["code"] == "permission_denied", deny_host
        # Allowed read-only remote attach succeeds and streams S2F2
        ok_ro = c_scoped.call(
            "terminal.attach",
            {"host": "peer2", "session_id": sid_peer, "binary_frames": True},
        )
        assert ok_ro["ok"] is True and ok_ro["payload"]["attached"] is True, ok_ro
        _ = c_scoped.wait_binary(lambda f: f["session_id"] == int(sid_peer))
        c_scoped.close()

        # The signal grant must not need terminal lifecycle permissions.
        signal_grant = c.call("token.issue", {"label": "signal-only",
            "scopes": "term:signal,fleet:route"})
        signal_client = UnixWsClient(ws_hub, protocol="side2.v2", extra_headers={
            "Authorization": "Bearer " + signal_grant["payload"]["token"]})
        signal_client.recv_json()
        target = {"host": "peer2", "session_id": sid_peer, "signal": "CONT"}
        assert not signal_client.call("terminal.close", target)["ok"]
        assert not signal_client.call("terminal.signal", dict(target, signal=0))["ok"]
        signaled = signal_client.call("terminal.signal", target)
        assert signaled["ok"], signaled

        # 3. Verify abrupt WS disconnect cleanly unbinds peer stream without crash or leak
        c_drop = UnixWsClient(ws_hub, protocol="side2.v2")
        assert c_drop.status == 101
        _ = c_drop.recv_json()
        att2 = c_drop.call(
            "terminal.attach",
            {"host": "peer2", "session_id": sid_peer, "binary_frames": True},
        )
        assert att2["ok"] is True, att2
        _ = c_drop.wait_binary(lambda f: f["session_id"] == int(sid_peer))
        c_drop.close()
        time.sleep(0.15)
        assert p_hub.poll() is None, "Hub A crashed after WS disconnect"
        assert p_peer.poll() is None, "Peer B crashed after WS disconnect"

        # Verify Fleet Prompt V2 forwarding (prompt.created, prompt.list, prompt.answer, prompt.resolved)
        from mcp_test_client import Bridge
        ctl = str(Path(exe).resolve().with_name("side2ctl"))
        peer_bridge = Bridge(ctl, sock_peer)
        try:
            peer_bridge.initialize()
            c.events.clear()
            pseq = peer_bridge.send(
                "tools/call",
                {
                    "name": "side2_ask_user",
                    "arguments": {
                        "title": "Remote Fleet Prompt",
                        "question": "Enable remote modes?",
                        "options": [
                            {"label": "Fast", "description": "Quick mode", "recommended": True},
                            {"label": "Safe", "description": "Strict mode"},
                        ],
                        "multi_select": True,
                        "allow_custom": True,
                    },
                },
            )
            ev_pc = c.wait_event(
                lambda e: e["event"] == "prompt.created" and e["host"] == "peer2"
            )
            rp = ev_pc["payload"]
            assert rp["schema_version"] == 2 and rp["title"] == "Remote Fleet Prompt", rp
            assert rp["multi_select"] is True and len(rp["questions"]) == 1, rp
            rlist = c.call("prompt.list", {"host": "peer2"})
            assert rlist["ok"] and any(
                x["prompt_id"] == rp["prompt_id"] and x["title"] == "Remote Fleet Prompt"
                for x in rlist["payload"]["prompts"]
            ), rlist
            rans = c.call(
                "prompt.answer",
                {
                    "host": "peer2",
                    "prompt_id": rp["prompt_id"],
                    "prompt_epoch": rp["prompt_epoch"],
                    "request_id": "fleet-v2-1",
                    "selected_indices": [0, 1],
                    "custom_text": "remote note\nline 2",
                },
            )
            assert rans["ok"] and rans["payload"]["status"] == "answered", rans
            assert rans["payload"]["selected_indices"] == [0, 1], rans
            assert rans["payload"]["custom_text"] == "remote note\nline 2", rans
            ev_pr = c.wait_event(
                lambda e: e["event"] == "prompt.resolved" and e["host"] == "peer2"
            )
            assert ev_pr["payload"] == rans["payload"], ev_pr
            preply = peer_bridge.reply(pseq)
            assert preply["structuredContent"]["answer"] == "Fast, Safe: remote note\nline 2", preply
        finally:
            peer_bridge.close()

        # Original client remains fully functional and receives peer terminal.exited event
        c.events.clear()
        cl_peer = c.call(
            "terminal.close",
            {"host": "peer2", "session_id": sid_peer, "signal": "SIGKILL"},
        )
        assert cl_peer["ok"] is True, cl_peer
        ev_ex = c.wait_event(
            lambda e: e["event"] == "terminal.exited"
            and e["host"] == "peer2"
            and e["payload"]["session_id"] == sid_peer
        )
        assert ev_ex["host"] == "peer2", ev_ex
        failed = signal_client.call("terminal.signal", target)
        assert not failed["ok"] and "exited" in failed["error"]["message"], failed
        signal_client.close()
        remaining = c.call("terminal.list", {"host": "peer2"})["payload"]["terminals"]
        assert any(t["session_id"] == sid_peer and not t["alive"] for t in remaining), remaining
        assert c.call("terminal.close", {"session_id": sid_hub, "signal": "SIGKILL"})["ok"] is True
        p_peer.send_signal(signal.SIGSTOP)
        try:
            submit("lost-peer")
            c.send_frame(1, b'{"type":"ping","id":"ready"}')
            assert response()["id"] == "ready"
            p_peer.kill()
            lost = response(3)
            assert lost["id"] == "lost-peer" and not lost["ok"], lost
            assert "disconnect" in lost["error"]["message"], lost
            assert c.call("ping")["ok"]
        finally:
            if p_peer.poll() is None:
                p_peer.send_signal(signal.SIGCONT)
        c.close()
    finally:
        stop_daemon(p_hub)
        stop_daemon(p_peer)


def test_prompt_v2(exe: str, root: Path):
    """End-to-end Prompt V2 tests over MCP side2_ask_user + side2.v2 WebSocket:
    1. Legacy v1 side2_ask_user + legacy prompt.answer (full backwards compat)
    2. Multi-select + custom multiline text + option metadata
    3. allow_custom=false rejection + pure freeform (options=[])
    4. Batched multi-question round (single + multi + custom)
    5. Idempotent request_id replay + stale prompt_epoch rejection
    6. Cancel via legacy option_index=-1 and v2 cancel=true
    """
    from mcp_test_client import Bridge

    proc, sock, ws_sock = start_daemon(exe, root)
    ctl = str(Path(exe).resolve().with_name("side2ctl"))
    c = UnixWsClient(ws_sock, protocol="side2.v2")
    assert c.status == 101
    _ = c.recv_json()  # welcome
    bridge = Bridge(ctl, sock)
    try:
        bridge.initialize()

        # 1. Legacy v1 side2_ask_user + legacy ws_v2 prompt.answer
        seq = bridge.send(
            "tools/call",
            {
                "name": "side2_ask_user",
                "arguments": {
                    "question": "Legacy question?",
                    "options": ["Alpha", "Beta"],
                },
            },
        )
        ev = c.wait_event(lambda e: e["event"] == "prompt.created")
        p = ev["payload"]
        assert p["schema_version"] == 2, p
        assert p["question"] == "Legacy question?", p
        assert p["options"] == ["Alpha", "Beta"], p
        assert p["multi_select"] is False and p["allow_custom"] is True, p
        assert len(p["questions"]) == 1, p
        assert p["questions"][0]["id"] == "q1", p
        assert [o["label"] for o in p["questions"][0]["options"]] == ["Alpha", "Beta"], p

        listed = c.call("prompt.list")
        assert listed["ok"] and len(listed["payload"]["prompts"]) == 1, listed
        assert listed["payload"]["prompts"][0]["prompt_id"] == p["prompt_id"], listed

        # Stale prompt_epoch returns already_resolved
        stale = c.call(
            "prompt.answer",
            {
                "prompt_id": p["prompt_id"],
                "prompt_epoch": str(int(p["prompt_epoch"]) + 5),
                "request_id": "req-stale-1",
                "option_index": 0,
            },
        )
        assert stale["ok"] and stale["payload"]["status"] == "already_resolved", stale
        assert stale["payload"]["option_index"] == -1, stale

        ans1 = c.call(
            "prompt.answer",
            {
                "prompt_id": p["prompt_id"],
                "prompt_epoch": p["prompt_epoch"],
                "request_id": "req-legacy-1",
                "option_index": 1,
            },
        )
        assert ans1["ok"], ans1
        res1 = ans1["payload"]
        assert res1["status"] == "answered" and res1["option_index"] == 1, res1
        assert res1["selected_indices"] == [1] and res1["custom_text"] == "", res1
        assert len(res1["answers"]) == 1 and res1["answers"][0]["answer"] == "Beta", res1

        ev_res = c.wait_event(lambda e: e["event"] == "prompt.resolved")
        assert ev_res["payload"] == res1, (ev_res, res1)

        mcp_r1 = bridge.reply(seq)
        assert not mcp_r1.get("isError", False), mcp_r1
        sc1 = mcp_r1["structuredContent"]
        assert sc1["status"] == "answered" and sc1["option_index"] == 1, sc1
        assert sc1["answer"] == "Beta" and sc1["schema_version"] == 2, sc1
        assert sc1["selected_indices"] == [1] and sc1["selected_labels"] == ["Beta"], sc1
        assert sc1["custom_text"] == "" and len(sc1["answers"]) == 1, sc1

        # Idempotent retry with same request_id returns identical result
        retry1 = c.call(
            "prompt.answer",
            {
                "prompt_id": p["prompt_id"],
                "prompt_epoch": p["prompt_epoch"],
                "request_id": "req-legacy-1",
                "option_index": 1,
            },
        )
        assert retry1["ok"] and retry1["payload"] == res1, retry1

        # Different request_id on already-resolved prompt returns already_resolved
        late1 = c.call(
            "prompt.answer",
            {
                "prompt_id": p["prompt_id"],
                "prompt_epoch": p["prompt_epoch"],
                "request_id": "req-legacy-2",
                "option_index": 0,
            },
        )
        assert late1["ok"] and late1["payload"]["status"] == "already_resolved", late1

        # 2. Multi-select + option descriptions/recommended + multiline custom_text
        seq = bridge.send(
            "tools/call",
            {
                "name": "side2_ask_user",
                "arguments": {
                    "title": "Build Options",
                    "question": "Select features to enable",
                    "options": [
                        {"label": "TLS", "description": "Enable mTLS", "recommended": True},
                        {"label": "Metrics", "description": "Prometheus endpoint"},
                        "Tracing",
                    ],
                    "multi_select": True,
                    "allow_custom": True,
                    "custom_placeholder": "Extra flags...",
                },
            },
        )
        ev = c.wait_event(lambda e: e["event"] == "prompt.created")
        p2 = ev["payload"]
        assert p2["title"] == "Build Options" and p2["multi_select"] is True, p2
        assert p2["custom_placeholder"] == "Extra flags...", p2
        assert p2["questions"][0]["options"][0]["recommended"] is True, p2
        assert p2["questions"][0]["options"][0]["description"] == "Enable mTLS", p2
        assert p2["options"] == ["TLS", "Metrics", "Tracing"], p2

        multiline = "enable debug logs\nkeep artifacts"
        ans2 = c.call(
            "prompt.answer",
            {
                "prompt_id": p2["prompt_id"],
                "prompt_epoch": p2["prompt_epoch"],
                "request_id": "req-multi-1",
                "selected_indices": [2, 0, 2],  # tests dedupe + ascending sort
                "custom_text": multiline,
            },
        )
        assert ans2["ok"], ans2
        res2 = ans2["payload"]
        assert res2["status"] == "answered" and res2["option_index"] == 0, res2
        assert res2["selected_indices"] == [0, 2], res2
        assert res2["custom_text"] == multiline, res2
        assert res2["answers"][0]["selected_labels"] == ["TLS", "Tracing"], res2
        assert res2["answers"][0]["answer"] == f"TLS, Tracing: {multiline}", res2

        mcp_r2 = bridge.reply(seq)
        sc2 = mcp_r2["structuredContent"]
        assert sc2["selected_indices"] == [0, 2], sc2
        assert sc2["selected_labels"] == ["TLS", "Tracing"], sc2
        assert sc2["custom_text"] == multiline, sc2
        assert sc2["answer"] == f"TLS, Tracing: {multiline}", sc2
        _ = c.wait_event(lambda e: e["event"] == "prompt.resolved")

        # 3. allow_custom=false rejects custom text; empty options + allow_custom=false rejected
        bad_ask = bridge.request(
            "tools/call",
            {
                "name": "side2_ask_user",
                "arguments": {
                    "question": "Impossible",
                    "options": [],
                    "allow_custom": False,
                },
            },
        )
        assert bad_ask.get("isError") is True, bad_ask

        seq = bridge.send(
            "tools/call",
            {
                "name": "side2_ask_user",
                "arguments": {
                    "question": "Strict choice",
                    "options": ["Yes", "No"],
                    "allow_custom": False,
                },
            },
        )
        ev = c.wait_event(lambda e: e["event"] == "prompt.created")
        p3 = ev["payload"]
        assert p3["allow_custom"] is False, p3

        bad_custom = c.call(
            "prompt.answer",
            {
                "prompt_id": p3["prompt_id"],
                "prompt_epoch": p3["prompt_epoch"],
                "request_id": "req-strict-bad",
                "custom_text": "nope",
            },
        )
        assert bad_custom["ok"] is False, bad_custom

        # Cancel via v2 cancel=true
        cancel3 = c.call(
            "prompt.answer",
            {
                "prompt_id": p3["prompt_id"],
                "prompt_epoch": p3["prompt_epoch"],
                "request_id": "req-strict-cancel",
                "cancel": True,
            },
        )
        assert cancel3["ok"] and cancel3["payload"]["status"] == "cancelled", cancel3
        assert cancel3["payload"]["option_index"] == -1, cancel3
        mcp_r3 = bridge.reply(seq)
        assert mcp_r3.get("isError") is True, mcp_r3
        assert mcp_r3["structuredContent"]["status"] == "cancelled", mcp_r3
        _ = c.wait_event(lambda e: e["event"] == "prompt.resolved")

        # 4. Pure freeform question (options: [], allow_custom: true)
        seq = bridge.send(
            "tools/call",
            {
                "name": "side2_ask_user",
                "arguments": {
                    "question": "Describe the bug",
                    "options": [],
                    "allow_custom": True,
                    "custom_placeholder": "Steps to reproduce...",
                },
            },
        )
        ev = c.wait_event(lambda e: e["event"] == "prompt.created")
        p4 = ev["payload"]
        assert p4["options"] == [] and p4["allow_custom"] is True, p4

        free_text = "1. Open app\n2. Click button"
        ans4 = c.call(
            "prompt.answer",
            {
                "prompt_id": p4["prompt_id"],
                "prompt_epoch": p4["prompt_epoch"],
                "request_id": "req-free-1",
                "custom_text": free_text,
            },
        )
        assert ans4["ok"] and ans4["payload"]["option_index"] == -1, ans4
        assert ans4["payload"]["custom_text"] == free_text, ans4
        assert ans4["payload"]["answers"][0]["answer"] == free_text, ans4
        mcp_r4 = bridge.reply(seq)
        assert not mcp_r4.get("isError", False), mcp_r4
        assert mcp_r4["structuredContent"]["answer"] == free_text, mcp_r4
        assert mcp_r4["structuredContent"]["option_index"] == -1, mcp_r4
        _ = c.wait_event(lambda e: e["event"] == "prompt.resolved")

        # 5. Batched multi-question round (3 mixed single / multi / freeform questions)
        seq = bridge.send(
            "tools/call",
            {
                "name": "side2_ask_user",
                "arguments": {
                    "title": "Architecture Review",
                    "questions": [
                        {
                            "id": "db",
                            "header": "Database",
                            "question": "Primary storage?",
                            "options": [
                                {"label": "SQLite", "description": "Embedded", "recommended": True},
                                {"label": "Postgres", "description": "Server"},
                            ],
                            "allow_custom": False,
                        },
                        {
                            "id": "obs",
                            "header": "Observability",
                            "question": "Telemetry layers?",
                            "options": ["Logs", "Metrics", "Traces"],
                            "multi_select": True,
                        },
                        {
                            "id": "notes",
                            "header": "Notes",
                            "question": "Any rollout constraints?",
                            "options": [],
                            "allow_custom": True,
                        },
                    ],
                },
            },
        )
        ev = c.wait_event(lambda e: e["event"] == "prompt.created")
        p5 = ev["payload"]
        assert p5["title"] == "Architecture Review" and len(p5["questions"]) == 3, p5
        assert p5["question"] == "Primary storage?" and p5["options"] == ["SQLite", "Postgres"], p5

        # Incomplete batch rejected while prompt stays pending
        incomplete = c.call(
            "prompt.answer",
            {
                "prompt_id": p5["prompt_id"],
                "prompt_epoch": p5["prompt_epoch"],
                "request_id": "req-batch-bad",
                "answers": [{"id": "db", "option_index": 0}],
            },
        )
        assert incomplete["ok"] is False, incomplete

        # Duplicate question_index rejected
        dup_qi = c.call(
            "prompt.answer",
            {
                "prompt_id": p5["prompt_id"],
                "prompt_epoch": p5["prompt_epoch"],
                "request_id": "req-batch-dup",
                "answers": [
                    {"question_index": 0, "option_index": 0},
                    {"question_index": 0, "option_index": 1},
                    {"question_index": 2, "custom_text": "hi"},
                ],
            },
        )
        assert dup_qi["ok"] is False, dup_qi

        # Full batch answered by id (out-of-order to verify id matching)
        ans5 = c.call(
            "prompt.answer",
            {
                "prompt_id": p5["prompt_id"],
                "prompt_epoch": p5["prompt_epoch"],
                "request_id": "req-batch-ok",
                "answers": [
                    {"id": "notes", "custom_text": "Zero downtime\nCanary first"},
                    {"id": "db", "option_index": 0},
                    {"id": "obs", "selected_indices": [0, 2]},
                ],
            },
        )
        assert ans5["ok"], ans5
        res5 = ans5["payload"]
        assert res5["status"] == "answered" and res5["option_index"] == 0, res5
        assert len(res5["answers"]) == 3, res5
        assert res5["answers"][0]["id"] == "db" and res5["answers"][0]["answer"] == "SQLite", res5
        assert res5["answers"][1]["id"] == "obs" and res5["answers"][1]["selected_labels"] == ["Logs", "Traces"], res5
        assert res5["answers"][2]["id"] == "notes" and res5["answers"][2]["custom_text"] == "Zero downtime\nCanary first", res5

        ev_res5 = c.wait_event(lambda e: e["event"] == "prompt.resolved")
        assert ev_res5["payload"] == res5, ev_res5

        mcp_r5 = bridge.reply(seq)
        assert not mcp_r5.get("isError", False), mcp_r5
        sc5 = mcp_r5["structuredContent"]
        assert sc5["schema_version"] == 2 and sc5["title"] == "Architecture Review", sc5
        assert len(sc5["answers"]) == 3 and sc5["answers"][1]["answer"] == "Logs, Traces", sc5
        assert sc5["answers"][2]["answer"] == "Zero downtime\nCanary first", sc5
    finally:
        bridge.close()
        c.close()
        stop_daemon(proc)


def test_activity_timestamps(exe: str, root: Path):
    proc, sock, ws_sock = start_daemon(exe, root, extra_args=["--holders"])
    with ExitStack() as stack:
        stack.callback(stop_daemon, proc)
        c = stack.enter_context(closing(UnixWsClient(ws_sock, protocol="side2.v2")))
        assert c.status == 101
        _ = c.recv_json()  # welcome

        before_ms = int(time.time() * 1000) - 2000
        tc = c.call(
            "terminal.create",
            {
                "cols": 80,
                "rows": 24,
                "cwd": str(root),
                "argv": [
                    "/bin/sh",
                    "-c",
                    "stty -echo; printf 'TS_READY\\n'; "
                    "while IFS= read -r line; do "
                    "  if [ \"$line\" = BURST ]; then "
                    "    i=0; while [ $i -lt 150 ]; do printf 'LINE_%d\\n' \"$i\"; i=$((i+1)); done; "
                    "    printf 'BURST_DONE\\n'; "
                    "  else printf 'GOT:%s\\n' \"$line\"; fi; "
                    "done",
                ],
            },
        )
        assert tc["ok"] is True, tc
        sid = tc["payload"]["session_id"]
        track_fixture_holder(stack, root, sid)
        created_at = tc["payload"].get("created_at_ms")
        last_act = tc["payload"].get("last_activity_ms")
        assert isinstance(created_at, int) and created_at >= before_ms, tc
        assert isinstance(last_act, int) and last_act >= created_at, tc

        ev_created = c.wait_event(
            lambda e: e["event"] == "terminal.created"
            and e["payload"].get("session_id") == sid
        )
        assert ev_created["payload"].get("created_at_ms") == created_at, ev_created
        assert ev_created["payload"].get("last_activity_ms", 0) >= created_at, ev_created

        # Snapshot via terminal.list and fresh welcome must carry both timestamps
        tlist = c.call("terminal.list")["payload"]["terminals"]
        row = next(t for t in tlist if t["session_id"] == sid)
        assert row.get("created_at_ms") == created_at, row
        assert row.get("last_activity_ms", 0) >= created_at, row

        with closing(UnixWsClient(ws_sock, protocol="side2.v2")) as c2:
            w2 = c2.recv_json()
            wrow = next(t for t in w2["terminals"] if t["session_id"] == sid)
            assert wrow.get("created_at_ms") == created_at, wrow
            assert wrow.get("last_activity_ms", 0) >= created_at, wrow

        # User input + PTY output advances last_activity_ms while keeping created_at_ms fixed
        prev_act = row["last_activity_ms"]
        time.sleep(0.03)
        assert c.call("terminal.input", {"session_id": sid, "data": "hello\n"})["ok"]
        time.sleep(0.05)
        row2 = next(
            t for t in c.call("terminal.list")["payload"]["terminals"]
            if t["session_id"] == sid
        )
        assert row2["created_at_ms"] == created_at, row2
        assert row2["last_activity_ms"] > prev_act, (prev_act, row2)
        prev_act = row2["last_activity_ms"]

        # Agent state transition emits terminal.status with updated last_activity_ms
        c.events.clear()
        time.sleep(0.03)
        subprocess.run(
            [
                exe, "ctl", "--socket", sock, "report-agent", sid,
                "--harness", "codex", "--state", "working", "--source", "hook",
            ],
            check=True,
            capture_output=True,
            timeout=5,
        )
        ev_ag = c.wait_event(
            lambda e: e["event"] == "terminal.status"
            and e["payload"].get("session_id") == sid
            and e["payload"].get("agent_state") == "working"
        )
        assert ev_ag["payload"].get("created_at_ms") == created_at, ev_ag
        assert ev_ag["payload"].get("last_activity_ms", 0) > prev_act, (prev_act, ev_ag)
        prev_act = ev_ag["payload"]["last_activity_ms"]

        # Burst PTY output must advance in-memory last_activity_ms without per-line WS spam
        c.events.clear()
        time.sleep(0.03)
        assert c.call("terminal.input", {"session_id": sid, "data": "BURST\n"})["ok"]
        time.sleep(0.15)
        assert c.call("ping", {"nonce": 99})["ok"]
        status_burst = [
            e for e in c.events
            if e["event"] == "terminal.status" and e["payload"].get("session_id") == sid
        ]
        assert len(status_burst) <= 3, f"expected throttled activity updates, got {len(status_burst)}"
        row3 = next(
            t for t in c.call("terminal.list")["payload"]["terminals"]
            if t["session_id"] == sid
        )
        assert row3["created_at_ms"] == created_at, row3
        assert row3["last_activity_ms"] > prev_act, (prev_act, row3)
        persisted_act = row3["last_activity_ms"]

        # Restart daemon and confirm persisted timestamps survive holder re-adoption
        c.close()
        stop_daemon(proc)
        proc, sock, ws_sock = start_daemon(exe, root, extra_args=["--holders"])
        stack.callback(stop_daemon, proc)
        c = stack.enter_context(closing(UnixWsClient(ws_sock, protocol="side2.v2")))
        w3 = c.recv_json()
        wrow3 = next(t for t in w3["terminals"] if t["session_id"] == sid)
        assert wrow3.get("created_at_ms") == created_at, (created_at, wrow3)
        assert wrow3.get("last_activity_ms", 0) >= persisted_act, (persisted_act, wrow3)

        close_fixture_terminal(c, sid)


def test_resumed_chat(exe: str, root: Path):
    # Only the original has an Antigravity presence lock. The newer shell
    # shares its directory but must not be silently bound to the same log.
    home = root / "owner" / "home"
    agy = home / ".gemini/antigravity-cli"
    cid = "01a295ff-0000-7000-8000-00000000000a"
    lock = agy / "presence" / (cid + ".lock")
    lock.parent.mkdir(parents=True)
    lock.touch()
    log = agy / "brain" / cid / ".system_generated/logs/transcript.jsonl"
    log.parent.mkdir(parents=True)
    with ExitStack() as stack:
        proc, sock, ws = start_daemon(exe, root / "owner")
        stack.callback(stop_daemon, proc)
        owner = stack.enter_context(closing(UnixWsClient(ws)))
        owner.recv_json()

        def create(script):
            sid = owner.call("terminal.create", {
                "cwd": str(home), "argv": ["/bin/bash", "--norc", "-c",
                    'exec -a agy "$1" -c "$2"', "shell", sys.executable, script],
            })["payload"]["session_id"]
            stack.callback(close_fixture_terminal, owner, sid)
            return sid

        original = create(f"import time; a=open({str(lock)!r}); time.sleep(60)")
        other = create("import time; time.sleep(60)")
        deadline = time.monotonic() + 5
        while True:
            agents = {a["session_id"]: a for a in owner.call("agent.list")["payload"]["agents"]}
            if (agents.get(original, {}).get("external_session_id") == cid and
                    agents.get(other, {}).get("harness") == "agy"):
                break
            assert time.monotonic() < deadline, agents
            time.sleep(.05)

        (agy / "history.jsonl").write_text(json.dumps({"workspace": str(home), "conversationId": cid}) + "\n")
        def row(i):
            return json.dumps({"type": "USER_INPUT", "content": f"marker {i}",
                               "metadata": "long text " * 680}) + "\n"
        history = "".join(row(i) for i in range(339))
        message = "a" * 2048 + "é" * 1037 + "z" * 2048
        clipped = message[:2048] + "\n<truncated 2074 bytes>\n" + message[-2048:]
        def reply(text):
            return json.dumps({"type": "PLANNER_RESPONSE", "step_index": 339, "content": text}) + "\n"
        log.write_text(history + reply(clipped))
        full = log.with_name("transcript_full.jsonl")
        assert log.stat().st_size > 2 ** 21
        params = {"session_id": original, "limit": 1}
        for condition in ("absent", "symlink", "stale", "partial", "corrupt", "mismatch", "hardlink"):
            if condition == "symlink":
                unrelated = agy / "brain" / "other.jsonl"
                unrelated.write_text(history + reply("private " + message))
                full.symlink_to(unrelated)
            elif condition == "stale":
                full.write_text(history + reply("old " + message))
                os.utime(full, (1, 1))
            elif condition == "partial":
                full.write_text(history + reply(message).rstrip())
            elif condition == "corrupt":
                full.write_text(history + reply(message) + "{bad json}\n")
            elif condition == "mismatch":
                full.write_text(history + reply(message).replace('"step_index": 339', '"step_index": 338'))
            elif condition == "hardlink":
                full.write_text(history + reply(message))
                os.link(full, full.with_name("second-name.jsonl"))
            compact = owner.call("transcript.subscribe", params)
            assert compact["ok"] and compact["payload"]["entries"][-1]["markdown"] == clipped, condition
            assert owner.call("transcript.unsubscribe", {"session_id": original})["ok"]
            full.unlink(missing_ok=True)
        full.write_text(history + reply(message))
        hub, ipc, wsh = start_daemon(exe, root / "hub")
        stack.callback(stop_daemon, hub)
        register_peer(exe, ipc, sock)
        gateway = stack.enter_context(closing(UnixWsClient(wsh)))
        gateway.recv_json()
        deadline = time.monotonic() + 5
        while not any(p["id"] == "peer2" and p["state"] == "connected"
                      for p in gateway.call("fleet.status")["payload"]["hosts"]):
            assert time.monotonic() < deadline
            time.sleep(.05)

        snapshots = []
        for client, route in [(owner, {}), (gateway, {"host": "peer2"})]:
            err = client.call("transcript.subscribe", dict(route, session_id=other))
            assert not err["ok"] and err["error"]["code"] == "transcript_unverified", err
            assert cid not in str(err) and str(home) not in str(err) and "marker" not in str(err)
            ok = client.call("transcript.subscribe", dict(route, session_id=original, limit=250))
            assert ok["ok"], ok
            entries = ok["payload"]["entries"]
            assert len(entries) == 250 and entries[-1]["markdown"] == message
            snapshots.append([e["markdown"] for e in entries])
        assert snapshots[0] == snapshots[1]
        with full.open("a") as out:
            out.write(row(340))
        for client in (owner, gateway):
            evt = client.wait_event(lambda e: e["event"] == "transcript.entries")
            assert "marker 340" in str(evt["payload"])
        agents = {a["session_id"]: a for a in owner.call("agent.list")["payload"]["agents"]}
        assert agents[original]["external_session_id"] == cid
        assert not agents[other]["external_session_id"]


def test_foreground_change(exe, root, held):
    home = root / "home"
    old = "01a295ff-0000-7000-8000-00000000000a"
    new = "00672b55-9c2d-43b4-84df-000000000000"
    agy = home / ".gemini/antigravity-cli"
    history = agy / "brain" / new / ".system_generated/logs/transcript.jsonl"
    history.parent.mkdir(parents=True)
    history.write_text(json.dumps({"type": "USER_INPUT", "content": "new marker"}) + "\n")
    lock = agy / "presence" / (new + ".lock")
    lock.parent.mkdir()
    lock.touch()
    (lock.parent / "other.lock").touch()
    proc, sock, ws = start_daemon(exe, root, extra_args=["--holders"] if held else [])
    with ExitStack() as stack:
        stack.callback(stop_daemon, proc)
        c = stack.enter_context(closing(UnixWsClient(ws)))
        space = c.call("space.create", {"name": "reuse", "cwd": str(home)})["payload"]
        # Leave the shell in charge through a temporary command, then exec an
        # agent with two conflicting descriptors. Drop one without changing PID.
        script = """
import os, time
a = open('.gemini/antigravity-cli/presence/%s.lock')
b = open('.gemini/antigravity-cli/presence/other.lock')
while not os.path.exists('resolve'):
    time.sleep(.02)
b.close()
time.sleep(20)
""" % new
        cmd = 'while ! test -f go; do sleep .04; done; exec -a agy "$1" -c "$2"'
        sid = c.call("terminal.create", {
            "cwd": str(home), "cols": 60, "rows": 8,
            "argv": ["/bin/bash", "--norc", "-c", cmd, "shell", sys.executable, script],
        })["payload"]["session_id"]
        if held:
            track_fixture_holder(stack, root, sid)
        stack.callback(close_fixture_terminal, c, sid)
        assert c.call("tab.create", {"space_id": space["space_id"], "title": "reuse",
                                     "session_id": sid})["ok"]

        def report(harness, external, state):
            subprocess.run([exe, "ctl", "--socket", sock, "report-agent", sid,
                            "--source", "hook", "--harness", harness,
                            "--external-id", external, "--state", state],
                           check=True, timeout=4, capture_output=True)

        def expect(harness, external, state=None):
            deadline = time.monotonic() + 4
            while True:
                agent = next(a for a in c.call("agent.list")["payload"]["agents"]
                             if a["session_id"] == sid)
                keep = c.call("workspace.get")["payload"]["tabs"][0]["nodes"][0]["keep"]
                if all((a["harness"], a["external_session_id"]) == (harness, external)
                       for a in (agent, keep)) and (state is None or agent["agent_state"] == state):
                    return
                assert time.monotonic() < deadline, (agent, keep)
                time.sleep(.05)

        report("codex", old, "working")
        time.sleep(.45)
        expect("codex", old, "working")
        (home / "go").touch()
        expect("agy", "", "unknown")
        report("codex", old, "idle")
        expect("agy", "", "unknown")
        assert not c.call("transcript.subscribe", {"session_id": sid})["ok"]
        (home / "resolve").touch()
        expect("agy", new)
        sub = c.call("transcript.subscribe", {"session_id": sid})
        assert [e["markdown"] for e in sub["payload"]["entries"]] == ["new marker"], sub
        report("agy", new, "idle")
        report("codex", old, "working")
        expect("agy", new, "idle")


def main():
    if len(sys.argv) < 2:
        print("usage: ws_v2_test.py <path/to/side2d>", file=sys.stderr)
        sys.exit(2)
    exe = sys.argv[1]
    root = Path(tempfile.mkdtemp(prefix="side2-wsv2-"))
    try:
        for held in (False, True):
            test_foreground_change(exe, root / f"change-{held}", held)
        test_gateway_capacity(exe, root / "capacity")
        test_request_turns(exe, root / "turns")
        test_holder_progress(exe, root / "holder")
        test_holder_reconnect_retry(exe, root / "holder-retry")
        proc, sock, ws_sock = start_daemon(exe, root / "main")
        try:
            c, _ = test_handshake_and_framing(ws_sock)
            test_full_lifecycle_and_s2f2(c, str(root))
            test_transcript_stream_live(c, root / "main" / "home")
            test_local_transcript_pending(proc, c, root / "main")
            test_ambiguous_codex_transcript_guard(exe, sock, c, root / "main")
            test_resume_contract(ws_sock, c, str(root))
            c.close()
        finally:
            stop_daemon(proc)

        test_default_and_disabled_ws_unix(exe, root / "flags")
        test_scope_attenuation(exe, root / "scoped")
        test_mesh_progress(exe, root / "mesh")
        test_fleet_replay_gap(exe, root / "fleet")
        test_owner_revision(exe, root / "stale")
        test_owner_revision(exe, root / "older", legacy=True)
        test_forked_peer_fd_reuse(exe, root / "reuse")
        test_agent_indicators(exe, root / "indicators")
        test_nanocoder(exe, root / "nd", False)
        test_nanocoder(exe, root / "nh", True)
        test_fleet_metadata_before_attach(exe, root / "meta")
        test_fleet_remote_attach_and_streaming(exe, root / "fleet_remote")
        test_resumed_chat(exe, root / "resumed")
        test_prompt_v2(exe, root / "prompt_v2")
        test_activity_timestamps(exe, root / "activity_ts")
        print("ws_v2_test: ALL CHECKS PASSED")
    finally:
        shutil.rmtree(root, ignore_errors=True)


if __name__ == "__main__":
    main()
