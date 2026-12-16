# Transcript & Resume Test Fixtures

Archived from the legacy Lua UI reference implementation (`lua/ui/harness_transcript.lua`, `lua/ui/templates.lua`, `tests/harness_view.lua`, `tests/indicators_and_resume.lua`, and `tests/active_tab_resume.lua`) before `lua/ui/` removal in Phase 1.2.

These fixtures serve as the golden corpus for Phase 2 daemon-side `TranscriptStream` differential tests and session-resume parity across `side2d`, `cl-side2`, Generix, CADRLET, and `side2-remote`.

## Files

- `claude_sample.jsonl` — Claude Code on-disk JSONL transcript format.
- `codex_sample.jsonl` — OpenAI Codex rollout JSONL transcript format.
- `agy_generic_step_index.jsonl` — Antigravity `transcript.jsonl` format covering `step_index` correlation, `RUNNING -> DONE` in-place updates, planner boundaries, and unlabelled `GENERIC` FIFO pairing.
- `resume_cases.json` — Session resume argv rules, tab/space status aggregation, dormant/revisit/live-exit guards, host isolation, failure rollback, and external session ID / transcript path resolution edge cases.

---

## Expected Normalized Outputs

Verified directly against `lua/ui/harness_transcript.lua` (`bad_lines == 0` for all three files).

### 1. `claude_sample.jsonl` (`harness = "claude"`)

- **Metadata:** `model = "claude-opus-5-5"`, `session_id = "S1"`, `cwd = "/work/proj"`, `status_hint = "working"` (set on last user message `/clear`; prior assistant `end_turn` set `"idle"`).
- **Filtered lines (must NOT produce entries):** `permission-mode`, `api-request-blob` (including decoy `"type":"user"` inside nested text), `isMeta: true`, `isSidechain: true`, `<local-command-caveat>`, `system` (`stop_hook_summary`), `last-prompt`.
- **Entries (8 total):**
  1. `role = "user"`, `ts = "04:12"`, `text = "Fix the build please"`
  2. `role = "thinking"`, `ts = "04:12"`, `text = "Look at the Makefile first."`, `duration_ms = 1500`
  3. `role = "assistant"`, `ts = "04:12"`, `text = "I'll run the build:\n```sh\nmake -j8\n```\nDone — ok 👋"`
  4. `role = "tool"`, `name = "Bash"`, `call_id = "toolu_1"`, `summary = "make -j8"`, `done = true`, `is_error = true`, `v = 2`, `output = "main.c:3: error: expected ';'"`
  5. `role = "tool"`, `name = "Read"`, `call_id = "toolu_2"`, `summary = "/work/proj/main.c"`, `target = "/work/proj/main.c"`, `done = true`, `is_error = false`, `v = 2`, `output = "1\tint main(void) {"` (list-form `tool_result`)
  6. `role = "tool"`, `name = "Edit"`, `call_id = "toolu_3"`, `summary = "/work/proj/main.c"`, `target = "/work/proj/main.c"`, `diff != nil` (`@@\n-return 0\n+return 0;`), `done = true`, `is_error = false`, `v = 2`, `output = "Updated /work/proj/main.c"`
  7. `role = "assistant"`, `ts = "04:12"`, `text = "Fixed the missing semicolon."`
  8. `role = "meta"`, `ts = "04:12"`, `text = "/clear"`

### 2. `codex_sample.jsonl` (`harness = "codex"`)

- **Metadata:** `model = "gpt-6.2-sol"`, `session_id = "019a-c0de"`, `cwd = "/work/proj"`, `status_hint = "idle"` (`task_started -> working`, `task_complete -> idle`).
- **Filtered lines:** `session_meta` (metadata extracted in prefilter; decoy `"type":"message"` ignored), `turn_context` (model extracted in prefilter), `role = "developer"`, injected `# AGENTS.md instructions` and `<environment_context>...</environment_context>` user messages, `item_completed`, `token_usage_record`, `token_count`.
- **Entries (8 total):**
  1. `role = "user"`, `ts = "04:33"`, `text = "Add a test"`
  2. `role = "thinking"`, `ts = "04:33"`, `text = ""` (encrypted reasoning with empty `summary`)
  3. `role = "assistant"`, `ts = "04:33"`, `text = "Looking at the tests."`
  4. `role = "tool"`, `name = "exec_command"`, `call_id = "call_A"`, `summary = "ls tests"`, `done = true`, `is_error = false`, `v = 2`, `output` contains `"a_test.lua"`
  5. `role = "tool"`, `name = "apply_patch"`, `call_id = "call_B"`, `summary = "*** Begin Patch"`, `target = "tests/b_test.lua"`, `done = true`, `is_error = false`, `v = 2`, `output` contains `"Success. Updated the following files:"`
  6. `role = "tool"`, `name = "exec_command"`, `call_id = "call_C"`, `summary = "luajit tests/b_test.lua"`, `done = true`, `is_error = true` (non-zero exit code 1), `v = 2`, `output` contains `"assertion failed"`
  7. `role = "thinking"`, `ts = "04:33"`, `text = "**Checking** the failure"`
  8. `role = "assistant"`, `ts = "04:33"`, `text = "Added tests/b_test.lua."`

