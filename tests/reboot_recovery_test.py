"""End-to-end tests for daemon-side crash / sudden-reboot session auto-recovery.

    python3 tests/reboot_recovery_test.py build/side2d
"""
import base64
from contextlib import closing
import fcntl
import hashlib
import json
import os
from pathlib import Path
import select
import signal
import socket
import struct
import subprocess
import sys
import tempfile
import time


WS_GUID = "258EAFA5-E914-47DA-95CA-C5AB0DC85B11"


class UnixWsClient:
    """Minimal stdlib RFC 6455 client over AF_UNIX for side2.v2."""

    def __init__(self, sock_path: str, timeout: float = 5.0, bearer: str = ""):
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
            "Sec-WebSocket-Protocol: side2.v2",
        ]
        if bearer:
            headers.append(f"Authorization: Bearer {bearer}")
        self.sock.sendall(("\r\n".join(headers) + "\r\n\r\n").encode())
        head = b""
        while b"\r\n\r\n" not in head:
            part = self.sock.recv(4096)
            if not part:
                raise EOFError("closed during HTTP handshake")
            head += part
        head, self.buf = head.split(b"\r\n\r\n", 1)
        lines = head.decode().split("\r\n")
        status = int(lines[0].split()[1])
        assert status == 101, f"expected 101, got {status}: {head!r}"
        hdrs = {
            l.split(":", 1)[0].lower(): l.split(":", 1)[1].strip()
            for l in lines[1:]
            if ":" in l
        }
        want = base64.b64encode(
            hashlib.sha1((key + WS_GUID).encode()).digest()
        ).decode()
        assert hdrs.get("sec-websocket-accept") == want
        self.events = []
        self._req_id = 0
        # Consume initial welcome
        self.welcome = self.recv_json(timeout=timeout)
        assert self.welcome.get("type") == "welcome", self.welcome

    def close(self):
        try:
            self.sock.close()
        except Exception:
            pass

    def send_frame(self, opcode: int, payload: bytes):
        n = len(payload)
        hdr = bytes([0x80 | opcode])
        if n < 126:
            hdr += bytes([0x80 | n])
        elif n < 65536:
            hdr += bytes([0x80 | 126]) + struct.pack(">H", n)
        else:
            hdr += bytes([0x80 | 127]) + struct.pack(">Q", n)
        mask = os.urandom(4)
        body = mask + bytes(b ^ mask[i % 4] for i, b in enumerate(payload))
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
        opcode = b0 & 0x0F
        plen = b1 & 0x7F
        if plen == 126:
            (plen,) = struct.unpack(">H", self._exact(2, deadline))
        elif plen == 127:
            (plen,) = struct.unpack(">Q", self._exact(8, deadline))
        payload = self._exact(plen, deadline)
        return opcode, payload

    def recv_json(self, timeout: float = 5.0):
        deadline = time.time() + timeout
        while True:
            op, payload = self.recv_frame(max(0.05, deadline - time.time()))
            if op == 0x1:
                return json.loads(payload.decode("utf-8"))
            if op == 0x9:
                self.send_frame(0xA, payload)
            elif op == 0x8:
                raise ConnectionError("ws closed")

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


def make_mock_resume_bin(script_path: Path, harness_tag: str, log_file: Path) -> Path:
    script_path.write_text(
        f"""#!/usr/bin/env python3
import json, os, sys

record = {{
    "harness": {harness_tag!r},
    "argv": sys.argv,
    "cwd": os.getcwd(),
    "side2_session_id": os.environ.get("SIDE2_SESSION_ID", ""),
    "side2_daemon_id": os.environ.get("SIDE2_DAEMON_ID", ""),
    "side2_socket": os.environ.get("SIDE2_SOCKET", ""),
}}
with open({str(log_file)!r}, "a", encoding="utf-8") as f:
    f.write(json.dumps(record) + "\\n")
    f.flush()

ext_id = sys.argv[-1] if len(sys.argv) > 1 else ""
print(f"RECOVERED_{harness_tag.upper()}_{{ext_id}}", flush=True)

try:
    while sys.stdin.read(1):
        pass
except Exception:
    pass
""",
        encoding="utf-8",
    )
    script_path.chmod(0o755)
    return script_path


def kill_holders_in_dir(holders_dir: Path):
    needle = str(holders_dir).encode("utf-8")
    for entry in os.listdir("/proc"):
        if not entry.isdigit():
            continue
        pid = int(entry)
        if pid == os.getpid():
            continue
        try:
            cmdline = Path(f"/proc/{pid}/cmdline").read_bytes()
        except OSError:
            continue
        if needle in cmdline:
            try:
                os.kill(pid, signal.SIGKILL)
            except OSError:
                pass


def simulate_reboot(proc, holders_dir: Path):
    if proc is not None and proc.poll() is None:
        proc.kill()
        proc.wait(timeout=5)
    kill_holders_in_dir(holders_dir)
    time.sleep(0.05)
    if holders_dir.exists():
        for p in holders_dir.iterdir():
            try:
                p.unlink()
            except OSError:
                pass


def stop_daemon(proc, kill_holders_dir: Path = None):
    if proc is not None and proc.poll() is None:
        proc.terminate()
        try:
            proc.wait(timeout=5)
        except subprocess.TimeoutExpired:
            proc.kill()
            proc.wait(timeout=3)
    if kill_holders_dir is not None:
        kill_holders_in_dir(kill_holders_dir)


