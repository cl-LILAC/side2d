#!/usr/bin/env python3
"""Phase 4.2 External Supervised Updater & Verified Rollback recovery matrix tests.

Exercises real `side2d` processes with real detached `side2d hold` PTYs:
  1. Happy-path upgrade (Release A -> Release B) with live holder survival,
     same child PID, preserved scrollback marker, and subsequent input.
  2. Candidate crashes on boot -> automatic rollback + quarantine + live holder intact.
  3. Candidate binds socket (--no-holders) and drops expected holder ->
     probe catches missing holder -> automatic rollback + quarantine + live holder intact.
  4. Candidate fails --self-check -> aborted in Prepare with ZERO restart
     (same DaemonId), current unchanged, candidate quarantined.
  5. Interrupted pending_tx.json (state=switching) -> `updater resume` restores
     last_good, restarts daemon, verifies live holder, and bounds recovery attempts.

Usage:
    python3 tests/updater_test.py <path-to-side2d> <path-to-side2_updater_harness>
"""

import fcntl
import hashlib
import json
import os
import re
import shutil
import signal
import stat
import subprocess
import sys
import tempfile
import time
from pathlib import Path


def sha256_file(path: Path) -> str:
    h = hashlib.sha256()
    with path.open("rb") as f:
        for chunk in iter(lambda: f.read(65536), b""):
            h.update(chunk)
    return h.hexdigest()


def clean_env(extra=None) -> dict:
    env = {k: v for k, v in os.environ.items() if not k.startswith("SIDE2_")}
    env["SIDE2_FLEET_FILE"] = "/dev/null"
    if extra:
        env.update(extra)
    return env


def run_ctl(side2d_bin: Path, sock: Path, args, env: dict, check=True) -> subprocess.CompletedProcess:
    cmd = [str(side2d_bin), "ctl", "--socket", str(sock)] + [str(a) for a in args]
    res = subprocess.run(cmd, env=env, capture_output=True, text=True, timeout=15)
    if check and res.returncode != 0:
        raise AssertionError(
            f"side2ctl failed ({res.returncode}): {cmd}\n"
            f"stdout={res.stdout}\nstderr={res.stderr}"
        )
    return res


def get_daemon_id(side2d_bin: Path, sock: Path, env: dict) -> int:
    res = run_ctl(side2d_bin, sock, ["status"], env)
    m = re.search(r"daemon\s+(\d+)", res.stdout)
    assert m, f"unexpected status output: {res.stdout!r}"
    return int(m.group(1))


def wait_for_daemon_ready(side2d_bin: Path, sock: Path, env: dict, timeout=8.0) -> int:
    deadline = time.monotonic() + timeout
    last_err = ""
    while time.monotonic() < deadline:
        if sock.exists():
            res = run_ctl(side2d_bin, sock, ["status"], env, check=False)
            if res.returncode == 0:
                m = re.search(r"daemon\s+(\d+)", res.stdout)
                if m:
                    return int(m.group(1))
            last_err = res.stderr.strip()
        time.sleep(0.05)
    raise TimeoutError(f"daemon at {sock} did not become ready: {last_err}")


def wait_for_screen_text(side2d_bin: Path, sock: Path, sid: int, needle: str, env: dict, timeout=6.0) -> str:
    deadline = time.monotonic() + timeout
    last_text = ""
    while time.monotonic() < deadline:
        res = run_ctl(side2d_bin, sock, ["read", str(sid), "--lines", "120"], env, check=False)
        if res.returncode == 0:
            last_text = res.stdout
            if needle in last_text:
                return last_text
        time.sleep(0.05)
    raise AssertionError(f"timed out waiting for {needle!r} in session {sid}; screen:\n{last_text}")


def pid_alive(pid: int) -> bool:
    if pid <= 0:
        return False
    try:
        os.kill(pid, 0)
        return True
    except OSError:
        return False


def run_updater(updater_bin: Path, args, env: dict) -> tuple[int, dict]:
    cmd = [str(updater_bin)] + [str(a) for a in args]
    res = subprocess.run(cmd, env=env, capture_output=True, text=True, timeout=30)
    raw = res.stdout.strip()
    assert raw, (
        f"updater produced empty stdout (rc={res.returncode})\n"
        f"cmd={cmd}\nstderr={res.stderr}"
    )
    try:
        data = json.loads(raw)
    except json.JSONDecodeError as exc:
        raise AssertionError(
            f"updater emitted invalid JSON (rc={res.returncode}): {exc}\n"
            f"stdout={raw}\nstderr={res.stderr}"
        ) from exc
    return res.returncode, data