### 3. `agy_generic_step_index.jsonl` (`harness = "agy"`)

- **Metadata:** `model = "gemini-4-neon-high"`, `status_hint = "idle"`.
- **Filtered lines:** `CONVERSATION_HISTORY`, `EPHEMERAL_MESSAGE`.
- **Key behaviors exercised:**
  - `USER_INPUT` unwraps `<USER_REQUEST>...</USER_REQUEST>` and strips `<ADDITIONAL_METADATA>`.
  - `PLANNER_RESPONSE` at `step_index = 3` registers `tool_calls[i]` at expected result `step_index = 3 + i` (`4 -> run_command`, `5 -> read_file`), decoding JSON-stringified argument values (`"\"ls -la\"" -> "ls -la"`).
  - Out-of-order completion: `step_index = 5` (`read_file`) completes before `step_index = 4` (`run_command`).
  - In-place `RUNNING -> DONE` update: `step_index = 4` receives `status = "RUNNING"` (`v = 2`, `done = false`) and then `status = "DONE"` (`v = 3`, `done = true`) on the **same** entry without creating a duplicate.
  - Header stripping: leading `Created At:` and `Completed At:` lines are stripped from tool outputs.
  - Background task heuristic: `step_index = 7` (`schedule`) stays `status = "RUNNING"` with `"Tool is running as a background task"` and is marked `done = true`.
  - Planner boundary closure: `silent_tool` (second call of `step_index = 6`) never receives a `GENERIC` output; the next `PLANNER_RESPONSE` (`step_index = 9`) closes remaining `agy_pending` calls (`done = true`, `v = 2`, `output = nil`/empty).
  - Error step: `step_index = 10` (`status = "ERROR"`) sets `is_error = true`, `done = true`.
  - Unlabelled `GENERIC` FIFO fallback: the `PLANNER_RESPONSE` without `step_index` emits `grep_search` and `read_file` into `agy_pending`; two subsequent `GENERIC` lines without `step_index` attach to them in FIFO order.
- **Entries (13 total):**
  1. `role = "user"`, `ts = "04:06"`, `text = "Please list the files"`
  2. `role = "thinking"`, `ts = "04:06"`, `text = "Listing the directory first."`
  3. `role = "tool"`, `name = "run_command"`, `summary = "ls -la"`, `done = true`, `is_error = false`, `v = 3`, `output` starts with `"Command exited with code 0."` and contains `"main.c"`
  4. `role = "tool"`, `name = "read_file"`, `summary = "/work/proj/README.md"`, `target = "/work/proj/README.md"`, `done = true`, `is_error = false`, `v = 2`, `output = "Showing lines 1-1 of 1\n1: # Readme"`
  5. `role = "tool"`, `name = "schedule"`, `summary = "180"`, `done = true`, `is_error = false`, `v = 2`, `output = "Tool is running as a background task"`
  6. `role = "tool"`, `name = "silent_tool"`, `summary = "/work/proj/pending.txt"`, `target = "/work/proj/pending.txt"`, `done = true`, `v = 2`, `output = nil`
  7. `role = "system"`, `ts = "04:08"`, `text = "[Notice] Subagents were stopped."`
  8. `role = "tool"`, `name = "call_mcp_tool"`, `summary = "side2"`, `done = true`, `is_error = true`, `v = 2`, `output = "Encountered error in step execution: permission_denied"`
  9. `role = "tool"`, `name = "grep_search"`, `summary = "main"`, `done = true`, `is_error = false`, `v = 2`, `output = "main.c:1: int main(void) {}"`
  10. `role = "tool"`, `name = "read_file"`, `summary = "/work/proj/main.c"`, `target = "/work/proj/main.c"`, `done = true`, `is_error = false`, `v = 2`, `output = "1: int main(void) { return 0; }"`
  11. `role = "thinking"`, `ts = "04:09"`, `text = "Summarize."`
  12. `role = "assistant"`, `ts = "04:09"`, `text = "There are two files: `README.md` and `main.c`."`
  13. `role = "meta"`, `ts = "03:40"`, `text = "Context compacted"`

### 4. `resume_cases.json`

Structured JSON cases capturing:
- `resume_argv_cases`: CLI resume argv construction for `claude`, `codex`, `agy`, and custom `keep.argv`.
- `status_aggregation_cases`: tab/space `blocked`, `working`, `unread`, `running` counts and `clear_flags` scoping on visited tabs.
- `visit_and_resume_cases`: dormant background tabs/spaces, `auto_resume_tabs = false`, one-leaf-per-visit split recovery + `register_session`, anti-loop revisit suppression, `state.seen` + `status.was_alive` live-exit guards, per-host state isolation (`local` vs `remote`), launch failure error tracking, and orphan terminal cleanup when `tab_update` fails.
- `external_session_id_matching_cases`: exact `session_id` vs cross-dir lookup vs `cwd` newest fallback, `/var/home/` -> `/home/` and `file://` normalization, shell-injection rejection in `safe_id`, Codex cwd precedence over newer unrelated rollouts, Antigravity `history.jsonl` workspace matching, and explicit `override` precedence.
