"""Phase 3 Wave 2 end-to-end tests:
- Scoped MCP tokens (readonly + --space <name> + fail-closed invalid token)
- Owner-side resource filtering & enforcement over side2.v2 & MCP
- Legacy phone_token one-time import (v1 allowed, v2 denied, permanent revoke across restart)
- Live token revocation (WS Close 1008 + reconnect HTTP 401)
- Network side2.v2 (--ws-v2-listen) mandatory bearer auth & query-token rejection
- Two-daemon mTLS 1.3 mesh pairing (invite, pin-mismatch reject, join, single-use replay reject, ping, revoke -> ping rejected)
- Audit log JSONL verification & zero plaintext secret leakage in audit.jsonl / tokens.json / known_peers.json

    python3 tests/phase3_auth_mesh_test.py build/side2d
"""
import base64
import hashlib
import json
import os
from pathlib import Path
import select
import shutil
import socket
import stat
import ssl
import struct
import subprocess
import sys
import tempfile
import time

sys.path.insert(0, str(Path(__file__).resolve().parent))
from mcp_failover_test import RawMcpBridge  # noqa: E402

WS_GUID = "258EAFA5-E914-47DA-95CA-C5AB0DC85B11"


def clean_env(extra=None):
    env = {k: v for k, v in os.environ.items() if not k.startswith("SIDE2_")}
    env["SIDE2_NO_HOLDERS"] = "1"
    env["SIDE2_FLEET_FILE"] = "/dev/null"
    if extra:
        env.update(extra)
    return env


def free_tcp_port():
    with socket.socket(socket.AF_INET, socket.SOCK_STREAM) as s:
        s.bind(("127.0.0.1", 0))
        return s.getsockname()[1]


def wait_for_file(path: Path, timeout=5.0):
    deadline = time.monotonic() + timeout
    while time.monotonic() < deadline:
        if path.exists():
            return
        time.sleep(0.03)
    raise TimeoutError(f"timed out waiting for {path}")


def wait_for_tcp(port: int, timeout=5.0):
    deadline = time.monotonic() + timeout
    while time.monotonic() < deadline:
        try:
            with socket.create_connection(("127.0.0.1", port), timeout=0.2):
                return
        except OSError:
            time.sleep(0.03)
    raise TimeoutError(f"timed out waiting for TCP 127.0.0.1:{port}")


def run_ctl(ctl_bin: Path, sock: Path, args, env=None, stdin_text=None, check=True):
    cmd = [str(ctl_bin), "--socket", str(sock)] + [str(a) for a in args]
    res = subprocess.run(
        cmd,
        input=stdin_text.encode() if stdin_text is not None else None,
        stdout=subprocess.PIPE,
        stderr=subprocess.PIPE,
        env=env,
        timeout=15,
    )
    if check and res.returncode != 0:
        raise AssertionError(
            f"side2ctl failed ({res.returncode}): {cmd}\n"
            f"stdout={res.stdout.decode(errors='replace')}\n"
            f"stderr={res.stderr.decode(errors='replace')}"
        )
    return res


def start_daemon(side2d: Path, sock: Path, state_dir: Path, extra_args=None, env=None):
    cmd = [
        str(side2d),
        "--socket", str(sock),
        "--state-dir", str(state_dir),
        "--no-holders",
        "--allow-mcp-terminal-read",
    ]
    if extra_args:
        cmd.extend(str(a) for a in extra_args)
    p = subprocess.Popen(
        cmd,
        stdout=subprocess.PIPE,
        stderr=subprocess.PIPE,
        env=env,
    )
    wait_for_file(sock, timeout=6.0)
    ws_sock = sock.parent / "ws.sock"
    wait_for_file(ws_sock, timeout=6.0)
    return p


def stop_proc(p):
    if p is None:
        return
    if p.poll() is None:
        p.terminate()
        try:
            p.wait(timeout=5)
        except subprocess.TimeoutExpired:
            p.kill()
            p.wait(timeout=5)
    for stream in (p.stdout, p.stderr):
        try:
            if stream:
                stream.close()
        except Exception:
            pass


