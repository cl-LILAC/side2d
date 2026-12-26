# 0B · Native harness hooks and phone answers

**Conclusion, 2026-12-09.** All three harnesses have a documented way to observe lifecycle events. A notification, a tool call about to run, and an answerable on-screen prompt are three different events. Use native hooks for context, the live terminal for human interaction, and a SIDE2-owned MCP question for the first phone card that must deliver a choice exactly once. A VT digest and epoch can reject a stale client request. They cannot atomically bind PTY bytes to a prompt inside an independently running CLI.

## Verified empirically (this host)

| Harness | Installed binary | Experiment | Result |
| --- | --- | --- | --- |
| Claude | `2.1.340 (Claude Code)` | `probe_claude.sh` runs `claude --init-only` with project settings, an empty home and no network. | **Two real invocations.** Setup (`init`) and SessionStart (`startup`) both inherited the probe's `SIDE2_SESSION_ID` and accepted the logger's `{}`. |
| Codex | `codex-cli 0.175.0` | Offline `codex exec --skip-git-repo-check --ephemeral "Phase 0 startup fixture"` with an isolated project hook. | Reported untrusted project configuration disabled. No tagged hook fired before the 8-second cutoff (exit 124). No trust was granted. |
| Antigravity | `1.5.27` | Offline `agy -p "Phase 0 startup fixture" --print-timeout 3s` with an isolated workspace hook. | Requested authentication. No tagged hook fired before the outer 8-second cutoff (exit 124). No login performed. |

The startup probes used Bubblewrap with a private network namespace and no mounted user home. Each saw only its executable, system binaries/libraries, and spike-local data. The logger inspects stdin, its own argv, and one environment variable. The raw records live in the ignored `logs/` directory. It never follows a transcript or artifact path.

**Real sanitized Claude stdin** (all observed keys retained, paths and opaque identifiers replaced):

```json
{"cwd":"/fixture","hook_event_name":"Setup","session_id":"example","transcript_path":"/fixture/transcript.jsonl","trigger":"init"}
```

```json
{"cwd":"/fixture","hook_event_name":"SessionStart","session_id":"example","source":"startup","transcript_path":"/fixture/transcript.jsonl"}
```

Both produced stdout `{}` and exit 0. No live question, approval, denial, desktop cancellation or phone answer was triggered in these tests. The separate `test_logger.py` replay exercises stdin, Codex notify argv, event-specific stdout, UTC, raw payload preservation and session tagging for five fixtures. It verifies the logger only.

## Verified from official docs/source

