# side2 Phone Protocol v1

> Historical reference for the retired phone bridge. The Rust daemon and
> SIDE2 Remote use the [side2.v2 client contract](side2-v2.md).

A small JSON-over-WebSocket protocol for driving a side2 desktop from a phone:
see which agents need attention, answer `side2_ask_user` questions, watch and
type into terminals, and read agent transcripts.

The protocol is defined by message shapes, not by a server. Two kinds of server
speak it:

* **`side2ctl ws-serve`**, the reference bridge. It runs on the desktop next to
  `side2d` and the phone reaches it directly, typically over Tailscale.
* **An aggregator** (planned: Switchyard). It fans several hosts into one
  socket using the same schema. See [Aggregators](#aggregators).

The bridge is a translator only. Every request maps onto side2d's binary RPC
(`shared/protocol.hpp`), and side2d remains the only owner of state.

## Running the bridge

```sh
side2ctl ws-serve [--listen ADDR:PORT] [--token TOKEN | --token-file PATH]
                  [--socket SOCK] [--print-token] [--allow-query-token]
                  [--tls-cert CHAIN --tls-key KEY] [--allow-cleartext-ws]
```

| flag | default | notes |
|---|---|---|
| `--listen` | `127.0.0.1:8782` | `0.0.0.0:8782`, a Tailscale IP (`100.x.y.z:8782`) or `[::]:8782`. Port `0` picks a free port. |
| `--token-file` | `~/.config/side2/phone_token` (`$XDG_CONFIG_HOME/side2/phone_token`) | Created on first run: 32 random bytes as 64 hex chars, mode `0600`, `O_EXCL`/`O_NOFOLLOW`. The bridge refuses an existing file that is not owned by you or is group/world accessible, and any token shorter than 16 characters. |
| `--token` | | Inline token. Visible in `ps`; prefer the file. |
| `--socket` | side2ctl's usual socket | The `side2d` to bridge to (`side2ctl --socket S ws-serve` also works). |
| `--print-token` | off | Prints `side2 phone bridge: token TOKEN` to stdout (for pairing, e.g. as a QR code). |

With a [service identity](side2-v2.md#tls-deployment) or an explicit
`--tls-cert` and `--tls-key` pair, the bridge listens on
`wss://HOST:PORT/v1` using TLS 1.3. It prints the effective scheme
and bind address on startup. Complete TLS and the HTTP upgrade within
five seconds. SIGINT and SIGTERM stop the service.

Limits: 32 phones at once, 16 KiB of HTTP headers, 1 MiB per message. A phone
that stops reading is paused at 4 MiB of queued output, which also stops
reading from side2d (side2d coalesces terminal frames meanwhile), and is
dropped at 64 MiB.

Each phone gets its own `side2d` connection (Hello `client_name = "side2-phone"`),
so attaches, sizing policy and subscriptions are per phone.

## Security

* **Transport.** Verify the WSS certificate chain and host identity
  before sending headers. Without a service identity the bridge allows
  cleartext on loopback only. An independently protected tunnel can use
  `--allow-cleartext-ws` for an explicit network bind.
* **Authentication.** Use an `Authorization: Bearer TOKEN` header. The
  bridge rejects query credentials by default. The temporary compatibility
  option `--allow-query-token` enables `?token=TOKEN` for old browser
  clients. Query strings may leak through logs. A missing or invalid
  credential returns `401 Unauthorized`. The bridge records the successful
  authentication method without the token. It rechecks active clients on
  changes to the credential files, including during idle periods. Managed
  grants must remain active with full legacy rights and no resource filters.
  Revocation closes the connection, with code 1008 when possible.
* **Scope.** A phone can do what the desktop user can do in a terminal: typing
  into a shell is arbitrary code execution. Treat the token like an SSH key.
  Rotate it by deleting the file and restarting the bridge.
* `transcript.tail` is confined by side2d to harness transcript roots under the
  daemon user's HOME (`~/.claude/projects`, `~/.codex/sessions`,
  `~/.gemini/antigravity-cli/brain`).

## Connection

```
GET /v1 HTTP/1.1
Upgrade: websocket
Connection: Upgrade
Sec-WebSocket-Version: 13
Sec-WebSocket-Key: ...
Sec-WebSocket-Protocol: side2.phone.v1      (optional; echoed when offered)
Authorization: Bearer TOKEN
```

Any path is accepted (`/v1` is conventional). Status codes: `101` switching
protocols, `401` bad or missing token, `400` not a WebSocket upgrade, `426`
unsupported `Sec-WebSocket-Version`, and `503` when side2d is unreachable.

Frames follow RFC 6455: client frames must be masked; fragmentation, ping/pong
and close are supported. Every message is a **UTF-8 JSON text frame**. Binary
frames close the socket with 1003. Invalid UTF-8 closes it with 1007, messages
over 1 MiB with 1009, and loss of side2d with 1011.

### Welcome

The first message from the server, sent once the daemon handshake has
finished, is a snapshot of everything a phone home screen needs:

```json
{
  "type": "welcome",
  "protocol": 1,
  "server": "side2ctl ws-serve",
  "host": "steam-machine1",
  "daemon_id": 7,
  "daemon_revision": 4,
  "sizing_policies": ["desktop-primary", "follow-active"],
  "active_space_id": 1,
  "spaces": [Space],
  "tabs": [Tab],
  "terminals": [TerminalSummary],
  "questions": [Question]
}
```

Push events (below) only start **after** `welcome`; anything that happened
earlier is already included in it. Clients should ignore unknown fields and
unknown `type`/`event` values: v1 may grow.

## Requests and responses

A request is `{"type": "...", "id": ANY, ...fields}`. `id` is optional and
echoed verbatim, so string and number ids both work. Requests are pipelined,
and responses may arrive interleaved with events:

```json
{"type": "response", "request": "inbox.list", "id": 2, "ok": true, "result": {...}}
{"type": "response", "request": "terminal.resize", "id": 3, "ok": false,
 "error": {"code": "sizing_policy", "message": "..."}}
```

Error codes:

| code | meaning |
|---|---|
| `bad_json`, `bad_request` | malformed message or field |
| `unknown_type` | unsupported request `type` |
| `stale` | the question was already resolved or the epoch moved on |
| `unknown_option` | `question.answer` `text` matches no option |
| `sizing_policy` | `terminal.resize` without `follow-active` |
| `invalid`, `missing`, `limit`, `io`, `version`, `revision_conflict` | side2d's own `ErrorCode` |

### `ping`
→ `{"pong": true}`. WebSocket-level pings are answered too.

### `inbox.list`
→ `{"terminals": [TerminalSummary], "questions": [Question]}`. This is the same
data as in `welcome`. Use it to refresh after reconnecting or backgrounding.

### `workspace.get`
→ `Workspace` (see `workspace.updated`).

### `space.create`

Creates a space on the target daemon. Supply a string `name` of 1–128 UTF-8
bytes after trimming surrounding whitespace. The optional string `cwd` defaults
to `""` and accepts up to 4096 bytes. Omit `template`, or pass `"none"` or
`""`, to create an empty space. The result is `{"space": Space}`.

For a starter tab, pass `"shell"`, `"claude"`, `"codex"`, or `"agy"`. The
result also contains `tab` and `session_id`. If the daemon creates the space
and the starter fails, the error response includes the created space in
`result.space`. Use its ID to retry with `tab.create`.

### `tab.create`

Supply the target `space_id` as an unsigned JSON integer. The optional
`template` defaults to `"shell"` and accepts the four starter templates above.
Omitting `cwd` or passing `""` uses the target space’s directory. A nonempty
`cwd` overrides it (up to 4096 bytes). The optional string `title` accepts
up to 256 bytes. An omitted or empty title uses the template’s default.

| Template | Default title | Command |
|---|---|---|
| `shell` | Shell | daemon’s default shell |
| `claude` | Claude | `claude` |
| `codex` | Codex | `codex` |
| `agy` | Antigravity | `agy` |

Both methods create terminal tabs with one keep-enabled pane and an initial
80×24 terminal. The tab carries the `template` label. Attach using
`terminal.attach` to receive frames for the returned `session_id`.
`tab.create` returns `{"tab": Tab, "session_id": id}`.

In fleet mode both requests require a known `host` even with one configured
host. Missing and unknown hosts and unsupported templates return `bad_request`.
Returned spaces and tabs carry `host`, and `tab.create` also includes it in
`result.host`.

### `question.answer`
Answers a pending `side2_ask_user` question.

| field | |
|---|---|
| `prompt_id`, `prompt_epoch` | from `Question` (both required) |
| one of `choice` / `option_index` (int), `text` (exact option text), `cancel: true` | |
| `request_id` | optional idempotency key (≤128 bytes); generated if absent |

→ `{"prompt_id", "prompt_epoch", "status": "answered" | "cancelled", "option_index"}`.

**Stale taps are rejected.** If the question was answered elsewhere (on the
desktop or another phone), withdrawn, or the epoch no longer matches, the
response has `ok: false`, `error.code = "stale"`, and the daemon's verdict in
`result` (`status: "already_resolved"`). Retrying with the same `request_id`
returns the original outcome.

### `terminal.attach`
`{"session_id", "sizing_policy"?: "desktop-primary" | "follow-active", "cols"?, "rows"?, "cell_w_px"?, "cell_h_px"?}`

Subscribes to a terminal. → `{"session_id", "sizing_policy", "generation", "cols", "rows"}`,
followed by a `terminal.snapshot` event. After that, `terminal.diff` events
arrive as the screen changes. Attaching again re-sends a snapshot and replaces
the policy.

Sizing policies:

* **`desktop-primary`** (default): the desktop owns the terminal size. The
  phone renders whatever `cols`×`rows` the frames report, by scaling or
  scrolling. `terminal.resize` is rejected.
* **`follow-active`**: the phone may resize the PTY, for example when it is
  the only active viewer. Optional `cols`/`rows` on attach resize immediately.
  The desktop sees the new size too; the last resize wins.

### `terminal.detach`
`{"session_id"}` → `{}`. Stops frames for that terminal.

### `terminal.input` / `terminal.paste`
`{"session_id", "text"}` (1..65536 bytes) → `{}`. `input` writes raw bytes, so
`"\r"` is Enter and `"\u0003"` is Ctrl-C. `paste` wraps them in
bracketed-paste markers when the application asked for them.

### `terminal.key`
`{"session_id", "key", "mods"?}` → `{}`. The key is encoded by the terminal
itself, so cursor-key mode, kitty keyboard protocol and similar are honoured.

* `key`: `Enter`/`Return`, `Escape`/`Esc`, `Tab`, `Backspace`, `Delete`,
  `Insert`, `Up`/`Down`/`Left`/`Right` (also `ArrowUp`...), `Home`, `End`,
  `PageUp`, `PageDown`, `Space`, `F1`–`F12`, a letter or digit, any printable
  ASCII character, or a single non-ASCII character. Names are case-insensitive.
* `mods`: array (`["ctrl", "shift"]`), string (`"ctrl+shift"`), or the Ghostty
  bitmask (shift 1, ctrl 2, alt 4, super 8). Aliases: `control`,
  `meta`/`option` = alt, `cmd` = super.

### `terminal.resize`
`{"session_id", "cols", "rows", "cell_w_px"?, "cell_h_px"?}` (2..1000) → `{}`.
Only honoured for terminals attached with `follow-active`; otherwise it fails
with `sizing_policy`.

### `transcript.find`
`{"session_id"?, "harness"?, "cwd"?, "external_session_id"?}` → `{"found", "path", "harness", "external_session_id"}`.

Finds the agent transcript (Claude Code / Codex / Antigravity JSONL) for a
terminal. Empty fields are filled from the terminal's detected agent and cwd.
`found: false` means none was found; that is not an error.

### `transcript.tail`
`{"path", "offset"?: 0, "max_bytes"?: 262144}` (4..1048576) → `{"data", "next_offset", "file_size", "truncated"}`.

Reads from `offset`. `data` always ends on a UTF-8 character boundary, so
bytes of a split character are held back and `next_offset` points at them.
Poll with the returned `next_offset`. `truncated: true` means `offset` was past
the end of the file (it was rotated or rewritten) and the read restarted from
the end.

## Events

### `terminal.snapshot` / `terminal.diff`

```json
{
  "type": "terminal.diff",
  "session_id": 3, "generation": 118, "cols": 120, "rows": 40, "active_screen": 0,
  "cursor": {"x": 4, "y": 39, "visible": true, "style": 0},
  "lines": [
    {"y": 39, "text": "$ ls", "runs": [{"t": "$ ", "fg": 2}, {"t": "ls"}]}
  ]
}
```

A snapshot carries every row and replaces the phone's view. A diff carries
only changed rows; replace those rows wholesale. Frames are coalesced, so
`generation` can skip values. A change in `cols`/`rows` means the terminal
was resized: reallocate the grid and expect a full repaint.

* `text`: the row as plain text, with trailing blanks trimmed (good enough
  for notification previews and search).
* `runs`: styled spans whose `t` values concatenate to the row (trailing
  unstyled blanks trimmed). Each run may carry:
  * `fg`/`bg`: a palette index (0–255) or `"#rrggbb"`; absent means the default colour.
  * `a`: attribute bits: 1 bold, 2 italic, 4 inverse, 8 strikethrough,
    16 faint.
  * `u`: underline style: 1 single, 2 double, 3 curly, 4 dotted, 5 dashed.
* Wide characters occupy two columns. Their spacer cell is omitted from `t`,
  so measure display width rather than counting code points.
* `active_screen`: 0 primary, 1 alternate (full-screen apps).
* `cursor.style` (Ghostty's visual style, as the desktop draws it): 0 bar,
  1 block, 2 underline, 3 hollow block.

The bridge sends a terminal's full screen as text rows, with no
screen-digest/checksum field (side2d has no `vt_screen_digest`). To verify
convergence, re-attach for a fresh snapshot.

### `terminal.summary`
Partial updates for one entry of `terminals`. Merge the present fields:

```json
{"type": "terminal.summary", "session_id": 3, "attention": true, "unread": false, "alive": true, "exit_status": -1}
{"type": "terminal.summary", "session_id": 3, "harness": "claude", "attention": true,
 "agent": {"state": "blocked", "harness": "claude", "detail": "...", "source": "...", "external_session_id": "...", "seq": 12}}
{"type": "terminal.summary", "session_id": 3, "alive": false, "exit_status": 0, "term_signal": 0}
```

### `workspace.updated`
A full `Workspace`, replacing the previous one:
`{"type": "workspace.updated", "workspace_rev", "active_space_id", "spaces": [Space], "tabs": [Tab]}`.

### `inbox.event`

```json
{"type": "inbox.event", "event": "question.opened", "question": Question}
{"type": "inbox.event", "event": "question.resolved", "prompt_id": 5, "prompt_epoch": 9,
 "status": "answered" | "cancelled" | ..., "option_index": 1}
{"type": "inbox.event", "event": "notification" | "bell", "session_id": 3, "title": "...", "body": "..."}
```

`question.resolved` is the cue to remove the question card, whoever answered
it. `notification` is an OSC 9/777 desktop notification from the terminal.

## Shapes

```
TerminalSummary = {session_id, cols, rows, alive, exit_status, generation,
                   attention, unread, agent?: Agent, harness?, tab_id?, space_id?, title?}
Agent           = {state: "idle"|"working"|"blocked"|"exited"|"unknown", harness, detail,
                   source, external_session_id, seq}
Question        = {prompt_id, prompt_epoch, session_id, question, options: [string], daemon_id}
Space           = {space_id, name, cwd, active_tab_id, tab_order: [tab_id], labels: {k: v}}
Tab             = {tab_id, space_id, title, pinned, labels: {k: v},
                   panes: [{kind: "terminal"|"editor"|"custom", session_id?, buffer_id?,
                            pane_name?, harness?, cwd?}]}
```

`attention` is true when the terminal asked for attention (bell, notification)
or its agent is `blocked`, for example waiting on a permission prompt or
question. It drives the phone's inbox.

All ids are unsigned integers that are unique within one daemon (`daemon_id`).

## Daemon mapping

| Phone | side2d (`shared/protocol.hpp`) |
|---|---|
| connect | `Hello{transcript_server_revision, "side2-phone"}` (retries v1) → `Welcome` |
| `welcome`, `inbox.list` | `TerminalList` + `AgentStatusList` + `PromptsRead` + `WorkspaceGet` |
| `workspace.get` | `WorkspaceGet` |
| `space.create` | `SpaceCreate` → `SpaceState`, optionally `TerminalCreate` + `TabCreate` + `WorkspaceGet` |
| `tab.create` | `WorkspaceGet` + `TerminalCreate` → `TerminalCreated`, then `TabCreate` → `TabState` |
| `question.answer` | `PromptAnswer` → `PromptResult` |
| `terminal.attach` | `TerminalAttach` (+ `TerminalResize` for follow-active) → `TerminalFrame` |
| `terminal.detach` | `TerminalDetach` |
| `terminal.input` / `paste` | `TerminalInputBytes` / `TerminalPaste` |
| `terminal.key` | `TerminalKeyEvent` (Ghostty key + mods, `action = press`) |
| `terminal.resize` | `TerminalResize` |
| `transcript.find` / `tail` | `TranscriptFind` / `TranscriptTail` (daemon revision ≥ 3) |
| `terminal.snapshot`/`diff` | pushed `TerminalFrame` |
| `workspace.updated` | `WorkspaceStateUpdated` |
| `terminal.summary` | `TerminalStatusUpdate`, `AgentStatusUpdate`, `TerminalExited` |
| `inbox.event` | `PromptOpened`, `PromptResult`, `TerminalSignal` (Notification, Bell) |

Buffers, layout, LSP, config sync and MCP traffic are not part of v1.

## Aggregators

A multi-host aggregator (for example Switchyard, connecting to each host's
bridge or directly to each `side2d` over SSH) speaks this same protocol to the
phone, with these conventions:

* Its `welcome` sets `"server"` to its own name and adds
  `"hosts": [{"host", "daemon_id", "status"}]`. The lists it merges
  (`terminals`, `questions`, `spaces`, `tabs`) carry a `"host"` field on each entry.
* Every request that names a terminal, question or transcript may carry
  `"host"`. A single-host bridge ignores the field. An aggregator routes on
  it and rejects a missing `host` with `bad_request` when ids would be ambiguous.
* Events gain `"host"` as well.
* Ids stay per daemon. `(host, session_id)` and `(host, prompt_id, prompt_epoch)`
  are the global keys.

A phone client written against a single bridge works against an aggregator
if it treats `host` as an opaque part of each id.