class WsClient:
    """Minimal stdlib RFC 6455 client over AF_UNIX or AF_INET."""

    def __init__(
        self,
        *,
        unix_path=None,
        tcp_port=None,
        path="/v2",
        protocol="side2.v2",
        bearer=None,
        timeout=5.0,
        tls=None,
        hostname="127.0.0.1",
    ):
        if unix_path is not None:
            self.sock = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
            self.sock.settimeout(timeout)
            self.sock.connect(str(unix_path))
            host_hdr = "localhost"
        else:
            self.sock = socket.create_connection(("127.0.0.1", tcp_port), timeout=timeout)
            self.sock.settimeout(timeout)
            if tls is not None:
                self.sock = tls.wrap_socket(self.sock, server_hostname=hostname)
            host_hdr = f"{hostname}:{tcp_port}"

        key = base64.b64encode(os.urandom(16)).decode()
        headers = [
            f"GET {path} HTTP/1.1",
            f"Host: {host_hdr}",
            "Upgrade: websocket",
            "Connection: Upgrade",
            f"Sec-WebSocket-Key: {key}",
            "Sec-WebSocket-Version: 13",
        ]
        if protocol is not None:
            headers.append(f"Sec-WebSocket-Protocol: {protocol}")
        if bearer is not None:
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
        self.status = int(lines[0].split()[1])
        self.headers = {
            l.split(":", 1)[0].lower(): l.split(":", 1)[1].strip()
            for l in lines[1:]
            if ":" in l
        }
        if self.status == 101:
            want = base64.b64encode(hashlib.sha1((key + WS_GUID).encode()).digest()).decode()
            assert self.headers.get("sec-websocket-accept") == want, self.headers
        self._req_id = 0

    def close(self):
        try:
            self.sock.close()
        except Exception:
            pass

    def send_frame(self, opcode: int, payload: bytes):
        mask = os.urandom(4)
        n = len(payload)
        hdr = bytes([0x80 | opcode])
        if n < 126:
            hdr += bytes([0x80 | n])
        elif n < 65536:
            hdr += bytes([0x80 | 126]) + struct.pack(">H", n)
        else:
            hdr += bytes([0x80 | 127]) + struct.pack(">Q", n)
        masked = bytes(b ^ mask[i & 3] for i, b in enumerate(payload))
        self.sock.sendall(hdr + mask + masked)

    def _exact(self, n: int, deadline: float) -> bytes:
        while len(self.buf) < n:
            rem = deadline - time.monotonic()
            if rem <= 0:
                raise TimeoutError("WS read timed out")
            if not isinstance(self.sock, ssl.SSLSocket) or not self.sock.pending():
                r, _, _ = select.select([self.sock], [], [], rem)
                if not r:
                    raise TimeoutError("WS select timed out")
            chunk = self.sock.recv(65536)
            if not chunk:
                raise EOFError("WS connection closed")
            self.buf += chunk
        out, self.buf = self.buf[:n], self.buf[n:]
        return out

    def recv_frame(self, timeout=5.0):
        deadline = time.monotonic() + timeout
        b0, b1 = self._exact(2, deadline)
        op = b0 & 0x0F
        n = b1 & 0x7F
        if n == 126:
            n = struct.unpack(">H", self._exact(2, deadline))[0]
        elif n == 127:
            n = struct.unpack(">Q", self._exact(8, deadline))[0]
        return op, self._exact(n, deadline)

    def recv_json(self, timeout=5.0):
        deadline = time.monotonic() + timeout
        while True:
            rem = max(0.05, deadline - time.monotonic())
            op, data = self.recv_frame(timeout=rem)
            if op == 0x1:
                return json.loads(data.decode())
            if op == 0x8:
                code = struct.unpack(">H", data[:2])[0] if len(data) >= 2 else 0
                reason = data[2:].decode(errors="replace") if len(data) > 2 else ""
                return {"_closed": True, "code": code, "reason": reason}
            if op == 0x9:
                self.send_frame(0xA, data)

    def call(self, method: str, payload=None, timeout=5.0):
        self._req_id += 1
        rid = self._req_id
        msg = {"id": rid, "type": method}
        if payload:
            msg["payload"] = payload
        self.send_frame(0x1, json.dumps(msg).encode())
        deadline = time.monotonic() + timeout
        while True:
            rem = max(0.05, deadline - time.monotonic())
            obj = self.recv_json(timeout=rem)
            if obj.get("_closed"):
                return obj
            if obj.get("type") == "response" and obj.get("id") == rid:
                return obj


def write_secret_file(path: Path, secret: str):
    path.write_text(secret + "\n")
    os.chmod(path, 0o600)