Every contract below is documentary unless explicitly identified above as captured. Sources are the [Claude hooks reference](https://code.claude.com/docs/en/hooks), [Codex hooks reference](https://learn.chatgpt.com/docs/hooks), [Codex notification configuration](https://learn.chatgpt.com/docs/config-file/config-advanced), [Google's CLI hooks reference](https://antigravity.google/docs/hooks/) and the installed Antigravity manual at `~/.gemini/antigravity-cli/builtin/skills/agy-customizations/docs/hooks.md`.

| Contract | Claude Code | Codex CLI | Antigravity CLI |
| --- | --- | --- | --- |
| Settings | `~/.claude/settings.json`, project `.claude/settings.json`, personal project override `.claude/settings.local.json`. A top-level `hooks` object groups events. | `$CODEX_HOME/hooks.json` (default `~/.codex/hooks.json`), trusted project `.codex/hooks.json` or inline `[hooks]` in the corresponding TOML layer. Project trust and hook-definition review both matter. | `~/.gemini/config/hooks.json` or project `.agents/hooks.json`. The top-level key names a hook bundle. Tool events contain matcher/hook groups; lifecycle events contain a flat handler array. |
| Matching and timeouts | Tool names on Pre/Post/PermissionRequest; notification type on Notification. Exact name/list or regex. Stop has no matcher. Default command timeout for these events is 600 s. | Tool-name regex on Pre/Post/PermissionRequest (`Bash`, `apply_patch` with Edit/Write aliases, MCP names). Stop ignores matcher. Default 600 s for these command hooks. Interrupt defaults to 1 s, allowed 1–3 s. | Tool-name regex on Pre/Post, e.g. `^ask_question$`. Other listed events ignore matcher. Synchronous shell commands, cwd is the hooks file's directory, default 30 s. |
| Common stdin | Snake case. Usually `session_id`, `cwd`, `transcript_path`, `hook_event_name`, plus event-dependent fields such as `permission_mode`. | Snake case. `session_id`, nullable `transcript_path`, `cwd`, `hook_event_name`, `model`; turn events also have `turn_id` and relevant events have `permission_mode`. | Camel-case protojson. `conversationId`, `workspacePaths`, `transcriptPath`, `artifactDirectoryPath`, `modelName`, `lastUserInput`, `hookEventName`, `cwd`. Treat transcript/artifact locations as opaque. |
| Permission and questions | PermissionRequest includes tool name and input, optionally permission suggestions; it omits the tool-use ID. PreToolUse for `AskUserQuestion` includes `tool_use_id` and `tool_input.questions`. Permission suggestions do not enumerate the actual dialog buttons. | PermissionRequest includes `tool_name`, `tool_input`, `turn_id`; description is optional. Pre/Post carry `tool_use_id`. The installed release's source defines synchronous and asynchronous question tools, with different argument and completion semantics (below). | No documented PermissionRequest event. PreToolUse includes `toolCall.{id,name,args}` and `stepIdx`; it fires before executing the tool even if no approval will appear. `ask_question` takes questions with options. PostToolUse repeats the tool call ID and can include `error`. |
| Control and no-op | A passive command returns `{}` with exit 0. PermissionRequest can return `hookSpecificOutput.decision.behavior` (allow/deny). For AskUserQuestion, a supported structured answer preserves the original questions and adds an answers map in updatedInput, paired with allow. | Passive observer returns `{}` or empty stdout where supported. Stop takes JSON. PermissionRequest can return the named event and allow/deny decision. Updated input, updated permissions and interrupt on this event are reserved and can fail closed. | PostToolUse accepts `{}`; Stop accepts a string decision and only `continue` forces another turn. Use `{"decision":"stop"}` to finish. PreToolUse has a required decision. There is a documentation conflict over `allow` (below). |
| Attention / turn end | Notification filters include `permission_prompt` (about 6 s of inactivity) and `idle_prompt` (about 60 s). Notification sends `message`, optional `title`, and `notification_type`. Stop includes `stop_hook_active` and last assistant message. | Stop includes `stop_hook_active` and nullable `last_assistant_message`. Separate TOML `notify` transports turn completion as one JSON **argv** value. Built-in TUI attention can use OSC 9 or BEL and can depend on focus. | Stop includes `terminationReason`, `executionNum`, `fullyIdle`, possible `error` and `continuationActive`. No documented Notification event in the installed hook set. Treat observed terminal notifications as generic attention. |

### Sanitized contract examples

The following are constructed examples. Only the two Claude startup objects above came from live hook stdin.

**Claude · PreToolUse**. A passive listener replies `{}`. The original questions may be available in this hook before the question is visible.

```json
{"session_id":"s1","cwd":"/fixture","transcript_path":"/fixture/log.jsonl","permission_mode":"default","hook_event_name":"PreToolUse","tool_name":"AskUserQuestion","tool_use_id":"q1","tool_input":{"questions":[{"header":"Format","question":"Which output?","options":[{"label":"Text","description":"Readable text"},{"label":"JSON","description":"Machine-readable"}],"multiSelect":false}]}}
```

**Codex · PermissionRequest**. Passive stdout is `{}`. A decision on this same callback would use `{"hookSpecificOutput":{"hookEventName":"PermissionRequest","decision":{"behavior":"deny","message":"Declined"}}}`. SIDE2 should abstain in its observation hook.

```json
{"session_id":"s2","turn_id":"t1","cwd":"/fixture","transcript_path":null,"model":"fixture","permission_mode":"default","hook_event_name":"PermissionRequest","tool_name":"Bash","tool_input":{"command":"pwd","description":"Show the current directory"}}
```

**Codex · notify**. One trailing argv string contains the object below. No stdin or stdout protocol for answering. Use `notify = ["/path/to/side2-hook", "codex", "notify"]` only if the user chooses that integration.

```json
{"type":"agent-turn-complete","thread-id":"s2","turn-id":"t1","cwd":"/fixture","input-messages":["Summarize"],"last-assistant-message":"Done"}
```

**Antigravity · PostToolUse**. Passive stdout is `{}`. For PreToolUse the same tool envelope arrives before execution with `hookEventName` set to `PreToolUse`. Google documents question/options at the CLI level. Treat the detailed option object shape as version-specific until captured in a live CLI.

```json
{"conversationId":"s3","workspacePaths":["/fixture"],"transcriptPath":"/fixture/log","artifactDirectoryPath":"/fixture/artifacts","modelName":"auto","lastUserInput":"Choose a format","hookEventName":"PostToolUse","cwd":"/fixture","stepIdx":4,"toolCall":{"id":"q1","name":"ask_question","args":{"questions":[{"question":"Which output?","options":[{"id":"text","text":"Text"},{"id":"json","text":"JSON"}],"is_multi_select":false}]}}}
```

**Two contract details change the design.**

- In Codex 0.175.0, `request_user_input` accepts `questions[{id,header,question,options:[{label,description}]}]` and awaits a response. `request_user_input_async` accepts `questions[{title,options?:[string]}]` and returns `{"accepted":true}` after publishing. A post-tool event for the async call would acknowledge publication, and cannot retire a card on the assumption that the human answered. Both are local function tools; the release registry supplies generic pre/post payloads. Availability by mode/client and actual delivery through the installed CLI remain unverified. [Release tool registry](https://github.com/openai/codex/blob/rust-v0.175.0/codex-rs/core/src/tools/registry.rs) · [Blocking tool](https://github.com/openai/codex/blob/rust-v0.175.0/codex-rs/core/src/tools/handlers/request_user_input.rs) · [Async tool](https://github.com/openai/codex/blob/rust-v0.175.0/codex-rs/core/src/tools/handlers/request_user_input_async.rs)
- Google's public docs say PreToolUse `allow` defers to normal policy. The shipped 1.5.27 manual calls the same value an automatic allow. Neither text gives an unambiguous passive decision for this installed version. Leave the PreToolUse observer unregistered until a disposable authorized test verifies normal approvals still appear. The logger explicitly declines that event with a diagnostic; workspace hook failures are documented to fail open. It supports passive SessionStart/PostToolUse and Stop. Never use a permission override or synthesize a denial merely to collect a notification. [CLI decision contract](https://antigravity.google/docs/hooks/#pretooluse)

## Proposed side2-hook and side2d protocol (Phase 4)

Launch each terminal with a fresh SIDE2 session ID and `SIDE2_SOCKET`. Invoke `side2-hook <claude|codex|agy> event` with one provider object on stdin. Use `side2-hook codex notify '<json>'` for the argv-based notifier. Select the event from its documented field; ignore unknown types. Capture only an allowlist of fields for a normalized event. Raw logging in this spike is confined to isolated fixtures. Production ingress should omit transcripts, full assistant responses, and arbitrary tool arguments from ordinary telemetry.

Use a user-owned Unix socket in a private runtime directory, peer UID check, and length-prefixed UTF-8 JSON (32-bit big-endian length, maximum 64 KiB). The hook has a short local delivery deadline (proposed 100 ms), drops oversized input and returns that event's normal passive response if the daemon is offline. It never waits for the phone. A sample ingress message and phone reply follow:

```json
{"v":1,"type":"hook.event","event_id":"e7","session_id":"pty-42","harness":"claude","event":"PreToolUse","provider_session":"s1","turn_id":null,"tool_call_id":"q1","tool":"AskUserQuestion","questions":[{"id":"0","text":"Which output?","options":[{"id":"0","label":"Text"},{"id":"1","label":"JSON"}]}]}
```

```json
{"v":1,"type":"prompt.answer","request_id":"r9","daemon_id":"d1","session_id":"pty-42","prompt_id":"p7","prompt_epoch":12,"vt_screen_digest":"sha256:…","answers":[{"question_id":"0","option_id":"1"}]}
```

1. **Publish.** Scope records to daemon incarnation and session. Match provider call/turn IDs where provided. An early hook creates a candidate. A matching visible prompt may supply context for a read-only card. OSC, BEL, turn completion and uncorrelated notifications can only raise attention. Duplicate ingress must not recreate a dismissed prompt.
2. **Invalidate.** Serialize desktop input, resize, child exit, PTY reads, hook events and mobile actions per session. Before forwarding desktop input, atomically advance the epoch and invalidate outstanding actionable cards. Also invalidate on terminal screen switch, relevant screen change, interrupt, session loss, superseding prompt or positively correlated completion. Prompt identity includes the viewport, active screen, prompt text/options and selection. The digest is secondary to a monotonic epoch: identical successive screens are possible. Broadcast dismissal immediately, allow conservative false dismissals, and discard late hooks for retired generations.
3. **Answer.** For a SIDE2-owned MCP question, serialize both desktop and mobile decisions against the same pending request. Validate all guards and option IDs, atomically consume, record an idempotent result for `request_id`, then deliver through the original request. Send `already_resolved` on a stale choice; a duplicate accepted request gets its stored result. Cancel pending requests on client disconnect or daemon restart. A transparent native harness hook can still be the source of informational cards.
4. **Terminal fallback.** Native CLIs may resolve or replace a prompt without an immediately visible screen transition. Even after draining PTY output and checking the digest, a child can change state before it consumes a key. Guarded synthetic keys therefore cannot prove the spec's zero-misfire invariant. For these cards, open the correct live terminal. Actual user input follows the normal terminal path. Revisit one-tap native answers only for an official per-request reply channel with tested cancellation, or an explicitly owned single-resolver interaction.

| Harness | When to show / retire | Recommended answer route |
| --- | --- | --- |
| Claude | Create a candidate at PreToolUse/PermissionRequest. PostToolUse for the same question can retire it. A manual denial can lack a completion hook; invalidate before desktop input and on context loss. PermissionRequest lacks `tool_use_id`. | Passive hook + open native terminal. Claude documents hook/host first-decider semantics for SDK permission hosts; that does not establish equivalent cancellation for the interactive TUI. A blocking PreToolUse question adapter would delay the native prompt. |
| Codex | PermissionRequest or visible question provides context. Retire synchronous tool-use candidates on correlated completion, and observe Interrupt and turn changes. For async questions, immediate PostToolUse is insufficient to show resolution. | Passive hook + live terminal. A blocking PermissionRequest delays normal approval flow. Never convert a completion notification or async acceptance into a permission decision. |
| Antigravity | Where the PreToolUse decision contract is validated, match `ask_question`; retire at PostToolUse with the same `toolCall.id`, or conservatively on desktop input, cancellation or session change. On 1.5.27 start with terminal attention, PostToolUse and Stop. | Live terminal or a SIDE2-owned MCP question. Hooks run synchronously; waiting inside PreToolUse stalls the tool that would present the question. |

**Remaining empirical gate.** For each supported interactive version, record one question, one permission request, desktop answer, Escape/denial, a repeated identical prompt and disconnect. Deliver an old tap after each transition. Until that experiment proves a correlated reply for a given harness, keep that harness's native cards informational.
