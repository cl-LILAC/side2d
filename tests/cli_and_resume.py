"""Verify side2ctl CLI parity, stdio connect bridge, and SIGKILL harness resume persistence."""
import json
import os
from pathlib import Path
import signal
import socket
import subprocess
import sys
import tempfile
import time


def run_ctl(ctl, sock, *args):
    r = subprocess.run(
        [str(ctl), "--socket", str(sock), *[str(a) for a in args]],
        capture_output=True,
        text=True,
        timeout=10,
    )
    if r.returncode != 0:
        raise RuntimeError(f"side2ctl {' '.join(map(str, args))} failed:\n{r.stdout}\n{r.stderr}")
    return r.stdout.strip()


def wait_sock(sock):
    import socket as pysock
    for _ in range(200):
        try:
            with pysock.socket(pysock.AF_UNIX) as s:
                s.connect(str(sock))
                return
        except OSError:
            time.sleep(0.01)
    raise RuntimeError("daemon socket did not accept connections")


def nanocoder_install(ctl, root):
    # Exercise the actual installers without contacting a daemon, provider,
    # user configuration, or anything inherited from an enclosing SIDE2 PTY.
    home = root / "private home 'quoted'"
    config = home / "custom"
    config.mkdir(parents=True)
    alias = home / ".local/bin/side2ctl"
    alias.parent.mkdir(parents=True)
    alias.symlink_to(ctl.resolve())
    env = dict(HOME=str(home), PATH="/usr/bin:/bin", NANOCODER_CONFIG_DIR=str(config),
               XDG_CONFIG_HOME=str(root / "xdg"), XDG_RUNTIME_DIR=str(root / "run"))
    secret = "private_fixture_do_not_log"

    def install(kind, *args, fail=False, **overrides):
        r = subprocess.run([alias, kind + "-install", "nanocoder", *args], cwd=root,
                           env={**env, **overrides}, text=True, capture_output=True, timeout=5)
        assert secret not in r.stdout + r.stderr
        assert bool(r.returncode) == fail, r
        return r

    cfg = config / "agents.config.json"
    mcp = config / ".mcp.json"
    events = {"session-start": "idle", "session-end": "idle",
              "user-prompt-submit": "working", "pre-tool-use": "working"}
    custom = {"name": "custom", "command": secret}
    hooks = {}
    for event, state in events.items():
        old = ('[ -n "${SIDE2_SESSION_ID:-}" ] && (side2ctl --socket "${SIDE2_SOCKET:-}" '
               'report-agent "$SIDE2_SESSION_ID" --state ' + state +
               ' --source hook --harness nanocoder >/dev/null 2>&1 || true)')
        hooks[event] = [custom, {"name": "side2-" + event, "command": old, "timeout": 4567}]
    cfg.write_text(json.dumps({"nanocoder": {"hooks": hooks, "providers": [secret]}}))
    (root / cfg.name).write_text(cfg.read_text())
    before = cfg.read_bytes()
    dry = install("hook", "--dry-run")
    assert "replace" in dry.stderr and "4567" in dry.stdout and before == cfg.read_bytes()
    assert "xdg/nanocoder" in install("hook", "--dry-run", NANOCODER_CONFIG_DIR="").stdout
    install("hook")
    ns = json.loads(cfg.read_text())["nanocoder"]
    assert ns["providers"] == [secret] and ns.keys() == {"hooks", "providers"}
    assert ns["hooks"].keys() == events.keys()
    for event in events:
        first, ours = ns["hooks"][event]
        assert first == custom and ours["timeout"] == 4567
        cmd = ours["command"]
        assert "--harness nanocoder" in cmd and "--external-id" not in cmd
        for extra in ({}, {"SIDE2_SESSION_ID": "1"},
                      {"SIDE2_SESSION_ID": "1", "SIDE2_SOCKET": str(root / "missing.sock")}):
            subprocess.run(["/bin/sh", "-c", cmd], env={**env, **extra}, check=True, timeout=4)

    # An IPC connection can succeed with a stopped daemon. Even that case
    # must return success before Nanocoder's own hook budget expires.
    with socket.socket(socket.AF_UNIX, socket.SOCK_STREAM) as stalled:
        path = str(root / "stalled.sock")
        stalled.bind(path)
        stalled.listen()
        cmd = ns["hooks"]["user-prompt-submit"][1]["command"]
        subprocess.run(["/bin/sh", "-c", cmd], check=True, timeout=2.5,
                       env={**env, "SIDE2_SESSION_ID": "1", "SIDE2_SOCKET": path})
        stalled.settimeout(.5)
        conn, _ = stalled.accept()
        conn.close()

    old = dict(command="side2ctl", args=["mcp"], timeout=4321, enabled=False,
               alwaysAllow=["existing"], env={"TOKEN": secret})
    mcp.write_text(json.dumps({"mcpServers": {"other": custom, "side2": old}}))
    (root / mcp.name).write_text(mcp.read_text())
    warnings = install("mcp", "--dry-run", NANOCODER_MCPSERVERS=secret).stderr
    assert all(note in warnings for note in ("60 seconds", "disabled", "project", "environment"))
    install("mcp", SIDE2_SESSION_ID="123456", SIDE2_SOCKET="/never/save")
    servers = json.loads(mcp.read_text())["mcpServers"]
    assert servers["other"] == custom
    assert servers["side2"] == {**old, "transport": "stdio", "command": str(alias),
                                "env": {"TOKEN": secret, "XDG_RUNTIME_DIR": env["XDG_RUNTIME_DIR"]},
                                "toolTimeout": 86400000}
    for kind, f in (("hook", cfg), ("mcp", mcp)):
        before = f.stat()
        install(kind)
        assert f.stat().st_ino == before.st_ino and f.stat().st_mtime_ns == before.st_mtime_ns
    install("mcp", "--profile", "different", fail=True)
    startup = ns["hooks"]["session-start"][1]
    startup["timeout"] = 500
    cfg.write_text(json.dumps({"nanocoder": ns}))
    before = cfg.read_bytes()
    assert "timeout" in install("hook", fail=True).stderr and cfg.read_bytes() == before
    startup["timeout"] = 4567
    startup["command"] = secret
    for kind, f, data in (
        ("hook", cfg, {"nanocoder": ns}),
        ("mcp", mcp, {"mcpServers": {"side2": {**old, "command": "foreign"}}}),
        ("mcp", mcp, {"mcpServers": {"side2": {**old, "env": {"SIDE2_SESSION_ID": "23"}}}}),
    ):
        f.write_text(json.dumps(data))
        before = f.read_bytes()
        install(kind, "--dry-run", fail=True)
        install(kind, fail=True)
        assert f.read_bytes() == before
    cfg.write_text('{"nanocoder":{},"nanocoder":{}}')
    install("hook", fail=True)
    # A new global config should be private and avoid changing execution mode.
    explicit = root / "new-home" / "agents.config.json"
    install("hook", "--config-path", explicit)
    assert explicit.stat().st_mode & 0o777 == 0o600
    assert json.loads(explicit.read_text())["nanocoder"].keys() == {"hooks"}
    explicit.unlink()
    explicit.symlink_to(cfg)
    install("hook", "--config-path", explicit, fail=True)
    assert explicit.is_symlink()