def main():
    side2d = Path(sys.argv[1]).resolve()
    ctl = side2d.parent / "side2ctl"
    if not ctl.exists():
        ctl = side2d

    tmp = Path(tempfile.mkdtemp(prefix="side2_p3_e2e_"))
    all_secrets = []
    procs = []
    try:
        # ------------------------------------------------------------------
        # Setup Daemon A with legacy phone_token + --ws-v2-listen + --mesh-listen
        # ------------------------------------------------------------------
        run_a = tmp / "run_a"
        run_a.mkdir(mode=0o700)
        state_a = tmp / "state_a"
        state_a.mkdir(mode=0o700)
        sock_a = run_a / "side2d.sock"
        ws_a = run_a / "ws.sock"

        legacy_secret = "a1b2c3d4e5f60718293a4b5c6d7e8f90a1b2c3d4e5f60718"
        all_secrets.append(legacy_secret)
        phone_token_file = tmp / "phone_token"
        write_secret_file(phone_token_file, legacy_secret)

        ws_tcp_port = free_tcp_port()
        mesh_port_a = free_tcp_port()
        env_a = clean_env({
            "HOME": str(tmp / "home_a"),
            "XDG_STATE_HOME": str(tmp / "xdg_state_a"),
            "SIDE2_PHONE_TOKEN_FILE": str(phone_token_file),
            "SIDE2_STATE_DIR": str(state_a),
        })
        (tmp / "home_a").mkdir(mode=0o700)

        daemon_a = start_daemon(
            side2d,
            sock_a,
            state_a,
            extra_args=[
                "--ws-v2-listen", f"127.0.0.1:{ws_tcp_port}",
                "--mesh-listen", f"127.0.0.1:{mesh_port_a}",
            ],
            env=env_a,
        )
        procs.append(daemon_a)
        wait_for_tcp(ws_tcp_port)
        wait_for_tcp(mesh_port_a)

        # Create spaces 'alpha' and 'beta' with live shells.
        sp_alpha = int(run_ctl(ctl, sock_a, ["space", "new", "alpha", "--cwd", str(tmp)], env=env_a).stdout.decode().strip())
        sp_beta = int(run_ctl(ctl, sock_a, ["space", "new", "beta", "--cwd", str(tmp)], env=env_a).stdout.decode().strip())
        sid_alpha = int(run_ctl(ctl, sock_a, ["run", "--space", str(sp_alpha), "--cwd", str(tmp), "--", "/bin/sh"], env=env_a).stdout.decode().strip())
        sid_beta = int(run_ctl(ctl, sock_a, ["run", "--space", str(sp_beta), "--cwd", str(tmp), "--", "/bin/sh"], env=env_a).stdout.decode().strip())
        assert sid_alpha > 0 and sid_beta > 0 and sid_alpha != sid_beta

        # ------------------------------------------------------------------
        # 1. Readonly MCP token via side2ctl token issue + side2ctl mcp --token-file
        # ------------------------------------------------------------------
        ro_tok = json.loads(
            run_ctl(
                ctl,
                sock_a,
                ["token", "issue", "readonly-agent", "--scopes", "workspace:read,term:read", "--json"],
                env=env_a,
            ).stdout.decode()
        )
        assert ro_tok["token"].startswith("s2t_"), ro_tok
        all_secrets.append(ro_tok["token"])
        ro_file = tmp / "ro.tok"
        write_secret_file(ro_file, ro_tok["token"])

        bridge = RawMcpBridge(ctl, sock_a, extra_args=["--token-file", str(ro_file)], env=env_a)
        try:
            bridge.initialize()
            # Allowed reads
            lt = bridge.call_raw("tools/call", {"name": "side2_list_terminals", "arguments": {}})
            assert not lt["result"].get("isError"), lt
            tr = bridge.call_raw("tools/call", {"name": "side2_terminal_read", "arguments": {"session_id": sid_alpha}})
            assert not tr["result"].get("isError"), tr

            # Denied mutations
            ts = bridge.call_raw(
                "tools/call",
                {"name": "side2_terminal_send", "arguments": {"session_id": sid_alpha, "text": "echo nope\n"}},
            )
            assert ts["result"].get("isError"), ts
            assert ts["result"]["structuredContent"]["error"] == "permission_denied", ts

            ct = bridge.call_raw(
                "tools/call",
                {"name": "side2_create_tab", "arguments": {"space_id": sp_alpha, "title": "blocked"}},
            )
            assert ct["result"].get("isError"), ct
            assert ct["result"]["structuredContent"]["error"] == "permission_denied", ct
        finally:
            bridge.close()

        # Invalid token file MUST fail-closed (never fall back to UID Scope::All)
        bad_file = tmp / "bad.tok"
        write_secret_file(bad_file, "s2t_000000000000_" + "f" * 64)
        bad_bridge = RawMcpBridge(ctl, sock_a, extra_args=["--token-file", str(bad_file)], env=env_a)
        try:
            bad_bridge.initialize()
            denied_call = bad_bridge.call_raw("tools/call", {"name": "side2_list_terminals", "arguments": {}})
            assert "error" in denied_call, f"invalid token must fail-closed, got: {denied_call}"
            assert "permission_denied" in denied_call["error"]["message"] or "token" in denied_call["error"]["message"], denied_call
        finally:
            bad_bridge.close()

        # ------------------------------------------------------------------
        # 2. --space <name> scoped token (MCP + side2.v2 resource enforcement)
        # ------------------------------------------------------------------
        sp_tok = json.loads(
            run_ctl(
                ctl,
                sock_a,
                [
                    "token", "issue", "alpha-only",
                    "--scopes", "workspace:read,term:read,term:write",
                    "--space", "alpha",
                    "--json",
                ],
                env=env_a,
            ).stdout.decode()
        )
        all_secrets.append(sp_tok["token"])
        assert sp_tok["allowed_space_ids"] == [str(sp_alpha)], sp_tok
        sp_file = tmp / "alpha.tok"
        write_secret_file(sp_file, sp_tok["token"])

        # Test via MCP bridge
        sp_bridge = RawMcpBridge(ctl, sock_a, extra_args=["--token-file", str(sp_file)], env=env_a)
        try:
            sp_bridge.initialize()
            lt = sp_bridge.call_raw("tools/call", {"name": "side2_list_terminals", "arguments": {}})
            assert not lt["result"].get("isError"), lt
            listed_sids = [t["session_id"] for t in lt["result"]["structuredContent"]["terminals"]]
            assert sid_alpha in listed_sids and sid_beta not in listed_sids, listed_sids

            ls = sp_bridge.call_raw("tools/call", {"name": "side2_list_spaces", "arguments": {}})
            listed_sp_ids = [s["space_id"] for s in ls["result"]["structuredContent"]["spaces"]]
            assert sp_alpha in listed_sp_ids and sp_beta not in listed_sp_ids, listed_sp_ids

            ok_send = sp_bridge.call_raw(
                "tools/call",
                {"name": "side2_terminal_send", "arguments": {"session_id": sid_alpha, "text": "echo ALPHA_OK\n"}},
            )
            assert not ok_send["result"].get("isError"), ok_send

            deny_send = sp_bridge.call_raw(
                "tools/call",
                {"name": "side2_terminal_send", "arguments": {"session_id": sid_beta, "text": "echo BETA_NO\n"}},
            )
            assert deny_send["result"].get("isError"), deny_send
            assert deny_send["result"]["structuredContent"]["error"] == "permission_denied", deny_send
        finally:
            sp_bridge.close()

        # Test same --space token over side2.v2 UDS attenuation
        ws_sp = WsClient(unix_path=ws_a, bearer=sp_tok["token"])
        try:
            assert ws_sp.status == 101
            welcome = ws_sp.recv_json()
            assert welcome["type"] == "welcome"
            ws_space_ids = [s["space_id"] for s in welcome["workspace"]["spaces"]]
            assert ws_space_ids == [str(sp_alpha)], ws_space_ids
            ws_term_ids = [t["session_id"] for t in welcome["terminals"]]
            assert str(sid_alpha) in ws_term_ids and str(sid_beta) not in ws_term_ids, ws_term_ids

            r_ok = ws_sp.call("terminal.input", {"session_id": str(sid_alpha), "data": "echo WS_OK\n"})
            assert r_ok["ok"] is True, r_ok
            r_deny = ws_sp.call("terminal.input", {"session_id": str(sid_beta), "data": "echo WS_NO\n"})
            assert r_deny["ok"] is False and r_deny["error"]["code"] == "permission_denied", r_deny
        finally:
            ws_sp.close()

        # ------------------------------------------------------------------
        # 3. Scoped network side2.v2 (--ws-v2-listen 127.0.0.1:<port>)
        # ------------------------------------------------------------------
        # Missing bearer -> 401
        c_noauth = WsClient(tcp_port=ws_tcp_port, bearer=None)
        assert c_noauth.status == 401, c_noauth.status
        c_noauth.close()

        # Invalid bearer -> 401
        c_badauth = WsClient(tcp_port=ws_tcp_port, bearer="s2t_deadbeef0000_" + "0" * 64)
        assert c_badauth.status == 401, c_badauth.status
        c_badauth.close()

        # Query string token -> 401 even if secret is valid
        c_qs = WsClient(tcp_port=ws_tcp_port, path=f"/v2?token={ro_tok['token']}", bearer=None)
        assert c_qs.status == 401, c_qs.status
        c_qs.close()

        # Valid scoped bearer over TCP -> 101 + scoped enforcement
        c_net = WsClient(tcp_port=ws_tcp_port, bearer=ro_tok["token"])
        try:
            assert c_net.status == 101
            w_net = c_net.recv_json()
            assert w_net["type"] == "welcome"
            p_net = c_net.call("ping", {"nonce": 7})
            assert p_net["ok"] is True, p_net
            deny_net = c_net.call("terminal.create", {"cols": 80, "rows": 24})
            assert deny_net["ok"] is False and deny_net["error"]["code"] == "permission_denied", deny_net
        finally:
            c_net.close()

        # ------------------------------------------------------------------
        # A scoped connection may neither observe nor answer a different
        # session's question, even when its token includes both prompt scopes.
        owner = WsClient(unix_path=ws_a)
        owner.recv_json()
        grant = owner.call("token.issue", {"label": "questions", "session_ids": [sid_alpha],
                           "scopes": "prompt:read,prompt:answer,transcript:read"})
        all_secrets.append(grant["payload"]["token"])
        limited = WsClient(unix_path=ws_a, bearer=grant["payload"]["token"])
        before = limited.recv_json()
        asker = RawMcpBridge(ctl, sock_a, env=env_a)
        try:
            asker.initialize()
            asker.send("tools/call", {"name": "side2_ask_user",
                       "arguments": {"session_id": sid_beta, "question": "Fixture?", "options": ["Yes"]}})
            for _ in range(100):
                pending = owner.call("prompt.list")["payload"]["prompts"]
                if pending:
                    break
                time.sleep(.02)
            assert pending and pending[0]["session_id"] == str(sid_beta)
            assert limited.call("prompt.list")["payload"]["prompts"] == []
            answer = {key: pending[0][key] for key in ("prompt_id", "prompt_epoch")}
            answer.update(option_index=0, request_id="private-fixture")
            assert limited.call("prompt.answer", answer)["error"]["code"] == "permission_denied"
            assert owner.call("prompt.answer", answer)["ok"]
            resumed = limited.call("resume", {"epoch": before["epoch"], "cursor": before["cursor"]})
            assert not any(e["event"].startswith("prompt.") for e in resumed["payload"]["events"])
            assert not limited.call("transcript.subscribe", {"session_id": sid_alpha,
                                                             "path": str(tmp / "other")})["ok"]
        finally:
            asker.close()
            owner.close()
            limited.close()

        # Expiry must close an already authenticated socket with no traffic.
        admin = WsClient(unix_path=ws_a)
        assert admin.recv_json()["type"] == "welcome"
        issued = admin.call("token.issue", {"label": "short-lived",
                            "scopes": ["term:meta"], "ttl_ms": 650})
        assert issued["ok"], issued
        secret = issued["payload"]["token"]
        all_secrets.append(secret)
        short = WsClient(tcp_port=ws_tcp_port, bearer=secret)
        assert short.recv_json()["type"] == "welcome"
        short.sock.settimeout(3)
        assert not short.sock.recv(1)
        short.close()
        # Idle local handshakes expire without affecting upgraded clients.
        with socket.socket(socket.AF_UNIX, socket.SOCK_STREAM) as idle:
            idle.connect(str(ws_a))
            idle.settimeout(8)
            assert not idle.recv(1)
        assert admin.call("ping", {})["ok"]
        admin.close()

        # 4. Live revocation (WS Close 1008 + reconnect HTTP 401)
        # ------------------------------------------------------------------
        rev_tok = json.loads(
            run_ctl(
                ctl,
                sock_a,
                ["token", "issue", "live-rev", "--scopes", "workspace:read,term:meta", "--json"],
                env=env_a,
            ).stdout.decode()
        )
        all_secrets.append(rev_tok["token"])

        c_live = WsClient(tcp_port=ws_tcp_port, bearer=rev_tok["token"])
        try:
            assert c_live.status == 101
            assert c_live.recv_json()["type"] == "welcome"
            assert c_live.call("ping")["ok"] is True

            rev_res = json.loads(
                run_ctl(ctl, sock_a, ["token", "revoke", rev_tok["token_id"], "--json"], env=env_a).stdout.decode()
            )
            assert rev_res["revoked"] is True, rev_res

            # Active WS client must receive Close 1008 immediately!
            closed_msg = c_live.recv_json(timeout=3.0)
            assert closed_msg.get("_closed") is True and closed_msg.get("code") == 1008, closed_msg
        finally:
            c_live.close()

        # Reconnect after revocation -> 401
        c_reconn = WsClient(tcp_port=ws_tcp_port, bearer=rev_tok["token"])
        assert c_reconn.status == 401, c_reconn.status
        c_reconn.close()

        # ------------------------------------------------------------------
        # 5. Legacy phone_token one-time import & permanent revocation
        # ------------------------------------------------------------------
        tok_list = json.loads(run_ctl(ctl, sock_a, ["token", "list", "--json"], env=env_a).stdout.decode())
        legacy_entries = [t for t in tok_list["tokens"] if t["token_id"] == "legacy-phone"]
        assert len(legacy_entries) == 1 and legacy_entries[0]["v1_only"] is True and legacy_entries[0]["active"] is True, legacy_entries

        # Legacy phone_token MUST be rejected on side2.v2 (both UDS and TCP)!
        c_v2_legacy_uds = WsClient(unix_path=ws_a, bearer=legacy_secret)
        assert c_v2_legacy_uds.status == 401, c_v2_legacy_uds.status
        c_v2_legacy_uds.close()

        c_v2_legacy_tcp = WsClient(tcp_port=ws_tcp_port, bearer=legacy_secret)
        assert c_v2_legacy_tcp.status == 401, c_v2_legacy_tcp.status
        c_v2_legacy_tcp.close()

        # Legacy phone_token MUST work on v1 ws-serve!
        v1_port = free_tcp_port()
        ws_v1 = subprocess.Popen(
            [
                str(ctl), "--socket", str(sock_a),
                "ws-serve",
                "--listen", f"127.0.0.1:{v1_port}",
                "--token-file", str(phone_token_file),
                "--state-dir", str(state_a),
            ],
            stdout=subprocess.PIPE,
            stderr=subprocess.PIPE,
            env=env_a,
        )
        procs.append(ws_v1)
        wait_for_tcp(v1_port)

        restricted = WsClient(tcp_port=v1_port, path="/v1",
                              protocol="side2.phone.v1", bearer=ro_tok["token"])
        assert restricted.status == 401, restricted.status
        restricted.close()
        c_v1_ok = WsClient(tcp_port=v1_port, path="/v1", protocol="side2.phone.v1", bearer=legacy_secret)
        assert c_v1_ok.status == 101, c_v1_ok.status
        v1_welcome = c_v1_ok.recv_json()
        assert v1_welcome.get("type") == "welcome", v1_welcome
        # Revoke while the v1 socket remains connected and otherwise idle.
        rev_leg = json.loads(
            run_ctl(ctl, sock_a, ["token", "revoke", "legacy-phone", "--json"], env=env_a).stdout.decode()
        )
        assert rev_leg["revoked"] is True, rev_leg
        closed = c_v1_ok.recv_json(timeout=3)
        assert closed.get("_closed") and closed.get("code") == 1008, closed
        c_v1_ok.close()

        stop_proc(daemon_a)
        procs.remove(daemon_a)
        daemon_a = start_daemon(
            side2d,
            sock_a,
            state_a,
            extra_args=[
                "--ws-v2-listen", f"127.0.0.1:{ws_tcp_port}",
                "--mesh-listen", f"127.0.0.1:{mesh_port_a}",
            ],
            env=env_a,
        )
        procs.append(daemon_a)
        wait_for_tcp(ws_tcp_port)
        wait_for_tcp(mesh_port_a)

        # Must stay permanently revoked after restart on BOTH v2 and v1!
        tok_list_after = json.loads(run_ctl(ctl, sock_a, ["token", "list", "--json"], env=env_a).stdout.decode())
        leg_after = [t for t in tok_list_after["tokens"] if t["token_id"] == "legacy-phone"]
        assert len(leg_after) == 1 and leg_after[0]["active"] is False and leg_after[0]["revoked_at_ms"] > 0, leg_after

        c_v2_after = WsClient(tcp_port=ws_tcp_port, bearer=legacy_secret)
        assert c_v2_after.status == 401, c_v2_after.status
        c_v2_after.close()

        c_v1_after = WsClient(tcp_port=v1_port, path="/v1", protocol="side2.phone.v1", bearer=legacy_secret)
        assert c_v1_after.status == 401, c_v1_after.status
        c_v1_after.close()

        stop_proc(ws_v1)
        procs.remove(ws_v1)

        # ------------------------------------------------------------------
        # 6. Two-daemon mTLS 1.3 Mesh (invite, pin mismatch, join, replay, ping, revoke)
        # ------------------------------------------------------------------
        run_b = tmp / "run_b"
        run_b.mkdir(mode=0o700)
        state_b = tmp / "state_b"
        state_b.mkdir(mode=0o700)
        sock_b = run_b / "side2d.sock"
        mesh_port_b = free_tcp_port()
        env_b = clean_env({
            "HOME": str(tmp / "home_b"),
            "XDG_STATE_HOME": str(tmp / "xdg_state_b"),
            "SIDE2_STATE_DIR": str(state_b),
        })
        (tmp / "home_b").mkdir(mode=0o700)

        daemon_b = start_daemon(
            side2d,
            sock_b,
            state_b,
            extra_args=["--mesh-listen", f"127.0.0.1:{mesh_port_b}"],
            env=env_b,
        )
        procs.append(daemon_b)
        wait_for_tcp(mesh_port_b)

        id_a = json.loads(run_ctl(ctl, sock_a, ["mesh", "identity", "--json"], env=env_a).stdout.decode())
        id_b = json.loads(run_ctl(ctl, sock_b, ["mesh", "identity", "--json"], env=env_b).stdout.decode())
        assert len(id_a["fingerprint"]) == 64 and len(id_b["fingerprint"]) == 64
        assert id_a["fingerprint"] != id_b["fingerprint"]
        assert id_a["mesh_listen"].endswith(f":{mesh_port_a}"), id_a

        # The private, as-yet unpaired peer sends a field of the wrong type.
        # A normal pairing and ping below must still succeed.
        ctx = ssl.SSLContext(ssl.PROTOCOL_TLS_CLIENT)
        ctx.check_hostname = False
        ctx.load_verify_locations(cafile=str(state_a / "host.crt"))
        ctx.load_cert_chain(str(state_b / "host.crt"), str(state_b / "host.key"))
        with socket.create_connection(("127.0.0.1", mesh_port_a), timeout=3) as local:
            with ctx.wrap_socket(local) as peer:
                peer.sendall(b'{"type":"mesh.join","keep_alive":null}\n')
                assert json.loads(peer.makefile("rb").readline())["ok"] is False
        assert daemon_a.poll() is None

        inv = json.loads(
            run_ctl(
                ctl,
                sock_a,
                ["mesh", "invite", "--label", "daemon-b", "--addr", f"127.0.0.1:{mesh_port_a}", "--json"],
                env=env_a,
            ).stdout.decode()
        )
        all_secrets.append(inv["secret"])
        assert inv["uri"].startswith("side2://mesh-join?"), inv
        assert inv["fingerprint"] == id_a["fingerprint"], inv

        # Wrong fingerprint MUST be rejected during mTLS 1.3 handshake BEFORE sending secret!
        wrong_fp = ("0" if id_a["fingerprint"][0] != "0" else "1") + id_a["fingerprint"][1:]
        bad_uri = inv["uri"].replace(id_a["fingerprint"], wrong_fp)
        bad_join = run_ctl(ctl, sock_b, ["mesh", "join", "--json"], env=env_b, stdin_text=bad_uri, check=False)
        assert bad_join.returncode != 0, f"wrong fingerprint must fail join: {bad_join.stdout}"

        # Valid join via --invite-file (still works because wrong-fp never consumed invite!)
        inv_file = tmp / "mesh.invite"
        write_secret_file(inv_file, inv["uri"])
        joined = json.loads(
            run_ctl(
                ctl,
                sock_b,
                ["mesh", "join", "--invite-file", str(inv_file), "--label", "daemon-b", "--json"],
                env=env_b,
            ).stdout.decode()
        )
        assert joined["fingerprint"] == id_a["fingerprint"], joined
        assert joined["active"] is True, joined

        # Mutual pinning visible in mesh list on BOTH A and B
        list_a = json.loads(run_ctl(ctl, sock_a, ["mesh", "list", "--json"], env=env_a).stdout.decode())
        list_b = json.loads(run_ctl(ctl, sock_b, ["mesh", "list", "--json"], env=env_b).stdout.decode())
        assert any(p["fingerprint"] == id_b["fingerprint"] and p["active"] for p in list_a["peers"]), list_a
        assert any(p["fingerprint"] == id_a["fingerprint"] and p["active"] for p in list_b["peers"]), list_b
        peer_b_on_a = next(p for p in list_a["peers"] if p["fingerprint"] == id_b["fingerprint"])
        peer_a_on_b = next(p for p in list_b["peers"] if p["fingerprint"] == id_a["fingerprint"])

        # Second join with same invite MUST fail (strict single-use!)
        replay_join = run_ctl(
            ctl, sock_b, ["mesh", "join", "--invite-file", str(inv_file), "--json"], env=env_b, check=False
        )
        assert replay_join.returncode != 0, f"replayed invite must fail: {replay_join.stdout}"
        assert "consumed" in replay_join.stderr.decode(errors="replace").lower(), replay_join.stderr

        # mTLS 1.3 mesh.ping succeeds while pinned
        ping_ok = json.loads(
            run_ctl(ctl, sock_b, ["mesh", "ping", peer_a_on_b["peer_id"], "--json"], env=env_b).stdout.decode()
        )
        assert ping_ok["ok"] is True and ping_ok["fingerprint"] == id_a["fingerprint"], ping_ok

        # Revoke B on A -> mesh.ping from B MUST fail immediately!
        rev_mesh = json.loads(
            run_ctl(ctl, sock_a, ["mesh", "revoke", peer_b_on_a["peer_id"], "--json"], env=env_a).stdout.decode()
        )
        assert rev_mesh["revoked"] is True, rev_mesh

        ping_after = run_ctl(
            ctl, sock_b, ["mesh", "ping", peer_a_on_b["peer_id"], "--json"], env=env_b, check=False
        )
        assert ping_after.returncode != 0, f"ping after revoke must fail: {ping_after.stdout}"
        assert "revoked" in ping_after.stderr.decode(errors="replace").lower() or "pinned" in ping_after.stderr.decode(errors="replace").lower(), ping_after.stderr

        # ------------------------------------------------------------------
        # 7. Audit Log & Zero Plaintext Secret Verification
        # ------------------------------------------------------------------
        audit_a = state_a / "audit.jsonl"
        assert audit_a.exists(), "audit.jsonl missing"
        assert stat.S_IMODE(audit_a.stat().st_mode) == 0o600, oct(audit_a.stat().st_mode)
        audit_raw = audit_a.read_text()
        entries = [json.loads(line) for line in audit_raw.splitlines() if line.strip()]
        assert len(entries) >= 10, f"expected rich audit trail, got {len(entries)}"
        for e in entries:
            for field in ("ts_ms", "principal", "token_id", "host", "op", "scope", "target", "decision", "outcome"):
                assert field in e, f"missing field {field} in {e}"

        ops_seen = {e["op"] for e in entries}
        decisions_seen = {e["decision"] for e in entries}
        assert "deny" in decisions_seen and "allow" in decisions_seen, decisions_seen
        assert "token.issue" in ops_seen and "token.revoke" in ops_seen, ops_seen
        assert "mesh.invite" in ops_seen and "mesh.join" in ops_seen and "mesh.revoke" in ops_seen, ops_seen

        # Assert ZERO plaintext secrets anywhere in audit.jsonl, tokens.json, known_peers.json!
        for check_path in [
            state_a / "audit.jsonl",
            state_a / "tokens.json",
            state_a / "known_peers.json",
            state_b / "audit.jsonl",
            state_b / "known_peers.json",
        ]:
            if not check_path.exists():
                continue
            text = check_path.read_text()
            assert "s2t_" not in text, f"plaintext s2t_ token leaked in {check_path}"
            for sec in all_secrets:
                assert sec not in text, f"secret leaked in {check_path}"

        print("phase3_auth_mesh_test: ALL CHECKS PASSED")
    finally:
        for p in reversed(procs):
            stop_proc(p)
        shutil.rmtree(tmp, ignore_errors=True)


if __name__ == "__main__":
    main()
