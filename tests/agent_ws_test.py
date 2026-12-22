"""Agent v1 over real WebSockets, direct PTYs, detached holders and a local fleet link.

Only the compiled inert fixture is copied into the private test profile. No
provider executable, bearer provisioning, user config or outside peer is used.
"""
from contextlib import ExitStack, closing
import json
import os
from pathlib import Path
import signal
import shutil
import socket
import struct
import subprocess
import sys
import tempfile
import time

from ws_v2_test import (UnixWsClient, fixture_holder_pidfd, ipc_encode, ipc_recv, ipc_str, register_peer,
                        start_daemon, stop_daemon)


SCOPES = "agent:observe,agent:launch,agent:message:owned,agent:message:granted,fleet:route"


def wait(check, timeout=5):
    deadline = time.monotonic() + timeout
    result = None
    while time.monotonic() < deadline:
        result = check()
        if result:
            return result
        time.sleep(.05)
    raise AssertionError(f"condition timed out: {result!r}")


def ok(ws, op, **params):
    response = ws.call(op, params)
    assert response["ok"], (op, response)
    return response["payload"]


def denied(ws, op, code="permission_denied", **params):
    response = ws.call(op, params)
    assert not response["ok"] and response["error"]["code"] == code, (op, response)


def connect(stack, path):
    client = stack.enter_context(closing(UnixWsClient(path)))
    welcome = client.recv_json()
    assert welcome["type"] == "welcome"
    return client, welcome


def seed(exe, root, fixture, harness="codex"):
    # Prepare an ordinary workspace with no terminal, then reopen the private
    # state under only the narrow grants, as a fresh confirmation client.
    proc, _, path = start_daemon(exe, root)
    try:
        with closing(UnixWsClient(path)) as owner:
            owner.recv_json()
            space = ok(owner, "space.create", name="Example", cwd=str(root))
            tab = ok(owner, "tab.create", space_id=space["space_id"], title="Tasks",
                     meta_json='{"private":"SECRET"}')
    finally:
        stop_daemon(proc)
    private = root / "work"
    private.mkdir(mode=0o700)
    (private / "fixture-only").touch()
    assert harness in ("codex", "claude", "agy")
    endpoint = private / harness
    shutil.copyfile(fixture, endpoint)
    endpoint.chmod(0o700)
    config = root / "state" / "agent-profiles.json"
    config.write_text(json.dumps({"profiles": [
        {"profile_id": "review", "label": "Review", "executable": str(endpoint),
         "harness": harness, "cwd": str(private), "space_ids": [space["space_id"]]}]}))
    config.chmod(0o600)
    return space["space_id"], tab["tab_id"], private


def cleanup_session(ipc, sid, directory):
    (directory / "stop").touch()
    # The first close on a running session signals it. Wait for exit before
    # closing so that the detached holder is reaped as well.
    with closing(UnixWsClient(str(Path(ipc).with_name("ws.sock")))) as ws:
        ws.recv_json()
        wait(lambda: all(s["session_id"] != sid or not s["alive"]
                         for s in ok(ws, "agent.snapshot")["sessions"]))
    with socket.socket(socket.AF_UNIX, socket.SOCK_STREAM) as s:
        s.settimeout(3)
        s.connect(ipc)
        s.sendall(ipc_encode(0, 1, struct.pack(">H", 8) + ipc_str("fixture-cleanup")))
        assert ipc_recv(s)[:2] == (1, 1)
        s.sendall(ipc_encode(13, 2, struct.pack(">Qi", int(sid), 15)))
        for _ in range(50):
            op, rid, _ = ipc_recv(s)
            if rid == 2:
                assert op == 31, op
                wait(lambda: not (directory.parent / "state" / "holders" /
                                  f"term-{sid}.sock").exists())
                return
        raise AssertionError("fixture close was not acknowledged")


def flags(exe, root):
    proc, _, path = start_daemon(exe, root, {"SIDE2_WS_V2_DEFAULT_SCOPES": "term:meta"})
    try:
        with closing(UnixWsClient(path)) as ws:
            ws.recv_json()
            ok(ws, "terminal.list")
            denied(ws, "terminal.clear_flags", session_id="99")
            denied(ws, "agent.snapshot")
    finally:
        stop_daemon(proc)


