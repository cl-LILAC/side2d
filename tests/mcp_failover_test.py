"""Phase 3.3 end-to-end tests: cold-start resilient side2ctl mcp, named profiles,
mesh MCP directory (side2_fleet_status + side2://fleet/mcp-directory),
CallerContext scope enforcement, and safe read-only peer failover."""
import json
import os
from pathlib import Path
import select
import stat
import subprocess
import sys
import tempfile
import time
from mcp_test_client import Native, string, u32


class RawMcpBridge:
    def __init__(self, ctl, sock, extra_args=None, env=None):
        cmd = [str(ctl), "--socket", str(sock), "mcp"]
        if extra_args:
            cmd.extend(str(a) for a in extra_args)
        self.p = subprocess.Popen(
            cmd,
            stdin=subprocess.PIPE,
            stdout=subprocess.PIPE,
            stderr=subprocess.PIPE,
            bufsize=0,
            env=env,
        )
        self.seq = 0
        self.buf = b""
        self.notifications = []

    def send(self, method, params=None, notify=False):
        msg = {"jsonrpc": "2.0", "method": method}
        if params is not None:
            msg["params"] = params
        if not notify:
            self.seq += 1
            msg["id"] = self.seq
        raw = json.dumps(msg, separators=(",", ":")).encode() + b"\n"
        self.p.stdin.write(raw)
        self.p.stdin.flush()
        return self.seq

    def read_packet(self, timeout=5.0):
        deadline = time.monotonic() + timeout
        while b"\n" not in self.buf:
            rem = max(0.01, deadline - time.monotonic())
            r, _, _ = select.select([self.p.stdout], [], [], rem)
            assert r, f"MCP bridge timed out waiting for stdout (stderr={self.stderr_preview()})"
            chunk = os.read(self.p.stdout.fileno(), 65536)
            if not chunk:
                raise EOFError(f"MCP bridge exited unexpectedly (rc={self.p.poll()}, stderr={self.stderr_preview()})")
            self.buf += chunk
        line, self.buf = self.buf.split(b"\n", 1)
        return json.loads(line)

    def call_raw(self, method, params=None, timeout=5.0):
        rid = self.send(method, params, notify=False)
        while True:
            pkt = self.read_packet(timeout=timeout)
            if "method" in pkt and "id" not in pkt:
                self.notifications.append(pkt)
                continue
            assert pkt.get("id") == rid, f"unexpected packet id: {pkt} (expected {rid})"
            return pkt

    def initialize(self):
        pkt = self.call_raw(
            "initialize",
            {
                "protocolVersion": "2025-06-18",
                "capabilities": {},
                "clientInfo": {"name": "failover-test", "version": "1"},
            },
        )
        assert "result" in pkt, pkt
        res = pkt["result"]
        assert res["capabilities"]["tools"]["listChanged"] is True, res
        self.send("notifications/initialized", {}, notify=True)
        return res

    def stderr_preview(self):
        try:
            r, _, _ = select.select([self.p.stderr], [], [], 0.01)
            if r:
                return os.read(self.p.stderr.fileno(), 4096).decode(errors="replace")
        except Exception:
            pass
        return ""

    def close(self):
        try:
            self.p.stdin.close()
        except Exception:
            pass
        try:
            self.p.wait(timeout=5)
        except subprocess.TimeoutExpired:
            self.p.kill()
            self.p.wait(timeout=5)
        for s in (self.p.stdout, self.p.stderr):
            try:
                s.close()
            except Exception:
                pass


def clean_env(extra=None):
    env = {
        k: v
        for k, v in os.environ.items()
        if not k.startswith("SIDE2_")
    }
    env["SIDE2_NO_HOLDERS"] = "1"
    env["SIDE2_FLEET_FILE"] = "/dev/null"
    if extra:
        env.update(extra)
    return env


def spawn_daemon(daemon_path, root, sock, script=None, allow_read=False, extra_env=None):
    env = clean_env(extra_env)
    cmd = [
        str(daemon_path),
        "--socket",
        str(sock),
        "--state-dir",
        str(root / "state"),
    ]
    if allow_read:
        cmd.append("--allow-mcp-terminal-read")
    proc = subprocess.Popen(cmd, cwd=root, env=env)
    for _ in range(250):
        if sock.exists():
            return proc
        if proc.poll() is not None:
            raise RuntimeError(f"side2d exited early with rc={proc.returncode}")
        time.sleep(0.01)
    proc.terminate()
    proc.wait(timeout=5)
    raise AssertionError("side2d did not bind socket in time")


