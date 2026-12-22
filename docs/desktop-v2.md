# Desktop operations over side2.v2

Workbench connects to the local Unix WebSocket. The welcome message advertises
`desktop` for local peer credentials. The desktop extensions require an
unrestricted local caller and reuse the daemon's existing handlers and access
checks. A bearer token over TCP does not grant desktop access.

- `space.select` takes `space_id`. `tab.select` also takes `tab_id`.
- `tab.update` takes `tab_id`, the last observed `workspace_rev`, a flat
  `nodes` array and zero-based `active_leaf`. Reuse a node with its original
  zero-based `origin` to preserve restart metadata. For a new terminal
  node use `kind` with `session_id`. A revision conflict
  requires a fresh `workspace.get` before editing again.
- `agent.list` supplies agent states.
- The Rust daemon sets `buffer_review` to false in `welcome`. It answers
  `buffer.list` with an empty array for desktop discovery. Use an external
  editor for file operations. Older desktop daemons may omit this flag and
  support opening buffers, inspecting diagnostics and resolving proposals.
- `fleet.peer.upsert`, `fleet.peer.remove` and `fleet.peer.reconnect`
  operate on the local hub and take a `peer_id`. Upsert also accepts
  `ssh`, `label` and `auto_connect`. Read the result with `fleet.status`.
- Subscribe to a remote transcript by session ID through the local hub.
  The peer resolves the path. The hub releases watches on disconnect.

Use decimal strings for 64-bit IDs and revisions. Run
`python3 tests/ws_v2_test.py build/side2d` to exercise the desktop operations,
including remote edits, revision conflicts and restricted access.
