"""End-to-end regression for a shutdown AGY process holding a resumed chat.

Run with python3 tests/agent_resume_test.py dist/side2d. All terminal,
diagnostic and transcript files live in the temporary daemon's HOME.
"""
from contextlib import closing, ExitStack
import json
import os
from pathlib import Path
import shutil
import sys
import tempfile
import termios
import time
import tty


def entry(index):
    return json.dumps(dict(step_index=index, type="PLANNER_RESPONSE",
                           content=f"reply {index}")) + "\n"


def simulate(role, cid, filename):
    """Model the native process, including its open files and PTY discipline."""
    base = Path.home() / ".gemini/antigravity-cli"
    name = f"{cid}-{role}"
    log = (base / "log" / filename).open("a")
    os.dup2(log.fileno(), 1)
    os.dup2(log.fileno(), 2)

    def record(file, line):
        print(f"I1224 15:50:16.898630    1494 {file}.go:123] {line}", file=log, flush=True)

    if role.startswith("old"):
        # Keep a real presence descriptor open even after shutdown.
        os.open(base / "presence" / f"{cid}.lock", os.O_WRONLY | os.O_CREAT, 0o600)
    if role.startswith("old") and role != "old-live":
        attrs = termios.tcgetattr(0)
        attrs[3] |= termios.ICANON | termios.ECHO
        termios.tcsetattr(0, termios.TCSANOW, attrs)
    else:
        tty.setraw(0)

    if role != "shared":
        record("conversation_manager", f"Streaming conversation {cid}")
        record("server", f"Starting conversation update stream for {cid}")
    if role.startswith("old") and role != "old-live":
        record("server", "Language server shutting down")
        record("conversation_manager", f"Stream completed for {cid}, clearing ResponsePending")
        record("common", "Terminal gone, shutting down")
    if role == "old-child" and os.fork() == 0:
        time.sleep(60)
        os._exit(0)
    (base / name).write_text(str(os.getpid()))
    while True:
        data = os.read(0, 4096)
        if not data:
            return
        with (base / f"{name}.input").open("ab") as out:
            out.write(data)


if __name__ == "__main__" and len(sys.argv) == 5 and sys.argv[1] == "--simulate":
    simulate(*sys.argv[2:])
    sys.exit(0)

from mcp_test_client import Bridge
from ws_v2_test import (
    UnixWsClient, register_peer, start_daemon, stop_daemon, track_fixture_holder,
)


def wait(fn, timeout=10):
    end = time.monotonic() + timeout
    while time.monotonic() < end:
        if result := fn():
            return result
        time.sleep(.1)
    raise AssertionError(f"timed out waiting for {fn}")


def tool(bridge, op, **args):
    r = bridge.tool("side2_" + op, **args)
    assert not r.get("isError"), r
    return r["structuredContent"]


def ok(client, op, **args):
    r = client.call(op, args)
    assert r["ok"], r
    return r["payload"]