def main(daemon_path):
    daemon = Path(daemon_path).resolve()
    ctl = daemon.with_name("side2ctl")
    with tempfile.TemporaryDirectory(prefix="side2-cli-") as td:
        tmp = Path(td)
        sock = tmp / "run/side2.sock"
        state = tmp / "state"
        env = dict(os.environ, SIDE2_NO_HOLDERS="1")

        proc = subprocess.Popen([str(daemon), "--socket", str(sock), "--state-dir", str(state)], cwd=tmp, env=env)
        try:
            wait_sock(sock)
            nanocoder_install(ctl, tmp)
            # 1. Space CRUD
            sp1 = int(run_ctl(ctl, sock, "space", "new", "alpha", "--cwd", str(tmp)))
            sp2 = int(run_ctl(ctl, sock, "space", "new", "beta", "--cwd", "/tmp"))
            ls_out = run_ctl(ctl, sock, "space", "ls")
            assert "alpha" in ls_out and "beta" in ls_out, ls_out

            # 2. side2ctl run + read + send + interrupt + register-session
            sid = int(
                run_ctl(
                    ctl,
                    sock,
                    "run",
                    "--space",
                    sp1,
                    "--cwd",
                    str(tmp),
                    "--title",
                    "Agent",
                    "--keep",
                    "--",
                    "/bin/sh",
                    "-c",
                    "echo CLI_READY; read line; echo GOT:$line; sleep 30",
                )
            )
            found_ready = False
            for _ in range(100):
                out = run_ctl(ctl, sock, "read", sid, "--lines", "10")
                if "CLI_READY" in out:
                    found_ready = True
                    break
                time.sleep(0.02)
            assert found_ready, "side2ctl read did not see CLI_READY"

            # Never inherit a permissive umask, follow an old temp symlink,
            # or include other services' credentials in installation output.
            marker = "private_fixture_do_not_log"
            previous = os.umask(0o022)
            try:
                for cmd in ("mcp-install", "hook-install"):
                    for harness in ("claude", "agy", "codex", "nanocoder"):
                        cfg = tmp / (cmd + "-" + harness)
                        args = (cmd, harness, "--config-path", cfg)
                        run_ctl(ctl, sock, *args)
                        assert cfg.stat().st_mode & 0o777 == 0o600
                        cfg.write_text(('other = "' + marker + '"\n')
                                       if (cmd, harness) == ("mcp-install", "codex")
                                       else json.dumps({"other": marker}))
                        trap = tmp / (cfg.name + ".trap")
                        trap.write_text("unchanged")
                        Path(str(cfg) + ".side2tmp").symlink_to(trap)
                        for mode in (0o600, 0o400):
                            cfg.chmod(mode)
                            assert marker not in run_ctl(ctl, sock, *args, "--dry-run")
                            assert marker not in run_ctl(ctl, sock, *args)
                            assert marker in cfg.read_text() and trap.read_text() == "unchanged"
                            assert cfg.stat().st_mode & 0o777 == mode
                        cfg.chmod(0o600)
                        cfg.write_text("{" + marker + "}")
                        if (cmd, harness) != ("mcp-install", "codex"):
                            result = subprocess.run([ctl, *args], capture_output=True, text=True)
                            assert result.returncode and marker not in result.stderr
                            assert cfg.read_text() == "{" + marker + "}"
                        cfg.unlink()
                        cfg.symlink_to(trap)
                        result = subprocess.run([ctl, *args], capture_output=True, text=True)
                        assert result.returncode and cfg.is_symlink()
                        assert trap.read_text() == "unchanged"
                        assert not list(tmp.glob(cfg.name + ".side2.*"))
            finally:
                os.umask(previous)

            codex_config = tmp / "config.toml"
            run_ctl(ctl, sock, "mcp-install", "codex", "--config-path", codex_config)
            forwarded = 'env_vars = ["XDG_RUNTIME_DIR", "SIDE2_SOCKET", "SIDE2_SESSION_ID", "SIDE2_MCP_PROFILE", "SIDE2_MCP_TOKEN_FILE"]\n'
            generated = codex_config.read_text()
            assert generated.count(forwarded) == 1
            legacy = generated.replace(forwarded, "").replace("[mcp_servers.side2]", "[mcp_servers.side2] # local")
            other = '\n[mcp_servers.other]\nenv_vars = ["OTHER"]\n'
            codex_config.write_text(legacy + other)
            for _ in range(2):
                run_ctl(ctl, sock, "mcp-install", "codex", "--config-path", codex_config)
                assert codex_config.read_text() == legacy + forwarded + other

            config = tmp / "settings.json"
            run_ctl(ctl, sock, "hook-install", "claude", "--config-path", config)
            settings = json.loads(config.read_text())
            hooks = settings["hooks"]["Notification"][0]["hooks"]
            command = hooks[0]["command"]
            hooks[0]["command"] = command.replace("--state claude-notification", "--state blocked")
            hooks.append({"type": "command", "command": "echo user"})
            config.write_text(json.dumps(settings))
            run_ctl(ctl, sock, "hook-install", "claude", "--config-path", config)
            installed = json.loads(config.read_text())["hooks"]["Notification"][0]["hooks"]
            assert [h["command"] for h in installed] == [command, "echo user"]
            hook_env = dict(env, SIDE2_SOCKET=str(sock), SIDE2_SESSION_ID=str(sid),
                            PATH=str(ctl.parent) + os.pathsep + env["PATH"])
            notifications = [("permission_prompt", "blocked"), ("idle_prompt", "idle"),
                             ("auth_success", "idle"), ("elicitation_dialog", "blocked"),
                             ("other", "blocked")]
            for kind, expected_state in notifications:
                subprocess.run(["sh", "-c", command], input=json.dumps({"notification_type": kind, "session_id": "hook-claude"}),
                               text=True, env=hook_env, check=True, timeout=3)
                assert run_ctl(ctl, sock, "wait", sid, "--timeout", 0).split()[0] == expected_state

            # The tracker rejects a hook from a different external session.
            def mismatched_hook(session):
                return run_ctl(ctl, sock, "report-agent", session, "--source", "hook",
                               "--state", "working", "--external-id", "unrelated").split()[0]

            assert mismatched_hook(sid) == "blocked"
            # Codex uses nested hooks under SessionStart/UserPromptSubmit/PermissionRequest/Stop.
            codex_hs = run_ctl(ctl, sock, "term-new", "/bin/cat")
            codex_cfg = tmp / "codex.json"
            codex_cfg.write_text(json.dumps({
                "hooks": {"SessionStart": [{"hooks": [{"type": "command", "command": "echo existing"}]}]}
            }))
            run_ctl(ctl, sock, "hook-install", "codex", "--config-path", codex_cfg)
            first_codex = codex_cfg.read_text()
            run_ctl(ctl, sock, "hook-install", "codex", "--config-path", codex_cfg)
            assert codex_cfg.read_text() == first_codex, "codex hook-install must be idempotent"
            codex_hooks = json.loads(first_codex)["hooks"]
            assert codex_hooks["SessionStart"][0]["hooks"][0]["command"] == "echo existing"
            assert set(("SessionStart", "UserPromptSubmit", "PermissionRequest", "Stop")).issubset(codex_hooks.keys())
            codex_start = codex_hooks["SessionStart"][1]["hooks"][0]["command"]
            subprocess.run(["sh", "-c", codex_start], input=json.dumps({"session_id": "codex-id"}),
                           text=True, env=dict(hook_env, SIDE2_SESSION_ID=codex_hs), check=True, timeout=3)
            assert mismatched_hook(codex_hs) == "idle"
            # Also confirm Stop hook accepts thread_id fallback.
            codex_hs2 = run_ctl(ctl, sock, "term-new", "/bin/cat")
            codex_stop = codex_hooks["Stop"][0]["hooks"][0]["command"]
            subprocess.run(["sh", "-c", codex_stop], input=json.dumps({"thread_id": "codex-thread-id"}),
                           text=True, env=dict(hook_env, SIDE2_SESSION_ID=codex_hs2), check=True, timeout=3)
            assert mismatched_hook(codex_hs2) == "idle"
            # Shared codex app-server sends hooks with the first terminal's SIDE2_SESSION_ID:
            # a hook sent to codex_hs carrying codex_hs2's external ID must reroute to codex_hs2.
            codex_submit = codex_hooks["UserPromptSubmit"][0]["hooks"][0]["command"]
            subprocess.run(["sh", "-c", codex_submit], input=json.dumps({"session_id": "codex-thread-id"}),
                           text=True, env=dict(hook_env, SIDE2_SESSION_ID=codex_hs), check=True, timeout=3)
            assert run_ctl(ctl, sock, "wait", codex_hs, "--timeout", 0).split()[0] == "idle"
            # wait --timeout 0 exits nonzero while working, then returns idle once Stop reroutes.
            assert subprocess.run([ctl, "--socket", sock, "wait", codex_hs2, "--timeout", "0"],
                                  capture_output=True, text=True).returncode != 0
            subprocess.run(["sh", "-c", codex_stop], input=json.dumps({"session_id": "codex-thread-id"}),
                           text=True, env=dict(hook_env, SIDE2_SESSION_ID=codex_hs), check=True, timeout=3)
            assert run_ctl(ctl, sock, "wait", codex_hs2, "--timeout", 0).split()[0] == "idle"
            # Real Codex UserPromptSubmit/Stop hooks also include turn_id, which upgrades the
            # request to AgentTurnReport; it must reroute to codex_hs2 too (even when the
            # apparent SIDE2_SESSION_ID terminal has no external ID yet).
            codex_unregistered = run_ctl(ctl, sock, "term-new", "/bin/cat")
            for apparent_sid, turn_id in ((codex_hs, "codex-turn-1"), (codex_unregistered, "codex-turn-2")):
                subprocess.run(["sh", "-c", codex_submit],
                               input=json.dumps({"session_id": "codex-thread-id", "turn_id": turn_id}),
                               text=True, env=dict(hook_env, SIDE2_SESSION_ID=apparent_sid),
                               check=True, timeout=3)
                assert subprocess.run([ctl, "--socket", sock, "wait", codex_hs2, "--timeout", "0"],
                                      capture_output=True, text=True).returncode != 0
                # Automatic compaction runs SessionStart again in the middle of the
                # same turn. It must not finish it, even via a shared app-server.
                subprocess.run(["sh", "-c", codex_start],
                               input=json.dumps({"session_id": "codex-thread-id", "source": "compact",
                                                 "hook_event_name": "SessionStart"}),
                               text=True, env=dict(hook_env, SIDE2_SESSION_ID=apparent_sid),
                               check=True, timeout=3)
                after_compact = subprocess.run([ctl, "--socket", sock, "wait", codex_hs2, "--timeout", "0"],
                                               capture_output=True, text=True, timeout=3)
                assert after_compact.returncode == 124, "compaction ended an active turn"
                subprocess.run(["sh", "-c", codex_stop],
                               input=json.dumps({"session_id": "codex-thread-id", "turn_id": turn_id}),
                               text=True, env=dict(hook_env, SIDE2_SESSION_ID=apparent_sid),
                               check=True, timeout=3)
                assert run_ctl(ctl, sock, "wait", codex_hs2, "--timeout", 0).split()[0] == "idle"
            assert run_ctl(ctl, sock, "wait", codex_hs, "--timeout", 0).split()[0] == "idle"

            agy_hs = run_ctl(ctl, sock, "term-new", "/bin/cat")
            agy_cfg = tmp / "agy.json"
            agy_cfg.write_text(json.dumps({
                "moshi-hook": {"enabled": True, "Stop": [{"type": "command", "command": "echo moshi"}]}
            }))
            run_ctl(ctl, sock, "hook-install", "agy", "--config-path", agy_cfg)
            first_agy = agy_cfg.read_text()
            run_ctl(ctl, sock, "hook-install", "agy", "--config-path", agy_cfg)
            assert agy_cfg.read_text() == first_agy, "agy hook-install must be idempotent"
            agy_data = json.loads(first_agy)
            assert agy_data["moshi-hook"]["Stop"][0]["command"] == "echo moshi"
            assert agy_data["side2"]["enabled"] is True
            assert set(("SessionStart", "PreInvocation", "Stop")).issubset(agy_data["side2"].keys())
            agy_stop = agy_data["side2"]["Stop"][0]["command"]
            res = subprocess.run(["sh", "-c", agy_stop], input=json.dumps({"conversationId": "agy-id"}),
                                 capture_output=True, text=True, env=dict(hook_env, SIDE2_SESSION_ID=agy_hs),
                                 check=True, timeout=3)
            assert json.loads(res.stdout) == {}, res.stdout
            assert mismatched_hook(agy_hs) == "idle"

            run_ctl(ctl, sock, "send", sid, "hello_side2\n")
            found_got = False
            for _ in range(100):
                out = run_ctl(ctl, sock, "read", sid)
                if "GOT:hello_side2" in out:
                    found_got = True
                    break
                time.sleep(0.02)
            assert found_got, "side2ctl send/read roundtrip failed"

            run_ctl(
                ctl,
                sock,
                "register-session",
                sid,
                "--harness",
                "claude",
                "--external-id",
                "ext-claude-777",
                "--cwd",
                str(tmp),
            )
            run_ctl(ctl, sock, "interrupt", sid)

            # 3. tab ls / new / close + shell add / ls / rename / close
            tid = int(run_ctl(ctl, sock, "tab", "new", "--space", sp1, "--title", "Temp", "--cwd", str(tmp), "--cmd", "/bin/sh", "-c", "sleep 30"))
            tabs_out = run_ctl(ctl, sock, "tab", "ls", "--space", sp1)
            assert "Agent" in tabs_out and "Temp" in tabs_out, tabs_out

            sh_sid = int(
                run_ctl(
                    ctl,
                    sock,
                    "shell",
                    "add",
                    "--tab",
                    tid,
                    "--name",
                    "WorkerShell",
                    "--cwd",
                    str(tmp),
                    "--cmd",
                    "/bin/sh",
                    "-c",
                    "printf 'CLI_SHELL_OK\\n'; sleep 30",
                )
            )
            sh_ls = run_ctl(ctl, sock, "shell", "ls", "--tab", tid)
            assert str(sh_sid) in sh_ls and "WorkerShell" in sh_ls and "index=1" in sh_ls, sh_ls
            run_ctl(ctl, sock, "shell", "rename", sh_sid, "RenamedWorker")
            sh_ls2 = run_ctl(ctl, sock, "shell", "ls", "--tab", tid)
            assert "RenamedWorker" in sh_ls2, sh_ls2
            run_ctl(ctl, sock, "shell", "close", sh_sid)
            sh_ls3 = run_ctl(ctl, sock, "shell", "ls", "--tab", tid)
            assert str(sh_sid) not in sh_ls3, sh_ls3

            run_ctl(ctl, sock, "tab", "close", tid)
            run_ctl(ctl, sock, "space", "rm", sp2)

            # 4. Verify side2ctl connect stdio binary frame bridge handles real Hello/Welcome
            bridge = subprocess.Popen(
                [str(ctl), "--socket", str(sock), "connect"],
                stdin=subprocess.PIPE,
                stdout=subprocess.PIPE,
            )
            try:
                # Wire format (big-endian): u32 payload_len, u16 opcode(0=Hello), u64 req_id(1), u16 version(1), u32 len("bridge"), "bridge"
                import struct
                payload = struct.pack(">HQHI", 0, 1, 1, 6) + b"bridge"
                frame = struct.pack(">I", len(payload)) + payload
                bridge.stdin.write(frame)
                bridge.stdin.flush()
                hdr = bridge.stdout.read(4)
                assert len(hdr) == 4
                (plen,) = struct.unpack(">I", hdr)
                reply = bridge.stdout.read(plen)
                opcode, req_id = struct.unpack(">HQ", reply[:10])
                assert req_id == 1 and opcode == 1, (req_id, opcode)  # Welcome = opcode 1
            finally:
                bridge.stdin.close()
                bridge.wait(timeout=5)

            # 5. SIGKILL daemon and restart: Spaces + Agent tab must survive!
            proc.send_signal(signal.SIGKILL)
            proc.wait(timeout=5)
            proc = subprocess.Popen([str(daemon), "--socket", str(sock), "--state-dir", str(state)], cwd=tmp, env=env)
            wait_sock(sock)
            ls_after = run_ctl(ctl, sock, "space", "ls")
            tabs_after = run_ctl(ctl, sock, "tab", "ls", "--space", sp1)
            assert "alpha" in ls_after and "beta" not in ls_after, ls_after
            assert "Agent" in tabs_after, tabs_after
            status_out = run_ctl(ctl, sock, "status")
            assert "spaces 1" in status_out and "tabs 1" in status_out, status_out
            print("cli_and_resume: side2ctl parity, connect bridge, and SIGKILL recovery verified")
        finally:
            if proc.poll() is None:
                proc.terminate()
                proc.wait(timeout=5)


if __name__ == "__main__":
    main(sys.argv[1])
