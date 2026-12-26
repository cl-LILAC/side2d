# side2d architecture

How the daemon is built today. The plan this file used to hold is in [docs/history/modernization-plan.md](docs/history/modernization-plan.md). Client contracts are in [docs/side2-v2.md](docs/side2-v2.md), [docs/desktop-v2.md](docs/desktop-v2.md) and [docs/agent-v1.md](docs/agent-v1.md).

## Processes

One static binary, dispatched by name or subcommand, runs as several kinds of process.

| Process | Lifetime | Owns |
|---|---|---|
| `side2d daemon` | One per user, restarted on upgrade | Workspace, listeners, clients, fleet links, mesh |
| `side2d hold -- <cmd>` | One per terminal, outlives the daemon | The PTY, the child process and its screen |
| `side2ctl mcp` | One per agent harness | A stdio MCP bridge to the daemon's socket |
| `side2d updater` | Runs for one upgrade | The release pointer and the upgrade record |
| `side2ctl`, `side2 tui` | One command | Nothing; clients of the socket |

A terminal's PTY belongs to its holder, not to the daemon. The daemon connects to each holder over a Unix socket in the runtime directory, and reconnects with backoff if that fails. This is what lets the daemon restart, crash or be replaced without ending a shell. A holder logs to `holder.log` because it has no terminal of its own.

## The daemon is one thread

`DaemonServer::run` in `rust/crates/side2-net/src/server.rs` is a level-triggered epoll loop on a single thread. Every listener, client, holder link, fleet link and timer is served from it, and all state is owned by it without locks.

Consequences to keep in mind when changing it:

- Anything slow on that thread delays every client. `daemon.stats` (`side2ctl stats`) reports loop latency and the slowest sections, and a section over 20 ms is logged.
- Requests to a held terminal are asynchronous: the request is sent to the holder and the reply is routed back when it arrives. Only non-held terminals and terminal creation are served inline.
- Each client gets at most 32 requests per turn of the loop. The rest wait in a backlog so that one busy client cannot starve the others.
- An event is encoded once and the bytes are shared between the clients that receive it.
- Work that must block runs on a worker thread and reports back through a channel that the loop polls: outbound mesh calls, and the jobs in `background.rs`.

## Crates

| Crate | Lines | Holds |
|---|---|---|
| `side2-proto` | 2,300 | Binary wire codec, compact terminal frames, protocol types |
| `side2-crypto` | 1,300 | Host identity, mTLS helpers, the pinned-peer store |
| `side2-vt` | 3,000 | libghostty-vt wrapper, PTY, screen capture, agent screen classifiers |
| `side2-core` | 16,400 | Workspace store, scopes and authorization, tokens, audit, `agent.v1`, transcripts, releases, mesh config |
| `side2-net` | 28,000 | The loop, WebSocket gateway, holder, fleet, mesh server, MCP |
| `side2-cli` | 8,300 | `side2ctl`, the MCP bridge, the TUI, the updater |
| `side2d` | 400 | Entry point |

Dependencies point one way. `side2-proto` depends on nothing here. `side2-crypto` and `side2-vt` depend on it. `side2-core` adds `side2-crypto`; it does not use `side2-vt`. `side2-net` uses all four, `side2-cli` adds `side2-net`, and `side2d` is the binary.

`side2-vt` links a static libghostty-vt built by `tools/build-ghostty-vt.sh` with a pinned Zig. The release binary is static musl for x86_64 and aarch64, and aborts on panic: a panic in the daemon ends it, and the panic hook records where.

## Interfaces

| Interface | Transport | Framing | Used by |
|---|---|---|---|
| Binary IPC | Unix socket, same user only | `u32` length, `u16` opcode, `u64` request ID, body | `side2ctl`, TUI, MCP bridge, holders, fleet links over SSH |
| `side2.v2` | WebSocket over the Unix socket, TCP or TLS | JSON requests and events, binary terminal frames | Generix, cadrlet, SIDE2 Remote through `cl-side2` |
| MCP | stdio to `side2ctl mcp`, then binary IPC | JSON-RPC | Claude Code, Codex, Antigravity, OpenCode, Nanocoder |
| Mesh | TCP with mutual TLS 1.3 between pinned hosts | One JSON object per line | Other daemons: releases and config |
| `.activity` | Read-only Unix socket | JSON lines | Status displays |

