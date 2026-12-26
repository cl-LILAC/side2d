#!/usr/bin/env python3
"""Capture isolated Phase 0 fixtures. No network, transcript or config access."""
import datetime
import fcntl
import json
import os
from pathlib import Path
import sys

root = Path(__file__).resolve().parent
harness, *args = sys.argv[1:]
if harness not in {"claude", "codex", "agy"}:
    sys.exit("expected claude, codex or agy")
if not Path.cwd().resolve().is_relative_to(root / "sandbox"):
    sys.exit("raw capture requires the spike sandbox")

notify = harness == "codex" and args[:1] == ["notify"]
raw = args[1] if notify else sys.stdin.read()
event = json.loads(raw)
record = {
    "utc": datetime.datetime.now(datetime.UTC).isoformat(),
    "side2_session_id": os.environ.get("SIDE2_SESSION_ID"),
    "argv": sys.argv[1:],
    "raw_json": raw,
}
os.umask(0o077)
logs = root / "logs"
logs.mkdir(exist_ok=True)
with (logs / f"{harness}.jsonl").open("a") as stream:
    fcntl.flock(stream, fcntl.LOCK_EX)
    stream.write(json.dumps(record) + "\n")
    stream.flush()

if harness == "agy" and event.get("hookEventName") == "PreToolUse":
    # Installed docs call 'allow' an automatic grant. There is no agreed
    # neutral result for this event. Never register this probe on that gate.
    sys.exit("unsupported agy PreToolUse observer (workspace hooks fail open)")
if not notify:
    result = {"decision": "stop"} if harness == "agy" and event.get("hookEventName") == "Stop" else {}
    print(json.dumps(result))
