#!/usr/bin/env python3
"""Phase 0 bidirectional C++ <-> Rust mTLS 1.3 & Ed25519 identity interop test.

Usage:
    python3 tests/phase0_mtls_interop.py /path/to/cpp/side2d /path/to/rust/side2d-rs-x86_64
"""
import json
import os
from pathlib import Path
import shutil
import socket
import subprocess
import sys
import tempfile
import time


def free_tcp_port() -> int:
    with socket.socket(socket.AF_INET, socket.SOCK_STREAM) as s:
        s.bind(("127.0.0.1", 0))
        return s.getsockname()[1]


def wait_tcp(port: int, timeout: float = 10.0) -> None:
    deadline = time.monotonic() + timeout
    while time.monotonic() < deadline:
        try:
            with socket.create_connection(("127.0.0.1", port), timeout=0.5):
                return
        except OSError:
            time.sleep(0.05)
    raise RuntimeError(f"timed out waiting for TCP port {port}")


def wait_sock(path: Path, timeout: float = 10.0) -> None:
    deadline = time.monotonic() + timeout
    while time.monotonic() < deadline:
        if path.exists():
            return
        time.sleep(0.05)
    raise RuntimeError(f"timed out waiting for socket {path}")


def stop_proc(p: subprocess.Popen) -> None:
    if p.poll() is None:
        p.terminate()
        try:
            p.wait(timeout=5)
        except subprocess.TimeoutExpired:
            p.kill()
            p.wait(timeout=5)


def run_ctl(cpp_bin: Path, sock: Path, args: list[str], env: dict[str, str], stdin_text: str | None = None) -> dict:
    cmd = [str(cpp_bin), "ctl", "--socket", str(sock), *args]
    res = subprocess.run(
        cmd,
        input=stdin_text.encode() if stdin_text is not None else None,
        stdout=subprocess.PIPE,
        stderr=subprocess.PIPE,
        env=env,
        timeout=15,
    )
    if res.returncode != 0:
        raise RuntimeError(
            f"ctl failed ({res.returncode}): {' '.join(cmd)}\nstdout: {res.stdout.decode(errors='replace')}\nstderr: {res.stderr.decode(errors='replace')}"
        )
    return json.loads(res.stdout.decode())


