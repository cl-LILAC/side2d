"""Phone Protocol v1 gate: `side2ctl ws-serve` against a live side2d.

Stdlib-only RFC 6455 client. Covers: 401 on missing/bad tokens (header and
?token=), WebSocket handshake + welcome, inbox.list, a real side2_ask_user
question answered over the socket (stale epoch rejected, text answer
accepted, MCP caller unblocked), terminal.attach + terminal.input -> updated
terminal.diff, terminal.key, desktop-primary vs follow-active resize,
transcript.find / transcript.tail (UTF-8 boundary held back), ping/pong and
the binary-frame close.

    python3 tests/phone_ws_test.py build/side2d
"""
import base64
import contextlib
import hashlib
import json
import os
from pathlib import Path
import re
import select
import socket
import struct
import subprocess
import sys
import time
from unittest.mock import patch

sys.path.insert(0, str(Path(__file__).resolve().parent))

TOKEN = "f00dfacecafe" * 4  # 48 chars


class WsClient:
    """Minimal masked-frame WebSocket client (text frames, ping, close)."""

    def __init__(self, port, token=TOKEN, query=False, path="/v1", timeout=5):
        self.sock = socket.create_connection(("127.0.0.1", port), timeout=timeout)
        key = base64.b64encode(os.urandom(16)).decode()
        target = path + (f"?token={token}" if query else "")
        headers = [
            f"GET {target} HTTP/1.1",
            f"Host: 127.0.0.1:{port}",
            "Upgrade: websocket",
            "Connection: Upgrade",
            f"Sec-WebSocket-Key: {key}",
            "Sec-WebSocket-Version: 13",
            "Sec-WebSocket-Protocol: side2.phone.v1",
        ]
        if not query:
            headers.append(f"Authorization: Bearer {token}")
        self.sock.sendall(("\r\n".join(headers) + "\r\n\r\n").encode())
        head = b""
        while b"\r\n\r\n" not in head:
            part = self.sock.recv(4096)
            if not part:
                raise EOFError("closed during handshake")
            head += part
        head, self.buf = head.split(b"\r\n\r\n", 1)
        lines = head.decode().split("\r\n")
        self.status = int(lines[0].split()[1])
        self.headers = {l.split(":", 1)[0].lower(): l.split(":", 1)[1].strip() for l in lines[1:] if ":" in l}
        if self.status == 101:
            want = base64.b64encode(hashlib.sha1((key + "258EAFA5-E914-47DA-95CA-C5AB0DC85B11").encode()).digest()).decode()
            assert self.headers.get("sec-websocket-accept") == want, self.headers
        self.events = []

    def send_frame(self, op, payload, fin=True):
        mask = os.urandom(4)
        n = len(payload)
        hdr = bytes([(0x80 if fin else 0) | op])
        if n < 126:
            hdr += bytes([0x80 | n])
        elif n < 65536:
            hdr += bytes([0x80 | 126]) + struct.pack(">H", n)
        else:
            hdr += bytes([0x80 | 127]) + struct.pack(">Q", n)
        self.sock.sendall(hdr + mask + bytes(b ^ mask[i % 4] for i, b in enumerate(payload)))

    def send(self, obj):
        self.send_frame(0x1, json.dumps(obj).encode())

    def _exact(self, n, deadline):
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

    def frame(self, timeout=5):
        deadline = time.time() + timeout
        b0, b1 = self._exact(2, deadline)
        assert not (b1 & 0x80), "server frames must not be masked"
        n = b1 & 0x7F
        if n == 126:
            n = struct.unpack(">H", self._exact(2, deadline))[0]
        elif n == 127:
            n = struct.unpack(">Q", self._exact(8, deadline))[0]
        return b0 & 0x0F, self._exact(n, deadline)

    def recv(self, timeout=5):
        while True:
            op, data = self.frame(timeout)
            if op == 0x1:
                return json.loads(data)
            if op == 0x8:
                raise EOFError(f"closed: {struct.unpack('>H', data[:2])[0] if len(data) >= 2 else 0} {data[2:].decode(errors='replace')}")

    def wait(self, pred, timeout=8, what="message"):
        """Next message matching pred; others are kept in self.events."""
        deadline = time.time() + timeout
        while True:
            left = deadline - time.time()
            if left <= 0:
                raise TimeoutError(f"timed out waiting for {what}; saw {[e.get('type') for e in self.events[-12:]]}")
            msg = self.recv(left)
            if pred(msg):
                return msg
            self.events.append(msg)

    def request(self, rid, typ, **fields):
        self.send({"type": typ, "id": rid, **fields})
        return self.wait(lambda m: m.get("type") == "response" and m.get("id") == rid, what=f"response to {typ}")

    def close(self):
        with contextlib.suppress(OSError):
            self.send_frame(0x8, struct.pack(">H", 1000))
        self.sock.close()