def make_distinct_binary(src: Path, dst: Path, tag: bytes) -> str:
    shutil.copy2(src, dst)
    with dst.open("ab") as f:
        f.write(b"\n#side2-updater-test-" + tag + b"\n")
    dst.chmod(dst.stat().st_mode | stat.S_IXUSR | stat.S_IXGRP | stat.S_IXOTH)
    return sha256_file(dst)


def write_script(path: Path, body: str) -> str:
    path.write_text(body, encoding="utf-8")
    path.chmod(0o755)
    return sha256_file(path)


def write_supervisor(script_path: Path, release_root: Path, sock: Path, state_dir: Path, pid_file: Path, log_file: Path):
    # Mimics systemd KillMode=process: terminates ONLY the daemon PID, leaving
    # all detached `side2d hold` PTY processes alive, then launches current/side2d.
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

SIDE2_FLEET_FILE=/dev/null "$BIN" --socket "$SOCK" --state-dir "$STATE" --holders </dev/null >>"$LOG_FILE" 2>&1 &
NEW_PID=$!
echo "$NEW_PID" > "$PID_FILE"
exit 0
"""
    write_script(script_path, script)


def stop_daemon_only(pid_file: Path):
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


def main() -> int:
    if len(sys.argv) < 3:
        print(f"Usage: {sys.argv[0]} <path-to-side2d> <path-to-side2_updater_harness>", file=sys.stderr)
        return 2

    side2d_bin = Path(sys.argv[1]).resolve()
    updater_bin = Path(sys.argv[2]).resolve()
    assert side2d_bin.is_file() and os.access(side2d_bin, os.X_OK), f"missing side2d: {side2d_bin}"
    assert updater_bin.is_file() and os.access(updater_bin, os.X_OK), f"missing updater: {updater_bin}"

    # Keep AF_UNIX socket paths well under Linux's 108-byte sun_path limit even
    # when build wrappers set a long worktree-local TMPDIR.
    tmp = Path(tempfile.mkdtemp(prefix="s2ut_", dir="/tmp"))
    pid_file = tmp / "supervisor.pid"
    shell_pid = -1
    holder_pids_to_clean = []

    try:
        release_root = tmp / "release_root"
        state_dir = tmp / "state"
        run_dir = tmp / "run"
        home_dir = tmp / "home"
        for d in (release_root, state_dir, run_dir, home_dir):
            d.mkdir(mode=0o700, parents=True)

        sock = run_dir / "side2d.sock"
        log_file = tmp / "supervisor.log"
        supervisor = tmp / "supervisor.sh"
        write_supervisor(supervisor, release_root, sock, state_dir, pid_file, log_file)
        restart_cmd = str(supervisor)

        env = clean_env({
            "HOME": str(home_dir),
            "XDG_RUNTIME_DIR": str(run_dir),
            "XDG_STATE_HOME": str(state_dir),
            "SIDE2_RELEASE_ROOT": str(release_root),
        })

        # Seed update_trust.json with pre-existing fields to verify preservation.
        trust_path = state_dir / "update_trust.json"
        trust_path.write_text(
            json.dumps({"highest_release_seq": {"stable": 7}, "custom_marker": "keep-me"}, indent=2) + "\n",
            encoding="utf-8",
        )
        os.chmod(trust_path, 0o600)

        # Install Release A as initial active release.
        rel_a_dir = release_root / "releases" / "rel-a"
        rel_a_dir.mkdir(parents=True)
        rel_a_bin = rel_a_dir / "side2d"
        sha_a = make_distinct_binary(side2d_bin, rel_a_bin, b"release-a")
        (rel_a_dir / "sha256").write_text(f"{sha_a}  side2d\n", encoding="utf-8")
        os.symlink("releases/rel-a", release_root / "current")

        # Launch Release A under supervisor and spawn a real held PTY.
        rc_sup = subprocess.run([restart_cmd], env=env, capture_output=True, text=True, timeout=10)
        assert rc_sup.returncode == 0, f"initial supervisor start failed: {rc_sup.stderr}"
        daemon_id_a = wait_for_daemon_ready(side2d_bin, sock, env)

        shell_pid_file = tmp / "held_shell.pid"
        shell_cmd = (
            f'echo $$ > "{shell_pid_file}"; '
            f'export SURVIVE_TOKEN=PHASE4_OK_42; '
            f'echo PHASE4_HOLDER_SURVIVED; '
            f'while IFS= read -r line; do eval "$line"; done'
        )
        created = run_ctl(side2d_bin, sock, ["term-new", "/bin/sh", "-c", shell_cmd], env)
        sid = int(created.stdout.strip())
        assert sid > 0, f"unexpected session id: {created.stdout!r}"

        # Wait for shell PID file and scrollback marker.
        deadline = time.monotonic() + 5.0
        while time.monotonic() < deadline and not shell_pid_file.exists():
            time.sleep(0.05)
        assert shell_pid_file.exists(), "held shell did not write pid file"
        shell_pid = int(shell_pid_file.read_text(encoding="utf-8").strip())
        assert pid_alive(shell_pid), f"held shell pid {shell_pid} is not alive"
        wait_for_screen_text(side2d_bin, sock, sid, "PHASE4_HOLDER_SURVIVED", env)

        # Record holder PID (parent of held shell + any .pid files) for clean teardown.
        try:
            for line in Path(f"/proc/{shell_pid}/status").read_text(encoding="utf-8").splitlines():
                if line.startswith("PPid:"):
                    ppid = int(line.split(":", 1)[1].strip())
                    if ppid > 1:
                        holder_pids_to_clean.append(ppid)
        except Exception:
            pass
        holders_dir = state_dir / "holders"
        for pf in holders_dir.glob("*.pid"):
            try:
                holder_pids_to_clean.append(int(pf.read_text().strip()))
            except Exception:
                pass

        # ------------------------------------------------------------------
        # Bonus Check: Exclusive updater.lock returns "updater_busy"
        # ------------------------------------------------------------------
        lock_file = release_root / "updater.lock"
        bin_b = tmp / "candidate_rel_b"
        sha_b = make_distinct_binary(side2d_bin, bin_b, b"release-b")
        assert sha_b != sha_a

        with lock_file.open("a+") as lf:
            fcntl.flock(lf.fileno(), fcntl.LOCK_EX | fcntl.LOCK_NB)
            rc_busy, out_busy = run_updater(
                updater_bin,
                [
                    "apply",
                    "--candidate", bin_b,
                    "--sha256", sha_b,
                    "--release-root", release_root,
                    "--state-dir", state_dir,
                    "--socket", sock,
                    "--release-id", "rel-b",
                    "--restart-cmd", restart_cmd,
                    "--no-self-check",
                ],
                env,
            )
            fcntl.flock(lf.fileno(), fcntl.LOCK_UN)
        assert rc_busy != 0 and out_busy.get("ok") is False and out_busy.get("error") == "updater_busy", (
            f"expected updater_busy while lock held, got rc={rc_busy}, out={out_busy}"
        )

        # ------------------------------------------------------------------
        # Bonus Check: SHA-256 mismatch aborts cleanly in Stage with zero restart
        # ------------------------------------------------------------------
        wrong_sha = "0" * 64
        rc_sha, out_sha = run_updater(
            updater_bin,
            [
                "apply",
                "--candidate", bin_b,
                "--sha256", wrong_sha,
                "--release-root", release_root,
                "--state-dir", state_dir,
                "--socket", sock,
                "--release-id", "rel-bad-sha",
                "--restart-cmd", restart_cmd,
                "--no-self-check",
            ],
            env,
        )
        assert rc_sha == 1 and out_sha.get("error") == "sha256_mismatch", out_sha
        assert os.readlink(release_root / "current") == "releases/rel-a"
        assert get_daemon_id(side2d_bin, sock, env) == daemon_id_a

        # ------------------------------------------------------------------
        # Test 1: Happy path + real holder survival (Release A -> Release B)
        # ------------------------------------------------------------------
        rc1, out1 = run_updater(
            updater_bin,
            [
                "apply",
                "--candidate", bin_b,
                "--sha256", sha_b,
                "--release-root", release_root,
                "--state-dir", state_dir,
                "--socket", sock,
                "--release-id", "rel-b",
                "--restart-cmd", restart_cmd,
                "--self-check-cmd", 'test -x "$SIDE2_CANDIDATE_BIN"',
                "--crash-detect-ms", "2500",
                "--ready-timeout-ms", "10000",
                "--stability-ms", "400",
            ],
            env,
        )
        assert rc1 == 0, f"Test 1 failed: rc={rc1}, out={out1}\nsupervisor log:\n{log_file.read_text()}"
        assert out1.get("ok") is True and out1.get("action") == "committed", out1
        assert out1.get("release_id") == "rel-b" and out1.get("sha256") == sha_b, out1
        assert out1.get("verified_holders", 0) >= 1, out1
        daemon_id_b = get_daemon_id(side2d_bin, sock, env)
        assert daemon_id_b != daemon_id_a, f"DaemonId did not change on upgrade: {daemon_id_b}"
        assert out1.get("new_daemon_id") == daemon_id_b, out1
        assert os.readlink(release_root / "current") == "releases/rel-b"
        assert (release_root / "last_good").read_text(encoding="utf-8").strip() == "releases/rel-a"
        assert (release_root / "releases" / "rel-b" / "sha256").read_text(encoding="utf-8").startswith(sha_b)

        # Verify EXACT SAME live holder child PID, preserved marker, and live input!
        assert pid_alive(shell_pid), "Test 1: held shell child died during upgrade!"
        wait_for_screen_text(side2d_bin, sock, sid, "PHASE4_HOLDER_SURVIVED", env)
        run_ctl(side2d_bin, sock, ["send", str(sid), "echo T1_AFTER_UPGRADE_$SURVIVE_TOKEN\n"], env)
        wait_for_screen_text(side2d_bin, sock, sid, "T1_AFTER_UPGRADE_PHASE4_OK_42", env)

        # Verify `updater status` output
        rc_st, out_st = run_updater(
            updater_bin,
            ["status", "--release-root", release_root, "--state-dir", state_dir],
            env,
        )
        assert rc_st == 0 and out_st.get("ok") is True, out_st
        assert out_st.get("current") == "releases/rel-b"
        assert out_st.get("last_good") == "releases/rel-a"
        assert out_st.get("lock_held") is False
        assert out_st.get("pending_tx", {}).get("state") == "committed"

        # The daemon that answered the probe runs the candidate's bytes.
        assert out1.get("running_build_matches") is True, out1
        assert out1.get("running_sha256") == out1.get("sha256"), out1
        print("Test 1 PASS: happy-path upgrade committed with real holder survival")

        # ------------------------------------------------------------------
        # Test 2: Candidate crashes on boot -> rollback + quarantine + holder intact
        # ------------------------------------------------------------------
        bad_crash = tmp / "candidate_crash.sh"
        sha_crash = write_script(bad_crash, "#!/bin/sh\nexit 1\n")

        rc2, out2 = run_updater(
            updater_bin,
            [
                "apply",
                "--candidate", bad_crash,
                "--sha256", sha_crash,
                "--release-root", release_root,
                "--state-dir", state_dir,
                "--socket", sock,
                "--release-id", "rel-crash",
                "--restart-cmd", restart_cmd,
                "--self-check-cmd", "true",
                "--crash-detect-ms", "1200",
                "--ready-timeout-ms", "8000",
                "--stability-ms", "300",
            ],
            env,
        )
        assert rc2 == 1, f"Test 2 expected rc=1, got rc={rc2}, out={out2}"
        assert out2.get("ok") is False and out2.get("action") == "rolled_back", out2
        assert out2.get("quarantined_sha256") == sha_crash, out2
        assert out2.get("restored_release") == "releases/rel-b", out2
        assert os.readlink(release_root / "current") == "releases/rel-b"

        trust = json.loads(trust_path.read_text(encoding="utf-8"))
        assert sha_crash in trust.get("quarantined", {}), f"missing quarantine entry: {trust}"
        assert trust.get("highest_release_seq", {}).get("stable") == 7, "existing trust fields lost!"
        assert trust.get("custom_marker") == "keep-me", "existing custom field lost!"

        # Quarantined candidate must be refused on re-apply.
        rc2_re, out2_re = run_updater(
            updater_bin,
            [
                "apply",
                "--candidate", bad_crash,
                "--sha256", sha_crash,
                "--release-root", release_root,
                "--state-dir", state_dir,
                "--socket", sock,
                "--release-id", "rel-crash-again",
                "--restart-cmd", restart_cmd,
                "--no-self-check",
            ],
            env,
        )
        assert rc2_re == 1 and out2_re.get("error") == "candidate_quarantined", out2_re

        # Live held PTY must still be alive with same child PID & responsive!
        assert pid_alive(shell_pid), "Test 2: held shell died during crash rollback!"
        wait_for_screen_text(side2d_bin, sock, sid, "PHASE4_HOLDER_SURVIVED", env)
        run_ctl(side2d_bin, sock, ["send", str(sid), "echo T2_AFTER_CRASH_ROLLBACK\n"], env)
        wait_for_screen_text(side2d_bin, sock, sid, "T2_AFTER_CRASH_ROLLBACK", env)

        print("Test 2 PASS: boot-crash candidate rolled back, quarantined, holder intact")

        # ------------------------------------------------------------------
        # Test 3: Candidate binds socket (--no-holders) & drops expected holder
        # ------------------------------------------------------------------
        rel_b_bin = release_root / "releases" / "rel-b" / "side2d"
        bad_no_holders = tmp / "candidate_no_holders.sh"
        sha_no_holders = write_script(
            bad_no_holders,
            f'#!/bin/sh\nexec "{rel_b_bin}" --socket "{sock}" --state-dir "{state_dir}" --no-holders\n',
        )

        rc3, out3 = run_updater(
            updater_bin,
            [
                "apply",
                "--candidate", bad_no_holders,
                "--sha256", sha_no_holders,
                "--release-root", release_root,
                "--state-dir", state_dir,
                "--socket", sock,
                "--release-id", "rel-no-holders",
                "--restart-cmd", restart_cmd,
                "--self-check-cmd", "true",
                "--crash-detect-ms", "1500",
                "--ready-timeout-ms", "8000",
                "--stability-ms", "300",
            ],
            env,
        )
        assert rc3 == 1, f"Test 3 expected rc=1, got rc={rc3}, out={out3}"
        assert out3.get("ok") is False and out3.get("action") == "rolled_back", out3
        assert "missing_expected_holders" in out3.get("reason", ""), out3
        assert out3.get("quarantined_sha256") == sha_no_holders, out3
        assert os.readlink(release_root / "current") == "releases/rel-b"

        trust = json.loads(trust_path.read_text(encoding="utf-8"))
        assert sha_no_holders in trust.get("quarantined", {}), trust

        # Live held PTY STILL alive & reattached on restored Release B!
        assert pid_alive(shell_pid), "Test 3: held shell died during --no-holders rollback!"
        wait_for_screen_text(side2d_bin, sock, sid, "PHASE4_HOLDER_SURVIVED", env)
        run_ctl(side2d_bin, sock, ["send", str(sid), "echo T3_AFTER_NOHOLDERS_ROLLBACK\n"], env)
        wait_for_screen_text(side2d_bin, sock, sid, "T3_AFTER_NOHOLDERS_ROLLBACK", env)

        print("Test 3 PASS: --no-holders candidate caught by holder probe, rolled back & quarantined")

        # ------------------------------------------------------------------
        # Test 3b: Candidate binds socket and hangs (never replies to Hello)
        # ------------------------------------------------------------------
        bad_hang = tmp / "candidate_hang.py"
        sha_hang = write_script(
            bad_hang,
            f"""#!{sys.executable}
