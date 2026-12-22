# Agent API v1 for side2.v2

Check `welcome.capabilities` for `agent.v1`. Use the existing WebSocket,
top-level fields and response envelope in [side2.v2](side2-v2.md). Every
request has a fresh RPC `id`. Omit `host` for local, or pass an exact peer ID
for a routed call (also needs `fleet:route`). Never retry a missing host
locally. Numeric IDs, epochs and cursors on the wire are decimal strings.
Use a separate snapshot and cursor for each host. A caller with `agent:observe`
receives `welcome.agent_hosts[]` entries containing `host`, `connected` and
`supported`. Only authorized routes are included. Reconnect to refresh this
hint. A peer can go offline or be upgraded at any time. Never fall back to
another peer, the active pane, an alias or a terminal-input method.

## Requests

```json
{"type":"agent.snapshot","id":"1"}
{"type":"agent.watch","id":"2","host":"lab","epoch":"80","after":"9"}
{"type":"agent.launch","id":"3","host":"lab","epoch":"80","space_id":"5","tab_id":"9","profile_id":"review","request_id":"launch-018af134"}
{"type":"agent.message","id":"4","host":"lab","epoch":"80","session_id":"140","session_ref":"opaque","text":"Please review the pending changes.","request_id":"message-018af135"}
{"type":"agent.request.get","id":"5","host":"lab","request_id":"message-018af135"}
```

- `agent:observe` allows `agent.snapshot` and `agent.watch`. Snapshot payload
  has `host, daemon_id, epoch, cursor, active_space_id, spaces[], tabs[], sessions[], profiles[]`.
  Spaces have `space_id, name`, tabs `space_id, tab_id, title`, sessions
  `space_id, tab_id, session_id, session_ref, name, alive, harness, state,
  question_pending, round_id, outcome, owned, can_message`. Unknown round IDs/outcomes are
  null. Names are display metadata only. `profiles` is empty without launch
  permission. Each entry contains `profile_id, label, harness, space_ids`.
- `agent.watch` is a replayable poll from the exclusive cursor. Returns
  `host, daemon_id, epoch, cursor, reset, more, events[]`. Apply ordered events by `cursor`,
  persist only after processing. On `reset:true` fetch a new snapshot and
  mark pending observations indeterminate. No inference of success from
  silence, a restart or an idle prompt.
- `agent:launch` starts one server-defined profile in an existing tab in
  the specified space. No free-form command, argv, environment, directory,
  keystrokes or initial prompt. Use a separate message when the agent is ready.
- `agent:message:owned` covers only the caller's own launches.
  `agent:message:granted` covers explicitly allowed existing agent sessions.
  Both require the exact current session identity, a ready agent and one
  plain text message. No implicit focus or name-based resolution.
- Generate one durable `request_id` per confirmed intent. Preserve the exact
  host, epoch, target and payload for retries. Use `agent.request.get` to
  reconcile. Same request returns its original receipt, different content
  fails with `request_conflict`. Receipt fields include `host, request_id,
  status` and, when known, `session_id, session_ref`. `launched` indicates
  session creation, `submitted` local submission only. `uncertain` or a lost
  reply means do not send a second action automatically. No guarantee the
  agent read or completed a message.

## Reading a round

Each event has `cursor` and `kind`. Except for `workspace` (layout invalidation),
it also has `session` using the same schema as a snapshot entry. Event kinds
are `created`, `updated`, `detached`, `replaced`, `exited`, `removed` and
`workspace`. Drain pages while `more` is true. Advance to the response cursor
even if filtered events produce an empty page. A layout refresh must never
skip intervening pages. Watch the exact tuple `(host, epoch, session_id,
session_ref, round_id)`. A replacement or removal invalidates the old target.

```json
{"type":"response","id":"2","ok":true,"payload":{"host":"lab","daemon_id":"25","epoch":"80","cursor":"10","reset":false,"more":false,"events":[{"cursor":"10","kind":"updated","session":{"space_id":"5","tab_id":"9","session_id":"140","session_ref":"80.1","name":"review","alive":true,"exit_status":null,"harness":"codex","state":"idle","question_pending":false,"needs_input":false,"round_id":"3","round_state":"ended","round_source":"reported","outcome":"completed","owned":true,"can_message":true}}]}}
```

