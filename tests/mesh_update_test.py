#!/usr/bin/env python3
"""Phase 4 Wave 2 End-to-End Multi-Daemon Integration Tests:
  Scenario 1: Signed data-only mesh config sync over mTLS 1.3
              (config sign -> publish -> mTLS sync -> local override precedence
               -> .lua/malicious rejection -> divergent parent conflict -> rollback)
  Scenario 2: Signed release gossip + mTLS 1.3 chunk-pull + inert --self-check
              + stage-only default (SIDE2_AUTO_UPDATE=stage) + SIDE2_AUTO_UPDATE=off
  Scenario 3: Security rejections (tampered binary, wrong signing key, expired
              manifest, downgraded release_seq) + audit.jsonl verification
  Scenario 4: Supervised apply (SIDE2_AUTO_UPDATE=apply / --apply) with live
              `side2d hold` PTY survival (exact same child PID & marker) +
              broken candidate auto-rollback & durable SHA-256 quarantine

Usage:
    python3 tests/mesh_update_test.py <path-to-side2d>
"""

from contextlib import closing
import hashlib
import json
import os
import re
import shutil
import signal
import socket
import stat
import subprocess
import sys
import tempfile
import time
from pathlib import Path

from ws_v2_test import UnixWsClient


def sha256_file(path: Path) -> str:
    h = hashlib.sha256()
    with path.open("rb") as f:
        for chunk in iter(lambda: f.read(65536), b""):
            h.update(chunk)
    return h.hexdigest()


def free_tcp_port() -> int:
    with socket.socket(socket.AF_INET, socket.SOCK_STREAM) as s:
        s.bind(("127.0.0.1", 0))
        return s.getsockname()[1]


def clean_env(extra=None) -> dict:
    env = {k: v for k, v in os.environ.items() if not k.startswith("SIDE2_")}
    env["SIDE2_FLEET_FILE"] = "/dev/null"
    if extra:
        env.update(extra)
    return env


def wait_for_file(path: Path, timeout: float = 8.0) -> None:
    deadline = time.monotonic() + timeout
    while time.monotonic() < deadline:
        if path.exists():
            return
        time.sleep(0.03)
    raise TimeoutError(f"timed out waiting for {path}")


def wait_for_tcp(port: int, timeout: float = 8.0) -> None:
    deadline = time.monotonic() + timeout
    while time.monotonic() < deadline:
        try:
            with socket.create_connection(("127.0.0.1", port), timeout=0.2):
                return
        except OSError:
            time.sleep(0.03)
    raise TimeoutError(f"timed out waiting for TCP 127.0.0.1:{port}")


def pid_alive(pid: int) -> bool:
    if pid <= 0:
        return False
    try:
        os.kill(pid, 0)
        return True
    except OSError:
        return False


def stop_proc(p) -> None:
    if p is None:
        return
    if p.poll() is None:
        p.terminate()
        try:
            p.wait(timeout=5)
        except subprocess.TimeoutExpired:
            p.kill()
            p.wait(timeout=5)
    for s in (p.stdout, p.stderr):
        try:
            if s:
                s.close()
        except Exception:
            pass


def stop_daemon_only(pid_file: Path) -> None:
    if not pid_file.exists():
        return
    try:
        pid = int(pid_file.read_text(encoding="utf-8").strip())
    except Exception:
        return
    if not pid_alive(pid):
        return
    try:
        os.kill(pid, signal.SIGTERM)
    except OSError:
        return
    deadline = time.monotonic() + 3.0
    while time.monotonic() < deadline and pid_alive(pid):
        time.sleep(0.05)
    if pid_alive(pid):
        try:
            os.kill(pid, signal.SIGKILL)
        except OSError:
            pass


def run_ctl(ctl_bin: Path, sock: Path | None, args, env: dict, stdin_text=None, check: bool = True):
    cmd = [str(ctl_bin)]
    if sock is not None:
        cmd.extend(["--socket", str(sock)])
    cmd.extend(str(a) for a in args)
    res = subprocess.run(
        cmd,
        input=stdin_text if stdin_text is not None else None,
        stdout=subprocess.PIPE,
        stderr=subprocess.PIPE,
        text=True,
        env=env,
        timeout=45,
    )
    if check and res.returncode != 0:
        raise AssertionError(
            f"side2ctl failed ({res.returncode}): {cmd}\n"
            f"stdout={res.stdout}\nstderr={res.stderr}"
        )
    return res


def get_daemon_id(ctl_bin: Path, sock: Path, env: dict) -> int:
    res = run_ctl(ctl_bin, sock, ["status"], env)
    m = re.search(r"daemon\s+(\d+)", res.stdout)
    assert m, f"unexpected status output: {res.stdout!r}"
    return int(m.group(1))


def wait_for_daemon_ready(ctl_bin: Path, sock: Path, env: dict, timeout: float = 10.0) -> int:
    deadline = time.monotonic() + timeout
    last_err = ""
    while time.monotonic() < deadline:
        if sock.exists() and (sock.parent / "ws.sock").exists():
            res = run_ctl(ctl_bin, sock, ["status"], env, check=False)
            if res.returncode == 0:
                m = re.search(r"daemon\s+(\d+)", res.stdout)
                if m:
                    return int(m.group(1))
            last_err = res.stderr.strip()
        time.sleep(0.05)
    raise TimeoutError(f"daemon at {sock} did not become ready: {last_err}")


def wait_for_screen_text(ctl_bin: Path, sock: Path, sid: int, needle: str, env: dict, timeout: float = 8.0) -> str:
    deadline = time.monotonic() + timeout
    last_text = ""
    while time.monotonic() < deadline:
        res = run_ctl(ctl_bin, sock, ["read", str(sid), "--lines", "120"], env, check=False)
        if res.returncode == 0:
            last_text = res.stdout
            if needle in last_text:
                return last_text
        time.sleep(0.05)
    raise AssertionError(f"timed out waiting for {needle!r} in session {sid}; screen:\n{last_text}")