import os, signal, socket, sys, time
signal.signal(signal.SIGTERM, lambda *_: sys.exit(0))
sock_path = {str(sock)!r}
try:
    os.unlink(sock_path)
except FileNotFoundError:
    pass
s = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
s.bind(sock_path)
s.listen(8)
conns = []
while True:
    try:
        c, _ = s.accept()
        conns.append(c)
    except Exception:
        time.sleep(0.1)
""",
        )

        rc3b, out3b = run_updater(
            updater_bin,
            [
                "apply",
                "--candidate", bad_hang,
                "--sha256", sha_hang,
                "--release-root", release_root,
                "--state-dir", state_dir,
                "--socket", sock,
                "--release-id", "rel-hang",
                "--restart-cmd", restart_cmd,
                "--self-check-cmd", "true",
                "--crash-detect-ms", "1000",
                "--ready-timeout-ms", "8000",
                "--stability-ms", "300",
            ],
            env,
        )
        assert rc3b == 1, f"Test 3b expected rc=1, got rc={rc3b}, out={out3b}"
        assert out3b.get("ok") is False and out3b.get("action") == "rolled_back", out3b
        assert out3b.get("quarantined_sha256") == sha_hang, out3b
        assert os.readlink(release_root / "current") == "releases/rel-b"
        assert pid_alive(shell_pid), "Test 3b: held shell died during hang rollback!"
        wait_for_screen_text(side2d_bin, sock, sid, "PHASE4_HOLDER_SURVIVED", env)

        print("Test 3b PASS: socket-hanging candidate caught by deadline, rolled back & quarantined")

        # ------------------------------------------------------------------
        # Test 4: Candidate fails --self-check -> ZERO restart, same DaemonId, quarantined
        # ------------------------------------------------------------------
        daemon_id_before_t4 = get_daemon_id(side2d_bin, sock, env)
        bad_selfcheck = tmp / "candidate_bad_selfcheck.sh"
        sha_sc = write_script(bad_selfcheck, "#!/bin/sh\necho should-never-run\nexit 0\n")

        rc4, out4 = run_updater(
            updater_bin,
            [
                "apply",
                "--candidate", bad_selfcheck,
                "--sha256", sha_sc,
                "--release-root", release_root,
                "--state-dir", state_dir,
                "--socket", sock,
                "--release-id", "rel-bad-sc",
                "--restart-cmd", restart_cmd,
                "--self-check-cmd", "echo checkpoint_corrupt >&2; exit 1",
            ],
            env,
        )
        assert rc4 == 1, f"Test 4 expected rc=1, got rc={rc4}, out={out4}"
        assert out4.get("ok") is False and out4.get("action") == "aborted", out4
        assert out4.get("reason") == "self_check_failed", out4
        assert out4.get("quarantined_sha256") == sha_sc, out4

        # Verify ZERO restart (exact same DaemonId) and current unchanged!
        daemon_id_after_t4 = get_daemon_id(side2d_bin, sock, env)
        assert daemon_id_after_t4 == daemon_id_before_t4, (
            f"Test 4: daemon restarted despite self-check failure! {daemon_id_before_t4} -> {daemon_id_after_t4}"
        )
        assert os.readlink(release_root / "current") == "releases/rel-b"
        trust = json.loads(trust_path.read_text(encoding="utf-8"))
        assert sha_sc in trust.get("quarantined", {}), trust
        assert pid_alive(shell_pid), "Test 4: held shell died!"

        print("Test 4 PASS: failed --self-check aborted with zero restart and quarantined")

        # ------------------------------------------------------------------
        # Test 5: Interrupted pending_tx.json recovery (`updater resume`)
        # ------------------------------------------------------------------
        broken_rel_dir = release_root / "releases" / "rel-broken-interrupted"
        broken_rel_dir.mkdir(parents=True)
        sha_broken = write_script(broken_rel_dir / "side2d", "#!/bin/sh\nexit 1\n")

        # Simulate crash/power-loss mid-swap: daemon stopped, current -> broken candidate,
        # pending_tx.json stuck in state="switching".
        stop_daemon_only(pid_file)
        assert pid_alive(shell_pid), "Test 5 setup: held shell must survive daemon stop"
        tmp_cur = release_root / ".test_cur_tmp"
        if tmp_cur.exists() or tmp_cur.is_symlink():
            tmp_cur.unlink()
        os.symlink("releases/rel-broken-interrupted", tmp_cur)
        os.replace(tmp_cur, release_root / "current")

        pending_tx_path = release_root / "pending_tx.json"
        synthetic_tx = {
            "tx_id": "synthetic-interrupted-001",
            "state": "switching",
            "candidate_release": "releases/rel-broken-interrupted",
            "candidate_sha256": sha_broken,
            "last_good_release": "releases/rel-b",
            "expected_session_ids": [sid],
            "prev_daemon_id": daemon_id_after_t4,
            "started_at_ms": int(time.time() * 1000),
            "updated_at_ms": int(time.time() * 1000),
            "attempts": 1,
            "last_error": "",
        }
        pending_tx_path.write_text(json.dumps(synthetic_tx, indent=2) + "\n", encoding="utf-8")
        os.chmod(pending_tx_path, 0o600)

        # Ensure `apply` refuses to clobber an unfinished transaction.
        bin_c = tmp / "candidate_rel_c"
        sha_c = make_distinct_binary(side2d_bin, bin_c, b"release-c")
        rc_blk, out_blk = run_updater(
            updater_bin,
            [
                "apply",
                "--candidate", bin_c,
                "--sha256", sha_c,
                "--release-root", release_root,
                "--state-dir", state_dir,
                "--socket", sock,
                "--restart-cmd", restart_cmd,
                "--no-self-check",
            ],
            env,
        )
        assert rc_blk == 1 and out_blk.get("error") == "pending_tx_unfinished", out_blk

        # Run `updater resume` to recover cleanly to Release B!
        rc5, out5 = run_updater(
            updater_bin,
            [
                "resume",
                "--release-root", release_root,
                "--state-dir", state_dir,
                "--socket", sock,
                "--restart-cmd", restart_cmd,
                "--crash-detect-ms", "2000",
                "--ready-timeout-ms", "10000",
                "--stability-ms", "300",
            ],
            env,
        )
        assert rc5 == 0, f"Test 5 resume failed: rc={rc5}, out={out5}\nlog:\n{log_file.read_text()}"
        assert out5.get("ok") is True and out5.get("action") == "rolled_back", out5
        assert out5.get("resumed") is True and out5.get("restored_release") == "releases/rel-b", out5
        assert out5.get("verified_holders", 0) >= 1, out5
        assert os.readlink(release_root / "current") == "releases/rel-b"

        trust = json.loads(trust_path.read_text(encoding="utf-8"))
        assert sha_broken in trust.get("quarantined", {}), trust

        resumed_tx = json.loads(pending_tx_path.read_text(encoding="utf-8"))
        assert resumed_tx["state"] == "rolled_back" and resumed_tx["attempts"] == 2, resumed_tx

        # Second `resume` is an idempotent noop.
        rc5_noop, out5_noop = run_updater(
            updater_bin,
            [
                "resume",
                "--release-root", release_root,
                "--state-dir", state_dir,
                "--socket", sock,
                "--restart-cmd", restart_cmd,
            ],
            env,
        )
        assert rc5_noop == 0 and out5_noop.get("action") == "noop", out5_noop

        # Live held PTY STILL alive, original marker preserved, input works!
        assert pid_alive(shell_pid), "Test 5: held shell died during resume!"
        wait_for_screen_text(side2d_bin, sock, sid, "PHASE4_HOLDER_SURVIVED", env)
        run_ctl(side2d_bin, sock, ["send", str(sid), "echo T5_AFTER_RESUME_OK\n"], env)
        wait_for_screen_text(side2d_bin, sock, sid, "T5_AFTER_RESUME_OK", env)

        # Anti-boot-loop bound check: attempts >= 2 halts cleanly with exit 2.
        loop_tx = dict(synthetic_tx)
        loop_tx["tx_id"] = "synthetic-loop-guard-002"
        loop_tx["state"] = "rolling_back"
        loop_tx["attempts"] = 2
        pending_tx_path.write_text(json.dumps(loop_tx, indent=2) + "\n", encoding="utf-8")
        rc_halt, out_halt = run_updater(
            updater_bin,
            [
                "resume",
                "--release-root", release_root,
                "--state-dir", state_dir,
                "--socket", sock,
                "--restart-cmd", restart_cmd,
            ],
            env,
        )
        assert rc_halt == 2 and out_halt.get("action") == "halted_manual_repair", (rc_halt, out_halt)
        assert out_halt.get("reason") == "max_recovery_attempts_exceeded", out_halt

        print("Test 5 PASS: interrupted pending_tx resumed cleanly and bounded recovery attempts")

        # ------------------------------------------------------------------
        # Test 6: an interruption alone never condemns a healthy build
        # ------------------------------------------------------------------
        # The updater died while probing: Release B is installed, serving and
        # has its session. `resume` must commit it, not quarantine it.
        daemon_id_t6 = get_daemon_id(side2d_bin, sock, env)
        sha_b = sha256_file(release_root / "releases" / "rel-b" / "side2d")
        healthy_tx = dict(synthetic_tx)
        healthy_tx.update({
            "tx_id": "synthetic-healthy-003",
            "state": "probing",
            "candidate_release": "releases/rel-b",
            "candidate_sha256": sha_b,
            "last_good_release": "releases/rel-a",
            "attempts": 1,
        })
        pending_tx_path.write_text(json.dumps(healthy_tx, indent=2) + "\n", encoding="utf-8")
        resume_args = [
            "resume",
            "--release-root", release_root,
            "--state-dir", state_dir,
            "--socket", sock,
            "--restart-cmd", restart_cmd,
            "--crash-detect-ms", "2000",
            "--ready-timeout-ms", "10000",
            "--stability-ms", "300",
        ]
        rc6, out6 = run_updater(updater_bin, resume_args, env)
        assert rc6 == 0 and out6.get("action") == "committed" and out6.get("resumed") is True, out6
        assert out6.get("running_build_matches") is True, out6
        assert os.readlink(release_root / "current") == "releases/rel-b"
        assert get_daemon_id(side2d_bin, sock, env) == daemon_id_t6, "resume restarted a healthy daemon"
        trust = json.loads(trust_path.read_text(encoding="utf-8"))
        assert sha_b not in trust.get("quarantined", {}), trust
        assert json.loads(pending_tx_path.read_text())["state"] == "committed"

        # The updater died before the switch: another release is still
        # installed and healthy. Nothing is rolled back or quarantined.
        early_tx = dict(healthy_tx)
        early_tx.update({
            "tx_id": "synthetic-early-004",
            "state": "switching",
            "candidate_release": "releases/rel-never-switched",
            "candidate_sha256": "ab" * 32,
            "last_good_release": "releases/rel-b",
        })
        pending_tx_path.write_text(json.dumps(early_tx, indent=2) + "\n", encoding="utf-8")
        rc6b, out6b = run_updater(updater_bin, resume_args, env)
        assert rc6b == 0 and out6b.get("action") == "aborted", out6b
        assert os.readlink(release_root / "current") == "releases/rel-b"
        assert get_daemon_id(side2d_bin, sock, env) == daemon_id_t6
        trust = json.loads(trust_path.read_text(encoding="utf-8"))
        assert "ab" * 32 not in trust.get("quarantined", {}), trust

        # An operator can lift a quarantine; the other entries stay.
        before_q = set(trust["quarantined"])
        assert sha_broken in before_q and sha_sc in before_q, before_q
        rc_un, out_un = run_updater(
            updater_bin,
            ["unquarantine", "--sha256", sha_sc, "--release-root", release_root, "--state-dir", state_dir],
            env,
        )
        assert rc_un == 0 and out_un.get("was_quarantined") is True, out_un
        trust = json.loads(trust_path.read_text(encoding="utf-8"))
        assert set(trust["quarantined"]) == before_q - {sha_sc}, trust
        assert any(h["action"] == "unquarantined" and h["sha256"] == sha_sc for h in trust["history"]), trust

        # A trust file that cannot be read stops every apply, and a
        # quarantine attempt does not replace it with a fresh one.
        good_trust = trust_path.read_text(encoding="utf-8")
        trust_path.write_text(good_trust[: len(good_trust) // 2], encoding="utf-8")
        damaged = trust_path.read_text(encoding="utf-8")
        rc_bad, out_bad = run_updater(
            updater_bin,
            [
                "apply",
                "--candidate", bin_c,
                "--sha256", sha_c,
                "--release-root", release_root,
                "--state-dir", state_dir,
                "--socket", sock,
                "--restart-cmd", restart_cmd,
                "--no-self-check",
            ],
            env,
        )
        assert rc_bad == 1 and str(out_bad.get("error", "")).startswith("update_trust_unreadable"), out_bad
        assert trust_path.read_text(encoding="utf-8") == damaged
        assert os.readlink(release_root / "current") == "releases/rel-b"
        assert get_daemon_id(side2d_bin, sock, env) == daemon_id_t6
        trust_path.write_text(good_trust, encoding="utf-8")
        print("Test 6 PASS: healthy interrupted upgrades commit, quarantine can be lifted, damaged trust file fails closed")
        print("updater_test: ALL 6 recovery matrix scenarios passed!")
        return 0

    finally:
        # Cleanly terminate supervised daemon + held shell + holder processes so no orphans linger.
        stop_daemon_only(pid_file)
        for p in ([shell_pid] + holder_pids_to_clean):
            if pid_alive(p):
                try:
                    os.kill(p, signal.SIGTERM)
                except OSError:
                    pass
        time.sleep(0.1)
        for p in ([shell_pid] + holder_pids_to_clean):
            if pid_alive(p):
                try:
                    os.kill(p, signal.SIGKILL)
                except OSError:
                    pass
        shutil.rmtree(tmp, ignore_errors=True)


if __name__ == "__main__":
    sys.exit(main())