def http_status(port, headers=(), path="/v1"):
    with socket.create_connection(("127.0.0.1", port), timeout=5) as s:
        req = [f"GET {path} HTTP/1.1", "Host: x", "Upgrade: websocket", "Connection: Upgrade",
               "Sec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==", "Sec-WebSocket-Version: 13", *headers]
        s.sendall(("\r\n".join(req) + "\r\n\r\n").encode())
        data = b""
        while b"\r\n" not in data:
            part = s.recv(4096)
            if not part:
                break
            data += part
        return int(data.split()[1])


def start_bridge(ctl, sock, token_file, extra=()):
    proc = subprocess.Popen(
        [str(ctl), "--socket", str(sock), "ws-serve", "--listen", "127.0.0.1:0", "--token-file", str(token_file), *extra],
        stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True)
    deadline = time.time() + 10
    while time.time() < deadline:
        if not select.select([proc.stdout], [], [], deadline - time.time())[0]:
            break
        line = proc.stdout.readline()
        if not line:
            break
        m = re.search(r"ws://127\.0\.0\.1:(\d+)/v1", line)
        if m:
            return proc, int(m.group(1))
    proc.kill()
    raise RuntimeError("ws-serve did not start: " + proc.stderr.read())


def frames_text(msg):
    return "\n".join(l.get("text", "") for l in msg.get("lines", []))


@patch.dict(os.environ, {"SIDE2_NO_HOLDERS": "1", "SIDE2_FLEET_FILE": "", "SHELL": "/bin/sh"})
def run(daemon):
    from mcp_test_client import instance

    daemon = Path(daemon).resolve()
    home = Path(os.path.abspath(f".s2-phone-home-{os.getpid()}"))
    (home / ".claude/projects/-work").mkdir(parents=True, exist_ok=True)
    transcript = home / ".claude/projects/-work/s1.jsonl"
    transcript.write_bytes("abcéxyz\n".encode())  # 61 62 63 c3 a9 78 79 7a 0a
    os.environ["HOME"] = str(home)  # the daemon only tails under its own HOME
    # Exercise agent templates using a local stand-in on the fixture daemon's PATH.
    (home / "bin").mkdir()
    (home / "bin/codex").symlink_to("/bin/sh")
    os.environ["PATH"] = str(home / "bin") + os.pathsep + os.environ["PATH"]
    os.environ["XDG_CONFIG_HOME"] = str(home / ".config")
    try:
        with instance(daemon, home=home) as (root, sock, ctl, m, n, script):
            tok = root / "phone_token"
            fd = os.open(tok, os.O_WRONLY | os.O_CREAT | os.O_EXCL, 0o600)
            os.write(fd, (TOKEN + "\n").encode())
            os.close(fd)
            sid = int(subprocess.check_output([ctl, "--socket", sock, "term-new", "/bin/sh"], text=True).strip())
            proc, port = start_bridge(ctl, sock, tok)
            try:
                check_bridge(port, sid, m, transcript, root, ctl, sock)
            finally:
                proc.terminate()
                proc.wait(timeout=5)
            single_peer, single_port = start_bridge(
                ctl, sock, tok, extra=("--fleet", "--allow-query-token"))
            try:
                with contextlib.closing(WsClient(single_port, query=True)) as phone:
                    welcome = phone.wait(lambda msg: msg["type"] == "welcome")
                    assert len(welcome["hosts"]) == 1, welcome
                    for rid, method in enumerate(("space.create", "tab.create")):
                        r = phone.request(rid, method, name="Test", space_id=1)
                        assert not r["ok"] and r["error"]["code"] == "bad_request", r
            finally:
                single_peer.terminate()
                single_peer.wait(timeout=5)
            # Replacing the standalone token file evicts a connected client.
            standalone, other_port = start_bridge(ctl, sock, tok)
            try:
                with contextlib.closing(WsClient(other_port)) as phone:
                    assert phone.recv()["type"] == "welcome"
                    tok.write_text("different-" + TOKEN)
                    op, data = phone.frame(timeout=3)
                    assert op == 8 and struct.unpack(">H", data[:2])[0] == 1008
                with contextlib.closing(WsClient(other_port)) as old:
                    assert old.status == 401
                with contextlib.closing(WsClient(other_port, token="different-" + TOKEN)) as new:
                    assert new.status == 101
            finally:
                tok.write_text(TOKEN + "\n")
                standalone.terminate()
                standalone.wait(timeout=5)
            # Fleet aggregator mode: hop from local daemon into a second peer daemon
            with instance(daemon, home=home) as (root2, sock2, ctl2, m2, _, _):
                sid2 = int(subprocess.check_output([ctl2, "--socket", sock2, "term-new", "/bin/sh"], text=True).strip())
                subprocess.check_output([ctl2, "--socket", sock2, "space", "new", "alpha-space", "--cwd", str(root2)])
                fproc, fport = start_bridge(ctl, sock, tok, extra=("--peer", f"alpha=unix:{sock2}"))
                try:
                    check_fleet(fport, sid, sid2, m2, root2)
                finally:
                    fproc.terminate()
                    fproc.wait(timeout=5)
    finally:
        subprocess.run(["rm", "-rf", str(home)])
    print("phone protocol v1: auth, welcome, inbox, questions, terminal attach/input/key/resize, transcripts, workspace creation, and fleet aggregation verified")