def run(exe, root, held=False, routed=False, guards=False, disabled=False):
    home = root / "home"
    base = home / ".gemini/antigravity-cli"
    for folder in ("log", "presence"):
        (base / folder).mkdir(parents=True)
    agy = home / "agy"
    shutil.copy(sys.executable, agy)
    args = ["--holders"] if held else []
    if disabled:
        args.extend(["--auto-close-exited", "off"])
    with ExitStack() as stack:
        proc, sock, ws = start_daemon(exe, root, extra_args=args)
        stack.callback(stop_daemon, proc)
        m = Bridge(exe.with_name("side2ctl"), sock)
        stack.callback(m.close)
        m.initialize()
        local = stack.enter_context(closing(UnixWsClient(ws)))
        local.recv_json()
        client, peer = local, {}
        if routed:
            hub, upstream, gateway = start_daemon(exe, root / "hub")
            stack.callback(stop_daemon, hub)
            register_peer(str(exe), upstream, sock)
            client = stack.enter_context(closing(UnixWsClient(gateway)))
            client.recv_json()
            peer = {"host": "peer2"}

        def listing():
            return {int(s["session_id"]): s for s in tool(m, "list_terminals")["terminals"]}

        # Retain a pidfd fallback in case a failed assertion or a lost daemon
        # connection prevents normal teardown through the test socket.
        held_processes = stack.enter_context(ExitStack())

        def cleanup():
            # A close on a live terminal only signals the child. Close the
            # exited records too, before the temporary state directory goes
            # away and the detached holders can no longer be reached.
            for sid, session in listing().items():
                if session["alive"]:
                    ok(local, "terminal.close", session_id=str(sid), signal="SIGKILL")
            wait(lambda: not any(s["alive"] for s in listing().values()))
            for sid in listing():
                ok(local, "terminal.close", session_id=str(sid))
            if held:
                holders = root / "state" / "holders"
                wait(lambda: not any(holders.glob("term-*.sock")))
        stack.callback(cleanup)

        def spawn(cid, role, n, space=False):
            argv = [str(agy), "-I", str(Path(__file__).resolve()), "--simulate", role, cid,
                    f"cli-20261224_{n:06d}.log"]
            if role == "writer" and held and n == 2:
                # A real job-control shell keeps the successor as its foreground job.
                argv = ["/bin/bash", "-mc", '"$@"; exit "$?"', "bash", *argv]
            args = dict(cwd=str(home), title=role, argv=argv)
            if space:
                result = tool(m, "create_space", name="fixture", **args)
            else:
                result = tool(m, "create_tab", space_name="fixture", **args)
            if held:
                track_fixture_holder(held_processes, root, result["session_id"])
            wait((base / f"{cid}-{role}").exists)
            return int(result["session_id"])

        def chat(cid):
            path = base / "brain" / cid / ".system_generated/logs/transcript.jsonl"
            path.parent.mkdir(parents=True)
            path.write_text("".join(map(entry, range(1, 251))))
            return path

        def identity(n):
            return f"01a295ff-0000-7000-8000-{n:012d}"

        cid = identity(1)
        transcript = chat(cid)
        old = spawn(cid, "old", 1, space=True)
        wait(lambda: listing()[old]["agent_status"]["external_session_id"] == cid)
        if routed:
            wait(lambda: any(p["id"] == "peer2" and p["state"] == "connected"
                             for p in ok(client, "fleet.status")["hosts"]))
        original = ok(client, "transcript.subscribe", session_id=str(old), limit=250, **peer)
        assert len(original["entries"]) == 250
        # The CLI updater can rename the original binary while it is running.
        agy.rename(home / "agy.123456.old")
        shutil.copy(sys.executable, agy)
        new = spawn(cid, "writer", 2)

        if disabled:
            time.sleep(9)
            assert set(listing()) == {old, new}
            print("agent_resume_test: automatic close disabled PASS", flush=True)
            return
        if not held:
            # An unreferenced holder can still own the presence lock.
            tool(m, "close_pane", session_id=old, terminate_terminal=False)
        if guards:
            # Same directory and ID alone are insufficient to close either TUI.
            for i, role in [(2, "old-live"), (3, "old-shared"),
                            (4, "old-ambiguous"), (5, "old-missing"), (6, "old-child")]:
                other = identity(i)
                if i != 5:
                    chat(other)
                spawn(other, role, i * 10)
                spawn(other, "writer", i * 10 + 1)
                if i == 3:
                    spawn(other, "shared", i * 10 + 1)
                if i == 4:
                    spawn(other, "second", i * 10 + 2)
            ask = Bridge(exe.with_name("side2ctl"), sock)
            stack.callback(ask.close)
            ask.initialize()
            seq = ask.send("tools/call", {"name": "side2_ask_user",
                           "arguments": {"session_id": old, "question": "Fixture question?",
                                         "options": ["Yes", "No"]}})
            prompt = local.wait_event(lambda e: e["event"] == "prompt.created")["payload"]
            assert int(prompt["session_id"]) == old
            before = set(listing())
            time.sleep(8)
            assert set(listing()) == before
            result = ok(local, "prompt.answer", prompt_id=prompt["prompt_id"],
                        prompt_epoch=prompt["prompt_epoch"], request_id="test-1", option_index=0)
            assert result["status"] == "answered" and not ask.reply(seq).get("isError")
        else:
            before = {old, new}

        wait(lambda: old not in listing(), 18)
        stopped_pid = int((base / f"{cid}-old").read_text())
        wait(lambda: not Path(f"/proc/{stopped_pid}/exe").exists())
        removed = client.wait_event(lambda e: e["event"] == "terminal.removed"
                                    and int(e["payload"]["session_id"]) == old)
        assert removed["payload"]["cause"] == "conversation_resumed"
        assert set(listing()) == before - {old}
        assert all(s["alive"] for s in listing().values())
        assert listing()[new]["agent_status"]["external_session_id"] == cid
        after = ok(client, "transcript.subscribe", session_id=str(new), limit=250, **peer)
        assert after["entries"] == original["entries"]
        assert not (base / f"{cid}-writer.input").exists()
        ok(client, "terminal.input", session_id=str(new), data="foobar\r", **peer)
        sent = base / f"{cid}-writer.input"
        wait(lambda: sent.exists() and sent.read_bytes() == b"foobar\r")
        with transcript.open("a") as out:
            out.write(entry(251))
        event = client.wait_event(lambda e: e["event"] == "transcript.entries")
        assert event["payload"]["subscription_id"] == after["subscription_id"]
        assert event["payload"]["entries"][-1]["markdown"] == "reply 251"
        assert sent.read_bytes() == b"foobar\r"
        assert ok(client, "transcript.unsubscribe", session_id=str(old), **peer)["removed"] == 0
        assert not any(e.get("event") == "transcript.entries" for e in client.events)
        print(f"agent_resume_test: held={held} routed={routed} guards={guards} PASS", flush=True)


if __name__ == "__main__":
    binary = Path(sys.argv[1]).absolute()
    with tempfile.TemporaryDirectory(prefix="s2-resume-") as d:
        run(binary, Path(d) / "local")
        run(binary, Path(d) / "held", held=True, routed=True, guards=True)
        run(binary, Path(d) / "off", disabled=True)