def start_daemon(exe: Path, root: Path, env_extra=None, extra_args=None):
    sock = root / "run" / "side2.sock"
    ws_sock = root / "run" / "ws.sock"
    state = root / "state"
    home = root / "home"
    home.mkdir(parents=True, exist_ok=True)
    env = os.environ.copy()
    env["HOME"] = str(home)
    for k in list(env.keys()):
        if k.startswith("SIDE2_"):
            env.pop(k, None)
    env["SIDE2_FLEET_FILE"] = "/dev/null"
    if env_extra:
        env.update(env_extra)
    cmd = [
        str(exe),
        "--socket", str(sock),
        "--ws-unix", str(ws_sock),
        "--state-dir", str(state),
        "--holders",
    ]
    if extra_args:
        cmd.extend(extra_args)
    proc = subprocess.Popen(
        cmd, env=env, stdout=subprocess.PIPE, stderr=subprocess.PIPE
    )
    deadline = time.time() + 8.0
    while time.time() < deadline:
        if proc.poll() is not None:
            _, err = proc.communicate()
            raise RuntimeError(
                f"side2d exited early ({proc.returncode}): {err.decode(errors='replace')}"
            )
        if sock.exists() and ws_sock.exists():
            # Verify accepting connections
            try:
                with socket.socket(socket.AF_UNIX) as s:
                    s.connect(str(sock))
                return proc, sock, ws_sock, state
            except OSError:
                pass
        time.sleep(0.03)
    proc.kill()
    raise TimeoutError("side2d did not start in time")


def run_ctl(ctl: Path, sock: Path, *args) -> str:
    r = subprocess.run(
        [str(ctl), "--socket", str(sock), *[str(a) for a in args]],
        capture_output=True,
        text=True,
        timeout=10,
    )
    if r.returncode != 0:
        raise RuntimeError(
            f"side2ctl {' '.join(map(str, args))} failed ({r.returncode}):\n"
            f"STDOUT:\n{r.stdout}\nSTDERR:\n{r.stderr}"
        )
    return r.stdout.strip()


def wait_until(pred, timeout=6.0, interval=0.05, msg="condition timed out"):
    deadline = time.time() + timeout
    last_err = None
    while time.time() < deadline:
        try:
            val = pred()
            if val:
                return val
        except Exception as e:
            last_err = e
        time.sleep(interval)
    if last_err is not None:
        raise AssertionError(f"{msg} (last error: {last_err})")
    raise AssertionError(msg)


def read_jsonl(path: Path):
    if not path.exists():
        return []
    out = []
    for line in path.read_text(encoding="utf-8").splitlines():
        line = line.strip()
        if line:
            out.append(json.loads(line))
    return out


def setup_two_agent_sessions(exe: Path, ctl: Path, root: Path):
    """Create space + tab (2 split panes) + 2 held terminals registered as claude & codex."""
    cwd1 = root / "proj_claude"
    cwd2 = root / "proj_codex"
    cwd1.mkdir(parents=True, exist_ok=True)
    cwd2.mkdir(parents=True, exist_ok=True)

    proc, sock, ws_sock, state = start_daemon(
        exe, root, env_extra={"SIDE2_REBOOT_RECOVERY": "off"}
    )
    try:
        ws = UnixWsClient(str(ws_sock))
        try:
            sp = ws.call("space.create", {"name": "Work", "cwd": str(root)})
            assert sp["ok"], sp
            sp_id = sp["payload"]["space_id"]

            t1 = ws.call(
                "terminal.create",
                {"cols": 100, "rows": 30, "cwd": str(cwd1), "argv": ["/bin/cat"]},
            )
            assert t1["ok"], t1
            sid1 = int(t1["payload"]["session_id"])

            t2 = ws.call(
                "terminal.create",
                {"cols": 100, "rows": 30, "cwd": str(cwd2), "argv": ["/bin/cat"]},
            )
            assert t2["ok"], t2
            sid2 = int(t2["payload"]["session_id"])

            tab = ws.call(
                "tab.create",
                {
                    "space_id": sp_id,
                    "title": "Agents",
                    "nodes": [
                        {
                            "is_split": True,
                            "vertical": True,
                            "ratio_milli": 500,
                            "first": 1,
                            "second": 2,
                        },
                        {
                            "is_split": False,
                            "kind": "terminal",
                            "session_id": sid1,
                            "pane_name": "ClaudePane",
                        },
                        {
                            "is_split": False,
                            "kind": "terminal",
                            "session_id": sid2,
                            "pane_name": "CodexPane",
                        },
                    ],
                },
            )
            assert tab["ok"], tab
        finally:
            ws.close()

        run_ctl(
            ctl,
            sock,
            "register-session",
            sid1,
            "--harness",
            "claude",
            "--external-id",
            "claude-ext-101",
            "--cwd",
            str(cwd1),
        )
        run_ctl(
            ctl,
            sock,
            "register-session",
            sid2,
            "--harness",
            "codex",
            "--external-id",
            "codex-ext-202",
            "--cwd",
            str(cwd2),
        )
        return proc, sock, ws_sock, state, sid1, sid2, cwd1, cwd2
    except Exception:
        stop_daemon(proc, root / "state" / "holders")
        raise


def creation_times(state: Path):
    return {int(sid): int(created) for sid, created, _ in
            (line.split() for line in (state / "terminal_timestamps").read_text().splitlines())}