def check_creation(port, ws, root, host=None):
    route = {"host": host} if host else {}

    def request(rid, method, **fields):
        reply = ws.request(rid, method, **route, **fields)
        assert reply["ok"], reply
        return reply["result"]

    empty = request(201, "space.create", name="  Project  ", cwd=str(root))
    assert set(empty) == {"space"} and empty["space"]["name"] == "Project", empty
    space = empty["space"]
    assert space["tab_order"] == [] and space["cwd"] == str(root), space

    starter = request(202, "space.create", name="Starter", template="codex", cwd=str(root))
    first = starter["tab"]
    assert first["title"] == "Codex" and first["labels"]["template"] == "codex", first
    assert starter["space"]["tab_order"] == [first["tab_id"]], starter
    assert starter["space"]["active_tab_id"] == first["tab_id"], starter
    assert first["space_id"] == starter["space"]["space_id"], starter
    assert first["panes"] == [dict(kind="terminal", harness="codex", cwd=str(root),
                                   session_id=starter["session_id"])], first

    shell = request(203, "tab.create", space_id=space["space_id"])
    tab = shell["tab"]
    assert tab["title"] == "Shell" and tab["labels"]["template"] == "shell", tab
    assert tab["space_id"] == space["space_id"], tab
    assert tab["panes"] == [dict(kind="terminal", cwd=str(root), session_id=shell["session_id"])], tab
    custom = request(204, "tab.create", space_id=space["space_id"], cwd=str(root.parent), title="Build")
    assert custom["tab"]["title"] == "Build" and custom["tab"]["panes"][0]["cwd"] == str(root.parent), custom
    if host:
        assert all(item["host"] == host for item in (space, starter["space"], first, shell, tab, custom)), shell

    # Check the welcome cache before a listing request has a chance to refresh it.
    with contextlib.closing(WsClient(port)) as observer:
        welcome = observer.wait(lambda msg: msg["type"] == "welcome")
    assert first in welcome["tabs"] and tab in welcome["tabs"], welcome
    for created in (starter, shell, custom):
        summary = next(t for t in welcome["terminals"] if t.get("host") == host
                       and t["session_id"] == created["session_id"])
        assert (summary["cols"], summary["rows"], summary["tab_id"]) == (80, 24, created["tab"]["tab_id"]), summary

    assert any(e.get("type") == "workspace.updated" and e.get("host") == host
               and any(t["tab_id"] == tab["tab_id"] for t in e["tabs"]) for e in ws.events)
    assert any(e.get("type") == "terminal.summary" and e.get("host") == host
               and e.get("session_id") == shell["session_id"] for e in ws.events)

    before = request(205, "workspace.get")
    assert first in before["tabs"] and tab in before["tabs"], before
    before_sessions = {t["session_id"] for t in request(206, "inbox.list")["terminals"]}
    invalid = [
        ("space.create", {}), ("space.create", {"name": "  "}),
        ("space.create", {"name": "é" * 65}), ("space.create", {"name": 12}),
        ("space.create", {"name": "x", "cwd": "x" * 4097}),
        ("space.create", {"name": "x", "template": "other"}),
        ("tab.create", {}), ("tab.create", {"space_id": "1"}),
        ("tab.create", {"space_id": space["space_id"], "template": "none"}),
        ("tab.create", {"space_id": space["space_id"], "title": 7}),
    ]
    for rid, (method, fields) in enumerate(invalid, 210):
        reply = ws.request(rid, method, **route, **fields)
        assert not reply["ok"] and reply["error"]["code"] == "bad_request", reply
    missing = ws.request(230, "tab.create", space_id=2**64 - 1, cwd=str(root), **route)
    assert not missing["ok"] and missing["error"]["code"] == "missing", missing
    assert request(231, "workspace.get") == before
    assert {t["session_id"] for t in request(232, "inbox.list")["terminals"]} == before_sessions

    # Close the requesting WebSocket while the daemon creates a starter. Another
    # phone must see the committed tab even if the original one never reads it.
    with contextlib.closing(WsClient(port)) as leaving:
        leaving.wait(lambda msg: msg["type"] == "welcome")
        leaving.send(dict(type="space.create", id=240, name="Disconnect", template="shell", **route))
        leaving.send_frame(0x8, struct.pack(">H", 1000))
        try:
            leaving.wait(lambda _: False, what="WebSocket close")
        except EOFError:
            pass

    def has_starter(msg):
        if msg.get("type") != "workspace.updated" or msg.get("host") != host:
            return False
        return any(s["name"] == "Disconnect" and s["tab_order"] for s in msg["spaces"])

    ws.wait(has_starter, what="starter tab after phone disconnect")

    # Rename a terminal pane via terminal.rename (and verify workspace.updated + inbox.list + clear)
    ren = request(241, "terminal.rename", session_id=custom["session_id"], name="Build Logs")
    assert ren["session_id"] == custom["session_id"] and ren["name"] == "Build Logs", ren
    def has_renamed_pane(msg):
        return (
            msg.get("type") == "workspace.updated"
            and msg.get("host") == host
            and any(
                p.get("session_id") == custom["session_id"] and p.get("pane_name") == "Build Logs"
                for t in msg.get("tabs", [])
                for p in t.get("panes", [])
            )
        )
    if not any(has_renamed_pane(e) for e in ws.events):
        ws.wait(has_renamed_pane, what="workspace.updated with pane_name")
    inbox_after = request(242, "inbox.list")
    renamed_term = next(t for t in inbox_after["terminals"] if t.get("host") == host and t["session_id"] == custom["session_id"])
    assert renamed_term["title"] == "Build Logs" and renamed_term.get("pane_name") == "Build Logs", renamed_term
    clr = request(243, "terminal.rename", session_id=custom["session_id"], name="")
    assert clr["name"] == "", clr
    inbox_cleared = request(244, "inbox.list")
    cleared_term = next(t for t in inbox_cleared["terminals"] if t.get("host") == host and t["session_id"] == custom["session_id"])
    assert cleared_term["title"] == "Build" and "pane_name" not in cleared_term, cleared_term

    # Rename tab and space over side2.phone.v1 (validation, not_found, field preservation)
    for rid, method, fields in [
        (253, "tab.rename", {}),
        (254, "tab.rename", {"tab_id": custom["tab"]["tab_id"], "title": "   "}),
        (255, "tab.rename", {"tab_id": custom["tab"]["tab_id"], "title": "x" * 257}),
        (256, "space.rename", {}),
        (257, "space.rename", {"space_id": space["space_id"], "name": "   "}),
        (258, "space.rename", {"space_id": space["space_id"], "name": "x" * 129}),
    ]:
        bad = ws.request(rid, method, **route, **fields)
        assert not bad["ok"] and bad["error"]["code"] == "bad_request", bad
    nf_tab = ws.request(259, "tab.rename", tab_id=999999, title="Nope", **route)
    assert not nf_tab["ok"] and nf_tab["error"]["code"] == "not_found", nf_tab
    nf_sp = ws.request(260, "space.rename", space_id=999999, name="Nope", **route)
    assert not nf_sp["ok"] and nf_sp["error"]["code"] == "not_found", nf_sp

    tr = request(261, "tab.rename", tab_id=custom["tab"]["tab_id"], title="  glish  ")
    assert tr["tab_id"] == custom["tab"]["tab_id"] and tr["title"] == "glish", tr
    if host:
        assert tr["host"] == host, tr
    sr = request(262, "space.rename", space_id=space["space_id"], name="  Renamed Space  ")
    assert sr["space_id"] == space["space_id"] and sr["name"] == "Renamed Space", sr
    if host:
        assert sr["host"] == host, sr
    ws_renamed = request(263, "workspace.get")
    renamed_tab = next(t for t in ws_renamed["tabs"] if t["tab_id"] == custom["tab"]["tab_id"])
    assert renamed_tab["title"] == "glish" and renamed_tab["panes"][0]["session_id"] == custom["session_id"], renamed_tab
    assert renamed_tab["shells"] == renamed_tab["panes"] and renamed_tab["active_shell_index"] == 0, renamed_tab
    renamed_space = next(s for s in ws_renamed["spaces"] if s["space_id"] == space["space_id"])
    assert renamed_space["name"] == "Renamed Space" and renamed_space["cwd"] == str(root), renamed_space

    # Add a second flat shell to the tab via tab.add_shell (both single-daemon and fleet)
    bad_add = ws.request(264, "tab.add_shell", **route)
    assert not bad_add["ok"] and bad_add["error"]["code"] == "bad_request", bad_add
    added_sh = request(
        265,
        "tab.add_shell",
        tab_id=custom["tab"]["tab_id"],
        name="AuxShell",
        cwd=str(root),
        command="printf 'V1_SHELL_OK\\n'; sleep 30",
    )
    assert added_sh["tab_id"] == custom["tab"]["tab_id"], added_sh
    assert added_sh["session_id"] and added_sh["session_id"] != custom["session_id"], added_sh
    assert added_sh["pane_name"] == "AuxShell" and added_sh["active_leaf"] == 1, added_sh
    assert len(added_sh["tab"]["shells"]) == 2 and added_sh["tab"]["shells"][1]["pane_name"] == "AuxShell", added_sh
    if host:
        assert added_sh["host"] == host, added_sh
    assert request(266, "terminal.close", session_id=added_sh["session_id"])["session_id"] == added_sh["session_id"]

    # Close terminal, close tab, and delete space over side2.phone.v1 (and reject bad/missing IDs)
    for rid, method, fields in [
        (245, "terminal.close", {}),
        (246, "tab.close", {}),
        (247, "space.delete", {}),
    ]:
        bad = ws.request(rid, method, **route, **fields)
        assert not bad["ok"] and bad["error"]["code"] == "bad_request", bad

    tc = request(248, "terminal.close", session_id=custom["session_id"])
    assert tc["session_id"] == custom["session_id"], tc
    tab_c = request(249, "tab.close", tab_id=custom["tab"]["tab_id"])
    assert tab_c["tab_id"] == custom["tab"]["tab_id"], tab_c
    ws_after_tab = request(250, "workspace.get")
    assert all(t["tab_id"] != custom["tab"]["tab_id"] for t in ws_after_tab["tabs"]), ws_after_tab
    sd = request(251, "space.delete", space_id=space["space_id"])
    assert sd["space_id"] == space["space_id"], sd
    ws_after_sp = request(252, "workspace.get")
    assert all(s["space_id"] != space["space_id"] for s in ws_after_sp["spaces"]), ws_after_sp