- `state` is `working|idle|blocked|unknown|exited`. `needs_input` also covers
  open prompts and asynchronous questions. `question_pending` is true when
  the terminal shows a supported inline question, even during `working`.
  This flag alone cannot end a round or authorize an answer. `can_message`
  stays false while it is set. `exit_status` is the terminal exit code when known.
- `round_id` is a target-local opaque string, assigned when a round is
  observed. `round_state` is `active|ended` and `round_source` is
  `observed|reported`. All three are null without a known round.
- `outcome` is `completed|failed|cancelled` only from a corresponding explicit
  report. An ended round can have a null outcome. A later update can add an
  outcome to the same round. Busy → unknown → busy retains the same identity.
- `active_space_id`, space `active_tab_id` and tab `active_session_id` are
  decimal strings or null. Unplaced sessions have null space/tab IDs.
  `harness` is nullable. A snapshot's `can_message` is advisory and rechecked
  on submission.

These grants do not confer terminal, transcript, workspace mutation, prompt
answer, administrative or general RPC access. Client confirmation UI is
independent of server authorization. These methods reject duplicate field
names, extra parameters and nested argument envelopes.

## Watching and reconnecting

1. Take a snapshot and retain its `epoch` and `cursor` together. Use the
   cursor from this API. The general v2 event cursor is independent.
2. Poll `agent.watch` with the last processed `after`. This is a finite poll.
   Drain `more` immediately and back off between empty pages. A target keeps
   1,024 changes in memory and returns up to 128 visible events per page.
   Hidden entries can advance the cursor. A `workspace` event contains no
   resource data. Refresh layout without skipping intervening session events.
3. After a disconnect use the same epoch and cursor on the same host.
   A future cursor, evicted history or a new epoch returns `reset:true`.
   Mark gaps explicitly and take a fresh snapshot. The journal preserves
   transitions observed by the daemon. A screen classifier can miss or
   misidentify work, particularly when a harness emits no explicit reports.
4. Match updates by the full session and round identity. The same ended round
   can gain an explicit outcome later. An agent replacement invalidates
   ownership and rotates `session_ref`. Restarting a target also rotates
   references, clears in-memory ownership and starts a new watch epoch.
   Persistent action receipts remain available for reconciliation.

A reporting hook can use `side2ctl report-agent` with `--round-id` (1–128
UTF-8 bytes) and optional `--outcome` on idle or exited reports. With
`--external-id-from-hook` the CLI also accepts `round_id`, `turn_id` or
`turnId` on the hook's JSON payload and an explicit final `outcome` when
idle. These identifiers are used for correlation. Observers receive opaque
round IDs. Reporting and clearing terminal flags require `term:write`.

## Choosing a destination

The target daemon loads `agent-profiles.json` from its state directory at
startup. The file is private, owned by the daemon user (mode `0600`), at most
64 KiB and contains up to 64 entries. Missing policy disables launches.
An invalid policy disables all profiles. An operator can supply a file like
the following, using paths and space IDs local to the target.

```json
{"profiles":[{"profile_id":"review","label":"Review","harness":"codex","executable":"/opt/tools/codex","cwd":"/srv/work","space_ids":["5"]}]}
```

A profile ID is 1–64 ASCII letters, digits, periods, underscores or hyphens.
The harness is `codex`, `claude` or `agy`. Use an absolute path named after
the harness, resolving to a native executable owned by root or the daemon
user with no set-ID or group/other write bits. Use an absolute working
directory and 1–128 positive decimal space IDs. The API exposes no path,
command, argument, environment or policy editor.

[Nanocoder](nanocoder.md) is observable in an ordinary terminal with
`can_message: false`. It has no managed launch profile. Adding a Nanocoder
entry to the policy would invalidate the entire profile list.

- Give an observer only `agent:observe`. Add `fleet:route` for remote methods.
  When restricting numeric resources on a remote credential, bind it to
  exactly one explicit host. The target enforces space and session filters.
- `agent:launch` requires an existing space and tab pair allowed by both
  the profile and caller. A session allowlist precludes new launches. A new
  pane is appended without changing focus. The client should wait for the
  returned exact session to become ready before offering to send text.
- `agent:message:owned` authorizes a caller's own launches for the current
  target epoch. The identity is bound to the issuing daemon and credential,
  never a display name. Local Unix callers under a single UID share identity.
- `agent:message:granted` also requires a nonempty explicit session allowlist.
  A broad credential alone does not opt existing sessions in. Use a separate
  restricted credential if the caller must also launch new sessions.
