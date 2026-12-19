# Agent API v1 for side2.v2

Proposed wire contract, 2026-12-19. Capability `agent.v1`. Same WebSocket,
top-level fields, `response` and `error` as [side2.v2](side2-v2.md). Every
request has a fresh RPC `id`. Omit `host` for local, or pass an exact peer ID
for a routed call (also needs `fleet:route`). Never retry a missing host
locally. Numeric IDs, epochs and cursors on the wire are decimal strings.
Use a separate snapshot and cursor for each host.

```json
{"type":"agent.snapshot","id":"1"}
{"type":"agent.watch","id":"2","host":"lab","epoch":"80","after":"9"}
{"type":"agent.launch","id":"3","host":"lab","epoch":"80","space_id":"5","tab_id":"9","profile_id":"review","request_id":"launch-018af134"}
{"type":"agent.message","id":"4","host":"lab","epoch":"80","session_id":"140","session_ref":"opaque","text":"Please review the pending changes.","request_id":"message-018af135"}
{"type":"agent.request.get","id":"5","host":"lab","request_id":"message-018af135"}
```

- `agent:observe` allows `agent.snapshot` and `agent.watch`. Snapshot payload
  has `host, epoch, cursor, spaces[], tabs[], sessions[], profiles[]`.
  Spaces have `space_id, name`, tabs `space_id, tab_id, title`, sessions
  `space_id, tab_id, session_id, session_ref, name, alive, harness, state,
  round_id, outcome, owned, can_message`. Unknown round IDs/outcomes are
  null. Names are display metadata only. Profiles have `profile_id, label`.
- `agent.watch` is a replayable poll from the exclusive cursor. Returns
  `host, epoch, cursor, reset, more, events[]`. Apply ordered events by `cursor`,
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
{"type":"response","id":"2","ok":true,"payload":{"host":"lab","epoch":"80","cursor":"10","reset":false,"more":false,"events":[{"cursor":"10","kind":"updated","session":{"space_id":"5","tab_id":"9","session_id":"140","session_ref":"80.1","name":"review","alive":true,"exit_status":null,"harness":"codex","state":"idle","needs_input":false,"round_id":"3","round_state":"ended","round_source":"reported","outcome":"completed","owned":true,"can_message":true}}]}}
```

- `state` is `working|idle|blocked|unknown|exited`. `needs_input` also covers
  pending questions. `exit_status` is the terminal exit code when known.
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
independent of server authorization. Implementation and fixtures forthcoming.