def check_bridge(port, sid, m, transcript, root, ctl, sock):
    # 1. auth: no token, wrong bearer, wrong ?token= -> 401; right token, no upgrade -> 400
    assert http_status(port) == 401
    assert http_status(port, ["Authorization: Bearer " + "0" * 48]) == 401
    assert http_status(port, path="/v1?token=nope") == 401
    with socket.create_connection(("127.0.0.1", port), timeout=5) as s:
        s.sendall(f"GET /v1 HTTP/1.1\r\nHost: x\r\nAuthorization: Bearer {TOKEN}\r\n\r\n".encode())
        assert s.recv(64).split()[1] == b"400"

    # 2. Header-only by default, including for an otherwise valid secret.
    with contextlib.closing(WsClient(port, query=True)) as insecure:
        assert insecure.status == 401
    q = WsClient(port)
    assert q.status == 101, q.status
    assert q.headers.get("sec-websocket-protocol") == "side2.phone.v1"
    w = q.wait(lambda x: x.get("type") == "welcome", what="welcome")
    assert w["protocol"] == 1 and isinstance(w["spaces"], list) and isinstance(w["tabs"], list), w
    assert any(t["session_id"] == sid and t["alive"] for t in w["terminals"]), w["terminals"]
    assert w["questions"] == [] and "desktop-primary" in w["sizing_policies"], w
    q.send_frame(0x9, b"hi")  # ping -> pong with the same payload
    op, data = q.frame()
    assert (op, data) == (0xA, b"hi"), (op, data)
    assert q.request(1, "ping")["result"] == {"pong": True}
    q.close()

    ws = WsClient(port)
    assert ws.status == 101
    ws.wait(lambda x: x.get("type") == "welcome", what="welcome")

    # 3. inbox.list
    r = ws.request(2, "inbox.list")
    assert r["ok"] and any(t["session_id"] == sid for t in r["result"]["terminals"]), r
    bad = ws.request(3, "no.such.thing")
    assert not bad["ok"] and bad["error"]["code"] == "unknown_type", bad

    # 4. a real side2_ask_user question, answered from the phone
    seq = m.ask()  # blocks the MCP caller until answered
    ev = ws.wait(lambda x: x.get("type") == "inbox.event" and x.get("event") == "question.opened", what="question.opened")
    qn = ev["question"]
    assert qn["options"] == ["First", "Second", "Third"], qn
    stale = ws.request(4, "question.answer", prompt_id=qn["prompt_id"], prompt_epoch=qn["prompt_epoch"] + 99, choice=0)
    assert not stale["ok"] and stale["error"]["code"] == "stale", stale
    r = ws.request(5, "inbox.list")
    assert any(x["prompt_id"] == qn["prompt_id"] for x in r["result"]["questions"]), r
    answer = dict(prompt_id=qn["prompt_id"], prompt_epoch=qn["prompt_epoch"], request_id="phone-retry")
    ok = ws.request(6, "question.answer", **answer, text="Second")
    assert ok["ok"] and ok["result"]["status"] == "answered" and ok["result"]["option_index"] == 1, ok
    reply = m.reply(seq)
    assert reply["structuredContent"]["answer"] == "Second", reply
    for i, value in enumerate((dict(text="Second"), dict(choice=1)), 100):
        retry = ws.request(i, "question.answer", **answer, **value)
        assert retry["ok"] and retry["result"] == ok["result"], retry
    for i, value in enumerate((dict(text="First"), dict(option_index=2), dict(cancel=True)), 110):
        conflict = ws.request(i, "question.answer", **answer, **value)
        assert not conflict["ok"] and conflict["error"]["code"] == "bad_request", conflict
    again = ws.request(7, "question.answer", prompt_id=qn["prompt_id"], prompt_epoch=qn["prompt_epoch"], choice=0)
    assert not again["ok"] and again["error"]["code"] == "stale", again  # a second phone's late tap

    # 5. terminal.attach -> snapshot; terminal.input -> diff with the command output
    r = ws.request(8, "terminal.attach", session_id=sid)
    assert r["ok"] and r["result"]["sizing_policy"] == "desktop-primary", r
    snap = ws.wait(lambda x: x.get("type") == "terminal.snapshot" and x["session_id"] == sid, what="snapshot")
    assert snap["cols"] > 0 and snap["rows"] > 0 and "cursor" in snap, snap
    assert ws.request(9, "terminal.input", session_id=sid, text="echo side2-phone-$((6*7))\r")["ok"]
    ws.wait(lambda x: x.get("type") in ("terminal.diff", "terminal.snapshot") and x.get("session_id") == sid
            and "side2-phone-42" in frames_text(x), timeout=10, what="echoed output in terminal.diff")
    for e in ws.events:  # every styled run concatenates back to its row text
        for line in e.get("lines", []):
            assert "".join(run["t"] for run in line["runs"]).rstrip(" ") == line["text"], line
    assert ws.request(10, "terminal.key", session_id=sid, key="c", mods=["ctrl"])["ok"]
    assert ws.request(11, "terminal.key", session_id=sid, key="Enter")["ok"]
    assert not ws.request(12, "terminal.key", session_id=sid, key="NoSuchKey")["ok"]

    # 6. resize: refused under desktop-primary, honored under follow-active
    r = ws.request(13, "terminal.resize", session_id=sid, cols=60, rows=20)
    assert not r["ok"] and r["error"]["code"] == "sizing_policy", r
    r = ws.request(14, "terminal.attach", session_id=sid, sizing_policy="follow-active")
    assert r["ok"] and r["result"]["sizing_policy"] == "follow-active", r
    assert ws.request(15, "terminal.resize", session_id=sid, cols=60, rows=20)["ok"]
    ws.wait(lambda x: x.get("type") in ("terminal.diff", "terminal.snapshot") and x.get("session_id") == sid
            and x["cols"] == 60 and x["rows"] == 20, timeout=10, what="resized frame")
    assert ws.request(16, "terminal.detach", session_id=sid)["ok"]

    # 7. transcripts (daemon rev-3 TranscriptFind / TranscriptTail) & terminal.scrollback
    bad_sb = ws.request(169, "terminal.scrollback")
    assert not bad_sb["ok"] and bad_sb["error"]["code"] == "bad_request", bad_sb
    assert ws.request(168, "terminal.attach", session_id=sid)["ok"]
    assert ws.request(167, "terminal.input", session_id=sid,
                      text="i=1; while [ $i -le 40 ]; do echo SB_SINGLE_$i; i=$((i+1)); done\r")["ok"]
    ws.wait(
        lambda x: x.get("type") in ("terminal.snapshot", "terminal.diff")
        and any("SB_SINGLE_40" in row.get("text", "") for row in x.get("lines", [])),
        what="SB_SINGLE_40",
    )
    sb = ws.request(166, "terminal.scrollback", session_id=sid, start_row=0, max_rows=200)
    assert sb["ok"] and sb["result"]["session_id"] == sid and sb["result"]["start_row"] == 0, sb
    assert sb["result"]["total"] >= 10 and len(sb["result"]["lines"]) >= 10, sb
    assert any("SB_SINGLE_1" in row["text"] for row in sb["result"]["lines"]), sb
    sb_page = ws.request(165, "terminal.scrollback", session_id=sid, start_row=1, max_rows=3)
    assert sb_page["ok"] and sb_page["result"]["start_row"] == 1 and len(sb_page["result"]["lines"]) == 3, sb_page
    assert ws.request(164, "terminal.detach", session_id=sid)["ok"]

    r = ws.request(17, "transcript.find", session_id=sid)  # plain shell: no harness transcript
    assert r["ok"] and r["result"]["found"] is False, r
    r = ws.request(170, "transcript.find", harness="claude", cwd="/work")
    assert r["ok"] and r["result"]["found"] and r["result"]["harness"] == "claude", r
    assert r["result"]["external_session_id"] == "s1" and r["result"]["path"].endswith("/-work/s1.jsonl"), r
    transcript = r["result"]["path"]  # tail exactly what find returned
    r = ws.request(18, "transcript.tail", path=str(transcript), offset=0, max_bytes=4)
    assert r["ok"] and r["result"]["data"] == "abc" and r["result"]["next_offset"] == 3, r  # c3 held back
    r = ws.request(19, "transcript.tail", path=str(transcript), offset=3, max_bytes=65536)
    assert r["ok"] and r["result"]["data"] == "éxyz\n" and r["result"]["next_offset"] == 9, r
    assert r["result"]["file_size"] == 9 and r["result"]["truncated"] is False, r
    r = ws.request(20, "transcript.tail", path="/etc/passwd")
    assert not r["ok"], r  # outside the harness transcript roots

    # 8. live workspace pushes reach the phone
    subprocess.check_output([ctl, "--socket", sock, "space", "new", "phone-space", "--cwd", str(root)])
    ws.wait(lambda x: x.get("type") == "workspace.updated" and any(s["name"] == "phone-space" for s in x["spaces"]),
            what="workspace.updated")

    # 9. binary frames are refused with 1003
    ws.send_frame(0x2, b"\x00")
    try:
        ws.recv()
        raise AssertionError("expected close")
    except EOFError as e:
        assert "1003" in str(e), e
    ws.sock.close()

    with contextlib.closing(WsClient(port)) as creator:
        creator.wait(lambda msg: msg["type"] == "welcome")
        check_creation(port, creator, root)


