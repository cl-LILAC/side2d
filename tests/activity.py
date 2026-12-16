"""Exercise the native read-only observer without a network or real workspace."""

import json
import os
from pathlib import Path
import socket
import subprocess
import sys
import tempfile
import time

from cli_and_resume import run_ctl, wait_sock


def main(daemon):
    ctl = daemon.with_name("side2ctl")
    with tempfile.TemporaryDirectory(prefix="activity-") as temp:
        home = Path(temp)
        sock = home / "run/s"
        observer = Path(str(sock) + ".activity")
        env = {k: v for k, v in os.environ.items() if not k.startswith("SIDE2_")}
        env.update(HOME=temp, SIDE2_NO_HOLDERS="1", SIDE2_NO_USER_CONFIG="1")
        for enabled in ("0", "1"):
            env["SIDE2_ACTIVITY"] = enabled
            with subprocess.Popen(
                [daemon, "--socket", sock, "--state-dir", home / "state"],
                cwd=temp, env=env,
            ) as process:
                try:
                    wait_sock(sock)
                    if enabled == "0":
                        assert not observer.exists()
                        continue
                    assert observer.stat().st_mode & 0o777 == 0o600
                    assert not json.loads(run_ctl(ctl, sock, "activity"))["agents"]
                    space = run_ctl(ctl, sock, "space", "new", "Orchid", "--cwd", temp)
                    sid = run_ctl(
                        ctl, sock, "run", "--space", space, "--cwd", temp,
                        "--title", "Init", "--", "/bin/sh", "-c",
                        "echo private-screen; sleep 20",
                    )
                    for state in ("working", "blocked", "idle"):
                        run_ctl(ctl, sock, "report-agent", sid, "--state", state,
                                "--harness", "codex", "--source", "explicit",
                                "--detail", "private-detail", "--external-id", "private-id")
                        for _ in range(60):
                            raw = run_ctl(ctl, sock, "activity")
                            data = json.loads(raw)
                            if data["agents"] and data["agents"][0]["state"] == state:
                                break
                            time.sleep(0.02)
                        assert "private-" not in raw and temp not in raw
                        assert set(data) == {"hosts", "offline", "agents"}
                        assert data["agents"] == [{
                            "host": data["hosts"][0], "project": "Orchid",
                            "task": "Init", "state": state,
                            "needs_input": state == "blocked",
                        }], data
                    with socket.socket(socket.AF_UNIX) as s:
                        s.settimeout(3)
                        s.connect(str(observer))
                        # No request handshake or control channel.
                        assert json.loads(s.recv(8192)) == data
                        assert s.recv(1) == b""
                    assert "running" in run_ctl(ctl, sock, "term-list")
                finally:
                    process.terminate()
                    process.wait(timeout=4)
            assert not observer.exists()


if __name__ == "__main__":
    main(Path(sys.argv[1]).resolve())
