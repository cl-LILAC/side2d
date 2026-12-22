#!/usr/bin/env python3
"""Tests versioned release installation via tools/install-service.sh --no-systemd."""

import fcntl
import hashlib
import signal
import time
import os
import shutil
import stat
import subprocess
import sys
import tempfile
from pathlib import Path


def sha256_file(path: Path) -> str:
    h = hashlib.sha256()
    with path.open("rb") as f:
        for chunk in iter(lambda: f.read(65536), b""):
            h.update(chunk)
    return h.hexdigest()


def run_installer(installer: Path, bin_path: Path, env: dict, extra_args=None) -> subprocess.CompletedProcess:
    cmd = ["bash", str(installer), "--no-systemd"]
    if extra_args:
        cmd.extend(extra_args)
    run_env = env.copy()
    run_env["SIDE2_BIN"] = str(bin_path)
    return subprocess.run(cmd, env=run_env, capture_output=True, text=True)


def activation_checks(installer, binary, previous, tmp, env):
    # A test service manager uses real disposable sockets and daemons only.
    # Neither a production bus nor an inherited SIDE2_SOCKET is a valid target.
    managers = tmp / "stub"
    managers.mkdir()
    mock = managers / "systemctl"
    mock.write_text("""#!/usr/bin/env python3
import os, sys, subprocess
from pathlib import Path
pid = Path(os.environ["TEST_PID_FILE"])
cmd = sys.argv[2]
if cmd == "show":
    print(pid.read_text() if pid.exists() else "0")
elif cmd == "restart":
    root = Path(os.environ["SIDE2_RELEASE_ROOT"])
    current = os.readlink(root / "current")
    if current == os.environ.get("FAIL_RELEASE"):
        sys.exit(1)
    daemon = subprocess.Popen(
        [root / "current/side2d", "daemon", "--no-holders", "--socket",
         os.environ["SIDE2_SERVICE_SOCKET"], "--state-dir", os.environ["SIDE2_STATE_DIR"]],
        stdin=subprocess.DEVNULL, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
    pid.write_text(str(daemon.pid))
""")
    mock.chmod(0o700)
    login = managers / "loginctl"
    login.write_text("#!/bin/sh\necho yes\n")
    login.chmod(0o700)
    root = Path(env["SIDE2_RELEASE_ROOT"])
    current, last = root / "current", root / "last_good"
    active, known = os.readlink(current), last.read_text()
    staged = tmp / "always-fail"
    staged.write_text("#!/bin/sh\nexit 1\n")
    staged.chmod(0o700)
    assert run_installer(installer, staged, env).returncode != 0
    assert os.readlink(current) == active and last.read_text() == known
    assert run_installer(installer, previous, env, ["--release-id", Path(active).name]).returncode != 0
    assert sha256_file(current / "side2d") == sha256_file(binary)
    with open(root / "updater.lock", "a") as lock:
        fcntl.flock(lock, fcntl.LOCK_EX)
        assert run_installer(installer, previous, env).returncode != 0
        assert os.readlink(current) == active

    private = tmp / "private" / "d"
    service = tmp / "service" / "d"
    pid = tmp / "mock-pid"
    env = dict(env, PATH=str(managers) + os.pathsep + env["PATH"],
               SIDE2_SOCKET=str(private), SIDE2_SERVICE_SOCKET=str(service),
               SIDE2_BIN=str(previous), SIDE2_STATE_DIR=str(tmp / "state"),
               TEST_PID_FILE=str(pid), SIDE2_FLEET_FILE="/dev/null",
               USER="test", XDG_RUNTIME_DIR=str(tmp))

    def ready(path):
        for _ in range(150):
            if path.exists() and subprocess.run(
                    [binary, "ctl", "--socket", path, "status"], env=env,
                    capture_output=True, timeout=2).returncode == 0:
                return True
            time.sleep(0.02)
        return False

    def launch(path, name):
        return subprocess.Popen(
            [binary, "daemon", "--no-holders", "--socket", path, "--state-dir", tmp / name],
            env=env, stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)

    cmd = ["bash", installer, "--switch", "--no-ws", "--release-id", "candidate"]
    with launch(private, "private-state") as other, launch(service, "state") as manual:
        try:
            assert ready(private) and ready(service)
            for fail in (True, False):
                try:
                    result = subprocess.run(
                        cmd, env=dict(env, FAIL_RELEASE="releases/candidate" if fail else ""),
                        capture_output=True, text=True, timeout=20)
                    assert (result.returncode != 0) == fail, result.stderr
                    assert manual.wait(timeout=2) == 0
                    assert other.poll() is None and ready(private)
                    assert pid.exists() and ready(service), result.stderr
                    assert os.readlink(current) == (active if fail else "releases/candidate")
                    assert last.read_text() == (known if fail else active + "\n")
                    assert (Path("/proc") / pid.read_text() / "exe").samefile(current / "side2d")
                finally:
                    if pid.exists():
                        os.kill(int(pid.read_text()), signal.SIGTERM)
                        pid.unlink()
                        for _ in range(100):
                            if not service.exists():
                                break
                            time.sleep(0.02)
        finally:
            other.terminate()
            if manual.poll() is None:
                manual.terminate()


