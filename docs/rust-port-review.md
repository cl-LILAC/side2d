# SIDE2 Rust port review

Reviewed 2026-12-22. The reference source is `archive/cpp-daemon` at
`df138ff`. The Rust cutover is `ae26cd9`. The deployed Rust baseline
`f14d4af` already incorporated fixes for Workbench text input, large WSS
replies, peer editing, remote Chat and shared agent prompt routing. This
change includes those commits and follows the behavior through the daemon,
its detached PTY holders, the shared Lisp client, Generix Workbench and
SIDE2 Remote.

## Findings and changes

| Impact | Finding | Change and regression coverage |
|---|---|---|
| High | The MCP close tools ignored instructions to keep a session alive. Template launches could quietly open an ordinary shell. | Honor detach flags and explicit commands, preserve restart details and validate targets before launching. Check peer capabilities for options older Rust owners could misinterpret. Test the resulting PTYs and saved workspace in `mcp_server.py`. |
| High | A recently touched Codex log could identify the wrong conversation when several sessions shared a directory. Stale hook IDs could update a different terminal. | Refresh the foreground process after launch, reject ambiguous and unverified matches, recheck identity before binding a result and use the external session ID to resolve stale reports. See `ws_v2_test.py` and `agent_ws_test.py`. |
| High | Some filtered snapshots, live events and replay paths disagreed about which workspace entries a caller could see. A peer operation could confuse the request ID with the target peer ID. | Apply grants when projecting layouts and forwarding events. Preserve host identity for equal numeric session IDs. Enforce authentication before using a scoped MCP bridge. See `phase3_auth_mesh_test.py`, `mcp_failover_test.py` and the peer tests. |
| High | An unresponsive holder, Git process, image or transcript read could delay unrelated interactive requests. Late replies could reach a reused socket. | Keep terminal state on the event loop. Offload bounded work, identify recipients by connection, cancel stale reads and complete accepted launches even if the bridge goes away. Tests stop an isolated holder and require an independent ping to finish first. |
| High | A pending MCP Enter could be overtaken by subsequent CLI or GUI input. A partial TLS write could truncate a large Chat reply. | Serialize pending input per PTY with bounded queues. Drain short TLS writes and check the following frame. Exercise interleaved sends, key events, paste, a 250-message WSS history and a subsequent ping. |
| High | Clean daemon builds lacked the multicall client names used by the integration suite. Generix referenced timestamp accessors missing from cl-side2 main. | Build the client entry points with the binary. Restore the timestamp model and reducers and constant-time queue append in cl-side2. Exercise both native and Lisp terminal rendering. |
| Medium | Each small output change sent a complete screen. Unchanged activity snapshots were repeatedly rebuilt. Delayed holder adoption could spin. | Coalesce dirty rows, use a full snapshot after a gap or resize, cache activity by generation and avoid retrying while a probe is pending. See the measurements below. |
| Medium | Several limits in the client contract were missing, leaving connection slots occupied by stalled handshakes or writers. | Restore reserved local capacity, the five-second upgrade deadline, frame and send budgets, and idle liveness rules. Exercise partial handshakes, malformed control frames, token expiry and revocation. |
| Medium | Remote edits could discard labels, use stale revisions or select the wrong shell. Peer state and timestamps could remain stale after reconnects. | Validate the owner's revision and shell identity, keep metadata, restore timestamps on adoption and refresh projected peer state. Test routed edits, session isolation, lifecycle transitions and resume. |

## Local performance

The table gives medians of three rounds on the same x86-64 machine. Each
round rotated the binary order. An isolated Unix WebSocket client used
12 idle PTYs, activity enabled, 20 warm-up pings, 1,500 measured pings and
240 terminal listings. The last column counts S2F2 payload bytes for 40
single-line changes at 128 columns by 35 rows, excluding initial attach.

| Build | Ping p50 / p95 in µs | List p50 / p95 in µs | S2F2 bytes | Full snapshots |
|---|---:|---:|---:|---:|
| Archived C++ binary `a7ce46246b60` | 15.37 / 23.95 | 71.72 / 166.02 | 2,960 | 0 |
| Deployed Rust `f14d4af` | 62.35 / 69.57 | 118.27 / 145.10 | 30,160 | 40 |
| Reviewed Rust candidate | 13.92 / 15.51 | 54.76 / 84.93 | 2,960 | 0 |

The measured candidate preceded the final MCP workspace and build changes.
The archived binary reports a development revision, so its digest identifies
the measured executable. These are local round trips through a Python client.
They include scheduling and serialization. They do not predict mobile network
latency. In a separate 0.9-second delayed-holder test the deployed daemon used
0.50 CPU seconds and the candidate used 0.00–0.01 seconds at the available
timer resolution.

To repeat the comparison, pass the three binary paths in the table's order.

```sh
python3 tests/terminal_benchmark.py "$CPP" "$BASELINE" "$CANDIDATE"
python3 tests/mcp_server.py "$CANDIDATE" "$BASELINE"
```

The optional second argument in the MCP test must be the pre-fix Rust
binary. The test requires the hub to refuse an unsupported detach and checks
that the older peer still owns the original process.

## Compatibility and limits

- The Rust daemon deliberately retired the embedded editor and phone v1
  bridge. It advertises `buffer_review: false`. The shared Lisp client
  declines file operations before sending a path. Legacy editor tests still
  run when the capability is available. See [desktop operations](desktop-v2.md).
- The same service can adopt older holders. Their running executable stays
  unchanged, so holder-side fixes take effect when a new terminal is created.
  Session recovery and mTLS were tested across the C++ and Rust boundary.
- Workbench tests cover native grids, reconnect, input and isolation. Android
  unit tests exercised the existing app plus captured JSON and S2F2 snapshot,
  delta and resize fixtures. Hardware-specific phone rendering and Android
  background scheduling remain outside those tests.
- The reactor still serializes some native compound workspace operations and
  reboot recovery. Changing their ordering and crash semantics needs separate
  design work. Clients must reconcile a lost mutation reply against owner
  state before retrying. See [the v2 contract](side2-v2.md).
