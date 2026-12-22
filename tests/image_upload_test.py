"""Real v2 and mesh image uploads with two independent terminal owners."""
import base64
from contextlib import ExitStack, closing
import hashlib
import json
import signal
import os
from pathlib import Path
import re
import stat
import struct
import sys
import tempfile
import time
import zlib

from ws_v2_test import UnixWsClient, register_peer, start_daemon, stop_daemon


def chunk(tag, data):
    return (struct.pack(">I", len(data)) + tag + data +
            struct.pack(">I", zlib.crc32(tag + data)))


def png(width=2, height=1, extra=b""):
    header = struct.pack(">IIBBBBB", width, height, 8, 2, 0, 0, 0)
    return (b"\x89PNG\r\n\x1a\n" + chunk(b"IHDR", header) + extra +
            chunk(b"IDAT", zlib.compress(b"\0\x80\x20\x10\x90\x60\x05")) + chunk(b"IEND", b""))


def fields(data):
    return dict(session_id="1", mime_type="image/png", data_base64=base64.b64encode(data).decode())


def exercise(exe, root, stack):
    def daemon(name):
        proc, sock, ws = start_daemon(exe, root / name)
        stack.callback(stop_daemon, proc)
        return proc, sock, ws

    def open_ws(ws, bearer=None):
        headers = {"Authorization": "Bearer " + bearer} if bearer else {}
        client = stack.enter_context(closing(UnixWsClient(ws, extra_headers=headers)))
        welcome = client.recv_json()
        assert "image_upload" in welcome["capabilities"]
        return client

    def grant(scopes, **restrictions):
        result = client.call("token.issue", {"label": "image-test", "scopes": scopes, **restrictions})
        assert result["ok"], result.get("error")
        return open_ws(ws, result["payload"]["token"])

    def reject(c, code="invalid", **changes):
        reply = c.call("image.upload", {**fields(png()), **changes})
        assert not reply["ok"] and reply["error"]["code"] == code, reply.get("error")

    def upload(c, owner, image=png(), **params):
        resp = c.call("image.upload", {**fields(image), **params})
        assert resp["ok"], resp.get("error")
        data = resp["payload"]
        path = Path(data["path"])
        assert data["session_id"] == "1" and data["mime_type"] == "image/png"
        assert data["size_bytes"] == len(image)
        assert data["host"] == params.get("host", local_host)
        # Both daemons have the same UID, cwd and session number.
        assert path.parent == directory(owner)
        assert re.fullmatch(r"s1-[a-f0-9]{32}\.png", path.name)
        assert path.read_bytes() == image
        assert stat.S_IMODE(path.parent.stat().st_mode) == 0o700
        assert stat.S_IMODE(path.stat().st_mode) == 0o600
        stack.callback(path.unlink, missing_ok=True)
        return path

    def directory(owner):
        suffix = hashlib.sha256(str(root / owner / "state").encode()).hexdigest()[:12]
        return Path(f"/tmp/side2-images-{os.geteuid()}-{suffix}")

    hub, sock, ws = daemon("hub")
    _, peer_sock, _ = daemon("owner")
    register_peer(exe, sock, peer_sock)
    client = open_ws(ws)
    local_host = client.call("fleet.status")["payload"]["local"]
    for _ in range(120):
        hosts = client.call("fleet.status")["payload"]["hosts"]
        if any(h["id"] == "peer2" and h["state"] == "connected" for h in hosts):
            break
        time.sleep(.05)
    else:
        raise AssertionError("test peer did not connect")

    for name, dest in [("hub", {}), ("owner", {"host": "peer2"})]:
        assert not directory(name).exists()
        # The stand-in agent can open the path from its own shell after Send.
        resp = client.call("terminal.create", {
            **dest, "cwd": str(root), "cols": 80, "rows": 24,
            "argv": ["/bin/sh", "-c", "stty -echo; IFS= read -r line; "
                     f'cat <"$line" >{name}.png && printf %s "$line" >{name}.txt; sleep 30'],
        })
        assert resp["ok"] and resp["payload"]["session_id"] == "1", resp

    reject(grant("term:read,transcript:read"), "permission_denied")
    reject(grant("term:write", session_ids=["2"]), "permission_denied")
    local = grant("term:write", session_ids=["1"])
    reject(local, "permission_denied", host="peer2")
    reject(grant("term:write,fleet:route", session_ids=["1"]), "permission_denied", host="peer2")
    remote = grant("term:write,fleet:route", session_ids=["1"], hosts=["peer2"])
    reject(remote, "permission_denied")
    reject(client, "not_found", session_id="300")
    exited = client.call("terminal.create", {"cwd": str(root), "argv": ["/bin/true"]})["payload"]["session_id"]
    for _ in range(100):
        known = client.call("terminal.list")["payload"]["terminals"]
        if not any(t["session_id"] == exited and t["alive"] for t in known):
            break
        time.sleep(.02)
    reject(client, "not_found", session_id=exited)
    for invalid in (
        {"session_id": "0"}, {"host": 1}, {"mime_type": "image/jpeg"},
        {"host": ""}, {"host": "Peer Two"}, {"params": {"host": "peer2"}}, {"payload": {"path": "/tmp/x"}},
        fields(png(extra=chunk(b"acTL", b"12345678"))),
        fields(png(extra=chunk(b"zTXt", b"k\0\0" + zlib.compress(b"z" * 4096)))),
        fields(png(extra=chunk(b"pHYs", b"\0" * 9)[:-1] + b"\0")),
        {"path": "../../x"}, {"filename": "../x"}, {"cwd": "/tmp"},
        {"data_base64": ""}, {"data_base64": "AA,="}, {"data_base64": "A==="},
        fields(b"<svg/>"), fields(png()[:12]), fields(png()[:-1]),
        fields(png() + b"junk"), fields(png(4097, 1)), fields(png(3000, 3000)),
        fields(png()[:40] + b"\xff" + png()[41:]), fields(b"x" * (2 * 1024 * 1024 + 1)),
    ):
        reject(client, **invalid)
    assert not directory("hub").exists()
    assert not directory("owner").exists()

    directory("hub").symlink_to(root)
    try:
        reject(client)
    finally:
        directory("hub").unlink()
    # A large valid routed frame exercises the same path as an Android photo.
    big = png(512, 1280)[:33] + chunk(b"IDAT", zlib.compress(
        (b"\0" * (512 * 3 + 1)) * 1280, level=0)) + chunk(b"IEND", b"")
    assert 1_900_000 < len(big) <= 2 * 1024 * 1024
    upload(remote, "owner", image=big, host="peer2")
    # Enqueue both complete frames before the daemon wakes. PNG validation
    # and storage must yield to the later ping even for a full-size bitmap.
    pixels = png(2048, 2048)[:33] + chunk(b"IDAT", zlib.compress(
        (b"\0" * (2048 * 3 + 1)) * 2048)) + chunk(b"IEND", b"")
    hub.send_signal(signal.SIGSTOP)
    try:
        _, status = os.waitpid(hub.pid, os.WUNTRACED)
        assert os.WIFSTOPPED(status)
        client.send_frame(1, json.dumps(dict(type="image.upload", id="decode", **fields(pixels))).encode())
        client.send_frame(1, b'{"type":"ping","id":"ping"}')
    finally:
        hub.send_signal(signal.SIGCONT)
    replies = []
    while len(replies) < 2:
        response = client.recv_json()
        if response.get("id") in ("ping", "decode"):
            replies.append(response)
    assert [r["id"] for r in replies] == ["ping", "decode"], replies
    assert all(r["ok"] for r in replies), replies
    path = Path(replies[1]["payload"]["path"])
    assert path.parent == directory("hub") and path.read_bytes() == pixels
    path.unlink()
    first = upload(local, "hub", host=local_host)
    other = upload(remote, "owner", host="peer2")
    assert not (root / "hub.txt").exists() and not (root / "owner.txt").exists()
    assert client.call("terminal.input", {"host": "peer2", "session_id": "1",
                                           "data": str(other) + "\r"})["ok"]
    for _ in range(100):
        if (root / "owner.txt").exists() and (root / "owner.txt").read_text():
            break
        time.sleep(.02)
    assert (root / "owner.txt").read_text() == str(other)
    assert (root / "owner.png").read_bytes() == png() and not (root / "hub.png").exists()
    assert not (root / "hub.txt").exists()

    os.utime(first, (1, 1))
    keep = first.parent / "unrelated.png"
    keep.write_bytes(png())
    stack.callback(keep.unlink, missing_ok=True)
    os.utime(keep, (1, 1))
    second = upload(local, "hub")
    assert first != second and not first.exists() and keep.exists()
    with second.open("rb+") as sparse:
        sparse.truncate(64 * 1024 * 1024)
    reject(client, "image_storage_full")
    audit = (root / "hub/state/audit.jsonl").read_text()
    assert "image.upload" in audit and "session:1" in audit
    assert fields(png())["data_base64"] not in audit and str(other) not in audit
    return directory("hub"), directory("owner")


if __name__ == "__main__":
    with tempfile.TemporaryDirectory(prefix="s2-img-") as tmp:
        with ExitStack() as context:
            directories = exercise(str(Path(sys.argv[1]).resolve()), Path(tmp), context)
        for path in directories:
            path.rmdir()
    print("PNG validation, private storage, expiry, quota, grants, local and routed sessions passed")
