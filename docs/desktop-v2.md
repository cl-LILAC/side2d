# Desktop operations over side2.v2

Workbench connects to the local Unix WebSocket. The welcome message advertises
`desktop` for local peer credentials. The desktop extensions require an
unrestricted local caller and reuse the daemon's existing handlers and access
checks. A bearer token over TCP does not grant desktop access.

- `space.select` takes `space_id`. `tab.select` also takes `tab_id`.
- `tab.update` takes `tab_id`, the last observed `workspace_rev`, a flat
  `nodes` array and zero-based `active_leaf`. Reuse a node with its original
  zero-based `origin` to preserve restart metadata. New terminal and editor
  nodes use `kind` with `session_id` or `buffer_id`. A revision conflict
  requires a fresh `workspace.get` before editing again.
- `agent.list` supplies agent states. `buffer.list` and `buffer.open`
  supply buffer metadata and opened file content. Use `buffer.get`,
  `buffer.proposals`, `buffer.highlights`, `buffer.diagnostics` and
  `buffer.annotations` with a `buffer_id` for details. A `buffer.changed`
  event invalidates cached data. The event carries no file text.
- `buffer.resolve` takes `buffer_id`, `proposal_id`, `index` and `accept`.
  This changes review state and does not save the file.
- `fleet.peer.upsert`, `fleet.peer.remove` and `fleet.peer.reconnect`
  operate on the local hub and take a `peer_id`. Upsert also accepts
  `ssh`, `label` and `auto_connect`. Read the result with `fleet.status`.
- Subscribe to a remote transcript by session ID through the local hub.
  The peer resolves the path. The hub releases watches on disconnect.

Use decimal strings for 64-bit IDs and revisions. Run
`python3 tests/ws_v2_test.py build/side2d` to exercise the desktop operations,
including remote edits, revision conflicts and restricted access.
