"""Only lower the disposable daemon's soft descriptor limit, never the runner's."""
from pathlib import Path
import resource
import socket
import sys
import tempfile
import time

from phase3_auth_mesh_test import WsClient, clean_env, start_daemon, stop_proc


def run(binary, root):
    ipc = root / "ipc"
    ws = root / "ws.sock"
    proc = start_daemon(binary, ipc, root / "state",
                        env=clean_env({"HOME": str(root), "XDG_CONFIG_HOME": str(root)}))
    pending = []
    try:
        admin = WsClient(unix_path=ws)
        assert admin.recv_json()["type"] == "welcome"
        limit = resource.RLIMIT_NOFILE
        original = resource.prlimit(proc.pid, limit)
        # Existing streams remain usable, but both listeners now get EMFILE.
        resource.prlimit(proc.pid, limit, (3, original[1]))
        try:
            for path in (ipc, ws):
                client = socket.socket(socket.AF_UNIX)
                client.settimeout(2)
                client.connect(str(path))
                pending.append(client)
            time.sleep(.08)
            start = time.monotonic()
            for i in range(4):
                assert admin.call("ping", {"nonce": i})["payload"]["nonce"] == i
            assert time.monotonic() - start < .5
        finally:
            if proc.poll() is None:
                resource.prlimit(proc.pid, limit, original)
            for client in pending:
                client.close()
        assert proc.poll() is None
        again = WsClient(unix_path=ws, timeout=3)
        assert again.recv_json()["type"] == "welcome"
        assert again.call("ping")["ok"] and admin.call("ping")["ok"]
        again.close()
        admin.close()
    finally:
        if proc.poll() is None:
            proc.terminate()
        try:
            errors = proc.communicate(timeout=4)[1]
        finally:
            stop_proc(proc)
    for source in (b"ipc accept", b"websocket"):
        assert errors.count(source + b" failed") in (1, 2, 3), errors


if __name__ == "__main__":
    with tempfile.TemporaryDirectory() as tmp:
        run(Path(sys.argv[1]), Path(tmp))