def test_1_eager_staggered_recovery(exe: Path, ctl: Path):
    with tempfile.TemporaryDirectory(dir="/tmp", prefix="s2r-e-") as td:
        root = Path(td)
        claude_log = root / "claude.jsonl"
        codex_log = root / "codex.jsonl"
        mock_claude = make_mock_resume_bin(root / "mock-claude", "claude", claude_log)
        mock_codex = make_mock_resume_bin(root / "mock-codex", "codex", codex_log)

        proc, sock, ws_sock, state, sid1, sid2, cwd1, cwd2 = setup_two_agent_sessions(
            exe, ctl, root
        )
        holders_dir = state / "holders"
        try:
            created = creation_times(state)
            # Simulate sudden reboot: kill daemon + holders + remove holder sockets
            simulate_reboot(proc, holders_dir)
            proc = None

            env_rec = {
                "SIDE2_REBOOT_RECOVERY": "eager",
                "SIDE2_RESUME_BIN_CLAUDE": str(mock_claude),
                "SIDE2_RESUME_BIN_CODEX": str(mock_codex),
            }
            proc, sock, ws_sock, state = start_daemon(
                exe,
                root,
                env_extra=env_rec,
                extra_args=["--reboot-recovery-stagger-ms=100"],
            )

            # Wait until both sessions are recovered
            status = wait_until(
                lambda: (
                    lambda s: s
                    if len(s["recovered"]) == 2 and len(s["pending"]) == 0
                    else None
                )(
                    json.loads(
                        run_ctl(ctl, sock, "recover-sessions", "--status", "--json")
                    )
                ),
                timeout=6.0,
                msg="expected both sessions to auto-recover in eager mode",
            )
            assert status["mode"] == "eager", status
            assert status["pending"] == [], status
            assert status["failed"] == [], status

            rec_by_sid = {int(r["session_id"]): r for r in status["recovered"]}
            assert set(rec_by_sid.keys()) == {sid1, sid2}, rec_by_sid
            assert rec_by_sid[sid1]["pane_name"] == "ClaudePane", rec_by_sid[sid1]
            assert rec_by_sid[sid1]["cwd"] == str(cwd1), rec_by_sid[sid1]
            assert rec_by_sid[sid1]["harness"] == "claude", rec_by_sid[sid1]
            assert rec_by_sid[sid1]["external_session_id"] == "claude-ext-101"
            assert rec_by_sid[sid2]["pane_name"] == "CodexPane", rec_by_sid[sid2]
            assert rec_by_sid[sid2]["cwd"] == str(cwd2), rec_by_sid[sid2]
            assert rec_by_sid[sid2]["harness"] == "codex", rec_by_sid[sid2]
            assert rec_by_sid[sid2]["external_session_id"] == "codex-ext-202"

            # Verify human-readable side2ctl recover-sessions --status works too
            human = run_ctl(ctl, sock, "recover-sessions", "--status")
            assert "mode=eager pending=0 recovered=2 failed=0" in human, human

            # Verify exact argv, cwd, and SIDE2_SESSION_ID recorded by mock scripts
            c_recs = wait_until(lambda: read_jsonl(claude_log) or None, msg="claude mock log")
            x_recs = wait_until(lambda: read_jsonl(codex_log) or None, msg="codex mock log")
            assert len(c_recs) == 1, c_recs
            assert len(x_recs) == 1, x_recs
            assert c_recs[0]["argv"] == [str(mock_claude), "--resume", "claude-ext-101"], c_recs[0]
            assert c_recs[0]["cwd"] == str(cwd1), c_recs[0]
            assert c_recs[0]["side2_session_id"] == str(sid1), c_recs[0]
            assert x_recs[0]["argv"] == [str(mock_codex), "resume", "codex-ext-202"], x_recs[0]
            assert x_recs[0]["cwd"] == str(cwd2), x_recs[0]
            assert x_recs[0]["side2_session_id"] == str(sid2), x_recs[0]

            # Verify live PTY screen contains RECOVERED_CLAUDE_... and RECOVERED_CODEX_...
            wait_until(
                lambda: "RECOVERED_CLAUDE_claude-ext-101"
                in run_ctl(ctl, sock, "read", sid1, "--lines", "10"),
                msg="PTY screen missing RECOVERED_CLAUDE output",
            )
            wait_until(
                lambda: "RECOVERED_CODEX_codex-ext-202"
                in run_ctl(ctl, sock, "read", sid2, "--lines", "10"),
                msg="PTY screen missing RECOVERED_CODEX output",
            )

            # Verify ws_v2 terminal.list exposes exact original session_ids and identities
            ws = UnixWsClient(str(ws_sock))
            try:
                tl = ws.call("terminal.list")
                assert tl["ok"], tl
                by_sid = {int(t["session_id"]): t for t in tl["payload"]["terminals"]}
                assert set(by_sid.keys()) == {sid1, sid2}, by_sid
                assert {sid: row["created_at_ms"] for sid, row in by_sid.items()} == created
                assert by_sid[sid1]["alive"] and by_sid[sid1]["harness"] == "claude"
                assert by_sid[sid1]["external_session_id"] == "claude-ext-101"
                assert by_sid[sid2]["alive"] and by_sid[sid2]["harness"] == "codex"
                assert by_sid[sid2]["external_session_id"] == "codex-ext-202"
            finally:
                ws.close()
        finally:
            stop_daemon(proc, holders_dir)
    print("  [PASS] Test 1: Eager staggered recovery after simulated reboot")


def test_2_lazy_on_attach_and_ctl_recovery(exe: Path, ctl: Path):
    with tempfile.TemporaryDirectory(dir="/tmp", prefix="s2r-l-") as td:
        root = Path(td)
        claude_log = root / "claude.jsonl"
        codex_log = root / "codex.jsonl"
        mock_claude = make_mock_resume_bin(root / "mock-claude", "claude", claude_log)
        mock_codex = make_mock_resume_bin(root / "mock-codex", "codex", codex_log)

        proc, sock, ws_sock, state, sid1, sid2, cwd1, cwd2 = setup_two_agent_sessions(
            exe, ctl, root
        )
        holders_dir = state / "holders"
        try:
            simulate_reboot(proc, holders_dir)
            proc = None

            env_rec = {
                "SIDE2_REBOOT_RECOVERY": "lazy",
                "SIDE2_RESUME_BIN_CLAUDE": str(mock_claude),
                "SIDE2_RESUME_BIN_CODEX": str(mock_codex),
            }
            proc, sock, ws_sock, state = start_daemon(exe, root, env_extra=env_rec)
            time.sleep(0.25)

            # 0 sessions spawned on boot; both pending
            st = json.loads(run_ctl(ctl, sock, "recover-sessions", "--status", "--json"))
            assert st["mode"] == "lazy", st
            assert len(st["pending"]) == 2, st
            assert st["recovered"] == [], st
            assert not claude_log.exists() and not codex_log.exists()

            # A caller that may only read cannot start a pending session.
            reader = json.loads(
                run_ctl(
                    ctl, sock, "token", "issue", "reader",
                    "--scopes", "workspace:read,term:read", "--json",
                )
            )
            ws = UnixWsClient(str(ws_sock), bearer=reader["token"])
            try:
                denied = ws.call("terminal.attach", {"session_id": sid1})
                assert not denied["ok"], denied
                assert "term:write" in denied["error"]["message"], denied
            finally:
                ws.close()
            time.sleep(0.3)
            st = json.loads(run_ctl(ctl, sock, "recover-sessions", "--status", "--json"))
            assert len(st["pending"]) == 2 and st["recovered"] == [], st
            assert not claude_log.exists(), "a read-only attach started a session"

            # Send terminal.attach for session 1 via ws.sock -> recovers sid1 on demand!
            ws = UnixWsClient(str(ws_sock))
            try:
                att = ws.call("terminal.attach", {"session_id": sid1})
                assert att["ok"], att
                assert int(att["payload"]["session_id"]) == sid1
                assert att["payload"]["alive"] is True
            finally:
                ws.close()

            wait_until(
                lambda: "RECOVERED_CLAUDE_claude-ext-101"
                in run_ctl(ctl, sock, "read", sid1, "--lines", "10"),
                msg="lazy-recovered sid1 PTY screen missing output",
            )
            st_mid = json.loads(
                run_ctl(ctl, sock, "recover-sessions", "--status", "--json")
            )
            assert [int(p["session_id"]) for p in st_mid["pending"]] == [sid2], st_mid
            assert [int(r["session_id"]) for r in st_mid["recovered"]] == [sid1], st_mid
            assert not codex_log.exists(), "sid2 should still be pending and not spawned"

            # Call side2ctl recover-sessions -> recovers session 2
            res_json = json.loads(run_ctl(ctl, sock, "recover-sessions", "--json"))
            assert res_json["pending"] == [], res_json
            assert {int(r["session_id"]) for r in res_json["recovered"]} == {sid1, sid2}
            wait_until(
                lambda: "RECOVERED_CODEX_codex-ext-202"
                in run_ctl(ctl, sock, "read", sid2, "--lines", "10"),
                msg="ctl-recovered sid2 PTY screen missing output",
            )
        finally:
            stop_daemon(proc, holders_dir)
    print("  [PASS] Test 2: Lazy on-attach & side2ctl recover-sessions recovery")


