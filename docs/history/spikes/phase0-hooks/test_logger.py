#!/usr/bin/env python3
"""Replay sanitized fixtures only. No harness or model runs in this test."""
import json
import os
from pathlib import Path
import subprocess
from uuid import uuid4

root = Path(__file__).resolve().parent
cwd = root / "sandbox"
cwd.mkdir(exist_ok=True)
tag = f"fixture-{uuid4()}"
cases = [
    ("claude", {"hook_event_name": "PermissionRequest", "tool_name": "Bash"}, {}),
    ("codex", {"hook_event_name": "Stop", "stop_hook_active": False}, {}),
    ("agy", {"hookEventName": "PostToolUse", "toolCall": {"id": "q1", "name": "ask_question", "args": {}}}, {}),
    ("agy", {"hookEventName": "Stop", "fullyIdle": True}, {"decision": "stop"}),
    ("codex", {"type": "agent-turn-complete", "turn-id": "t1"}, None),
]
for harness, payload, expected in cases:
    raw = json.dumps(payload, indent=2)
    args = [harness] if expected is not None else [harness, "notify", raw]
    process = subprocess.run([root / "side2-hook-logger.py", *args], cwd=cwd,
                             input=raw if expected is not None else "", text=True,
                             env={**os.environ, "SIDE2_SESSION_ID": tag},
                             capture_output=True, check=True)
    assert (json.loads(process.stdout) if process.stdout else None) == expected
    rows = (root / "logs" / f"{harness}.jsonl").read_text().splitlines()
    assert any(r["side2_session_id"] == tag and r["argv"] == args and
               r["raw_json"] == raw and r["utc"].endswith("+00:00")
               for r in map(json.loads, rows))
print(f"PASS {len(cases)} fixture transports, replies, session tags and raw records")