def exercise(exe, root, fixture, *, held=False, routed=False, draft=False,
             harness="codex", unbracketed=False):
    sp, tab, private = seed(exe, root, fixture, harness)
    if unbracketed:
        (private / "unbracketed").touch()
    if draft:
        (private / "draft").touch()
    with ExitStack() as stack:
        target, ipc, path = start_daemon(
            exe, root, {"SIDE2_WS_V2_DEFAULT_SCOPES": SCOPES},
            extra_args=["--holders"] if held else None)
        stack.callback(stop_daemon, target)
        args = {}
        if routed:
            hub, upstream, hub_path = start_daemon(
                exe, root / "hub", {"SIDE2_WS_V2_DEFAULT_SCOPES": SCOPES})
            stack.callback(stop_daemon, hub)
            register_peer(exe, upstream, ipc)
            args["host"] = "peer2"

            def ready():
                with closing(UnixWsClient(hub_path)) as consumer:
                    peers = consumer.recv_json()["agent_hosts"]
                    return any(h["host"] == "peer2" and h["supported"] and
                               h["connected"] for h in peers)

            wait(ready)
            path = hub_path
        ws, hello = connect(stack, path)
        assert "agent.v1" in hello["capabilities"]
        assert hello["workspace"] == {} and hello["terminals"] == [] and hello["hosts"] == []
        assert all(set(h) == {"host", "connected", "supported"} for h in hello["agent_hosts"])
        for op in ("terminal.clear_flags", "terminal.attach", "terminal.input", "terminal.key",
                   "terminal.paste", "terminal.list", "terminal.create", "terminal.close",
                   "tab.add_shell", "tab.create", "space.create", "workspace.get", "prompt.answer",
                   "prompt.list", "transcript.subscribe", "image.fetch", "image.upload", "buffer.get", "agent.list"):
            denied(ws, op, **args)
        if routed:
            denied(ws, "agent.snapshot", "invalid", host="Peer Two")
            denied(ws, "agent.snapshot", "unsupported", host="PEER2")
        denied(ws, "agent.snapshot", "invalid", host=False)
        ws.send_frame(1, b'{"type":"agent.snapshot","id":"a","id":"b"}')
        assert ws.recv_json()["error"]["code"] == "invalid"
        initial = ok(ws, "agent.snapshot", **args)
        assert initial["host"] == args.get("host", hello["peer_id"])
        assert initial["profiles"] == [{"profile_id": "review", "label": "Review",
                                        "harness": harness, "space_ids": [sp]}], initial
        assert initial["sessions"] == []
        assert "SECRET" not in str(initial) and str(root) not in str(initial)
        epoch = initial["epoch"]
        assert ok(ws, "agent.watch", epoch="1", after="0", **args)["reset"]
        launch = dict(**args, epoch=epoch, profile_id="review", space_id=sp, tab_id=tab,
                      request_id="launch-001")
        denied(ws, "agent.launch", "invalid", **launch, command="bad")
        denied(ws, "agent.launch", "invalid", **launch, argv=["bad"])
        denied(ws, "agent.launch", "invalid", **launch, cwd="/")
        disabled = {**launch, "request_id": "disabled"}
        (private / harness).chmod(0o600)
        denied(ws, "agent.launch", "profile_unavailable", **disabled)
        (private / harness).chmod(0o700)
        denied(ws, "agent.launch", "profile_unavailable", **disabled)
        rejection = ok(ws, "agent.request.get", request_id="disabled", **args)
        assert rejection["status"] == "rejected" and rejection["error"] == "profile_unavailable"
        # Re-evaluate launch policy on each request, including after the
        # configured executable is replaced or made writable by others.
        endpoint = private / harness
        endpoint.chmod(0o720)
        denied(ws, "agent.launch", "profile_unavailable", **{**launch, "request_id": "writable"})
        endpoint.chmod(0o700)
        endpoint.write_bytes(b"fixture data")
        denied(ws, "agent.launch", "profile_unavailable", **{**launch, "request_id": "non-native"})
        shutil.copyfile(fixture, endpoint)
        receipt = ok(ws, "agent.launch", **launch)
        assert receipt["status"] == "launched", receipt
        sid = receipt["session_id"]
        stack.callback(cleanup_session, ipc, sid, private)
        assert ok(ws, "agent.launch", **launch) == receipt
        assert ok(ws, "agent.request.get", request_id="launch-001", **args) == receipt
        denied(ws, "agent.launch", "request_conflict", **{**launch, "profile_id": "changed"})
        wait(lambda: (private / "received").exists())

        def current():
            snap = ok(ws, "agent.snapshot", **args)
            assert len(snap["sessions"]) == 1, snap
            entry = snap["sessions"][0]
            assert entry["owned"] and entry["session_ref"] == receipt["session_ref"]
            assert entry["space_id"] == sp and entry["tab_id"] == tab
            assert entry["session_id"] == sid and entry["name"] == "Review"
            assert "SECRET" not in str(snap) and str(root) not in str(snap)
            return entry

        send = dict(**args, epoch=epoch, session_id=sid, session_ref=receipt["session_ref"],
                    request_id="send-001", text="Review SECRET input.")
        if draft:
            wait(lambda: current()["state"] == "idle")
            assert not current()["can_message"]
            denied(ws, "agent.message", "not_ready", **send)
            assert not (private / "received").read_bytes()
            return

        wait(lambda: current()["can_message"])
        if unbracketed:
            # The holder must re-check native terminal mode, even after the
            # daemon recognizes the prompt. A refusal writes zero bytes.
            denied(ws, "agent.message", "not_ready", **send)
            assert not (private / "received").read_bytes()
            return
        if routed:
            direct, _ = connect(stack, str(root / "run" / "ws.sock"))
            denied(direct, "agent.message", **{k: v for k, v in send.items() if k != "host"})

        def report(state, outcome=None, target_sid=sid):
            command = [exe, "ctl", "--socket", ipc, "report-agent", target_sid,
                       "--state", state, "--source", "hook", "--harness", harness,
                       "--detail", "SECRET detail", "--external-id-from-hook"]
            body = {"turn_id": "SECRET opaque turn", "session_id": "SECRET conversation"}
            if outcome:
                body["outcome"] = outcome
            subprocess.run(command, input=json.dumps(body), text=True, check=True, timeout=5,
                           stdout=subprocess.PIPE, stderr=subprocess.PIPE)

        report("working")
        round_id = current()["round_id"]
        assert round_id and current()["round_source"] == "reported"
        denied(ws, "agent.message", "not_ready", **{**send, "request_id": "busy"})
        # A resumed hook can retain a stale local session number. Route an
        # unambiguous external id to the live terminal before queuing work.
        report("blocked", target_sid="999999")
        assert current()["needs_input"]
        denied(ws, "agent.message", "not_ready", **{**send, "request_id": "blocked"})
        assert not (private / "received").read_bytes()
        report("idle", "failed")
        last = current()
        assert last["outcome"] == "failed" and last["round_id"] == round_id
        assert last["round_state"] == "ended"
        denied(ws, "agent.message", "invalid", **{**send, "text": "first\rsecond"})
        denied(ws, "agent.message", "stale_target", **{**send, "session_ref": "old", "request_id": "old"})
        wait(lambda: current()["can_message"])
        before = ok(ws, "agent.snapshot", **args)
        if held and not routed:
            # Disconnect the writer before the holder can acknowledge. The
            # receipt must be finalized once, even if a descriptor is reused.
            writer, _ = connect(stack, path)
            pidfd = fixture_holder_pidfd(root, sid)
            signal.pidfd_send_signal(pidfd, signal.SIGSTOP)
            try:
                writer.send_frame(1, json.dumps(dict(type="agent.message", id="write", **send)).encode())
                assert writer.call("agent.snapshot", timeout=.7)["ok"]
                writer.close()
                assert ok(ws, "agent.request.get", request_id=send["request_id"])["status"] == "uncertain"
            finally:
                signal.pidfd_send_signal(pidfd, signal.SIGCONT)
                os.close(pidfd)
            def completed():
                receipt = ok(ws, "agent.request.get", request_id=send["request_id"])
                return receipt if receipt["status"] != "uncertain" else None
            posted = wait(completed)
        else:
            posted = ok(ws, "agent.message", **send)
        assert posted["status"] == "submitted", posted
        assert ok(ws, "agent.message", **send) == posted
        denied(ws, "agent.message", "request_conflict", **{**send, "text": "Changed"})
        expected = b"\x1b[200~Review SECRET input.\x1b[201~\r"
        wait(lambda: (private / "received").read_bytes() == expected)
        # Reconnect after an entire round occurred between polls.
        observer, _ = connect(stack, path)

        def replay():
            page = ok(observer, "agent.watch", **args, epoch=epoch, after=before["cursor"])
            assert not page["reset"] and not page["more"]
            assert "SECRET" not in str(page)
            events = [e["session"] for e in page["events"] if "session" in e]
            return events if any(s["round_id"] != round_id and s["round_state"] == "ended"
                                 for s in events) else None

        events = wait(replay)
        assert any(s["state"] == "working" and s["round_id"] == events[-1]["round_id"]
                   for s in events), events
        assert events[-1]["outcome"] is None
        assert ok(observer, "agent.message", **send) == posted
        assert (private / "received").read_bytes() == expected
        # A fast OSC-only round may complete without repainting the prompt.
        # Its ordered transitions must unlock the next distinct confirmation.
        wait(lambda: current()["can_message"])
        another = {**send, "request_id": "send-002", "text": "Another round."}
        assert ok(observer, "agent.message", **another)["status"] == "submitted"
        expected += b"\x1b[200~Another round.\x1b[201~\r"
        wait(lambda: (private / "received").read_bytes() == expected)
        assert not ws.events and not ws.binary_frames and not observer.events
        for file in (root / "state" / "agent-requests").iterdir():
            assert "SECRET" not in file.read_text()


if __name__ == "__main__":
    binary, inert = map(os.path.abspath, sys.argv[1:3])
    with tempfile.TemporaryDirectory(prefix="api-") as tmp:
        base = Path(tmp)
        flags(binary, base / "f")
        exercise(binary, base / "a", inert)
        exercise(binary, base / "b", inert, draft=True)
        exercise(binary, base / "c", inert, held=True, routed=True)
        exercise(binary, base / "d", inert, held=True)
        for harness in ("claude", "agy"):
            exercise(binary, base / (harness + "-direct"), inert, harness=harness)
            exercise(binary, base / (harness + "-held"), inert, harness=harness, held=True, routed=True)
            exercise(binary, base / (harness + "-draft"), inert, harness=harness, held=True, draft=True)
            exercise(binary, base / (harness + "-mode"), inert, harness=harness, held=True, unbracketed=True)
    print("agent.v1 UDS, PTY and fleet checks passed")