def stop_daemon(proc):
    if proc is not None and proc.poll() is None:
        proc.terminate()
        try:
            proc.wait(timeout=5)
        except subprocess.TimeoutExpired:
            proc.kill()
            proc.wait(timeout=5)


def run(daemon_arg):
    daemon_path = Path(daemon_arg).resolve()
    ctl_path = daemon_path.with_name("side2ctl")
    with tempfile.TemporaryDirectory(dir=".", prefix=".s2-p3-mcp-") as tmp:
        root = Path(tmp).resolve()
        script = None
        state_home = root / "xdg_state"
        state_home.mkdir()

        # =====================================================================
        # 1. Cold-start offline + recovery + profile-scoped peer cache (0600)
        # =====================================================================
        local_sock = root / "local/run/side2.sock"
        local_root = root / "local"
        local_root.mkdir()
        env_cold = clean_env({"XDG_STATE_HOME": str(state_home)})

        bridge = RawMcpBridge(
            ctl_path, local_sock, extra_args=["--profile", "coldtest"], env=env_cold
        )
        d_local = None
        try:
            init_res = bridge.initialize()
            assert init_res["protocolVersion"] == "2025-06-18", init_res
            ping_pkt = bridge.call_raw("ping", {})
            assert "result" in ping_pkt, ping_pkt

            # Local call while side2d is offline MUST fail explicitly with -32001
            # and keep the stdio bridge alive!
            offline_err = bridge.call_raw(
                "tools/call", {"name": "side2_list_terminals", "arguments": {}}
            )
            assert "error" in offline_err and offline_err["error"]["code"] == -32001, offline_err
            assert bridge.p.poll() is None, "bridge exited while offline"

            # Now start local side2d; next call recovers seamlessly!
            d_local = spawn_daemon(daemon_path, local_root, local_sock, script, allow_read=True)
            recovered = None
            for _ in range(60):
                pkt = bridge.call_raw(
                    "tools/call", {"name": "side2_list_terminals", "arguments": {}}
                )
                if "result" in pkt:
                    recovered = pkt["result"]["structuredContent"]
                    break
                time.sleep(0.03)
            assert recovered is not None, "cold-start bridge did not recover once side2d started"
            assert "terminals" in recovered, recovered

            # Profile-scoped peer directory snapshot written with 0600 permissions
            cache_file = state_home / "side2" / "mcp_peers_coldtest.json"
            for _ in range(60):
                if cache_file.exists():
                    break
                time.sleep(0.02)
            assert cache_file.exists(), f"missing profile peer cache: {cache_file}"
            mode = stat.S_IMODE(cache_file.stat().st_mode)
            assert mode == 0o600, f"expected 0600 on {cache_file}, got {oct(mode)}"
            cached = json.loads(cache_file.read_text())
            assert cached["profile"] == "coldtest" and "peers" in cached, cached

            # =================================================================
            # 2. Warm disconnect & zero write replay
            # =================================================================
            local_marker = root / "local_mutated.txt"
            local_sid = int(
                subprocess.check_output(
                    [
                        str(ctl_path),
                        "--socket",
                        str(local_sock),
                        "term-new",
                        "/bin/sh",
                        "-c",
                        f"read line; printf '%s' \"$line\" > {local_marker}; sleep 5",
                    ],
                    text=True,
                ).strip()
            )
            stop_daemon(d_local)
            d_local = None

            # Mutating send while disconnected MUST fail with -32001 and NOT replay
            send_err = bridge.call_raw(
                "tools/call",
                {
                    "name": "side2_terminal_send",
                    "arguments": {
                        "session_id": local_sid,
                        "text": "MUST_NOT_REPLAY",
                        "submit": True,
                    },
                },
            )
            assert "error" in send_err and send_err["error"]["code"] == -32001, send_err

            space_err = bridge.call_raw(
                "tools/call",
                {
                    "name": "side2_create_space",
                    "arguments": {
                        "name": "must-not-replay",
                        "cwd": str(local_root),
                        "template": "none",
                    },
                },
            )
            assert "error" in space_err and space_err["error"]["code"] == -32001, space_err

            # Restart local side2d and prove zero replay occurred
            d_local = spawn_daemon(daemon_path, local_root, local_sock, script, allow_read=True)
            ws_ok = None
            for _ in range(60):
                pkt = bridge.call_raw(
                    "tools/call", {"name": "side2_list_spaces", "arguments": {}}
                )
                if "result" in pkt:
                    ws_ok = pkt["result"]["structuredContent"]
                    break
                time.sleep(0.03)
            assert ws_ok is not None, "bridge did not recover after warm restart"
            assert all(s["name"] != "must-not-replay" for s in ws_ok["spaces"]), ws_ok
            assert not local_marker.exists(), "local terminal received replayed write!"
        finally:
            bridge.close()
            stop_daemon(d_local)

        # =====================================================================
        # 3. Safe Read-Only Peer Failover (local stopped, peer-b running)
        # =====================================================================
        peer_root = root / "peer_b"
        peer_root.mkdir()
        peer_sock = peer_root / "run/peer_b.sock"
        d_peer = spawn_daemon(daemon_path, peer_root, peer_sock, script, allow_read=True)
        d_local2 = None
        failover_bridge = None
        try:
            peer_marker = root / "peer_b_mutated.txt"
            peer_sid = int(
                subprocess.check_output(
                    [
                        str(ctl_path),
                        "--socket",
                        str(peer_sock),
                        "term-new",
                        "/bin/sh",
                        "-c",
                        f"printf 'PEER_B_MARKER\\n'; read line; printf '%s' \"$line\" > {peer_marker}; sleep 10",
                    ],
                    text=True,
                ).strip()
            )
            # Wait briefly so PEER_B_MARKER is on screen
            time.sleep(0.15)

            peers_file = root / "cached_peers.json"
            peers_file.write_text(
                json.dumps(
                    {
                        "profile": "failover",
                        "local_host": "local-down",
                        "updated_ms": int(time.time() * 1000),
                        "peers": [
                            {
                                "id": "peer-b",
                                "label": "Peer Bravo",
                                "state": "connected",
                                "transport": "unix",
                                "active_target": f"unix://{peer_sock}",
                                "rtt_ms": 1,
                                "terminal_count": 1,
                                "capabilities": 0,
                            }
                        ],
                    }
                )
            )

            down_sock = root / "down/run/side2.sock"
            down_root = root / "down"
            down_root.mkdir()
            env_fo = clean_env(
                {
                    "XDG_STATE_HOME": str(state_home),
                    "SIDE2_MCP_PEERS_FILE": str(peers_file),
                }
            )
            failover_bridge = RawMcpBridge(
                ctl_path, down_sock, extra_args=["--profile", "failover"], env=env_fo
            )
            failover_bridge.initialize()

            # Read-only side2_list_terminals(host="peer-b") succeeds via failover!
            lt = failover_bridge.call_raw(
                "tools/call",
                {"name": "side2_list_terminals", "arguments": {"host": "peer-b"}},
            )
            assert "result" in lt and not lt["result"]["isError"], lt
            sc = lt["result"]["structuredContent"]
            assert sc["host"] == "peer-b", sc
            assert any(t["session_id"] == peer_sid for t in sc["terminals"]), sc

            # Read-only side2_terminal_read(host="Peer Bravo") succeeds via label lookup!
            tr = failover_bridge.call_raw(
                "tools/call",
                {
                    "name": "side2_terminal_read",
                    "arguments": {"host": "Peer Bravo", "session_id": peer_sid, "max_rows": 8},
                },
            )
            assert "result" in tr and not tr["result"]["isError"], tr
            tr_sc = tr["result"]["structuredContent"]
            assert tr_sc["host"] == "peer-b", tr_sc
            assert any("PEER_B_MARKER" in line for line in tr_sc["visible_lines"]), tr_sc

            # Read-only side2_list_spaces & side2_fleet_status succeed via failover!
            ls_fo = failover_bridge.call_raw(
                "tools/call",
                {"name": "side2_list_spaces", "arguments": {"host": "peer-b"}},
            )
            assert "result" in ls_fo and not ls_fo["result"]["isError"], ls_fo
            fs_fo = failover_bridge.call_raw(
                "tools/call",
                {"name": "side2_fleet_status", "arguments": {"host": "peer-b"}},
            )
            assert "result" in fs_fo and not fs_fo["result"]["isError"], fs_fo
            assert fs_fo["result"]["structuredContent"]["host"] == "peer-b", fs_fo

            # Mutating side2_terminal_send(host="peer-b") MUST be denied (-32001)
            # and peer-b PTY MUST receive zero bytes!
            mut_err = failover_bridge.call_raw(
                "tools/call",
                {
                    "name": "side2_terminal_send",
                    "arguments": {
                        "host": "peer-b",
                        "session_id": peer_sid,
                        "text": "SHOULD_NOT_DELIVER",
                        "submit": True,
                    },
                },
            )
            assert "error" in mut_err and mut_err["error"]["code"] == -32001, mut_err
            assert "cannot fail over" in mut_err["error"]["message"].lower(), mut_err

            # Mutating side2_create_space(host="peer-b") MUST also be denied (-32001)
            mut_sp = failover_bridge.call_raw(
                "tools/call",
                {
                    "name": "side2_create_space",
                    "arguments": {"host": "peer-b", "name": "blocked", "cwd": str(peer_root)},
                },
            )
            assert "error" in mut_sp and mut_sp["error"]["code"] == -32001, mut_sp

            # Local call (no host) MUST fail explicitly (-32001)
            loc_err = failover_bridge.call_raw(
                "tools/call",
                {"name": "side2_list_terminals", "arguments": {}},
            )
            assert "error" in loc_err and loc_err["error"]["code"] == -32001, loc_err

            time.sleep(0.15)
            assert not peer_marker.exists(), "peer-b PTY received bytes despite failover write denial!"

            # Once local side2d comes up, bridge prefers local side2d again!
            d_local2 = spawn_daemon(daemon_path, down_root, down_sock, script, allow_read=True)
            loc_recovered = None
            for _ in range(60):
                pkt = failover_bridge.call_raw(
                    "tools/call", {"name": "side2_list_terminals", "arguments": {}}
                )
                if "result" in pkt:
                    loc_recovered = pkt["result"]["structuredContent"]
                    break
                time.sleep(0.03)
            assert loc_recovered is not None, "bridge did not switch back to local side2d"
            assert loc_recovered["terminals"] == [], loc_recovered

            # =================================================================
            # 4. Mesh MCP Directory: side2_fleet_status & side2://fleet/mcp-directory
            # =================================================================
            native = Native(down_sock)
            try:
                peer_cmd = [str(daemon_path), "ctl", "--socket", str(peer_sock), "connect"]
                spec_bytes = (
                    string("peer-b")
                    + string("Peer Bravo")
                    + string("")
                    + u32(0)
                    + u32(len(peer_cmd))
                    + b"".join(string(c) for c in peer_cmd)
                    + b"\x01"
                )
                native.call("FleetPeerUpsert", spec_bytes)
            finally:
                native.sock.close()

            dir_sc = None
            for _ in range(100):
                pkt = failover_bridge.call_raw(
                    "tools/call", {"name": "side2_fleet_status", "arguments": {}}
                )
                assert "result" in pkt and not pkt["result"]["isError"], pkt
                sc_try = pkt["result"]["structuredContent"]
                if any(p["id"] == "peer-b" and p["state"] == "connected" for p in sc_try["peers"]):
                    dir_sc = sc_try
                    break
                time.sleep(0.02)
            assert dir_sc is not None, "peer-b did not reach connected state in side2_fleet_status"
            assert dir_sc["local_host"] and dir_sc["daemon_id"], dir_sc
            assert dir_sc["allow_terminal_read"] is True, dir_sc
            assert "custom_lua_tools" not in dir_sc, dir_sc
            lb_pkt = failover_bridge.call_raw("tools/call", {"name": "list_buffers", "arguments": {}})
            assert "result" in lb_pkt and not lb_pkt["result"]["isError"] and "buffers" in lb_pkt["result"]["structuredContent"], lb_pkt
            p_entry = [p for p in dir_sc["peers"] if p["id"] == "peer-b"][0]
            for field in (
                "id",
                "label",
                "state",
                "transport",
                "active_target",
                "rtt_ms",
                "error",
                "terminal_count",
                "capabilities",
            ):
                assert field in p_entry, (field, p_entry)
            assert p_entry["terminal_count"] >= 1, p_entry

            # Once the gateway reconnects, route through its live connection.
            for host in ("peer-b", "Peer Bravo"):
                routed = failover_bridge.call_raw("tools/call", {
                    "name": "side2_list_terminals", "arguments": {"host": host}})
                result = routed["result"]["structuredContent"]
                assert result["host"] == "peer-b", routed
                assert any(t["session_id"] == peer_sid for t in result["terminals"])
                assert json.loads(routed["result"]["content"][0]["text"]) == result
            sent = failover_bridge.call_raw("tools/call", {
                "name": "side2_terminal_send",
                "arguments": {"host": "peer-b", "session_id": peer_sid,
                              "text": "live", "submit": True}})
            assert sent["result"]["structuredContent"]["bytes_sent"] == 5, sent
            for _ in range(100):
                if peer_marker.exists() and peer_marker.read_text() == "live":
                    break
                time.sleep(.02)
            assert peer_marker.read_text() == "live"

            # resources/list & resources/read on side2://fleet/mcp-directory
            rlist = failover_bridge.call_raw("resources/list", {})
            uris = [r["uri"] for r in rlist["result"]["resources"]]
            assert "side2://fleet/mcp-directory" in uris, uris
            rread = failover_bridge.call_raw(
                "resources/read", {"uri": "side2://fleet/mcp-directory"}
            )
            contents = rread["result"]["contents"]
            assert len(contents) == 1 and contents[0]["uri"] == "side2://fleet/mcp-directory"
            res_dir = json.loads(contents[0]["text"])
            assert res_dir["daemon_id"] == dir_sc["daemon_id"], res_dir
            assert any(p["id"] == "peer-b" for p in res_dir["peers"]), res_dir
        finally:
            if failover_bridge is not None:
                failover_bridge.close()
            stop_daemon(d_local2)
            stop_daemon(d_peer)

        # =====================================================================
        # 5. Named Profiles in mcp-install + CallerContext Scope Enforcement
        # =====================================================================
        codex_cfg = root / "codex.toml"
        claude_cfg = root / "claude.json"
        agy_cfg = root / "agy.json"
        subprocess.run(
            [str(ctl_path), "mcp-install", "codex", "--profile", "readonly", "--config-path", str(codex_cfg)],
            check=True,
            capture_output=True,
            text=True,
        )
        codex_txt = codex_cfg.read_text()
        assert 'args = ["mcp","--profile","readonly"]' in codex_txt or 'args = ["mcp", "--profile", "readonly"]' in codex_txt, codex_txt
        for var in (
            "XDG_RUNTIME_DIR",
            "SIDE2_SOCKET",
            "SIDE2_SESSION_ID",
            "SIDE2_MCP_PROFILE",
            "SIDE2_MCP_TOKEN_FILE",
        ):
            assert var in codex_txt, (var, codex_txt)
        for harness, path in (("claude", claude_cfg), ("agy", agy_cfg)):
            subprocess.run(
                [str(ctl_path), "mcp-install", harness, "--profile", "readonly", "--config-path", str(path)],
                check=True,
                capture_output=True,
                text=True,
            )
            cfg_j = json.loads(path.read_text())
            entry = cfg_j["mcpServers"]["side2"]
            assert entry["args"] == ["mcp", "--profile", "readonly"], entry
            assert "env" not in entry, f"must not embed secrets in {harness} config: {entry}"

        # CallerContext scope enforcement (via attenuated default scopes)
        scoped_root = root / "scoped"
        scoped_root.mkdir()
        scoped_sock = scoped_root / "run/scoped.sock"
        d_scoped = spawn_daemon(
            daemon_path,
            scoped_root,
            scoped_sock,
            script,
            allow_read=True,
            extra_env={"SIDE2_MCP_DEFAULT_SCOPES": "workspace:read,term:meta,fleet:read"},
        )
        scoped_bridge = RawMcpBridge(ctl_path, scoped_sock, env=env_cold)
        try:
            scoped_bridge.initialize()
            # Allowed scopes succeed:
            for ok_tool in ("side2_list_terminals", "side2_list_spaces", "side2_fleet_status"):
                r = scoped_bridge.call_raw("tools/call", {"name": ok_tool, "arguments": {}})
                assert "result" in r and not r["result"]["isError"], (ok_tool, r)
            rd = scoped_bridge.call_raw(
                "resources/read", {"uri": "side2://fleet/mcp-directory"}
            )
            assert "result" in rd, rd

            # Denied scopes return structured MCP tool error (isError: true, permission_denied)
            denied_calls = [
                ("side2_terminal_read", {"session_id": 1}),
                ("side2_terminal_send", {"session_id": 1, "text": "x"}),
                ("side2_create_space", {"name": "nope", "cwd": str(scoped_root)}),
                ("side2_propose_edit", {"buffer_id": 1, "base_rev": 1, "label": "x", "hunks": [{"start_byte": 0, "end_byte": 0, "replacement_utf8": "a"}]}),
                ("side2_ask_user", {"question": "hi?", "options": ["a"]}),
            ]
            for tool_name, args in denied_calls:
                r = scoped_bridge.call_raw("tools/call", {"name": tool_name, "arguments": args})
                assert "result" in r and r["result"]["isError"] is True, (tool_name, r)
                sc = r["result"]["structuredContent"]
                assert sc["error"] == "permission_denied", (tool_name, sc)
                assert sc["message"].startswith("permission_denied:"), (tool_name, sc)
        finally:
            scoped_bridge.close()
            stop_daemon(d_scoped)

    print("mcp_failover_test: cold-start, zero-replay disconnect, read-only peer failover, mesh MCP directory, named profiles, and CallerContext scopes verified")


if __name__ == "__main__":
    run(sys.argv[1])
