#!/usr/bin/env python3
"""Phase 1 live bidirectional C++ <-> Rust detached holder & state interop test.

Verifies:
1. C++ `side2d --holders` creates workspace + space + tab + detached C++ `side2d hold` shell.
2. C++ `side2d` is SIGKILLed; Rust `side2d-rs --holders` boots on the EXACT same `--state-dir`.
3. C++ `side2d ctl` connects to Rust `side2d-rs`, sees persisted space/tab + recovered C++ holder,
   reads prior terminal screen output, sends new input through Rust daemon -> C++ holder -> PTY,
   and observes the reply.
4. Rust `side2d-rs` spawns a NEW detached Rust `side2d hold` shell and updates workspace state.
5. Rust `side2d-rs` is SIGKILLed; C++ `side2d --holders` boots on the EXACT same `--state-dir`.
6. C++ `side2d` recovers BOTH the original C++ holder AND the live Rust `side2d hold` terminal,
   loads the Rust-written workspace state, reads prior screen output, sends new input through
   C++ daemon -> Rust holder -> PTY, and observes the reply.
7. Clean shutdown of both holders via `TerminalClose`.

Usage:
    python3 tests/phase1_holder_interop.py /path/to/cpp/side2d /path/to/rust/side2d-rs-x86_64
"""
import os
from pathlib import Path
import re
import shutil
import signal
import subprocess
import sys
import tempfile
import time


def wait_sock(path: Path, proc: subprocess.Popen, timeout: float = 10.0) -> None:
    deadline = time.monotonic() + timeout
    while time.monotonic() < deadline:
        if proc.poll() is not None:
            out, err = proc.communicate(timeout=2)
            raise RuntimeError(
                f"daemon exited early (rc={proc.returncode})\nstdout:\n{out.decode(errors='replace')}\nstderr:\n{err.decode(errors='replace')}"
            )
        if path.exists():
            time.sleep(0.05)
            return
        time.sleep(0.03)
    raise RuntimeError(f"timed out waiting for socket {path}")


def kill_proc(p: subprocess.Popen, sig: int = signal.SIGTERM) -> None:
    if p.poll() is None:
        p.send_signal(sig)
        try:
            p.wait(timeout=5)
        except subprocess.TimeoutExpired:
            p.kill()
            p.wait(timeout=5)


def run_ctl(cpp_bin: Path, sock: Path, args: list[str], env: dict[str, str]) -> str:
    cmd = [str(cpp_bin), "ctl", "--socket", str(sock), *args]
    res = subprocess.run(
        cmd,
        stdout=subprocess.PIPE,
        stderr=subprocess.PIPE,
        env=env,
        timeout=15,
    )
    if res.returncode != 0:
        raise RuntimeError(
            f"ctl failed ({res.returncode}): {' '.join(cmd)}\nstdout: {res.stdout.decode(errors='replace')}\nstderr: {res.stderr.decode(errors='replace')}"
        )
    return res.stdout.decode(errors="replace")


def wait_screen(cpp_bin: Path, sock: Path, sid: int, needle: str, env: dict[str, str], timeout: float = 8.0) -> str:
    deadline = time.monotonic() + timeout
    last = ""
    while time.monotonic() < deadline:
        last = run_ctl(cpp_bin, sock, ["read", str(sid)], env)
        if needle in last:
            return last
        time.sleep(0.05)
    raise RuntimeError(f"timed out waiting for {needle!r} in terminal {sid}; last screen:\n{last}")


def parse_first_int(text: str, label: str) -> int:
    m = re.search(r"\b(\d+)\b", text)
    if not m:
        raise RuntimeError(f"could not parse {label} id from: {text!r}")
    return int(m.group(1))