The binary opcodes and their bytes are frozen by `rust/crates/side2-proto/tests/wire_golden.rs`. A change that alters them breaks holders that are still running the previous build, and the `cl-side2` codec.

## Who may do what

Every request has a caller, and every operation names the scopes it needs (`rust/crates/side2-core/src/ops.rs`).

- A process of the same user on the Unix socket is the owner and holds every scope. The socket checks peer credentials on accept.
- A network client presents a bearer token. A token carries scopes and may be limited to hosts, spaces and sessions. Tokens are stored hashed in `tokens.json`.
- A caller that has not been identified holds no scopes.

`audit.jsonl` records each operation that changes something, after it ran. `security.jsonl` repeats every denial and every token, mesh and peer change.

## State on disk

The state directory is `$XDG_STATE_HOME/side2` (default `~/.local/state/side2`). Files are mode 0600 and replaced atomically.

| File | Contents | Written |
|---|---|---|
| workspace (binary) and `workspace.json` | Spaces, tabs, panes | Before a structural change is acknowledged; focus within 2 s |
| `tokens.json` | Token records, secrets hashed | On issue and revoke |
| `known_peers.json` | Pinned mesh peers and invites | On pair and revoke |
| `update_trust.json` | Highest accepted release, quarantined builds | By daemon and updater, under `update_trust.lock` |
| `mesh_config/` | Active, last good and rolled-back config bundles | On apply and rollback |
| `audit.jsonl`, `security.jsonl` | See above | Rotated at 4 MiB |

The release root is `$XDG_DATA_HOME/side2` (default `~/.local/share/side2`). It holds `releases/`, the `current` link, `last_good`, and `pending_tx.json`, the record of the last upgrade.

## Several hosts

Two mechanisms connect daemons, and they are separate.

**Fleet** makes another host's terminals usable from this one. The daemon starts `ssh` to the peer, or a command configured for it, and speaks binary IPC to the peer's daemon through it. Requests from local clients are forwarded and replies routed back by request ID. When a link drops, a request that had not been sent fails as such; any other fails with `outcome_unknown`.

**Mesh** distributes signed releases and signed config between hosts that have paired with an invite. Each side pins the other's key. A release manifest is signed by an operator key, checked against this host's architecture and state schema, and refused if its sequence number is not newer than the last accepted one.

An upgrade is carried out by `side2d updater`, outside the daemon: self-check the candidate, switch the `current` pointer, restart the daemon, and confirm that the new daemon answers and has every holder it had before. If it does not, the previous release is restored and the candidate is quarantined.

## Promised elsewhere, not implemented

Older documents, and some field names, promise more than the code does.

| Promise | State |
|---|---|
| A mesh pin's `allowed_scopes` limit what the peer can do | Stored and shown, not enforced. Requests outside them are logged as `mesh.scope_observed` |
| The invite `short_code` is confirmed by the operator | Printed only. Nothing compares it |
| A manifest's `abi_floor` is checked against the host | Carried in the signed manifest, never compared. Builds are static |
| A host relays releases for other architectures | A manifest for another architecture is refused, so it cannot be cached or passed on |
| An interrupted upgrade recovers by itself | `side2d updater resume` must be run by hand |
| The running build is verified before an upgrade commits | Its digest is reported (`running_build_matches`), not enforced |

## Known structural debts

- `server.rs` is 6,400 lines and `DaemonServer` holds most of the daemon's state in one struct.
- A method is declared in up to three places: its scopes in `ops.rs`, and its handling for local and for remote callers in `ws_v2_dispatch.rs` and `ws_v2_mesh.rs`. The copies can drift.
- A denial is an `Invalid` error whose message starts with `permission_denied`; three call sites test for that prefix.
- Agent screen classifiers run inside the holder, so a fix to one reaches a session only when its holder is replaced.
- Knowledge of each harness (Claude, Codex, Antigravity, Nanocoder) is spread over transcript lookup, process probing and resume code, with no common interface.