def main() -> int:
    if len(sys.argv) < 2:
        print(f"Usage: {sys.argv[0]} <path-to-side2d>", file=sys.stderr)
        return 2

    side2d_bin = Path(sys.argv[1]).resolve()
    assert side2d_bin.is_file() and os.access(side2d_bin, os.X_OK), f"missing executable: {side2d_bin}"

    repo_root = Path(__file__).resolve().parent.parent
    installer = repo_root / "tools" / "install-service.sh"
    deploy_script = repo_root / "tools" / "deploy-host.sh"
    assert installer.is_file(), f"missing installer: {installer}"
    assert deploy_script.is_file(), f"missing deploy script: {deploy_script}"

    # Guardrail: deploy-host.sh must never run git pull on target hosts.
    deploy_text = deploy_script.read_text(encoding="utf-8")
    for line in deploy_text.splitlines():
        stripped = line.strip()
        if not stripped.startswith("#"):
            assert "git pull" not in stripped, f"deploy-host.sh must not run git pull: {line}"

    with tempfile.TemporaryDirectory(prefix="side2_install_release_test_") as td:
        tmp = Path(td)
        fake_home = tmp / "home"
        prefix_bin = fake_home / ".local" / "bin"
        release_root = fake_home / ".local" / "share" / "side2"
        fake_home.mkdir(parents=True)

        # Create a distinct Release 1 binary by appending harmless trailing bytes to a copy.
        bin_v1 = tmp / "side2d_v1"
        shutil.copy2(side2d_bin, bin_v1)
        with bin_v1.open("ab") as f:
            f.write(b"\n#side2-test-release-v1\n")
        bin_v1.chmod(bin_v1.stat().st_mode | stat.S_IXUSR)

        bin_v2 = side2d_bin
        sha1 = sha256_file(bin_v1)
        sha2 = sha256_file(bin_v2)
        assert sha1 != sha2, "test releases must have distinct digests"
        id1 = sha1[:12]
        id2 = sha2[:12]
        assert id1 != id2

        env = {
            "PATH": os.environ.get("PATH", "/usr/bin:/bin"),
            "HOME": str(fake_home),
            "XDG_CONFIG_HOME": str(fake_home / ".config"),
            "XDG_DATA_HOME": str(fake_home / ".local" / "share"),
            "PREFIX_BIN": str(prefix_bin),
            "SIDE2_RELEASE_ROOT": str(release_root),
        }

        # 1. Install Release 1
        r1 = run_installer(installer, bin_v1, env)
        assert r1.returncode == 0, f"release 1 install failed:\nstdout={r1.stdout}\nstderr={r1.stderr}"

        rel1_dir = release_root / "releases" / id1
        rel1_bin = rel1_dir / "side2d"
        rel1_sha_file = rel1_dir / "sha256"
        current_link = release_root / "current"
        last_good = release_root / "last_good"

        assert rel1_bin.is_file() and os.access(rel1_bin, os.X_OK)
        assert sha256_file(rel1_bin) == sha1
        assert rel1_sha_file.is_file()
        assert rel1_sha_file.read_text(encoding="utf-8").strip().startswith(sha1)
        assert current_link.is_symlink()
        assert os.readlink(current_link) == f"releases/{id1}"
        assert current_link.resolve() == rel1_dir.resolve()
        assert not last_good.exists(), "last_good should not exist after initial release"
        assert not (fake_home / ".config" / "systemd").exists(), "--no-systemd must not create systemd units"

        for alias in ("side2d", "side2ctl", "side2"):
            link = prefix_bin / alias
            assert link.is_symlink(), f"{alias} must be a symlink"
            assert os.readlink(link) == str(current_link / "side2d")
            assert link.resolve() == rel1_bin.resolve()

        # 2. Install Release 2
        r2 = run_installer(installer, bin_v2, env)
        assert r2.returncode == 0, f"release 2 install failed:\nstdout={r2.stdout}\nstderr={r2.stderr}"

        rel2_dir = release_root / "releases" / id2
        rel2_bin = rel2_dir / "side2d"
        rel2_sha_file = rel2_dir / "sha256"

        assert rel1_bin.is_file(), "release 1 binary must be preserved alongside release 2"
        assert rel2_bin.is_file() and os.access(rel2_bin, os.X_OK)
        assert sha256_file(rel2_bin) == sha2
        assert rel2_sha_file.read_text(encoding="utf-8").strip().startswith(sha2)
        assert os.readlink(current_link) == f"releases/{id2}"
        assert current_link.resolve() == rel2_dir.resolve()
        assert last_good.is_file()
        assert last_good.read_text(encoding="utf-8").strip() == f"releases/{id1}"

        for alias in ("side2d", "side2ctl", "side2"):
            link = prefix_bin / alias
            assert os.readlink(link) == str(current_link / "side2d")
            assert link.resolve() == rel2_bin.resolve()

        # 3. Verify running side2ctl --help and side2d --help via the installed symlinks
        ctl_help = subprocess.run(
            [str(prefix_bin / "side2ctl"), "--help"],
            env=env,
            capture_output=True,
            text=True,
            timeout=10,
        )
        ctl_out = ctl_help.stdout + ctl_help.stderr
        assert "side2ctl" in ctl_out and "connect" in ctl_out and "mcp" in ctl_out, (
            f"unexpected side2ctl --help output (rc={ctl_help.returncode}):\n{ctl_out}"
        )

        daemon_help = subprocess.run(
            [str(prefix_bin / "side2d"), "--help"],
            env=env,
            capture_output=True,
            text=True,
            timeout=10,
        )
        assert daemon_help.returncode == 0, f"side2d --help failed: {daemon_help.stderr}"
        assert "SIDE2" in daemon_help.stdout and "side2ctl" in daemon_help.stdout

        # 4. Re-installing the active release must not clobber last_good with itself
        r2_again = run_installer(installer, bin_v2, env)
        assert r2_again.returncode == 0, f"idempotent reinstall failed: {r2_again.stderr}"
        assert last_good.read_text(encoding="utf-8").strip() == f"releases/{id1}"

        # 5. Explicit --release-id installs into that directory and updates last_good
        r3 = run_installer(installer, bin_v2, env, ["--release-id", "v1.2.3-rc1"])
        assert r3.returncode == 0, f"custom release-id install failed: {r3.stderr}"
        assert (release_root / "releases" / "v1.2.3-rc1" / "side2d").is_file()
        assert os.readlink(current_link) == "releases/v1.2.3-rc1"
        assert last_good.read_text(encoding="utf-8").strip() == f"releases/{id2}"

        # 6. Unsafe --release-id is rejected
        bad = run_installer(installer, bin_v2, env, ["--release-id", "../escape"])
        assert bad.returncode != 0, "unsafe release-id must fail"

        activation_checks(installer, bin_v2, bin_v1, tmp, env)

    print("install_release_test: versioned releases, atomic current flip, last_good, symlinks, and side2ctl --help verified")
    return 0


if __name__ == "__main__":
    sys.exit(main())