def check_fleet(port, local_sid, alpha_sid, m_alpha, root):
    ws = WsClient(port)
    assert ws.status == 101, ws.status
    w = ws.wait(lambda x: x.get("type") == "welcome", what="fleet welcome")
    local_host = w["host"]
    hosts_by_name = {h["host"]: h for h in w.get("hosts", [])}
    assert local_host in hosts_by_name and "alpha" in hosts_by_name, w
    assert hosts_by_name[local_host]["status"] == "connected", w
    # Wait until alpha is connected (usually already connected in welcome).
    if hosts_by_name["alpha"]["status"] != "connected":
        ev = ws.wait(
            lambda x: x.get("type") == "hosts.updated"
            and any(h["host"] == "alpha" and h["status"] == "connected" for h in x.get("hosts", [])),
            what="alpha connected",
        )
        assert ev
    r = ws.request(1, "inbox.list")
    assert r["ok"], r
    assert any(t["host"] == local_host and t["session_id"] == local_sid for t in r["result"]["terminals"]), r
    assert any(t["host"] == "alpha" and t["session_id"] == alpha_sid for t in r["result"]["terminals"]), r

    # A missing destination must never silently select the local host.
    targeted = ("terminal.attach", "terminal.detach", "terminal.input", "terminal.paste",
                "terminal.key", "terminal.resize", "question.answer", "workspace.get",
                "transcript.find", "transcript.tail", "space.create", "tab.create")
    for i, method in enumerate(targeted, 100):
        result = ws.request(i, method, session_id=alpha_sid)
        assert not result["ok"] and result["error"]["code"] == "bad_request", result
        assert "host is required" in result["error"]["message"], result
    for i, host in enumerate(("", None, 42, "alpha.old"), 120):
        result = ws.request(i, "terminal.detach", host=host, session_id=alpha_sid)
        code = "missing" if host == "alpha.old" else "bad_request"
        assert not result["ok"] and result["error"]["code"] == code, result

    for rid, method in enumerate(("space.create", "tab.create"), 140):
        reply = ws.request(rid, method, host="unknown", name="Test", space_id=1)
        assert not reply["ok"] and reply["error"]["code"] == "bad_request", reply

    # Route terminal.attach + input specifically to hopped peer "alpha"
    r = ws.request(2, "terminal.attach", host="alpha", session_id=alpha_sid)
    assert r["ok"] and r["result"]["host"] == "alpha", r
    snap = ws.wait(
        lambda x: x.get("type") == "terminal.snapshot" and x.get("host") == "alpha" and x["session_id"] == alpha_sid,
        what="alpha snapshot",
    )
    assert snap["cols"] > 0, snap
    assert ws.request(3, "terminal.input", host="alpha", session_id=alpha_sid, text="echo hopped-$((7*8))\r")["ok"]
    ws.wait(
        lambda x: x.get("type") in ("terminal.diff", "terminal.snapshot")
        and x.get("host") == "alpha"
        and x.get("session_id") == alpha_sid
        and "hopped-56" in frames_text(x),
        timeout=10,
        what="alpha terminal.diff",
    )

    # Route question.answer specifically to "alpha"
    seq = m_alpha.send("tools/call", {"name": "side2_ask_user", "arguments": {"question": "On alpha?", "options": ["Go", "Stop"]}})
    ev = ws.wait(
        lambda x: x.get("type") == "inbox.event" and x.get("host") == "alpha" and x.get("event") == "question.opened",
        what="alpha question.opened",
    )
    q = ev["question"]
    assert q["host"] == "alpha" and q["question"] == "On alpha?", q
    answer = dict(host="alpha", prompt_id=q["prompt_id"], prompt_epoch=q["prompt_epoch"], request_id="retry")
    # Pipeline both representations, then retry by text once the prompt has gone.
    ws.send(dict(type="question.answer", id=4, **answer, option_index=0))
    ws.send(dict(type="question.answer", id=130, **answer, text="Go"))
    ans = ws.wait(lambda x: x.get("type") == "response" and x.get("id") == 4)
    assert ans["ok"] and ans["result"]["host"] == "alpha" and ans["result"]["status"] == "answered", ans
    reply = m_alpha.reply(seq)
    assert reply["structuredContent"]["answer"] == "Go", reply

    duplicate = ws.wait(lambda x: x.get("type") == "response" and x.get("id") == 130)
    retry = ws.request(131, "question.answer", **answer, text="Go")
    for result in (duplicate, retry):
        assert result["ok"] and result["result"] == ans["result"], result
    conflict = ws.request(132, "question.answer", **answer, text="Stop")
    assert not conflict["ok"] and conflict["error"]["code"] == "bad_request", conflict
    assert ws.request(5, "terminal.detach", host="alpha", session_id=alpha_sid)["ok"]
    # Bell latches attention=True; terminal.clear_flags and terminal.attach both clear it.
    assert ws.request(6, "terminal.input", host="alpha", session_id=alpha_sid, text="printf '\\a'\r")["ok"]
    ws.wait(
        lambda x: x.get("type") == "terminal.summary"
        and x.get("host") == "alpha"
        and x.get("session_id") == alpha_sid
        and x.get("attention") is True,
        what="alpha bell attention=True",
    )
    cf = ws.request(7, "terminal.clear_flags", host="alpha", session_id=alpha_sid)
    assert cf["ok"] and cf["result"]["host"] == "alpha" and cf["result"]["session_id"] == alpha_sid, cf
    def alpha_attention_cleared(x):
        return (
            x.get("type") == "terminal.summary"
            and x.get("host") == "alpha"
            and x.get("session_id") == alpha_sid
            and x.get("attention") is False
        )
    if not any(alpha_attention_cleared(e) for e in ws.events):
        ws.wait(alpha_attention_cleared, what="alpha attention cleared by terminal.clear_flags")
    # Re-latch bell and verify terminal.attach clears attention by default.
    ws.events.clear()
    assert ws.request(8, "terminal.input", host="alpha", session_id=alpha_sid, text="printf '\\a'\r")["ok"]
    ws.wait(
        lambda x: x.get("type") == "terminal.summary"
        and x.get("host") == "alpha"
        and x.get("session_id") == alpha_sid
        and x.get("attention") is True,
        what="alpha second bell attention=True",
    )
    ws.events.clear()
    assert ws.request(9, "terminal.attach", host="alpha", session_id=alpha_sid)["ok"]
    if not any(alpha_attention_cleared(e) for e in ws.events):
        ws.wait(alpha_attention_cleared, what="alpha attention cleared by terminal.attach")
    # Fleet terminal.scrollback
    assert ws.request(91, "terminal.input", host="alpha", session_id=alpha_sid,
                      text="i=1; while [ $i -le 40 ]; do echo SB_FLEET_$i; i=$((i+1)); done\r")["ok"]
    ws.wait(
        lambda x: x.get("type") in ("terminal.snapshot", "terminal.diff")
        and x.get("host") == "alpha"
        and any("SB_FLEET_40" in row.get("text", "") for row in x.get("lines", [])),
        what="SB_FLEET_40",
    )
    fsb = ws.request(92, "terminal.scrollback", host="alpha", session_id=alpha_sid, start_row=0, max_rows=200)
    assert fsb["ok"] and fsb["result"]["host"] == "alpha" and fsb["result"]["session_id"] == alpha_sid, fsb
    assert fsb["result"]["total"] >= 10 and any("SB_FLEET_1" in row["text"] for row in fsb["result"]["lines"]), fsb
    assert ws.request(10, "terminal.detach", host="alpha", session_id=alpha_sid)["ok"]
    check_creation(port, ws, root, host="alpha")
    ws.close()


if __name__ == "__main__":
    run(sys.argv[1])