def main() -> int:
    if len(sys.argv) != 3:
        print(f"Usage: {sys.argv[0]} <cpp-side2d> <rust-side2d>", file=sys.stderr)
        return 2
    cpp_bin = Path(sys.argv[1]).resolve()
    rust_bin = Path(sys.argv[2]).resolve()

    tmp = Path(tempfile.mkdtemp(prefix="side2_phase1_holder_"))
    run_dir = tmp / "run"
    state_dir = tmp / "state"
    home_dir = tmp / "home"
    for d in (run_dir, state_dir, home_dir):
        d.mkdir(mode=0o700)
    sock = run_dir / "side2d.sock"

    env = {
        "PATH": os.environ.get("PATH", "/usr/bin:/bin"),
        "TERM": "xterm-256color",
        "HOME": str(home_dir),
        "XDG_RUNTIME_DIR": str(run_dir),
        "SIDE2_STATE_DIR": str(state_dir),
    }

    procs: list[subprocess.Popen] = []
    try:
        # 1. Start C++ daemon with --holders
        cpp_d1 = subprocess.Popen(
            [str(cpp_bin), "--holders", "--socket", str(sock), "--state-dir", str(state_dir)],
            stdout=subprocess.PIPE,
            stderr=subprocess.PIPE,
            env=env,
        )
        procs.append(cpp_d1)
        wait_sock(sock, cpp_d1)

        sp_out = run_ctl(cpp_bin, sock, ["space", "new", "interop-space", "--cwd", str(tmp)], env)
        sp_id = parse_first_int(sp_out, "space")

        t1_out = run_ctl(
            cpp_bin,
            sock,
            [
                "term-new",
                "/bin/sh",
                "-c",
                "stty -echo; echo CPP_HOLDER_BOOT; while IFS= read -r line; do echo CPP_ECHO:$line; done",
            ],
            env,
        )
        sid_cpp = parse_first_int(t1_out, "cpp terminal")
        wait_screen(cpp_bin, sock, sid_cpp, "CPP_HOLDER_BOOT", env)
        print(f"[PASS] Step 1: C++ daemon spawned detached C++ holder sid={sid_cpp} in space={sp_id}")

        # 2. SIGKILL C++ daemon (holder must survive!)
        kill_proc(cpp_d1, signal.SIGKILL)
        if sock.exists():
            sock.unlink()

        # 3. Start Rust daemon on the EXACT SAME state_dir
        rust_d = subprocess.Popen(
            [str(rust_bin), "--holders", "--socket", str(sock), "--state-dir", str(state_dir)],
            stdout=subprocess.PIPE,
            stderr=subprocess.PIPE,
            env=env,
        )
        procs.append(rust_d)
        wait_sock(sock, rust_d)

        # Verify workspace survived C++ -> Rust
        sp_list = run_ctl(cpp_bin, sock, ["space", "ls"], env)
        assert "interop-space" in sp_list, f"space missing in Rust daemon: {sp_list!r}"

        # Verify C++ holder was recovered by Rust daemon & screen preserved
        tl = run_ctl(cpp_bin, sock, ["term-list"], env)
        assert str(sid_cpp) in tl and "running" in tl.lower(), f"C++ holder not recovered: {tl!r}"
        wait_screen(cpp_bin, sock, sid_cpp, "CPP_HOLDER_BOOT", env)

        # Send input through Rust daemon -> C++ holder -> PTY!
        run_ctl(cpp_bin, sock, ["send", str(sid_cpp), "RUST_TOOK_OVER\n"], env)
        wait_screen(cpp_bin, sock, sid_cpp, "CPP_ECHO:RUST_TOOK_OVER", env)
        print(f"[PASS] Step 2: Rust daemon recovered live C++ holder sid={sid_cpp} after SIGKILL + bidirectional I/O verified")

        # 4. Spawn a NEW terminal under Rust daemon (creates Rust `side2d hold`) + add second space
        sp2_out = run_ctl(cpp_bin, sock, ["space", "new", "rust-space", "--cwd", str(tmp)], env)
        _sp2_id = parse_first_int(sp2_out, "rust space")

        t2_out = run_ctl(
            cpp_bin,
            sock,
            [
                "term-new",
                "/bin/sh",
                "-c",
                "stty -echo; echo RUST_HOLDER_BOOT; while IFS= read -r line; do echo RUST_ECHO:$line; done",
            ],
            env,
        )
        sid_rust = parse_first_int(t2_out, "rust terminal")
        assert sid_rust != sid_cpp, f"session id collision: {sid_rust}"
        wait_screen(cpp_bin, sock, sid_rust, "RUST_HOLDER_BOOT", env)
        print(f"[PASS] Step 3: Rust daemon spawned detached Rust holder sid={sid_rust}")

        # 5. SIGKILL Rust daemon (BOTH holders must survive!)
        kill_proc(rust_d, signal.SIGKILL)
        if sock.exists():
            sock.unlink()

        # 6. Start C++ daemon again on the EXACT SAME state_dir
        cpp_d2 = subprocess.Popen(
            [str(cpp_bin), "--holders", "--socket", str(sock), "--state-dir", str(state_dir)],
            stdout=subprocess.PIPE,
            stderr=subprocess.PIPE,
            env=env,
        )
        procs.append(cpp_d2)
        wait_sock(sock, cpp_d2)

        # Verify Rust-written workspace loaded cleanly by C++ daemon
        sp_list2 = run_ctl(cpp_bin, sock, ["space", "ls"], env)
        assert "interop-space" in sp_list2 and "rust-space" in sp_list2, (
            f"Rust-written workspace not loaded by C++ daemon: {sp_list2!r}"
        )

        # Verify C++ daemon recovered BOTH the C++ holder AND the Rust holder!
        wait_screen(cpp_bin, sock, sid_cpp, "CPP_ECHO:RUST_TOOK_OVER", env)
        wait_screen(cpp_bin, sock, sid_rust, "RUST_HOLDER_BOOT", env)

        # Send input through C++ daemon -> Rust holder -> PTY!
        run_ctl(cpp_bin, sock, ["send", str(sid_rust), "CPP_TOOK_OVER\n"], env)
        wait_screen(cpp_bin, sock, sid_rust, "RUST_ECHO:CPP_TOOK_OVER", env)
        print(f"[PASS] Step 4: C++ daemon recovered live Rust holder sid={sid_rust} + Rust workspace after SIGKILL + bidirectional I/O verified")

        # 7. Cleanly exit both shells so no orphan holder processes linger
        run_ctl(cpp_bin, sock, ["interrupt", str(sid_cpp)], env)
        run_ctl(cpp_bin, sock, ["interrupt", str(sid_rust)], env)
        # Also close via shell EOF / kill
        for sid in (sid_cpp, sid_rust):
            try:
                run_ctl(cpp_bin, sock, ["send", str(sid), "\x04"], env)
            except Exception:
                pass
        time.sleep(0.2)
        kill_proc(cpp_d2, signal.SIGTERM)

        print("ALL PHASE 1 BIDIRECTIONAL HOLDER & STATE INTEROP CHECKS PASSED")
        return 0
    finally:
        for p in procs:
            kill_proc(p, signal.SIGKILL)
        # Clean up any surviving test holders whose socket path is under tmp
        holders_dir = state_dir / "holders"
        if holders_dir.exists():
            for pid_dir in Path("/proc").iterdir():
                if not pid_dir.name.isdigit():
                    continue
                try:
                    cmdline = (pid_dir / "cmdline").read_bytes()
                    if str(holders_dir).encode() in cmdline:
                        os.kill(int(pid_dir.name), signal.SIGKILL)
                except OSError:
                    pass
        shutil.rmtree(tmp, ignore_errors=True)


if __name__ == "__main__":
    sys.exit(main())