def test_3_off_mode(exe: Path, ctl: Path):
    with tempfile.TemporaryDirectory(dir="/tmp", prefix="s2r-o-") as td:
        root = Path(td)
        claude_log = root / "claude.jsonl"
        codex_log = root / "codex.jsonl"
        mock_claude = make_mock_resume_bin(root / "mock-claude", "claude", claude_log)
        mock_codex = make_mock_resume_bin(root / "mock-codex", "codex", codex_log)

        proc, sock, ws_sock, state, sid1, sid2, cwd1, cwd2 = setup_two_agent_sessions(
            exe, ctl, root
        )
        holders_dir = state / "holders"
        try:
            simulate_reboot(proc, holders_dir)
            proc = None

            env_rec = {
                "SIDE2_REBOOT_RECOVERY": "off",
                "SIDE2_RESUME_BIN_CLAUDE": str(mock_claude),
                "SIDE2_RESUME_BIN_CODEX": str(mock_codex),
            }
            proc, sock, ws_sock, state = start_daemon(exe, root, env_extra=env_rec)
            time.sleep(0.25)

            st = json.loads(run_ctl(ctl, sock, "recover-sessions", "--status", "--json"))
            assert st["mode"] == "off", st
            assert st["pending"] == [], st
            assert st["recovered"] == [], st
            assert not claude_log.exists() and not codex_log.exists()

            ws = UnixWsClient(str(ws_sock))
            try:
                tl = ws.call("terminal.list")
                assert tl["ok"] and tl["payload"]["terminals"] == [], tl
            finally:
                ws.close()
        finally:
            stop_daemon(proc, holders_dir)
    print("  [PASS] Test 3: off mode spawns 0 sessions and pending=[]")


def test_4_live_holder_and_locked_socket_not_clobbered(exe: Path, ctl: Path):
    with tempfile.TemporaryDirectory(dir="/tmp", prefix="s2r-h-") as td:
        root = Path(td)
        claude_log = root / "claude.jsonl"
        codex_log = root / "codex.jsonl"
        mock_claude = make_mock_resume_bin(root / "mock-claude", "claude", claude_log)
        mock_codex = make_mock_resume_bin(root / "mock-codex", "codex", codex_log)

        proc, sock, ws_sock, state, sid1, sid2, cwd1, cwd2 = setup_two_agent_sessions(
            exe, ctl, root
        )
        holders_dir = state / "holders"
        locked_sock = None
        lock_fd = None
        try:
            # Stop daemon normally (SIGTERM) so holder 1 stays alive!
            stop_daemon(proc)
            proc = None

            # Kill ONLY holder 2, then create a locked, non-listening term-<sid2>.sock
            # to simulate a temporarily unreachable live holder whose .lock is held!
            sock2_path = holders_dir / f"term-{sid2}.sock"
            lock2_path = holders_dir / f"term-{sid2}.sock.lock"
            needle2 = str(sock2_path).encode("utf-8")
            for entry in os.listdir("/proc"):
                if not entry.isdigit():
                    continue
                pid = int(entry)
                try:
                    cmdline = Path(f"/proc/{pid}/cmdline").read_bytes()
                except OSError:
                    continue
                if needle2 in cmdline:
                    try:
                        os.kill(pid, signal.SIGKILL)
                    except OSError:
                        pass
            time.sleep(0.05)
            for p in (sock2_path, lock2_path):
                try:
                    p.unlink()
                except OSError:
                    pass

            lock_fd = open(lock2_path, "wb")
            fcntl.flock(lock_fd.fileno(), fcntl.LOCK_EX | fcntl.LOCK_NB)
            locked_sock = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
            locked_sock.bind(str(sock2_path))
            # Intentionally do NOT call listen() -> connect() fails with ECONNREFUSED,
            # while flock on .lock proves a live holder owns it!
            sock2_inode_before = os.lstat(sock2_path).st_ino
            created = creation_times(state)

            env_rec = {
                "SIDE2_REBOOT_RECOVERY": "eager",
                "SIDE2_RESUME_BIN_CLAUDE": str(mock_claude),
                "SIDE2_RESUME_BIN_CODEX": str(mock_codex),
            }
            proc, sock, ws_sock, state = start_daemon(
                exe,
                root,
                env_extra=env_rec,
                extra_args=["--reboot-recovery-stagger-ms=100"],
            )
            time.sleep(0.35)

            # Live holder 1 must be reattached normally; locked socket 2 must be preserved;
            # ZERO reboot-recovery spawns should occur!
            ws = UnixWsClient(str(ws_sock))
            try:
                tl = ws.call("terminal.list")
                assert tl["ok"], tl
                sids = [int(t["session_id"]) for t in tl["payload"]["terminals"]]
                assert sids == [sid1], f"expected only live holder {sid1}, got {sids}"
            finally:
                ws.close()

            st = json.loads(run_ctl(ctl, sock, "recover-sessions", "--status", "--json"))
            assert [int(h["session_id"]) for h in st["pending"]] == [sid2], st
            assert st["pending"][0]["kind"] == "holder"
            assert creation_times(state) == created
            assert st["pending"][0]["error"]
            assert st["recovered"] == [], st
            assert not claude_log.exists(), "live holder 1 must not be respawned"
            assert not codex_log.exists(), "locked holder 2 must not be double-spawned"
            assert sock2_path.exists(), "locked holder socket must never be unlinked"
            assert os.lstat(sock2_path).st_ino == sock2_inode_before, (
                "locked holder socket inode changed (clobbered!)"
            )
        finally:
            if locked_sock is not None:
                locked_sock.close()
            if lock_fd is not None:
                lock_fd.close()
            stop_daemon(proc, holders_dir)
    print("  [PASS] Test 4: Live holder reattached + locked socket never clobbered")