def make_distinct_binary(src: Path, dst: Path, tag: bytes) -> str:
    shutil.copy2(src, dst)
    with dst.open("ab") as f:
        f.write(b"\n#side2-mesh-update-test-" + tag + b"\n")
    dst.chmod(dst.stat().st_mode | stat.S_IXUSR | stat.S_IXGRP | stat.S_IXOTH)
    return sha256_file(dst)


def write_executable(path: Path, body: str) -> str:
    path.write_text(body, encoding="utf-8")
    path.chmod(0o755)
    return sha256_file(path)


def read_audit_entries(state_dir: Path) -> list[dict]:
    p = state_dir / "audit.jsonl"
    if not p.exists():
        return []
    out = []
    for line in p.read_text(encoding="utf-8").splitlines():
        line = line.strip()
        if line:
            out.append(json.loads(line))
    return out


def start_daemon(side2d: Path, sock: Path, state_dir: Path, extra_args, env: dict):
    cmd = [
        str(side2d),
        "--socket", str(sock),
        "--state-dir", str(state_dir),
        "--no-holders",
    ] + [str(a) for a in extra_args]
    p = subprocess.Popen(
        cmd,
        stdout=subprocess.PIPE,
        stderr=subprocess.PIPE,
        env=env,
    )
    wait_for_file(sock, timeout=8.0)
    wait_for_file(sock.parent / "ws.sock", timeout=8.0)
    return p


def write_supervisor_b(
    script_path: Path,
    release_root: Path,
    sock: Path,
    state_dir: Path,
    mesh_port: int,
    pid_file: Path,
    log_file: Path,
    env_exports: dict,
):
    export_lines = "\n".join(
        f'export {k}="{v}"' for k, v in env_exports.items()
    )
    script = f"""#!/usr/bin/env bash
set -euo pipefail
PID_FILE="{pid_file}"
LOG_FILE="{log_file}"
BIN="{release_root}/current/side2d"
SOCK="{sock}"
STATE="{state_dir}"

if [ -f "$PID_FILE" ]; then
  OLD_PID="$(cat "$PID_FILE" 2>/dev/null || true)"
  if [ -n "$OLD_PID" ] && kill -0 "$OLD_PID" 2>/dev/null; then
    kill -TERM "$OLD_PID" 2>/dev/null || true
    for _ in $(seq 1 40); do
      kill -0 "$OLD_PID" 2>/dev/null || break
      sleep 0.05
    done
    if kill -0 "$OLD_PID" 2>/dev/null; then
      kill -KILL "$OLD_PID" 2>/dev/null || true
      sleep 0.05
    fi
  fi
fi

if [ ! -x "$BIN" ]; then
  echo "supervisor: missing executable $BIN" >> "$LOG_FILE"
  exit 1
fi

{export_lines}
"$BIN" --socket "$SOCK" --state-dir "$STATE" --holders --mesh-listen "127.0.0.1:{mesh_port}" </dev/null >>"$LOG_FILE" 2>&1 &
NEW_PID=$!
echo "$NEW_PID" > "$PID_FILE"
exit 0
"""
    write_executable(script_path, script)


