# side2.v2 client contract

The [gateway](../rust/crates/side2-net/src/ws_v2.rs) handles the connection.
[Dispatch](../rust/crates/side2-net/src/ws_v2_dispatch.rs) implements the methods.
[Operations](../rust/crates/side2-core/src/ops.rs) defines method scopes and replay rules.
See [desktop operations](desktop-v2.md) for the local desktop extensions.

## Connection and envelopes

Upgrade GET /v2 with the WebSocket subprotocol `side2.v2`. Mask client frames.
The local Unix socket checks peer credentials. TCP requires an Authorization
Bearer header. On the Unix socket a supplied Bearer header also selects token
permissions. Query-string tokens are rejected. Invalid credentials return HTTP
401. Open clients can be disconnected on expiry or revocation. Complete TLS
and HTTP upgrade within five seconds. The server accepts up to 64 clients,
reserving the last four slots for local connections. The HTTP header limit
is 8 KiB and the incoming WebSocket message limit is 4 MiB.

For TCP, verify the certificate chain and DNS or IP subject alternative name
before sending HTTP headers on every candidate route. Never retry a failed
WSS connection with cleartext WS. See [RFC 6455 section 10.6](https://www.rfc-editor.org/rfc/rfc6455.html#section-10.6)
and [RFC 9525](https://www.rfc-editor.org/rfc/rfc9525.html).

## TLS deployment

To enable TLS on the configured TCP listeners, install a private
directory `$XDG_CONFIG_HOME/side2/wss` (default `~/.config/side2/wss`)
owned by the service user, mode `0700`. Put the PEM chain in
`chain.pem` and the private service key in `key.pem`, mode `0600`.
Stage the directory on the same filesystem, verify the SANs, chain,
matching key and expiry, then rename it into place and restart the
daemon. This directory alone does not open any ports. With the identity
present the daemon requires TLS on all configured WebSocket TCP ports,
including loopback. Explicit certificate
paths override the installed pair. An incomplete pair stops startup.
Supply clients with the **public** issuer certificate separately. Do
not distribute the issuer's key or a server's key to clients.

Without this installation, cleartext sockets are restricted to loopback
by default. A separate encrypted tunnel can explicitly opt in to
`--allow-cleartext-ws` on its protected interface. This option never
overrides an installed WSS identity.

For a WSS-only listener, supply a PEM leaf certificate followed by its
intermediates, and a separate, unencrypted, user-owned private key with
mode `0600`. The service key is separate from mesh credentials. The
certificate must cover each hostname or IP used to reach this daemon.
Include a subject key identifier and an authority key identifier in each
issued service certificate. A matching name and trusted issuer alone can
still fail strict client verification. Test the leaf and each configured
address against the same public CA file your clients use before switching.

```sh
openssl verify -CAfile ca.pem -x509_strict -purpose sslserver -verify_hostname "$DNS_NAME" chain.pem
openssl verify -CAfile ca.pem -x509_strict -purpose sslserver -verify_ip "$IP_ADDRESS" chain.pem
```

```sh
side2d daemon --ws-v2-tls-listen 0.0.0.0:8787 \
  --ws-v2-tls-cert /path/to/chain.pem --ws-v2-tls-key /path/to/key.pem
```

A migration may also set `--ws-v2-listen` for a second listener. That
listener uses TLS if the service identity is installed or
`--ws-v2-tls` is set. Otherwise it is **cleartext**. Protect it with a
separately authenticated encrypted route and retire it after migration.
For services already using an explicit TCP listener, the environment
variables `SIDE2_WS_V2_TLS_LISTEN`, `SIDE2_WS_V2_TLS_CERT` and
`SIDE2_WS_V2_TLS_KEY` provide the same three parameters. Command-line
values take precedence. Environment alone never opens a local-only daemon.
Missing, invalid, mismatched or permissive key files prevent startup.
Using only `--ws-v2-tls` with the original listener still selects the
mesh identity unless a service certificate and key are supplied. The
generated mesh certificate may lack a suitable subject alternative name.

Inspect `listeners` in the peer-credential Unix welcome for effective
addresses and TLS flags. `unavailable` names optional stores that failed
to load. Repair the original files and restart to resume their operations.
A preserved holder still being probed appears as a pending
`kind: "holder"` recovery. It never causes a second shell to launch.

The per-client send budget is 8 MiB including control frames. Stalled sends
time out after 30 seconds. Idle TCP clients receive an empty Ping after
120 seconds and must return an empty Pong within 30 seconds. The optional
`--ws-v2-idle-ping-ms` interval accepts 100 through 86400000 ms. Shorter
intervals reduce the Pong deadline to at most one interval.

### Read-only deployment check

Run `side2ctl doctor --json` as the service user before and after each
restart. It reports the running v2 listeners, optional store failures,
recovery counts, active token lifetime counts (including v1-only
credentials), and active and total mesh pins. A null field means unknown.
A zero next expiry means no active token has a scheduled expiry. The
Rust daemon has retired the v1 phone bridge. Legacy metadata in the
report cannot establish whether an older binary is running or a port
negotiated TLS. Verify the chain and each configured DNS or IP identity
from the clients' routes. Confirm plaintext is rejected and a
missing bearer receives HTTP 401 inside TLS before using a credential.

The hub is trusted to authorize forwarded requests. Session IDs are
local to an owner. A resource-filtered token needs a single explicit
remote host for supported remote terminal operations. A matching
session number on a different owner confers no access. The peer
authenticates the hub and relies on that authorization decision.

## Requests and replies

Use decimal strings for unsigned 64-bit IDs, generations, revisions, epochs
and cursors to avoid precision loss. Requests also accept JSON unsigned
integers. Dimensions, row indices, option indices and key codes are JSON
integers. Booleans are JSON booleans. UTF-8 strings carry text. Extra fields
may be added. Examples below show a request and the two possible reply shapes.

```json
{"type":"terminal.list","id":"7","host":"lab"}
{"type":"response","id":"7","ok":true,"payload":{"host":"lab","terminals":[]}}
{"type":"response","id":"7","ok":false,"error":{"code":"permission_denied","message":"..."}}
```

Use a unique request ID per connection. The server echoes its original type.
Keep the requested method, connection generation and host until completion.
Some payloads omit the host. An absent host targets the hub. Peer routes
require fleet:route in addition to the operation scope. Bare numeric session
grants apply locally. For a routed session grant use one explicit peer ID
and a supported direct terminal or agent operation. Space ownership, desktop-only
operations and other grants can further restrict these calls.

The first text message has type `welcome` and includes protocol, peer_id,
daemon_id, boot_id, epoch, cursor, capabilities (string array), workspace,
terminals and hosts filtered for the caller. Treat it as a new baseline.
For each connected authorized host request workspace.get, terminal.list
and prompt.list. Apply the three snapshots independently in any reply order.
Key entities by peer and ID. Drop outstanding requests when a connection
ends. Preserve drafts, reattach visible terminals and fetch fresh snapshots.

The optional `buffer_review` boolean is false on the headless Rust daemon.
The desktop flag still grants workspace operations on the local Unix socket.
Older desktop builds may omit `buffer_review` and implement the editor APIs.

On the local Unix socket, a desktop using same-user peer credentials starts
receiving authorized events for a remote host when it requests that host's
`terminal.list`. These include terminal lifecycle, unread and agent state
updates even when no pane is open. The snapshot includes the peer's current
`unread` and `attention` flags when known. Reading leaves both flags intact.
Repeated requests reuse one binding per connection and peer. Listing never
attaches a terminal or subscribes to a transcript.
Process events while waiting for the snapshot. Request the list again after
either end reconnects. Bearer clients retain their existing behavior.

Agent clients can use the [agent.v1 contract](agent-v1.md) independently
of the full workspace and terminal APIs. Discover targets through
`welcome.agent_hosts` and obtain a separate snapshot and watch cursor for
each one. `term:meta` permits reading metadata. Clearing flags and publishing
an agent report, including via binary IPC, require `term:write`.

`question_pending` is an optional boolean on agent status, welcome and routed
list rows. A visible inline Codex question can coexist with `working` or
`idle`. Preserve the flag across partial updates, clear it on explicit false
or exit and treat a missing flag on a new session as false. This is a
best-effort observation of a visible question counter or answer editor.
A hidden or clipped control can be missed. The field has no question text
or answer action. Open the terminal to reply. Opening it or clearing flags
does not answer the question. The binary fleet protocol keeps its existing
record layout and qualifies the activity source with `+question`. V2 keeps
`source` and `question_pending` separate.

## Requests

The table lists primary fields at the top level. A question mark marks an
optional field. Names ending in _id take decimal IDs except opaque strings
such as peer_id, token_id, invite_id and request_id. Labels use arrays of
objects with string key and value. Clients also accept the old string map.
Arrays of arguments and options contain strings. The server uses zero-based
indices. Desktop methods require local peer credentials at the hub.

| Method | Request fields | Successful payload |
|---|---|---|
| ping | nonce? | echoed nonce, server_ms, epoch, cursor |
| resume | epoch, cursor | resync_required, epoch, cursor, events[] |
| workspace.get | — | workspace_rev, active_space_id, spaces[], tabs[] |
| workspace.recover_sessions | session_id?, dry_run? | mode, pending, recovered, failed |
| space.create | name, cwd?, labels?, meta_json? | space |
| space.rename | space_id, name | space |
| space.delete | space_id | deleted, space_id |
| space.select | space_id | applied |
| tab.create | space_id, title, pinned?, labels?, nodes[]? or session_id?, pane_name?, meta_json? | tab |
| tab.rename | tab_id, title | tab |
| tab.close | tab_id | closed, tab_id |
| tab.select | space_id, tab_id | applied |
| tab.update | tab_id, workspace_rev, nodes[], active_leaf, title?, pinned? | updated tab |
| tab.add_shell | tab_id, name?, cwd?, argv[]? or command?, cols?, rows? | tab_id, session_id, active_shell_index |
| tab.select_shell | tab_id, session_id or index | selected shell |
| terminal.list | — | host, terminals[] |
| terminal.create | argv[]?, cwd?, cols?, rows? | session_id |
| terminal.attach | session_id, binary_frames?, stream_id?, sizing_policy?, cols?, rows?, cell_w_px?, cell_h_px? | host, session_id, attached, cols, rows, generation, binary_frames, then snapshot. Needs `term:write` when it resizes, or when the session is still waiting for lazy reboot recovery and the attach would start it |
| terminal.detach | session_id | host, session_id, detached |
| terminal.input | session_id, data or bytes or text | session_id |
| terminal.key | session_id, key, action?, mods?, utf8? | session_id |
| terminal.paste | session_id, text or utf8 | session_id |
| terminal.resize | session_id, cols, rows, cell_w_px?, cell_h_px? | session_id |
| terminal.signal | session_id, signal | session_id, signal |
| terminal.rename | session_id, name | session_id, name |
| terminal.close | session_id, signal? | session_id, closed |
| terminal.clear_flags | session_id (requires term:write) | session_id |
| terminal.scrollback | session_id, start_row?, max_rows? | session_id, start_row, total, rows[] with y and text |
| agent.list | — | agents[] |
| agent.snapshot | — | host, daemon_id, epoch, cursor, active_space_id, spaces[], tabs[], sessions[], profiles[] |
| agent.watch | epoch, after | host, daemon_id, epoch, cursor, reset, more, events[] |
| agent.launch | epoch, space_id, tab_id, profile_id, request_id | action receipt |
| agent.message | epoch, session_id, session_ref, text, request_id | action receipt |
| agent.request.get | request_id | action receipt |
| prompt.list | — | prompts[] |
| prompt.answer | prompt_id, prompt_epoch, option_index, request_id | prompt_id, prompt_epoch, status, option_index |
| transcript.subscribe | session_id or path, harness?, epoch?, cursor?, limit? | subscription_id, session_id, epoch, cursor, resync_required, meta, entries[] |
| transcript.unsubscribe | subscription_id, session_id or path | removed count |
| image.fetch | path, cwd?, max_bytes? | path, mime_type, data_base64, mtime_ms |
| image.upload | session_id, mime_type, data_base64 | host, session_id, path, mime_type, size_bytes |
| buffer.list | — | buffers[] (empty on headless builds) |
| buffer.highlights, buffer.proposals, buffer.annotations, buffer.diagnostics | buffer_id | empty items[] on headless builds |
| buffer.open, buffer.get, buffer.resolve | legacy editor requests | unavailable when buffer_review is false |
| fleet.status | — | local, hosts[] |
| daemon.stats | — | uptime_ms, slow_threshold_ms, loop, last_minute, sections[], terminals, ipc_clients, ws_clients, agent_ledger {entries, capacity} |
| fleet.peer.upsert | peer_id, ssh, label?, auto_connect? | peer description |
| fleet.peer.remove | peer_id | id, removed |
| fleet.peer.reconnect | peer_id | id, reconnecting |
| token.issue | label, scopes, spaces[]?, space_ids[]?, session_ids[]?, hosts[]?, ttl_ms?, v1_only? | token metadata and one-time secret |
| token.list | — | token metadata |
| token.revoke | token_id | revocation status |
| mesh.identity | — | peer_id, fingerprint, public key and listener |
| mesh.invite | label, addr?, ttl_ms?, scopes? | invite and one-time secret |
| mesh.join | addr, fingerprint, invite_id, secret, label?, endpoints[]? | joined peer |
| mesh.list | — | trusted peers and invitations |
| mesh.revoke | peer_id | revocation status |
| mesh.ping | peer_id or addr and fingerprint | peer response |
| mesh.publish_release | binary_path, manifest or manifest_json or manifest_path | manifest, notified_peers |
| mesh.sync_release | peer_id or peer_addr and peer_fingerprint, apply? | release sync result |
| mesh.update_status | — | updater status |
| mesh.config_publish | bundle or bundle_json, force_resolve? | publication result |
| mesh.config_sync | peer_id or peer_addr and peer_fingerprint, namespace?, force_resolve? | per-namespace results |
| mesh.config_status | — | configuration status |
| mesh.config_rollback | namespace | restored bundle status |

A session-scoped transcript subscription requires session_id and server-side
resolution. To answer a prompt, verify the rendered host, session, prompt_id,
prompt_epoch and option again. Use -1 to cancel. Keep the same request_id
when explicitly retrying the same choice. A prompt can be resolved elsewhere.

For Antigravity, open the terminal that owns the conversation. If an
inferred match belongs to another live terminal, `transcript_unverified`
means the caller must choose a shell. Never redirect to another shell by
matching its working directory alone. The owner prefers a complete
`transcript_full.jsonl` alongside the compact log when their last step and
record type agree. A literal `<truncated N bytes>` inside text can originate
in the compact file. This is independent of the history window and cursor.

A `watcher_unavailable` reply means the owning host could not establish
file notifications. Check its inotify instance, watch and open file limits.
After freeing resources, request the subscription again. The daemon can
acquire its notification descriptor after startup.

For [Nanocoder](nanocoder.md), subscribe by `session_id` to the foreground
process with `transcript:read` and, for a routed session, `fleet:route`.
The optional launcher publishes saved conversation snapshots. Accept a
new epoch and replace the previous entries on `reset`, even when the
new list is empty. Do not cache the runtime path or infer a recovery ID.
Keep input in the terminal. The chat stream is read-only.

## Uploading an image to a running shell

Check for `image_upload` in the welcome capabilities. A request on the existing
v2 connection requires `term:write` for the target shell, plus `fleet:route`
for a peer. The hub checks the same host and session grants as terminal
input. It requires `WireCapImageUpload` on the peer before forwarding the
new binary request. Upgrade both daemons for a routed upload.

Use only these top-level fields. Supply the canonical host ID from the welcome
or fleet listing. Omitting `host` selects the connected daemon. Aliases, nested
parameters, path and filename fields are rejected. The example abbreviates
the image and random filename.

```json
{"type":"image.upload","id":"37","host":"lab","session_id":"7","mime_type":"image/png","data_base64":"iVBOR..."}
{"type":"response","id":"37","ok":true,"payload":{"host":"lab","session_id":"7","path":"/tmp/side2-images-1000-abc123def456/s7-....png","mime_type":"image/png","size_bytes":12345}}
```

Send canonical padded base64 of one still PNG. The file limit is 2 MiB
before base64, 4096 pixels per side and 4,194,304 pixels total. The owner
checks the PNG signature, chunk boundaries and checksums, exact end marker,
dimensions and full pixel decode in its bounded file worker. It rejects
animation, iCCP, zTXt and iTXt chunks. Clients should re-render selected
images to remove original metadata before transmission.

The owner creates a file with mode `0600` in a private `0700` directory.
The path format is `/tmp/side2-images-<uid>-<12 hex>/s<session_id>-<32 hex>.png`
with lowercase hex and a fresh random suffix. The directory is scoped to
the daemon state root. Uploads share a 128-file and 64 MiB budget. Each new
upload prunes generated files at least 24 hours old. System temporary file
cleanup may remove them sooner. The agent needs access to the same user’s
temporary directory on the owner.

The v2 error `image_storage_full` indicates that the upload budget is
exhausted. Wait for expiry or clear unneeded files on the owner.
`image_unsupported` indicates that the selected peer needs an update.

An upload writes no PTY input. Match the reply to the request and verify
the host, session, file size, type and generated path before adding the
path to an editable prompt. Only send the prompt on explicit user action.
A timeout can leave a temporary file. Never replay uploads automatically.

The Rust workspace pins the PNG decoder in Cargo.lock. The static
builder checks the resulting runtime dependencies.

## Events and attachment lifetime

Events have type `event`, event name, host, epoch, cursor and object payload.
A resume response may require full resynchronization. Transcript cursors are
per stream. Refresh peer snapshots after fleet changes.

| Event | Meaning |
|---|---|
| workspace.updated | Replace this peer's workspace including layout and labels. |
| fleet.updated | Refresh the affected peer's metadata and connection state. |
| terminal.created | Start a new lifecycle for session_id. |
| terminal.status | Merge status fields such as alive, attention, unread, agent_state, question_pending, detail and harness. |
| terminal.exited | Retain the terminal and its exit status. |
| terminal.detached | The terminal may still be alive. |
| terminal.removed | Invalidate attachments and suppress later updates until creation or an authoritative snapshot. |
| terminal.frame | Apply the host-qualified JSON frame for a text attachment. |
| prompt.created | Store prompt_id, prompt_epoch, session_id, question and options. |
| prompt.resolved | Remove only the matching host, ID and epoch. |
| transcript.entries | Use subscription_id, session_id, epoch, change_cursor, reset, meta and entries. |
| buffer.changed | Refetch the affected buffer_id on the desktop. |

When the server advertises `stream_id`, a multiplexing client may supply
a unique nonzero u64 stream_id on each binary attach. Bind it to the requested
peer and session before polling. Retire the binding on replacement, detach,
failure, removal or disconnect. Ignore unmatched IDs. For older peers use
separate connections per host or host-tagged JSON when session IDs overlap.
A remote attach completes only when the owner returns the matching session
snapshot. Its dimensions and generation appear in the success response just
before that frame. A replacement or detach cancels an outstanding request.
A missing session, disconnection or four-second timeout returns an error
and retires the binding. Wait for the snapshot before drawing the stream.

Local and remote `terminal.signal` require `term:signal`. The owner rejects
zero and exited terminals and preserves their history. A peer must negotiate
`WireCapTerminalSendSignal` (bit 9). An older peer returns a version error
and receives no close request.

Binary messages begin with a 32-byte little-endian S2F2 header. Offsets 0–3
contain ASCII S2F2. Byte 4 holds snapshot, alternate screen, cursor visible
and stream trailer in bits 0–3 respectively. Byte 5 is cursor style. Five
u16 values at offset 6 give cols, rows, cursor x, cursor y and dirty row
count. Session ID and generation are u64 at offsets 16 and 24. With bit 3
set, the final eight bytes are the negotiated u64 stream ID.

Each changed row begins with u16 y and run count. Each run contains four
bytes each of foreground and background, one byte each of attributes,
underline, wide and reserved, followed by u16 cell count, u16 UTF-8 byte
count and that many text bytes. Empty text repeats blanks. A wide base
(wide 1) followed by a continuation (wide 2) consumes exactly two cells.
Do not print the continuation or count combining marks as columns.
[Capture the shared fixture](../tests/capture_v2_fixture.py) with a private daemon.
The first row contains é界A with A at zero-based column 3.

## Errors and retries

Use error.code for policy. The message is diagnostic text. Permission errors
use permission_denied. Missing entities can return not_found or missing.
Invalid arguments return invalid. Stale tab edits return revision_conflict. Limits may
surface as limit or invalid. Unsupported operations may return unsupported.
I/O failures use io or outcome_unknown. Disconnects can also leave the
outcome of writes unknown. Reconcile with a read before deciding to retry.
Never automatically replay input, creation, answers or deletion. After an
acknowledged edit, a failed refresh requires only a new read. Read the workspace again after a revision conflict and ask the user to
reapply the intended edit to the refreshed tab.

The owner checks the workspace revision on tab.update, tab.rename and
tab.select_shell using WireCapTabUpdateIfRevision (bit 8). Space renames,
shell additions and conditional last-shell closes use WireCapWorkspaceEdits
(bit 10). The owner checks before spawning an additional shell. A stale
request starts no process. The hub and CLI report an error
if a required capability is missing. Legacy IPC TabUpdate remains unchanged.

On one session, the delayed Enter for an MCP submission precedes subsequent
CLI, key, paste and WebSocket input. The daemon accepts up to 256 deferred items
and 4 MiB per session. Queued input is discarded if the terminal exits.
An acknowledgement confirms acceptance by the daemon, with no guarantee
that a process acted on the input.

### Slow fleet links

The hub waits four seconds for a remote attach and normally five seconds
for a chat subscription. A validated first history block adds four seconds
once. The gateway can report `io_error` or `io` on expiry. Retry an open
only while the same session is selected. Keep retries bounded. A successful
attach still needs a snapshot before the terminal is ready for input.

These changes apply to the daemon link. The WebSocket client continues to
receive ordinary `transcript.entries` and `terminal.frame` events. When both
binary peers negotiate `WIRE_CAP_TRANSCRIPT_BLOCKS` (bit 17), a sender can
precede an ordinary `TranscriptUpdate` with opcode 149 blocks on the same
request ID. Each carries a u32 byte offset, a u32 total uncompressed size
(up to 2 MiB) and length-prefixed bytes. The expected plaintext length is
the smaller of 64 KiB and the remaining size. Equal-length payloads are raw.
Shorter payloads are independent zlib streams that must consume exactly the
payload and produce exactly the expected length. The final update supplies
the original metadata with an empty data field. Only one update may be
partially received per connection. Interactive packets can pass between
blocks. Older peers receive the entire original update in one packet.

### Delayed operations

Match replies by request ID. A later read can finish before an earlier one.
One daemon can run one outbound mesh operation at a time. A concurrent join,
ping, release publication, release sync or config sync may return
`mesh operation busy`. Local terminal I/O, health checks and revocation stay
available during network waits. DNS resolution can keep the worker occupied
until the system resolver returns.

Disconnecting abandons any unfinished local commit. Revoking a peer cancels
the outbound operation. New release candidates remain private to the local
verifier until acceptance. The daemon rechecks trust before self-check and
before acceptance. It sends best-effort announcements after local publication.
A lost reply can therefore follow publication, a consumed invitation or a
started updater. Check `mesh.list`, `mesh.update_status` or `mesh.config_status`
as appropriate before retrying a change.

Transcript discovery by session shares an eight-request queue across local
IPC and WebSocket clients. The two-second budget starts on admission.
Unsubscribe by session to cancel a pending local subscription. Discovery
rechecks session identity before binding a path. A changed session can
produce `not_found` and a subsequent subscription can resolve its new identity.

MCP terminal reads share one 2.5-second deadline across the holder queries.
Headless MCP workspace context includes an empty editor view and up to
8192 bytes of Git status from the daemon working directory. At most four
status processes run at once, each with a 500 ms budget. Compound workspace
writes and reboot recovery still serialize some launches on the daemon loop.

Use `host` on fleet-aware MCP tools to select a configured peer by ID or
unambiguous label. Remote calls require the routing scope and the tool's
own scopes. They are never retried automatically. A terminal send receipt
acknowledges queuing input. With `submit`, a nonempty body that lacks a
final CR gets a separate Enter after 60 ms. The daemon preserves the order
of subsequent keyboard input on the same session during that interval.

### MCP workspace operations

A new space, tab or shell accepts one of `template`, `command` and `argv`.
The default template opens a shell. The other terminal templates are
`claude`, `codex`, `agy` and [`nanocoder`](nanocoder.md). The Nanocoder starter
runs `argv: ["nanocoder"]` and checks the destination daemon's PATH. Keep
metadata alone cannot resume a Nanocoder conversation. Use `template: "none"` with
`side2_create_space` for an empty space. Templates default to `keep: true`.
Explicit commands and argument lists default to `keep: false`. The keep
setting controls saved launch details for recovery.

`side2_add_shell` makes the appended shell active within the target tab.
`side2_split_pane` is a flat shell alias that preserves the active shell
unless `focus` is true. Both accept a tab or terminal ID, and default to
the caller's tab when the caller has a bound terminal. A true `focus`
selects the target space and tab.

Closing a tab or pane terminates its terminals by default. To remove only
the workspace entry, send `terminate_terminals: false` to `side2_close_tab`
or `terminate_terminal: false` to `side2_close_pane`. The detached sessions
remain available by ID. Hubs check the negotiated MCP workspace capability
(bit 16) before routing these options to a peer. Upgrade the hub and owner
before relying on detach. Earlier Rust owners could silently terminate the
process.

The headless server advertises the empty buffer list for discovery. A stale
client calling an editor operation receives an error. Opening an editor pane
never starts a shell as a fallback.