def test_5_invalid_injection_external_id_rejected(exe: Path, ctl: Path):
    with tempfile.TemporaryDirectory(dir="/tmp", prefix="s2r-i-") as td:
        root = Path(td)
        claude_log = root / "claude.jsonl"
        mock_claude = make_mock_resume_bin(root / "mock-claude", "claude", claude_log)

        proc, sock, ws_sock, state = start_daemon(
            exe, root, env_extra={"SIDE2_REBOOT_RECOVERY": "off"}
        )
        holders_dir = state / "holders"
        try:
            ws = UnixWsClient(str(ws_sock))
            try:
                sp = ws.call("space.create", {"name": "Inject", "cwd": str(root)})
                assert sp["ok"], sp
                sp_id = sp["payload"]["space_id"]

                t1 = ws.call(
                    "terminal.create",
                    {"cols": 80, "rows": 24, "cwd": str(root), "argv": ["/bin/cat"]},
                )
                assert t1["ok"], t1
                sid1 = int(t1["payload"]["session_id"])

                t2 = ws.call(
                    "terminal.create",
                    {"cols": 80, "rows": 24, "cwd": str(root), "argv": ["/bin/cat"]},
                )
                assert t2["ok"], t2
                sid2 = int(t2["payload"]["session_id"])

                tab = ws.call(
                    "tab.create",
                    {
                        "space_id": sp_id,
                        "title": "Evil",
                        "nodes": [
                            {
                                "is_split": True,
                                "vertical": True,
                                "ratio_milli": 500,
                                "first": 1,
                                "second": 2,
                            },
                            {
                                "is_split": False,
                                "kind": "terminal",
                                "session_id": sid1,
                                "pane_name": "EvilId",
                            },
                            {
                                "is_split": False,
                                "kind": "terminal",
                                "session_id": sid2,
                                "pane_name": "UnknownHarness",
                            },
                        ],
                    },
                )
                assert tab["ok"], tab
            finally:
                ws.close()

            run_ctl(
                ctl,
                sock,
                "register-session",
                sid1,
                "--harness",
                "claude",
                "--external-id",
                "--evil;rm -rf /",
                "--cwd",
                str(root),
            )
            run_ctl(
                ctl,
                sock,
                "register-session",
                sid2,
                "--harness",
                "evilsh",
                "--external-id",
                "safe-id-123",
                "--cwd",
                str(root),
            )

            simulate_reboot(proc, holders_dir)
            proc = None

            env_rec = {
                "SIDE2_REBOOT_RECOVERY": "eager",
                "SIDE2_RESUME_BIN_CLAUDE": str(mock_claude),
            }
            proc, sock, ws_sock, state = start_daemon(
                exe,
                root,
                env_extra=env_rec,
                extra_args=["--reboot-recovery-stagger-ms=100"],
            )
            time.sleep(0.35)

            st = json.loads(run_ctl(ctl, sock, "recover-sessions", "--status", "--json"))
            assert st["pending"] == [], st
            assert st["recovered"] == [], st
            assert not claude_log.exists(), "injection ID must never be executed"

            ws = UnixWsClient(str(ws_sock))
            try:
                tl = ws.call("terminal.list")
                assert tl["ok"] and tl["payload"]["terminals"] == [], tl
            finally:
                ws.close()
        finally:
            stop_daemon(proc, holders_dir)
    print("  [PASS] Test 5: Invalid/injection external_session_id rejected safely")