def main() -> int:
    if len(sys.argv) < 2:
        print(f"Usage: {sys.argv[0]} <path-to-side2d>", file=sys.stderr)
        return 2

    side2d_bin = Path(sys.argv[1]).resolve()
    ctl_bin = side2d_bin.parent / "side2ctl"
    if not ctl_bin.exists():
        ctl_bin = side2d_bin
    assert side2d_bin.is_file() and os.access(side2d_bin, os.X_OK), f"missing side2d: {side2d_bin}"

    # Keep AF_UNIX socket paths well under Linux's 108-byte sun_path limit even
    # when build wrappers set a long worktree-local TMPDIR.
    tmp = Path(tempfile.mkdtemp(prefix="s2mu_", dir="/tmp"))
    proc_a = None
    proc_b = None
    proc_off = None
    sup_pid_file = tmp / "daemon_b_sup.pid"
    shell_pid = -1
    holder_pids = []

    try:
        # Layout for Daemon A (publisher) and Daemon B (receiver)
        keys_dir = tmp / "keys"
        run_a = tmp / "run_a"
        state_a = tmp / "state_a"
        cfg_a = tmp / "cfg_a"
        home_a = tmp / "home_a"

        run_b = tmp / "run_b"
        state_b = tmp / "state_b"
        cfg_b = tmp / "cfg_b"
        home_b = tmp / "home_b"
        rel_root_b = tmp / "release_root_b"

        for d in (
            keys_dir, run_a, state_a, cfg_a, home_a,
            run_b, state_b, cfg_b, home_b, rel_root_b,
            cfg_a / "side2", cfg_b / "side2",
        ):
            d.mkdir(mode=0o700, parents=True, exist_ok=True)

        # ------------------------------------------------------------------
        # Pre-check: Unified binary `--self-check` & `updater status` dispatch
        # ------------------------------------------------------------------
        sc_res = subprocess.run(
            [str(side2d_bin), "--self-check", "--checkpoint", str(state_b)],
            capture_output=True, text=True, timeout=10, env=clean_env(),
        )
        assert sc_res.returncode == 0, f"--self-check failed: {sc_res.stdout} {sc_res.stderr}"
        sc_json = json.loads(sc_res.stdout)
        assert sc_json.get("ok") is True and sc_json.get("checkpoint_inspected") is True, sc_json

        upd_st = subprocess.run(
            [str(side2d_bin), "updater", "status", "--release-root", str(rel_root_b), "--state-dir", str(state_b)],
            capture_output=True, text=True, timeout=10, env=clean_env(),
        )
        assert upd_st.returncode == 0, f"updater status failed: {upd_st.stdout} {upd_st.stderr}"
        assert json.loads(upd_st.stdout).get("ok") is True

        # Generate offline operator release keypair & config keypair via side2ctl!
        rel_priv = keys_dir / "operator_release.key"
        rel_pub = keys_dir / "trusted_release_keys.pub"
        cfg_priv = keys_dir / "operator_config.key"
        cfg_pub = keys_dir / "trusted_config_keys.pub"
        rogue_priv = keys_dir / "rogue.key"
        rogue_pub = keys_dir / "rogue.pub"

        offline_env = clean_env({"HOME": str(home_a)})
        kp_rel = json.loads(run_ctl(
            ctl_bin, None,
            ["release", "keygen", "--out-key", rel_priv, "--out-pub", rel_pub, "--key-id", "op-rel-1", "--json"],
            offline_env,
        ).stdout)
        assert kp_rel["key_id"] == "op-rel-1" and len(kp_rel["fingerprint"]) == 64, kp_rel

        kp_cfg = json.loads(run_ctl(
            ctl_bin, None,
            ["release", "keygen", "--out-key", cfg_priv, "--out-pub", cfg_pub, "--key-id", "op-cfg-1", "--json"],
            offline_env,
        ).stdout)
        assert kp_cfg["key_id"] == "op-cfg-1", kp_cfg

        run_ctl(
            ctl_bin, None,
            ["release", "keygen", "--out-key", rogue_priv, "--out-pub", rogue_pub, "--key-id", "op-rogue", "--json"],
            offline_env,
        )

        # Configure local_overrides.json on Daemon B to verify local override precedence
        (cfg_b / "side2" / "local_overrides.json").write_text(
            json.dumps({"ui_defaults": {"theme": "local-obsidian"}}, indent=2) + "\n",
            encoding="utf-8",
        )

        port_a = free_tcp_port()
        port_b = free_tcp_port()
        sock_a = run_a / "side2d.sock"
        sock_b = run_b / "side2d.sock"

        env_a = clean_env({
            "HOME": str(home_a),
            "XDG_RUNTIME_DIR": str(run_a),
            "XDG_CONFIG_HOME": str(cfg_a),
            "SIDE2_TRUSTED_RELEASE_KEYS": str(rel_pub),
            "SIDE2_TRUSTED_CONFIG_KEYS": str(cfg_pub),
            "SIDE2_AUTO_UPDATE": "stage",
        })
        env_b = clean_env({
            "HOME": str(home_b),
            "XDG_RUNTIME_DIR": str(run_b),
            "XDG_CONFIG_HOME": str(cfg_b),
            "SIDE2_TRUSTED_RELEASE_KEYS": str(rel_pub),
            "SIDE2_TRUSTED_CONFIG_KEYS": str(cfg_pub),
            "SIDE2_RELEASE_ROOT": str(rel_root_b),
            # Intentionally omit SIDE2_AUTO_UPDATE here to prove default is `stage`!
        })

        proc_a = start_daemon(side2d_bin, sock_a, state_a, ["--mesh-listen", f"127.0.0.1:{port_a}"], env_a)
        proc_b = start_daemon(side2d_bin, sock_b, state_b, ["--mesh-listen", f"127.0.0.1:{port_b}"], env_b)
        wait_for_tcp(port_a)
        wait_for_tcp(port_b)

        # Pair Daemon A <-> Daemon B over mTLS 1.3 via mesh invite + mesh join!
        inv = json.loads(run_ctl(
            ctl_bin, sock_a,
            ["mesh", "invite", "--label", "daemon-b", "--addr", f"127.0.0.1:{port_a}", "--json"],
            env_a,
        ).stdout)
        joined = json.loads(run_ctl(
            ctl_bin, sock_b,
            ["mesh", "join", "--label", "daemon-b", "--json"],
            env_b,
            stdin_text=inv["uri"] + "\n",
        ).stdout)
        fp_a = joined["fingerprint"]
        assert fp_a == inv["fingerprint"], (joined, inv)

        # Verify mTLS ping succeeds between paired daemons
        pong = json.loads(run_ctl(
            ctl_bin, sock_b,
            ["mesh", "ping", "--addr", f"127.0.0.1:{port_a}", "--fp", fp_a, "--json"],
            env_b,
        ).stdout)
        assert pong["ok"] is True and pong["fingerprint"] == fp_a, pong

        # ==================================================================
        # Scenario 1: Signed Data-Only Config Sync
        # ==================================================================
        cfg_rev1_data = tmp / "ui_defaults_rev1.json"
        cfg_rev1_data.write_text(
            json.dumps({"theme": "nord", "font_size": 14, "tab_bar_position": "top"}),
            encoding="utf-8",
        )
        bundle_rev1 = tmp / "ui_defaults_rev1.bundle.json"
        signed_cfg1 = json.loads(run_ctl(
            ctl_bin, None,
            [
                "config", "sign", "ui_defaults", cfg_rev1_data,
                "--key", cfg_priv, "--key-id", "op-cfg-1",
                "--rev", "1", "--publisher", "op-host",
                "--out", bundle_rev1, "--json",
            ],
            offline_env,
        ).stdout)
        sha_cfg1 = signed_cfg1["sha256"]

        # Publish rev 1 to Daemon A
        pub_cfg1 = json.loads(run_ctl(
            ctl_bin, sock_a,
            ["mesh", "config-publish", bundle_rev1, "--json"],
            env_a,
        ).stdout)
        assert pub_cfg1["applied"] is True and pub_cfg1["revision"] == 1, pub_cfg1

        # Daemon B pulls signed config from Daemon A over mTLS 1.3
        sync_cfg1 = json.loads(run_ctl(
            ctl_bin, sock_b,
            ["mesh", "config-sync", "--peer", f"127.0.0.1:{port_a}", "--fp", fp_a, "--ns", "ui_defaults", "--json"],
            env_b,
        ).stdout)
        assert sync_cfg1["applied"] is True and sync_cfg1["revision"] == 1, sync_cfg1

        # Verify config-status shows rev 1 AND local override precedence!
        st_b = json.loads(run_ctl(ctl_bin, sock_b, ["mesh", "config-status", "--json"], env_b).stdout)
        assert st_b["namespaces"]["ui_defaults"]["active"] is True
        assert st_b["namespaces"]["ui_defaults"]["revision"] == 1
        eff_ui = st_b["effective_config"]["ui_defaults"]
        assert eff_ui["data"]["theme"] == "local-obsidian", eff_ui
        assert eff_ui["origins"]["theme"] == "local_override", eff_ui
        assert eff_ui["data"]["font_size"] == 14, eff_ui
        assert eff_ui["origins"]["font_size"] == "mesh:op-host:rev1", eff_ui

        # Verify .lua / malicious config is rejected offline AND on daemon!
        malicious_data = tmp / "malicious_lua.json"
        malicious_data.write_text(
            json.dumps({"theme": "dark", "init_script": "evil/hook.lua"}),
            encoding="utf-8",
        )
        res_mal_sign = run_ctl(
            ctl_bin, None,
            [
                "config", "sign", "ui_defaults", malicious_data,
                "--key", cfg_priv, "--key-id", "op-cfg-1",
                "--rev", "2", "--parent", sha_cfg1, "--publisher", "op-host",
            ],
            offline_env,
            check=False,
        )
        assert res_mal_sign.returncode != 0, "signing .lua config should fail!"

        # Also craft a raw malicious bundle JSON and submit directly to Daemon A -> must reject!
        forged_bundle = json.loads(bundle_rev1.read_text(encoding="utf-8"))
        forged_bundle["revision"] = 2
        forged_bundle["parent_sha256"] = sha_cfg1
        forged_bundle["data"]["init_script"] = "init.lua"
        forged_path = tmp / "forged_lua.bundle.json"
        forged_path.write_text(json.dumps(forged_bundle), encoding="utf-8")
        res_mal_pub = run_ctl(
            ctl_bin, sock_a,
            ["mesh", "config-publish", forged_path, "--json"],
            env_a,
            check=False,
        )
        assert res_mal_pub.returncode != 0, f"malicious .lua bundle was not rejected: {res_mal_pub.stdout}"

        # Publish valid rev 2 on Daemon A and sync to Daemon B
        cfg_rev2_data = tmp / "ui_defaults_rev2.json"
        cfg_rev2_data.write_text(
            json.dumps({"theme": "solarized", "font_size": 16, "tab_bar_position": "bottom"}),
            encoding="utf-8",
        )
        bundle_rev2 = tmp / "ui_defaults_rev2.bundle.json"
        signed_cfg2 = json.loads(run_ctl(
            ctl_bin, None,
            [
                "config", "sign", "ui_defaults", cfg_rev2_data,
                "--key", cfg_priv, "--key-id", "op-cfg-1",
                "--rev", "2", "--parent", sha_cfg1, "--publisher", "op-host",
                "--out", bundle_rev2, "--json",
            ],
            offline_env,
        ).stdout)
        sha_cfg2 = signed_cfg2["sha256"]
        run_ctl(ctl_bin, sock_a, ["mesh", "config-publish", bundle_rev2, "--json"], env_a)
        sync_cfg2 = json.loads(run_ctl(
            ctl_bin, sock_b,
            ["mesh", "config-sync", "--peer", f"127.0.0.1:{port_a}", "--fp", fp_a, "--ns", "ui_defaults", "--json"],
            env_b,
        ).stdout)
        assert sync_cfg2["applied"] is True and sync_cfg2["revision"] == 2, sync_cfg2

        # Divergent parent conflict (rev 3 referencing sha_cfg1 instead of sha_cfg2!)
        cfg_rev3_div = tmp / "ui_defaults_rev3_div.json"
        cfg_rev3_div.write_text(
            json.dumps({"theme": "gruvbox", "font_size": 18, "tab_bar_position": "top"}),
            encoding="utf-8",
        )
        bundle_rev3_div = tmp / "ui_defaults_rev3_div.bundle.json"
        run_ctl(
            ctl_bin, None,
            [
                "config", "sign", "ui_defaults", cfg_rev3_div,
                "--key", cfg_priv, "--key-id", "op-cfg-1",
                "--rev", "3", "--parent", sha_cfg1, "--publisher", "divergent-op",
                "--out", bundle_rev3_div, "--json",
            ],
            offline_env,
        )
        conflict_res = json.loads(run_ctl(
            ctl_bin, sock_b,
            ["mesh", "config-publish", bundle_rev3_div, "--json"],
            env_b,
        ).stdout)
        assert conflict_res["applied"] is False and conflict_res["status"] == "conflict", conflict_res
        assert "conflict" in conflict_res and len(conflict_res["conflict"]["diff_keys"]) >= 1, conflict_res

        st_b_conf = json.loads(run_ctl(ctl_bin, sock_b, ["mesh", "config-status", "--json"], env_b).stdout)
        assert len(st_b_conf["conflicts"]) == 1 and st_b_conf["namespaces"]["ui_defaults"]["revision"] == 2, st_b_conf

        # Config rollback restores rev 1 and clears conflict!
        rb_res = json.loads(run_ctl(
            ctl_bin, sock_b,
            ["mesh", "config-rollback", "ui_defaults", "--json"],
            env_b,
        ).stdout)
        assert rb_res["rolled_back"] is True and rb_res["revision"] == 1, rb_res
        st_b_rb = json.loads(run_ctl(ctl_bin, sock_b, ["mesh", "config-status", "--json"], env_b).stdout)
        assert st_b_rb["namespaces"]["ui_defaults"]["revision"] == 1
        assert len(st_b_rb["conflicts"]) == 0

        # A still serves rev 2. The next sync must not undo the rollback.
        resync = run_ctl(
            ctl_bin, sock_b,
            ["mesh", "config-sync", "--peer", f"127.0.0.1:{port_a}", "--fp", fp_a, "--ns", "ui_defaults", "--json"],
            env_b,
            check=False,
        )
        resync_out = json.loads(resync.stdout) if resync.stdout.strip() else {}
        assert resync_out.get("applied") is not True, resync_out
        st_b_after = json.loads(run_ctl(ctl_bin, sock_b, ["mesh", "config-status", "--json"], env_b).stdout)
        assert st_b_after["namespaces"]["ui_defaults"]["revision"] == 1, st_b_after
        assert st_b_after["namespaces"]["ui_defaults"]["sha256"] == sha_cfg1, st_b_after

        # It survives a restart of the store: the record is on disk.
        rolled = json.loads((state_b / "mesh_config" / "ui_defaults.rolled_back.json").read_text())
        assert rolled["sha256"] == [sha_cfg2], rolled
        print("Scenario 1 PASS: signed data-only config sync, override precedence, .lua reject, conflict & rollback")

        # ==================================================================
        # Scenario 2: Signed Release Gossip + Pull + Inert --self-check + Stage-Only Default
        # ==================================================================
        # Hold the signed canary's self-check at a deterministic barrier.
        # Only disposable peers, homes and signing keys are used in this test.
        canary, manifest = tmp / "delayed", tmp / "delayed.json"
        marker, release = home_b / "checking", home_b / "continue"
        digest = write_executable(canary, """#!/bin/sh
echo $$ > "$HOME/checking"
while [ ! -f "$HOME/continue" ]; do sleep .03; done
if [ -f "$HOME/fail" ]; then exit 13; fi
echo '{"ok":true}'
""")
        run_ctl(ctl_bin, None, [
            "release", "sign", canary, "--key", rel_priv, "--key-id", "op-rel-1",
            "--version", "0.4.0-delayed", "--seq", "1", "--channel", "canary",
            "--ttl", "7d", "--out", manifest, "--json"], offline_env)
        run_ctl(ctl_bin, sock_a, ["mesh", "publish-release", canary, manifest, "--json"], env_a)

        for trial in ("disconnect", "new_keys", "check_failure"):
            with closing(UnixWsClient(str(run_b / "ws.sock"))) as owner, \
                    closing(UnixWsClient(str(run_b / "ws.sock"))) as control:
                for c in (owner, control):
                    assert c.recv_json()["type"] == "welcome"
                marker.unlink(missing_ok=True)
                release.unlink(missing_ok=True)
                request = dict(type="mesh.sync_release", id="hold", channel="canary")
                owner.send_frame(1, json.dumps(request).encode())
                wait_for_file(marker, timeout=3)
                pid = int(marker.read_text())
                assert control.call("ping", timeout=1)["ok"]
                if trial == "disconnect":
                    owner.close()
                    deadline = time.monotonic() + 2
                    while pid_alive(pid):
                        assert time.monotonic() < deadline, "check outlived owner"
                        time.sleep(.02)
                    # The previous worker may still be returning its result.
                    while "busy" in control.call("mesh.ping", {"addr": "bad", "fingerprint": "bad"})["error"]["message"]:
                        assert time.monotonic() < deadline
                        time.sleep(.02)
                else:
                    before = rel_pub.read_bytes()
                    try:
                        if trial == "new_keys":
                            rel_pub.write_bytes(rogue_pub.read_bytes())
                        else:
                            (home_b / "fail").touch()
                        release.touch()
                        answer = owner.recv_json(timeout=2)
                        assert answer["id"] == "hold" and not answer["ok"], answer
                        reason = answer["error"]["message"]
                        assert ("verification" if trial == "new_keys" else "exited 13") in reason, reason
                    finally:
                        rel_pub.write_bytes(before)
                trust = control.call("mesh.update_status")["payload"]["trust_status"]
                assert "canary" not in trust["highest_accepted_seq"], trust
                assert (digest in trust["quarantined"]) == (trial == "check_failure"), trust
        print("Delayed canary PASS: disconnect, signing key change and failed self-check")

        cand_seq1 = tmp / "cand_seq1_side2d"
        sha_seq1 = make_distinct_binary(side2d_bin, cand_seq1, b"seq1")
        man_seq1 = tmp / "cand_seq1.manifest.json"
        signed_rel1 = json.loads(run_ctl(
            ctl_bin, None,
            [
                "release", "sign", cand_seq1,
                "--key", rel_priv, "--key-id", "op-rel-1",
                "--version", "0.4.1-seq1", "--seq", "1",
                "--channel", "stable", "--ttl", "7d",
                "--out", man_seq1, "--json",
            ],
            offline_env,
        ).stdout)
        assert signed_rel1["sha256"] == sha_seq1 and signed_rel1["release_seq"] == 1

        # Verify offline release verify works without daemon
        ver_rel1 = json.loads(run_ctl(
            ctl_bin, None,
            ["release", "verify", cand_seq1, man_seq1, "--trusted-keys", rel_pub, "--json"],
            offline_env,
        ).stdout)
        assert ver_rel1["ok"] is True and ver_rel1["sha256"] == sha_seq1, ver_rel1

        # Publish seq=1 to Daemon A
        pub_rel1 = json.loads(run_ctl(
            ctl_bin, sock_a,
            ["mesh", "publish-release", cand_seq1, man_seq1, "--json"],
            env_a,
        ).stdout)
        assert pub_rel1["ok"] is True and pub_rel1["manifest"]["release_seq"] == 1, pub_rel1

        # Record Daemon B's DaemonId before sync (must NOT restart in default stage mode!)
        daemon_id_b_before = get_daemon_id(ctl_bin, sock_b, env_b)

        # Daemon B (default SIDE2_AUTO_UPDATE=stage) pulls chunks over mTLS 1.3 & runs --self-check
        sync_rel1 = json.loads(run_ctl(
            ctl_bin, sock_b,
            ["mesh", "sync-release", "--json"],
            env_b,
        ).stdout)
        assert sync_rel1["status"] == "staged", sync_rel1
        assert sync_rel1["auto_update_mode"] == "stage", sync_rel1
        assert sync_rel1["updater_spawned"] is False, sync_rel1
        assert sync_rel1["manifest"]["release_seq"] == 1, sync_rel1
        assert sync_rel1["manifest"]["sha256"] == sha_seq1, sync_rel1
        assert sync_rel1["self_check"]["ok"] is True, sync_rel1

        # Verify Daemon B did NOT restart!
        assert get_daemon_id(ctl_bin, sock_b, env_b) == daemon_id_b_before

        # Verify update-status on Daemon B
        upd_status_b = json.loads(run_ctl(
            ctl_bin, sock_b, ["mesh", "update-status", "--json"], env_b
        ).stdout)
        assert upd_status_b["auto_update_mode"] == "stage", upd_status_b
        assert upd_status_b["staged_latest"]["manifest"]["release_seq"] == 1, upd_status_b
        assert upd_status_b["staged_latest"]["manifest"]["sha256"] == sha_seq1, upd_status_b
        assert upd_status_b["trust_status"]["highest_accepted_seq"]["stable"] == 1, upd_status_b

        # Verify SIDE2_AUTO_UPDATE=off refuses sync cleanly
        run_off = tmp / "run_off"
        state_off = tmp / "state_off"
        run_off.mkdir(mode=0o700)
        state_off.mkdir(mode=0o700)
        sock_off = run_off / "side2d.sock"
        env_off = clean_env({
            "HOME": str(home_b),
            "XDG_RUNTIME_DIR": str(run_off),
            "XDG_CONFIG_HOME": str(cfg_b),
            "SIDE2_AUTO_UPDATE": "off",
            "SIDE2_TRUSTED_RELEASE_KEYS": str(rel_pub),
        })
        proc_off = start_daemon(side2d_bin, sock_off, state_off, [], env_off)
        sync_off = json.loads(run_ctl(
            ctl_bin, sock_off, ["mesh", "sync-release", "--json"], env_off
        ).stdout)
        assert sync_off["status"] == "auto_update_off", sync_off
        stop_proc(proc_off)
        proc_off = None
        print("Scenario 2 PASS: signed release gossip, mTLS chunk-pull, inert --self-check, stage-only default & off mode")

        # ==================================================================
        # Scenario 3: Security Rejections + audit.jsonl
        # ==================================================================
        # 3a. Tampered binary
        tampered_bin = tmp / "cand_tampered"
        shutil.copy2(cand_seq1, tampered_bin)
        with tampered_bin.open("ab") as f:
            f.write(b"TAMPERED!")
        res_tamp_ver = run_ctl(
            ctl_bin, None,
            ["release", "verify", tampered_bin, man_seq1, "--trusted-keys", rel_pub, "--json"],
            offline_env, check=False,
        )
        assert res_tamp_ver.returncode != 0, "tampered binary passed offline verify!"
        res_tamp_pub = run_ctl(
            ctl_bin, sock_a,
            ["mesh", "publish-release", tampered_bin, man_seq1, "--json"],
            env_a, check=False,
        )
        assert res_tamp_pub.returncode != 0, "tampered binary accepted by publish-release!"

        # 3b. Wrong signing key
        man_rogue = tmp / "cand_rogue.manifest.json"
        run_ctl(
            ctl_bin, None,
            [
                "release", "sign", cand_seq1,
                "--key", rogue_priv, "--key-id", "op-rogue",
                "--version", "0.4.99-rogue", "--seq", "99",
                "--out", man_rogue, "--json",
            ],
            offline_env,
        )
        res_rogue_pub = run_ctl(
            ctl_bin, sock_a,
            ["mesh", "publish-release", cand_seq1, man_rogue, "--json"],
            env_a, check=False,
        )
        assert res_rogue_pub.returncode != 0, "rogue-key release accepted!"

        # 3c. Expired manifest
        man_expired = tmp / "cand_expired.manifest.json"
        run_ctl(
            ctl_bin, None,
            [
                "release", "sign", cand_seq1,
                "--key", rel_priv, "--key-id", "op-rel-1",
                "--version", "0.4.50-expired", "--seq", "50",
                "--issued-at-ms", "1000", "--expires-at-ms", "2000",
                "--out", man_expired, "--json",
            ],
            offline_env,
        )
        res_exp_pub = run_ctl(
            ctl_bin, sock_a,
            ["mesh", "publish-release", cand_seq1, man_expired, "--json"],
            env_a, check=False,
        )
        assert res_exp_pub.returncode != 0, "expired manifest accepted!"

        # 3d. Downgraded / non-monotonic release_seq on Daemon B (seq=1 already accepted!)
        res_downgrade = run_ctl(
            ctl_bin, sock_b,
            ["mesh", "sync-release", "--peer", f"127.0.0.1:{port_a}", "--fp", fp_a, "--json"],
            env_b, check=False,
        )
        assert res_downgrade.returncode != 0, f"downgrade/replay seq=1 accepted: {res_downgrade.stdout}"
        assert "downgrade" in res_downgrade.stderr.lower() or "release_seq" in res_downgrade.stderr.lower(), (
            res_downgrade.stderr
        )

        # Verify audit.jsonl recorded publish, sync, config ops, and security rejections!
        audit_a = read_audit_entries(state_a)
        audit_b = read_audit_entries(state_b)
        assert any(e["op"] == "mesh.publish_release" and e["decision"] == "allow" for e in audit_a), audit_a
        assert any(e["op"] == "mesh.publish_release" and e["decision"] == "deny" for e in audit_a), audit_a
        assert any(e["op"] == "mesh.config_publish" and e["decision"] == "deny" for e in audit_a), audit_a
        assert any(e["op"] == "mesh.sync_release" and e["decision"] == "allow" for e in audit_b), audit_b
        assert any(e["op"] == "mesh.sync_release" and e["decision"] == "deny" for e in audit_b), audit_b
        assert any(e["op"] == "mesh.config_rollback" and e["decision"] == "allow" for e in audit_b), audit_b

        # B was paired with the default scopes, which do not include config.
        # Its config pulls were served all the same (asserted above), and A
        # reported each kind of request once, as an allowed security event.
        security_a = [
            json.loads(line)
            for line in (state_a / "security.jsonl").read_text(encoding="utf-8").splitlines()
            if line.strip()
        ]
        gaps = [e for e in security_a if e["op"] == "mesh.scope_observed"]
        assert gaps and all(e["decision"] == "allow" for e in gaps), security_a
        gap_targets = [e["target"] for e in gaps]
        assert any(t.endswith(" config.latest") for t in gap_targets), gap_targets
        assert len(gap_targets) == len(set(gap_targets)), gap_targets
        assert not any("release." in t for t in gap_targets), gap_targets
        print("Scenario 3 PASS: tampered binary, wrong key, expired manifest & release_seq downgrade rejected & audited")

        # ==================================================================
        # Scenario 4: Supervised Apply + Live `side2d hold` PTY Survival +
        #             Bad-Candidate Rollback & Quarantine
        # ==================================================================
        # Stop unsup Daemon B and relaunch Daemon B under KillMode=process-style supervisor with --holders!
        stop_proc(proc_b)
        proc_b = None

        rel_init_dir = rel_root_b / "releases" / "rel-init"
        rel_init_dir.mkdir(parents=True, exist_ok=True)
        sha_init = make_distinct_binary(side2d_bin, rel_init_dir / "side2d", b"b-init")
        (rel_init_dir / "sha256").write_text(f"{sha_init}  side2d\n", encoding="utf-8")
        os.symlink("releases/rel-init", rel_root_b / "current")

        sup_script = tmp / "supervisor_b.sh"
        sup_log = tmp / "supervisor_b.log"
        sup_env_exports = {
            "HOME": str(home_b),
            "XDG_RUNTIME_DIR": str(run_b),
            "XDG_CONFIG_HOME": str(cfg_b),
            "SIDE2_FLEET_FILE": "/dev/null",
            "SIDE2_TRUSTED_RELEASE_KEYS": str(rel_pub),
            "SIDE2_TRUSTED_CONFIG_KEYS": str(cfg_pub),
            "SIDE2_RELEASE_ROOT": str(rel_root_b),
            "SIDE2_AUTO_UPDATE": "apply",
            "SIDE2_UPDATER_RESTART_CMD": str(sup_script),
            "SIDE2_UPDATER_CRASH_DETECT_MS": "1500",
            "SIDE2_UPDATER_READY_TIMEOUT_MS": "10000",
            "SIDE2_UPDATER_STABILITY_MS": "300",
        }
        write_supervisor_b(
            sup_script, rel_root_b, sock_b, state_b, port_b, sup_pid_file, sup_log, sup_env_exports
        )
        env_b_sup = clean_env(sup_env_exports)

        rc_sup = subprocess.run([str(sup_script)], env=env_b_sup, capture_output=True, text=True, timeout=10)
        assert rc_sup.returncode == 0, f"supervisor start failed: {rc_sup.stderr}"
        daemon_id_init = wait_for_daemon_ready(ctl_bin, sock_b, env_b_sup)
        wait_for_tcp(port_b)

        # Spawn LIVE `side2d hold` shell PTY on Daemon B!
        shell_pid_file = tmp / "live_shell.pid"
        shell_cmd = (
            f'echo $$ > "{shell_pid_file}"; '
            f'export LIVE_MESH_TOKEN=HOLD_OK_77; '
            f'echo MESH_UPDATE_LIVE_MARKER; '
            f'while IFS= read -r line; do eval "$line"; done'
        )
        sid = int(run_ctl(ctl_bin, sock_b, ["term-new", "/bin/sh", "-c", shell_cmd], env_b_sup).stdout.strip())
        assert sid > 0
        wait_for_file(shell_pid_file, timeout=6.0)
        shell_pid = int(shell_pid_file.read_text(encoding="utf-8").strip())
        assert pid_alive(shell_pid)
        wait_for_screen_text(ctl_bin, sock_b, sid, "MESH_UPDATE_LIVE_MARKER", env_b_sup)

        # Track holder PID for teardown hygiene
        try:
            for line in Path(f"/proc/{shell_pid}/status").read_text(encoding="utf-8").splitlines():
                if line.startswith("PPid:"):
                    ppid = int(line.split(":", 1)[1].strip())
                    if ppid > 1:
                        holder_pids.append(ppid)
        except Exception:
            pass
        for pf in (state_b / "holders").glob("*.pid"):
            try:
                holder_pids.append(int(pf.read_text().strip()))
            except Exception:
                pass

        # --- 4a. Publish validly signed seq=2 on Daemon A, apply on Daemon B ---
        cand_seq2 = tmp / "cand_seq2_side2d"
        sha_seq2 = make_distinct_binary(side2d_bin, cand_seq2, b"seq2")
        assert sha_seq2 != sha_init and sha_seq2 != sha_seq1
        man_seq2 = tmp / "cand_seq2.manifest.json"
        run_ctl(
            ctl_bin, None,
            [
                "release", "sign", cand_seq2,
                "--key", rel_priv, "--key-id", "op-rel-1",
                "--version", "0.4.2-seq2", "--seq", "2",
                "--out", man_seq2, "--json",
            ],
            offline_env,
        )
        run_ctl(ctl_bin, sock_a, ["mesh", "publish-release", cand_seq2, man_seq2, "--json"], env_a)

        sync_seq2 = json.loads(run_ctl(
            ctl_bin, sock_b,
            ["mesh", "sync-release", "--json"],
            env_b_sup,
        ).stdout)
        assert sync_seq2["status"] == "applying" and sync_seq2["updater_spawned"] is True, sync_seq2
        assert sync_seq2["manifest"]["release_seq"] == 2, sync_seq2

        # Wait for detached updater apply to commit seq=2 and restart Daemon B!
        pending_tx_path = rel_root_b / "pending_tx.json"
        deadline = time.monotonic() + 20.0
        tx_data = None
        while time.monotonic() < deadline:
            if pending_tx_path.exists():
                try:
                    tx_data = json.loads(pending_tx_path.read_text(encoding="utf-8"))
                    if tx_data.get("candidate_sha256") == sha_seq2 and tx_data.get("state") == "committed":
                        break
                except Exception:
                    pass
            time.sleep(0.1)
        assert tx_data and tx_data.get("state") == "committed", (
            f"seq=2 did not commit: tx={tx_data}\n"
            f"updater.log={ (rel_root_b / 'updater.log').read_text() if (rel_root_b / 'updater.log').exists() else '' }\n"
            f"sup.log={ sup_log.read_text() if sup_log.exists() else '' }"
        )

        daemon_id_seq2 = wait_for_daemon_ready(ctl_bin, sock_b, env_b_sup)
        assert daemon_id_seq2 != daemon_id_init, "DaemonId did not change after seq=2 upgrade!"
        cur_link_seq2 = os.readlink(rel_root_b / "current")
        assert sha_seq2[:12] in cur_link_seq2, f"unexpected current symlink: {cur_link_seq2}"

        upd_st_seq2 = json.loads(run_ctl(ctl_bin, sock_b, ["mesh", "update-status", "--json"], env_b_sup).stdout)
        assert upd_st_seq2["current_sha256"] == sha_seq2, upd_st_seq2

        # Live holder MUST survive with exact same child PID, marker, and live input!
        assert pid_alive(shell_pid), "Live shell child died during seq=2 upgrade!"
        wait_for_screen_text(ctl_bin, sock_b, sid, "MESH_UPDATE_LIVE_MARKER", env_b_sup)
        run_ctl(ctl_bin, sock_b, ["send", str(sid), "echo SEQ2_LIVE_$LIVE_MESH_TOKEN\n"], env_b_sup)
        wait_for_screen_text(ctl_bin, sock_b, sid, "SEQ2_LIVE_HOLD_OK_77", env_b_sup)
        print("Scenario 4a PASS: supervised apply upgraded to seq=2 with live PTY & holder survival")

        # --- 4b. Publish validly signed BROKEN candidate (seq=3, exits 1 on startup) ---
        cand_seq3_broken = tmp / "cand_seq3_broken"
        sha_seq3 = write_executable(
            cand_seq3_broken,
            '#!/bin/sh\n'
            'if [ "${1:-}" = "--self-check" ] || [ "${1:-}" = "self-check" ]; then\n'
            '  echo \'{"ok":true,"version":"0.4.3-broken"}\'\n'
            '  exit 0\n'
            'fi\n'
            'exit 1\n',
        )
        man_seq3 = tmp / "cand_seq3.manifest.json"
        run_ctl(
            ctl_bin, None,
            [
                "release", "sign", cand_seq3_broken,
                "--key", rel_priv, "--key-id", "op-rel-1",
                "--version", "0.4.3-broken", "--seq", "3",
                "--out", man_seq3, "--json",
            ],
            offline_env,
        )
        run_ctl(ctl_bin, sock_a, ["mesh", "publish-release", cand_seq3_broken, man_seq3, "--json"], env_a)

        sync_seq3 = json.loads(run_ctl(
            ctl_bin, sock_b,
            ["mesh", "sync-release", "--apply", "--json"],
            env_b_sup,
        ).stdout)
        assert sync_seq3["status"] == "applying" and sync_seq3["updater_spawned"] is True, sync_seq3
        assert sync_seq3["manifest"]["release_seq"] == 3, sync_seq3

        # Wait for detached updater apply to detect crash, roll back to seq=2, and quarantine seq=3!
        deadline = time.monotonic() + 25.0
        tx_rb = None
        while time.monotonic() < deadline:
            if pending_tx_path.exists():
                try:
                    tx_rb = json.loads(pending_tx_path.read_text(encoding="utf-8"))
                    if tx_rb.get("candidate_sha256") == sha_seq3 and tx_rb.get("state") == "rolled_back":
                        break
                except Exception:
                    pass
            time.sleep(0.1)
        assert tx_rb and tx_rb.get("state") == "rolled_back", (
            f"seq=3 did not roll back: tx={tx_rb}\n"
            f"updater.log={ (rel_root_b / 'updater.log').read_text() if (rel_root_b / 'updater.log').exists() else '' }\n"
            f"sup.log={ sup_log.read_text() if sup_log.exists() else '' }"
        )

        # Verify rolled back to seq=2!
        wait_for_daemon_ready(ctl_bin, sock_b, env_b_sup)
        assert os.readlink(rel_root_b / "current") == cur_link_seq2, (
            f"expected rollback to {cur_link_seq2}, got {os.readlink(rel_root_b / 'current')}"
        )

        # Verify seq=3's SHA-256 is durably quarantined in update_trust.json & visible via update-status!
        trust_b = json.loads((state_b / "update_trust.json").read_text(encoding="utf-8"))
        assert sha_seq3 in trust_b.get("quarantined", {}), trust_b

        upd_st_rb = json.loads(run_ctl(ctl_bin, sock_b, ["mesh", "update-status", "--json"], env_b_sup).stdout)
        assert upd_st_rb["current_sha256"] == sha_seq2, upd_st_rb
        assert sha_seq3 in upd_st_rb["trust_status"].get("quarantined", {}), upd_st_rb

        # Re-syncing quarantined seq=3 MUST be rejected immediately!
        res_re_q = run_ctl(ctl_bin, sock_b, ["mesh", "sync-release", "--json"], env_b_sup, check=False)
        assert res_re_q.returncode != 0, f"quarantined seq=3 was not rejected: {res_re_q.stdout}"
        assert "quarantine" in res_re_q.stderr.lower(), res_re_q.stderr

        # Live holder MUST STILL be alive with exact same child PID & responsive!
        assert pid_alive(shell_pid), "Live shell child died during seq=3 rollback!"
        wait_for_screen_text(ctl_bin, sock_b, sid, "MESH_UPDATE_LIVE_MARKER", env_b_sup)
        run_ctl(ctl_bin, sock_b, ["send", str(sid), "echo SEQ3_ROLLBACK_OK_$LIVE_MESH_TOKEN\n"], env_b_sup)
        wait_for_screen_text(ctl_bin, sock_b, sid, "SEQ3_ROLLBACK_OK_HOLD_OK_77", env_b_sup)

        print("Scenario 4b PASS: broken seq=3 auto-rolled back to seq=2, quarantined, live PTY survived!")
        print("mesh_update_test: ALL 4 scenarios passed!")
        return 0

    finally:
        stop_proc(proc_a)
        stop_proc(proc_b)
        stop_proc(proc_off)
        stop_daemon_only(sup_pid_file)
        for p in ([shell_pid] + holder_pids):
            if pid_alive(p):
                try:
                    os.kill(p, signal.SIGTERM)
                except OSError:
                    pass
        time.sleep(0.1)
        for p in ([shell_pid] + holder_pids):
            if pid_alive(p):
                try:
                    os.kill(p, signal.SIGKILL)
                except OSError:
                    pass
        shutil.rmtree(tmp, ignore_errors=True)


if __name__ == "__main__":
    sys.exit(main())