- An action requires the current `epoch`. A message also requires the exact
  current `session_id` and `session_ref`. The holder verifies a directly
  running native harness in the foreground, a recognized empty idle prompt,
  bracketed paste mode and no pending input. Legacy holders remain usable
  for observation but do not support guarded submission. Leave them running.
  Shell wrappers, drafts, approvals, unknown states and ambiguous attachments
  fail closed.

Message text is one UTF-8 line of 1–2,048 bytes. An ASCII first character
must be a letter or digit. Control characters, line separators, directional
overrides and invisible command prefixes are rejected. Send only the text.
The PTY owner performs a single bracketed paste plus carriage return. This
method accepts no raw key or terminal sequence.

## Confirming actions and resolving uncertain delivery

Use one opaque `request_id` (1–128 ASCII letters, digits, `.`, `-`, `_` or
`:`) for one confirmed operation across all methods and hosts for the issuing
credential. Save the intent before sending. A fresh transport `id` is allowed.
A retry must keep all action fields unchanged. A changed payload or target
with the same request ID returns `request_conflict`. A corrected request
requires fresh user confirmation and a new request ID.

```json
{"type":"response","id":"3","ok":true,"payload":{"host":"lab","epoch":"80","request_id":"launch-018af134","method":"agent.launch","space_id":"5","tab_id":"9","profile_id":"review","session_id":"140","session_ref":"80.1","status":"launched"}}
{"type":"response","id":"5","ok":true,"payload":{"host":"lab","epoch":"80","request_id":"message-018af135","method":"agent.message","session_id":"140","session_ref":"80.1","status":"uncertain"}}
```

A successful RPC can carry `uncertain`. A `submitted` receipt means the
complete write reached the local PTY. Only an independent agent response
can confirm processing. `launched` confirms creation and placement. Check
readiness separately. The initiating hub and target reserve the request on
disk before effects. Replays return the saved receipt or rejection. A read
via `agent.request.get` can settle an uncertain routed action without a
second write. Keep the original credential, hub, host and request ID.

| Result | Client action |
|---|---|
| `uncertain`, lost reply or timeout | Reconcile with `agent.request.get`. Never automatically issue another action. |
| `request_unknown` | Check the original route and credential. Absence of a receipt cannot prove non-delivery. |
| `rejected` | Read the receipt's `error`. A direct action rejection uses the v2 error envelope. |
| `stale_target`, `not_ready` | Refresh metadata and confirm the exact target again. |
| `invalid`, `permission_denied`, `profile_unavailable` | Correct the request or ask the operator to check local policy. |
| `unsupported`, `peer_unavailable`, `unavailable` | Recheck the selected host and its capability. |
| `ledger_unavailable` | Stop issuing actions. Ask the operator to check the private state directory. |

The private `agent-requests/` ledger retains a digest and a minimal receipt
per intent, excluding message bodies and bearer secrets. No automatic expiry
or eviction is performed. At 16,384 entries new reservations fail closed.
Preserve this directory through upgrades. Removing a reservation defeats
duplicate protection for that request.

## Compatibility and verification

The negotiated fleet capability uses bit 12. The holder submission feature
uses bit 13. Bit 14 is holder-only and advertises support for two more
empty prompt layouts. Claude can put a single nonbreaking space immediately
after the chevron. agy can leave blank rows below its ruled input box and
shortcuts footer. Both require the cursor in the empty input position.
The daemon checks this capability before offering readiness or submitting.
A restart keeps existing holders running. An older submission-capable
holder can still use previously supported layouts, but requires a new
session for the additional layouts. No prompt check can be bypassed by
sending a second confirmation or by using a fleet route.

Binary opcodes 140–143 follow the existing image upload pair.
No raw tunnel is granted by `fleet:route` alone. The agent RPC terminates on
one trusted target and cannot be nested. Older peers remain available to
their existing clients and do not accept agent requests.

The [wire vectors](../rust/crates/side2-proto/tests/wire_golden.rs) check
binary compatibility. The [directory tests](../rust/crates/side2-core/tests/agent_directory.rs)
exercise grants, session identity and replay. The [prompt tests](../rust/crates/side2-vt/tests/agent_prompts.rs)
cover empty prompts, drafts and questions. Run all three with `make test`.
The [WebSocket tests](../tests/agent_ws_test.py) exercise receipts, local
and routed requests with an [inert PTY fixture](../tests/agent_pty_fixture.cpp).