def test_6_delayed_holder(exe: Path, ctl: Path):
    for mode in ("eager", "lazy"):
        with tempfile.TemporaryDirectory(prefix="late-") as td:
            root = Path(td)
            path = root / "state/holders/term-71.sock"
            path.parent.mkdir(mode=0o700, parents=True)
            path.parent.parent.chmod(0o700)
            log = root / "resumed"
            mock = make_mock_resume_bin(root / "mock", "codex", log)
            env = {"SIDE2_REBOOT_RECOVERY": mode, "SIDE2_RESUME_BIN_CODEX": str(mock)}
            holder = subprocess.Popen(
                [exe, "hold", "--socket", path, "--id", "71", "--cwd", td,
                 "--daemon-sock", root / "run/side2.sock", "--", "/bin/cat"],
                cwd=root, start_new_session=True, stdin=subprocess.DEVNULL,
                stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL,
            )
            proc = None
            try:
                wait_until(path.is_socket)
                inode = path.stat().st_ino
                proc, sock, ws_sock, _ = start_daemon(exe, root, env)
                with closing(UnixWsClient(str(ws_sock))) as ws:
                    sid = ws.call("space.create", {"name": "test", "cwd": td})["payload"]["space_id"]
                    tab = ws.call("tab.create", {"space_id": sid, "title": "late",
                                  "nodes": [{"is_split": False, "kind": "terminal",
                                             "session_id": 71, "pane_name": "test"}]})
                    assert tab["ok"], tab
                run_ctl(ctl, sock, "register-session", 71, "--harness", "codex",
                        "--external-id", "codex-ext-202", "--cwd", td)
                created = creation_times(root / "state")[71]
                stop_daemon(proc)
                holder.send_signal(signal.SIGSTOP)
                _, status = os.waitpid(holder.pid, os.WUNTRACED)
                assert os.WIFSTOPPED(status)
                proc, sock, ws_sock, _ = start_daemon(exe, root, env)
                with closing(UnixWsClient(str(ws_sock))) as ws:
                    def listing():
                        return ws.call("terminal.list")["payload"]["terminals"]

                    def recovery():
                        return ws.call("workspace.recover_sessions",
                                       {"dry_run": True})["payload"]

                    assert listing() == []
                    pending = recovery()["pending"]
                    assert len(pending) == 1 and pending[0]["kind"] == "holder", pending
                    assert int(pending[0]["session_id"]) == 71
                    assert int(pending[0]["space_id"]) == int(sid)
                    assert ws.call("workspace.recover_sessions", {"session_id": 71})["ok"]
                    # Keep the holder paused across a retry. The daemon must
                    # continue to serve unrelated clients during its handshake.
                    def cpu_seconds():
                        ticks = Path(f"/proc/{proc.pid}/stat").read_text().split()[13:15]
                        return sum(map(int, ticks)) / os.sysconf("SC_CLK_TCK")
                    cpu_before = cpu_seconds()
                    until = time.monotonic() + 0.9
                    while time.monotonic() < until:
                        assert ws.call("workspace.get", timeout=0.4)["ok"]
                        time.sleep(0.05)
                    consumed = cpu_seconds() - cpu_before
                    assert consumed < .35, f"busy-polling during holder handshake: {consumed:.2f}s CPU"
                    holder.send_signal(signal.SIGCONT)
                    terms = wait_until(listing)
                    assert len(terms) == 1 and int(terms[0]["session_id"]) == 71
                    assert terms[0]["alive"]
                    assert terms[0]["created_at_ms"] == created
                    assert terms[0]["external_session_id"] == "codex-ext-202"
                    assert holder.poll() is None and path.stat().st_ino == inode
                    st = recovery()
                    assert st["pending"] == [] and st["failed"] == [], st
                    assert [int(r["session_id"]) for r in st["recovered"]] == [71]
                    assert not log.exists(), "original holder must not be duplicated"
            finally:
                holder.send_signal(signal.SIGCONT)
                stop_daemon(proc)
                stop_daemon(holder)
    print("  [PASS] Test 6: delayed holder adopted once without a second restart")


def test_7_optional_store_isolation(exe: Path):
    for filename, feature, method in (
        ("state/known_peers.json", "mesh", "mesh.list"),
        ("state/update_trust.json", "updates", "mesh.update_status"),
        ("config/side2/trusted_config_keys.pub", "config", "mesh.config_status"),
        ("config/side2/trusted_release_keys.pub", "config", "mesh.config_status"),
    ):
        with tempfile.TemporaryDirectory(prefix="state-") as td:
            root = Path(td)
            env = {"XDG_CONFIG_HOME": str(root / "config"), "SIDE2_MESH_CONFIG_SYNC": "0"}
            f = root / filename
            f.parent.mkdir(mode=0o700, parents=True)
            contents = b'{"keys":null}' if feature == "config" else b'{"schema_version":0}'
            f.write_bytes(contents)
            for damaged in (True, False):
                proc, _, ws_sock, _ = start_daemon(exe, root, env)
                try:
                    with closing(UnixWsClient(str(ws_sock))) as ws:
                        assert ws.welcome.get("unavailable", []) == ([feature] if damaged else [])
                        assert ws.call("workspace.get")["ok"]
                        assert ws.call("terminal.list")["ok"]
                        assert ws.call(method)["ok"] == (not damaged)
                finally:
                    stop_daemon(proc)
                if damaged:
                    assert f.read_bytes() == contents
                    f.unlink()
    print("  [PASS] Test 7: local sessions available, failed stores disabled until repair")


