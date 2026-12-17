"""Capture a real S2F2 snapshot and verify opt-in stream framing on a private daemon."""
import argparse
import struct
import tempfile
import time
from pathlib import Path

from ws_v2_test import UnixWsClient, start_daemon, stop_daemon


def capture(exe, root):
    (root / "run").mkdir(mode=0o700)
    daemon, _, sock = start_daemon(str(exe), root)
    try:
        client = UnixWsClient(sock)
        assert "stream_id" in client.recv_json()["capabilities"]
        result = client.call("terminal.create", {
            "argv": ["/bin/sh", "-c", "printf 'é界A\\r\\nx界BC\\r\\nalpha'; read line"],
            "cols": 40, "rows": 10, "cwd": str(root)})
        sid = result["payload"]["session_id"]

        def snapshot(tag):
            args = {"session_id": sid, "binary_frames": True}
            if tag:
                args["stream_id"] = str(tag)
            assert client.call("terminal.attach", args)["ok"]
            while True:
                op, raw = client.recv_frame(3)
                if op == 2 and raw[4] & 1:
                    assert struct.unpack_from("<Q", raw, 16)[0] == int(sid)
                    return raw

        for _ in range(40):
            raw = snapshot(0)
            if b"alpha" in raw:
                break
            time.sleep(0.05)
        assert b"alpha" in raw and not raw[4] & 8
        tag = 2**60 + 11
        tagged = snapshot(tag)
        assert tagged[4] & 8 and struct.unpack("<Q", tagged[-8:])[0] == tag
        assert tagged[32:-8] == raw[32:]
        client.close()
        return raw
    finally:
        stop_daemon(daemon)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("exe", type=Path)
    parser.add_argument("--out", type=Path, required=True)
    args = parser.parse_args()
    with tempfile.TemporaryDirectory() as tmp:
        args.out.write_bytes(capture(args.exe.resolve(), Path(tmp)))