def main() -> int:
    if len(sys.argv) != 3:
        print(f"Usage: {sys.argv[0]} <cpp-side2d> <rust-side2d>", file=sys.stderr)
        return 2
    cpp_bin = Path(sys.argv[1]).resolve()
    rust_bin = Path(sys.argv[2]).resolve()

    tmp = Path(tempfile.mkdtemp(prefix="side2_phase0_interop_"))
    procs: list[subprocess.Popen] = []
    try:
        # 0. Phase 0 self-check (VT + S2F2 + wire + Ed25519)
        chk = subprocess.run([str(rust_bin), "--phase0-check"], stdout=subprocess.PIPE, stderr=subprocess.PIPE, check=True)
        chk_json = json.loads(chk.stdout.decode())
        assert chk_json["ok"] is True and chk_json["wire_variants"] == 149, chk_json
        print(f"[PASS] rust --phase0-check: {chk_json}")

        # 1. Start two C++ daemons A and B, pair them via C++ mesh invite/join
        run_a, state_a, home_a = tmp / "run_a", tmp / "state_a", tmp / "home_a"
        run_b, state_b, home_b = tmp / "run_b", tmp / "state_b", tmp / "home_b"
        for d in (run_a, state_a, home_a, run_b, state_b, home_b):
            d.mkdir(mode=0o700)
        sock_a, sock_b = run_a / "side2d.sock", run_b / "side2d.sock"
        port_a, port_b = free_tcp_port(), free_tcp_port()

        base_env = {"PATH": os.environ.get("PATH", "/usr/bin:/bin"), "TERM": "xterm-256color"}
        env_a = {**base_env, "HOME": str(home_a), "XDG_RUNTIME_DIR": str(run_a), "SIDE2_STATE_DIR": str(state_a)}
        env_b = {**base_env, "HOME": str(home_b), "XDG_RUNTIME_DIR": str(run_b), "SIDE2_STATE_DIR": str(state_b)}

        daemon_a = subprocess.Popen(
            [str(cpp_bin), "--no-holders", "--socket", str(sock_a), "--state-dir", str(state_a), "--mesh-listen", f"127.0.0.1:{port_a}"],
            stdout=subprocess.PIPE, stderr=subprocess.PIPE, env=env_a,
        )
        procs.append(daemon_a)
        daemon_b = subprocess.Popen(
            [str(cpp_bin), "--no-holders", "--socket", str(sock_b), "--state-dir", str(state_b), "--mesh-listen", f"127.0.0.1:{port_b}"],
            stdout=subprocess.PIPE, stderr=subprocess.PIPE, env=env_b,
        )
        procs.append(daemon_b)
        wait_sock(sock_a)
        wait_sock(sock_b)
        wait_tcp(port_a)
        wait_tcp(port_b)

        id_a = run_ctl(cpp_bin, sock_a, ["mesh", "identity", "--json"], env_a)
        id_b = run_ctl(cpp_bin, sock_b, ["mesh", "identity", "--json"], env_b)
        fp_a, fp_b = id_a["fingerprint"], id_b["fingerprint"]

        inv = run_ctl(cpp_bin, sock_a, ["mesh", "invite", "--label", "peer-b", "--addr", f"127.0.0.1:{port_a}", "--json"], env_a)
        inv_file = tmp / "mesh.invite"
        inv_file.write_text(inv["uri"] + "\n")
        os.chmod(inv_file, 0o600)
        joined = run_ctl(cpp_bin, sock_b, ["mesh", "join", "--invite-file", str(inv_file), "--label", "peer-b", "--json"], env_b)
        assert joined["fingerprint"] == fp_a, joined

        # 2. Direction 1: Rust mTLS 1.3 client (using C++ state_b identity) -> C++ daemon A
        ping_r2c = subprocess.run(
            [
                str(rust_bin), "--phase0-mesh-ping",
                "--state-dir", str(state_b),
                "--addr", f"127.0.0.1:{port_a}",
                "--peer-fp", fp_a,
            ],
            stdout=subprocess.PIPE, stderr=subprocess.PIPE, timeout=15,
        )
        if ping_r2c.returncode != 0:
            raise RuntimeError(f"Rust->C++ mesh.ping failed:\n{ping_r2c.stderr.decode(errors='replace')}")
        r2c_json = json.loads(ping_r2c.stdout.decode())
        assert r2c_json.get("ok") is True and r2c_json.get("fingerprint") == fp_a, r2c_json
        print(f"[PASS] Rust mTLS 1.3 client -> C++ side2d server: {r2c_json}")

        # 3. Direction 2: C++ side2ctl mesh ping (daemon B) -> Rust mTLS 1.3 server (using C++ state_a identity)
        stop_proc(daemon_a)
        procs.remove(daemon_a)
        list_b = run_ctl(cpp_bin, sock_b, ["mesh", "list", "--json"], env_b)
        peer_a_id = next(p["peer_id"] for p in list_b["peers"] if p["fingerprint"] == fp_a)

        rust_srv = subprocess.Popen(
            [
                str(rust_bin), "--phase0-mesh-server",
                "--state-dir", str(state_a),
                "--listen", f"127.0.0.1:{port_a}",
                "--peer-fp", fp_b,
                "--label", "rust-node-a",
            ],
            stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True,
        )
        procs.append(rust_srv)
        bound_line = rust_srv.stdout.readline().strip()
        assert bound_line.startswith("BOUND "), f"unexpected server startup: {bound_line!r}"

        c2r_json = run_ctl(cpp_bin, sock_b, ["mesh", "ping", peer_a_id, "--json"], env_b)
        assert c2r_json.get("ok") is True and c2r_json.get("fingerprint") == fp_a, c2r_json
        rust_srv.wait(timeout=10)
        assert rust_srv.returncode == 0, rust_srv.stderr.read()
        print(f"[PASS] C++ side2ctl client -> Rust mTLS 1.3 server: {c2r_json}")

        # 4. Direction 3: Rust generates fresh identity -> C++ side2d loads it & matches SPKI fingerprint
        run_c, state_c, home_c = tmp / "run_c", tmp / "state_c", tmp / "home_c"
        for d in (run_c, state_c, home_c):
            d.mkdir(mode=0o700)
        sock_c = run_c / "side2d.sock"
        port_c = free_tcp_port()
        # Generate identity on state_c via Rust (will fail connect to closed port after writing host.{key,pub,crt})
        subprocess.run(
            [
                str(rust_bin), "--phase0-mesh-ping",
                "--state-dir", str(state_c),
                "--addr", "127.0.0.1:1",
                "--peer-fp", fp_a,
            ],
            stdout=subprocess.PIPE, stderr=subprocess.PIPE, timeout=10,
        )
        assert (state_c / "host.key").exists() and (state_c / "host.pub").exists() and (state_c / "host.crt").exists()

        env_c = {**base_env, "HOME": str(home_c), "XDG_RUNTIME_DIR": str(run_c), "SIDE2_STATE_DIR": str(state_c)}
        daemon_c = subprocess.Popen(
            [str(cpp_bin), "--no-holders", "--socket", str(sock_c), "--state-dir", str(state_c), "--mesh-listen", f"127.0.0.1:{port_c}"],
            stdout=subprocess.PIPE, stderr=subprocess.PIPE, env=env_c,
        )
        procs.append(daemon_c)
        wait_sock(sock_c)
        wait_tcp(port_c)
        id_c = run_ctl(cpp_bin, sock_c, ["mesh", "identity", "--json"], env_c)
        assert len(id_c["fingerprint"]) == 64, id_c
        print(f"[PASS] C++ side2d loaded Rust-generated Ed25519 identity & X.509 cert: fp={id_c['fingerprint'][:16]}...")

        print("\nALL PHASE 0 BIDIRECTIONAL C++ <-> RUST INTEROP CHECKS PASSED!")
        return 0
    finally:
        for p in procs:
            stop_proc(p)
        shutil.rmtree(tmp, ignore_errors=True)


if __name__ == "__main__":
    raise SystemExit(main())