def test_8_kept_shells_and_missing_id_panes_recover(exe: Path, ctl: Path):
    """Plain kept shells and shells whose agent ID was never discovered both recover as live shells."""
    with tempfile.TemporaryDirectory(dir="/tmp", prefix="s2r-sh-") as td:
        root = Path(td)
        cwd1 = root / "proj_plain"
        cwd2 = root / "proj_missing_id"
        cwd1.mkdir()
        cwd2.mkdir()
        proc, sock, ws_sock, state = start_daemon(
            exe, root, env_extra={"SIDE2_REBOOT_RECOVERY": "off", "SHELL": "/bin/sh"}
        )
        holders_dir = state / "holders"
        try:
            with closing(UnixWsClient(str(ws_sock))) as ws:
                sp = ws.call("space.create", {"name": "Apps", "cwd": str(root)})
                assert sp["ok"], sp
                sp_id = sp["payload"]["space_id"]
                t1 = ws.call("terminal.create", {"cols": 80, "rows": 24, "cwd": str(cwd1)})
                assert t1["ok"], t1
                sid1 = int(t1["payload"]["session_id"])
                tab = ws.call(
                    "tab.create",
                    {
                        "space_id": sp_id,
                        "title": "apps",
                        "nodes": [
                            {
                                "is_split": False,
                                "kind": "terminal",
                                "session_id": sid1,
                                "pane_name": "plain-shell",
                                "keep": {
                                    "enabled": True,
                                    "template_name": "shell",
                                    "cwd": str(cwd1),
                                    "argv": [],
                                    "harness": "",
                                    "external_session_id": "",
                                },
                            }
                        ],
                    },
                )
                assert tab["ok"], tab
                tab_id = tab["payload"]["tab_id"]
                add = ws.call(
                    "tab.add_shell",
                    {"tab_id": tab_id, "name": "new-ideas", "cwd": str(cwd2)},
                )
                assert add["ok"], add
                sid2 = int(add["payload"]["session_id"])

            # Reproduce `new-ideas` / `folio` state in persisted workspace.json (drop binary
            # cache so the daemon reloads the edited JSON snapshot on simulated reboot).
            stop_daemon(proc, holders_dir)
            proc = None
            ws_file = state / "workspace.json"
            saved = json.loads(ws_file.read_text(encoding="utf-8"))
            for t in saved["tabs"]:
                for n in t["nodes"]:
                    if n.get("session_id") == sid1:
                        n["keep"] = {
                            "enabled": True,
                            "template_name": "shell",
                            "cwd": str(cwd1),
                            "argv": [],
                            "harness": "",
                            "external_session_id": "",
                        }
                    elif n.get("session_id") == sid2:
                        n["keep"] = {
                            "enabled": True,
                            "template_name": "shell",
                            "cwd": str(cwd2),
                            "argv": [],
                            "harness": "codex",
                            "external_session_id": "",
                        }
            ws_file.write_text(json.dumps(saved, indent=2), encoding="utf-8")
            (state / "workspace").unlink(missing_ok=True)
            simulate_reboot(None, holders_dir)
            proc, sock, ws_sock, state = start_daemon(
                exe,
                root,
                env_extra={"SIDE2_REBOOT_RECOVERY": "eager", "SHELL": "/bin/sh"},
                extra_args=["--reboot-recovery-stagger-ms=50"],
            )

            status = wait_until(
                lambda: (
                    lambda s: s
                    if len(s["recovered"]) == 2 and len(s["pending"]) == 0
                    else None
                )(json.loads(run_ctl(ctl, sock, "recover-sessions", "--status", "--json"))),
                timeout=6.0,
                msg="expected both kept shells to recover",
            )
            assert {int(r["session_id"]) for r in status["recovered"]} == {sid1, sid2}, status

            # Both shells are alive and interactive in their saved cwds.
            run_ctl(ctl, sock, "send", sid1, "pwd; echo SHELL1_OK\n")
            run_ctl(ctl, sock, "send", sid2, "pwd; echo SHELL2_OK\n")
            wait_until(
                lambda: "SHELL1_OK" in run_ctl(ctl, sock, "read", sid1, "--lines", "12")
                and str(cwd1) in run_ctl(ctl, sock, "read", sid1, "--lines", "12"),
                msg="plain shell did not execute in saved cwd",
            )
            wait_until(
                lambda: "SHELL2_OK" in run_ctl(ctl, sock, "read", sid2, "--lines", "12")
                and str(cwd2) in run_ctl(ctl, sock, "read", sid2, "--lines", "12"),
                msg="missing-id shell did not execute in saved cwd",
            )

            # Stale harness on sid2 was cleared in persisted workspace.json while keep.enabled stays true.
            after = json.loads((state / "workspace.json").read_text(encoding="utf-8"))
            nodes = {
                n["session_id"]: n
                for t in after["tabs"]
                for n in t["nodes"]
                if not n.get("is_split")
            }
            assert nodes[sid2]["keep"]["enabled"] is True, nodes[sid2]
            assert nodes[sid2]["keep"]["harness"] == "", nodes[sid2]
            assert nodes[sid2]["keep"]["external_session_id"] == "", nodes[sid2]
        finally:
            stop_daemon(proc, holders_dir)
    print("  [PASS] Test 8: Kept plain shells and missing-ID panes recover cleanly as live shells")


