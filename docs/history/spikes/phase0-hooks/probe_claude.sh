#!/usr/bin/env bash
# Run the documented init-only lifecycle, with no provider connection or user home.
set -euo pipefail
root=$(cd "$(dirname "$0")" && pwd)
mkdir -p "$root/sandbox"
dir=$(mktemp -d "$root/sandbox/claude-init.XXXXXX")
mkdir -p "$dir"/{home,tmp,.claude} "$root/logs"
chmod 700 "$root/logs"
logger="$root/side2-hook-logger.py"
python3 - "$dir/.claude/settings.json" "$logger" <<'PY'
import json, shlex, sys
from pathlib import Path
hook = {"type": "command", "command": shlex.quote(sys.argv[2]) + " claude", "timeout": 3}
events = {name: [{"matcher": match, "hooks": [hook]}] for name, match in
          [("Setup", "init"), ("SessionStart", "startup")]}
Path(sys.argv[1]).write_text(json.dumps({"hooks": events}))
PY
probe_id="phase0-$(basename "$dir")"
timeout 20 bwrap --unshare-all --die-with-parent --new-session --clearenv \
    --ro-bind /usr /usr --symlink usr/bin /bin --symlink usr/lib /lib --symlink usr/lib /lib64 \
    --dev /dev --proc /proc --bind "$dir" "$dir" --bind "$dir/tmp" /tmp \
    --ro-bind "$(readlink -f "$(command -v claude)")" /cli/claude \
    --ro-bind "$logger" "$logger" --bind "$root/logs" "$root/logs" \
    --chdir "$dir" --setenv HOME "$dir/home" --setenv PATH /usr/bin \
    --setenv SIDE2_SESSION_ID "$probe_id" --setenv CLAUDE_CODE_DISABLE_NONESSENTIAL_TRAFFIC 1 \
    /cli/claude --init-only --setting-sources project --settings "$dir/.claude/settings.json" --strict-mcp-config </dev/null
python3 - "$root/logs/claude.jsonl" "$probe_id" <<'PY'
import json, sys
from pathlib import Path
records = [json.loads(line) for line in Path(sys.argv[1]).read_text().splitlines()]
events = [json.loads(r["raw_json"]) for r in records if r["side2_session_id"] == sys.argv[2]]
assert {e["hook_event_name"] for e in events} == {"Setup", "SessionStart"}, "missing tagged hook"
for e in events:
    print(e["hook_event_name"], "keys=" + ",".join(sorted(e)))
PY