def test_9_exec_shell_survives_agent_exit_and_clears_resume(exe: Path, ctl: Path):
    """When a resumed agent exits (clean or error), the pane drops into $SHELL and clears auto-resume."""
    with tempfile.TemporaryDirectory(dir="/tmp", prefix="s2r-ex-") as td:
        root = Path(td)
        cwd1 = root / "proj_clean"
        cwd2 = root / "proj_err"
        cwd1.mkdir()
        cwd2.mkdir()
        log_file = root / "launches.jsonl"

        def make_exiting_mock(path: Path, tag: str, exit_code: int) -> Path:
            path.write_text(
                f"""#!/usr/bin/env python3
import json, os, sys
with open({str(log_file)!r}, "a", encoding="utf-8") as f:
    f.write(json.dumps({{"tag": {tag!r}, "argv": sys.argv, "cwd": os.getcwd()}}) + "\\n")
print("EXITING_{tag.upper()}_" + (sys.argv[-1] if len(sys.argv) > 1 else ""), flush=True)
sys.exit({exit_code})
""",
                encoding="utf-8",
            )
            path.chmod(0o755)
            return path

        mock_codex = make_exiting_mock(root / "mock-codex", "codex", 0)
        mock_claude = make_exiting_mock(root / "mock-claude", "claude", 1)

        proc, sock, ws_sock, state, sid1, sid2, orig_cwd1, orig_cwd2 = setup_two_agent_sessions(
            exe, ctl, root
        )
        holders_dir = state / "holders"
        try:
            simulate_reboot(proc, holders_dir)
            proc = None

            env_rec = {
                "SIDE2_REBOOT_RECOVERY": "eager",
                "SIDE2_RESUME_BIN_CLAUDE": str(mock_claude),
                "SIDE2_RESUME_BIN_CODEX": str(mock_codex),
                "SHELL": "/bin/sh",
            }
            # Short auto-close grace so a bare exited PTY would definitely be reaped if exec-shell failed.
            proc, sock, ws_sock, state = start_daemon(
                exe,
                root,
                env_extra=env_rec,
                extra_args=[
                    "--reboot-recovery-stagger-ms=50",
                    "--auto-close-grace-s=1",
                ],
            )

            wait_until(
                lambda: len(read_jsonl(log_file)) == 2,
                timeout=6.0,
                msg="expected both mock resume binaries to run",
            )

            # Wait past auto_close_grace_s (1s) to prove neither pane gets closed/reaped!
            time.sleep(1.5)

            with closing(UnixWsClient(str(ws_sock))) as ws:
                tl = ws.call("terminal.list")
                assert tl["ok"], tl
                by_sid = {int(t["session_id"]): t for t in tl["payload"]["terminals"]}
                assert set(by_sid.keys()) == {sid1, sid2}, by_sid
                assert by_sid[sid1]["alive"] is True, by_sid[sid1]
                assert by_sid[sid2]["alive"] is True, by_sid[sid2]
                # Both cleared their harness/external_session_id upon returning to $SHELL.
                assert by_sid[sid1]["harness"] == "", by_sid[sid1]
                assert by_sid[sid1]["external_session_id"] == "", by_sid[sid1]
                assert by_sid[sid2]["harness"] == "", by_sid[sid2]
                assert by_sid[sid2]["external_session_id"] == "", by_sid[sid2]

            # Non-zero exit printed its diagnostic banner before dropping into $SHELL.
            scr1 = run_ctl(ctl, sock, "read", sid1, "--lines", "15")
            assert "exited with status 1" in scr1, scr1

            # Both panes are now live interactive shells in their saved directories.
            run_ctl(ctl, sock, "send", sid1, "pwd; echo FALLBACK_1_ALIVE\n")
            run_ctl(ctl, sock, "send", sid2, "pwd; echo FALLBACK_2_ALIVE\n")
            wait_until(
                lambda: "FALLBACK_1_ALIVE" in run_ctl(ctl, sock, "read", sid1, "--lines", "15")
                and str(orig_cwd1) in run_ctl(ctl, sock, "read", sid1, "--lines", "15"),
                msg="sid1 did not drop into interactive shell",
            )
            wait_until(
                lambda: "FALLBACK_2_ALIVE" in run_ctl(ctl, sock, "read", sid2, "--lines", "15")
                and str(orig_cwd2) in run_ctl(ctl, sock, "read", sid2, "--lines", "15"),
                msg="sid2 did not drop into interactive shell",
            )

            # Workspace cleared auto-resume targets while retaining keep.enabled = true.
            after = json.loads((state / "workspace.json").read_text(encoding="utf-8"))
            nodes = {
                n["session_id"]: n
                for t in after["tabs"]
                for n in t["nodes"]
                if not n.get("is_split")
            }
            for sid in (sid1, sid2):
                assert nodes[sid]["keep"]["enabled"] is True, nodes[sid]
                assert nodes[sid]["keep"]["harness"] == "", nodes[sid]
                assert nodes[sid]["keep"]["external_session_id"] == "", nodes[sid]

            # Reboot again: cleared panes come back as plain shells (NOT re-launching the quit agents!).
            log_file.unlink()
            simulate_reboot(proc, holders_dir)
            proc = None
            proc, sock, ws_sock, state = start_daemon(
                exe,
                root,
                env_extra=env_rec,
                extra_args=["--reboot-recovery-stagger-ms=50"],
            )
            wait_until(
                lambda: len(
                    json.loads(run_ctl(ctl, sock, "recover-sessions", "--status", "--json"))[
                        "recovered"
                    ]
                )
                == 2,
                timeout=6.0,
                msg="expected both cleared shells to recover on second reboot",
            )
            time.sleep(0.25)
            assert not log_file.exists(), "quit agents must not auto-relaunch on next reboot"
        finally:
            stop_daemon(proc, holders_dir)
    print("  [PASS] Test 9: exec-shell drops to $SHELL on agent exit and clears auto-resume")


def test_10_one_resume_per_conversation(exe: Path, ctl: Path):
    with tempfile.TemporaryDirectory(dir="/tmp", prefix="s2r-duplicate-") as td:
        root = Path(td)
        launches = root / "agy.jsonl"
        mock = make_mock_resume_bin(root / "mock-agy", "agy", launches)
        proc, sock, _, state, first, second, cwd1, cwd2 = setup_two_agent_sessions(exe, ctl, root)
        holders = state / "holders"
        conversation = "01a295ff-0000-7000-8000-00000000000a"
        try:
            for sid, cwd in ((first, cwd1), (second, cwd2)):
                run_ctl(ctl, sock, "register-session", sid, "--harness", "agy",
                        "--external-id", conversation, "--cwd", str(cwd))
            for _ in range(2):
                simulate_reboot(proc, holders)
                proc = None
                proc, sock, _, state = start_daemon(
                    exe, root,
                    env_extra={"SIDE2_REBOOT_RECOVERY": "eager", "SIDE2_RESUME_BIN_AGY": str(mock)},
                    extra_args=["--reboot-recovery-stagger-ms=100"],
                )

                def finished():
                    status = json.loads(run_ctl(ctl, sock, "recover-sessions", "--status", "--json"))
                    return status if status["recovered"] and not status["pending"] else None

                result = wait_until(finished)
                assert not result["failed"], result
                assert [int(s["session_id"]) for s in result["recovered"]] == [first], result
                wait_until(lambda: launches.is_file() and read_jsonl(launches))
                records = read_jsonl(launches)
                assert len(records) == 1 and records[0]["argv"] == [str(mock), "--resume", conversation]
                launches.unlink()
                saved = json.loads((state / "workspace.json").read_text())
                assert [n["session_id"] for tab in saved["tabs"] for n in tab["nodes"]] == [first]
        finally:
            stop_daemon(proc, holders)
        print("Test 10 PASS: duplicate conversation started once across consecutive reboots")


def main(daemon_path: str):
    exe = Path(daemon_path).resolve()
    ctl = exe.with_name("side2ctl")
    assert exe.exists(), f"missing daemon binary: {exe}"
    assert ctl.exists(), f"missing side2ctl symlink: {ctl}"
    print("reboot_recovery_test: running E2E suite...")
    test_1_eager_staggered_recovery(exe, ctl)
    test_2_lazy_on_attach_and_ctl_recovery(exe, ctl)
    test_3_off_mode(exe, ctl)
    test_4_live_holder_and_locked_socket_not_clobbered(exe, ctl)
    test_5_invalid_injection_external_id_rejected(exe, ctl)
    test_6_delayed_holder(exe, ctl)
    test_7_optional_store_isolation(exe)
    test_8_kept_shells_and_missing_id_panes_recover(exe, ctl)
    test_9_exec_shell_survives_agent_exit_and_clears_resume(exe, ctl)
    test_10_one_resume_per_conversation(exe, ctl)
    print("reboot_recovery_test: ALL 10 TESTS PASSED")


if __name__ == "__main__":
    main(sys.argv[1])
