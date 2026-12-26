# side2d

> Part of the **[LILAC](https://github.com/cl-LILAC)** (*Lisp-Integrated Linux Architecture & Core*) ecosystem alongside [cl-side2](https://github.com/cl-LILAC/cl-side2), [generix](https://github.com/cl-LILAC/generix), [cadrlet](https://github.com/cl-LILAC/cadrlet), and [glish](https://github.com/cl-LILAC/glish).

`side2d` is a headless workspace, PTY, and coding-agent daemon built in Rust as a single statically linked musl multicall binary (`side2d`, `side2ctl`, `side2`, `side2-updater`). It keeps interactive shells and terminal-native coding agents (`claude`, `codex`, `agy`, `nanocoder`) alive across restarts, streams server-side `libghostty-vt` terminal grids and agent transcripts over `side2.v2`, bridges MCP stdio clients, and federates hosts over an authenticated mTLS mesh.

## Key Features

- **Detached PTY holders (`side2d hold`):** Each terminal runs inside a detached holder process so live shells and coding agents survive daemon restarts and upgrades (`KillMode=process`) with non-destructive holder recovery.
- **Server-side VT emulation & `"S2F2"` binary frames:** `side2-vt` links `libghostty-vt` statically to track dirty rows, scrollback, Kitty keyboard encoding, and OSC 133 / OSC 9 / BEL signals, streaming compact binary row diffs to attached clients.
- **Unified `side2.v2` WebSocket & Agent APIs:** Serves local Unix-socket (`SO_PEERCRED`) and TLS 1.3 TCP (`wss://`) listeners with decimal-string 64-bit IDs, local desktop workspace extensions, incremental `TranscriptStream` watching, and `agent.v1` structured session observation and messaging.
- **Scoped capability tokens & mTLS Fleet Mesh:** Enforces SHA-256 hashed capability tokens scoped by host, space, and session. Peers pair with Ed25519 certificates (`side2ctl mesh invite` / `join` / `revoke`) over pinned mTLS with SSH stdio fallback, supporting signed data-only config sync and Ed25519-signed release staging with supervised rollback.
- **Resilient MCP stdio bridge & rescue TUI:** `side2ctl mcp` reconnects across daemon restarts with read-only peer failover; `side2` (`side2d tui`) provides a minimal terminal rescue console; optional read-only `.activity` snapshots drive ambient displays such as the [Atom Matrix bridge](tools/atom-matrix/README.md).

## Architecture

### Multicall Entry Points

The release artifact is a single static binary dispatched by `argv[0]` or subcommand:

| Command | Role |
|---|---|
| `side2d [daemon]` | Main workspace, PTY, WebSocket (`side2.v2`), and mesh daemon |
| `side2d hold -- <cmd>` | Detached PTY holder process that outlives daemon restarts |
| `side2ctl <subcmd>` | CLI for workspaces, terminals, tokens, hooks, MCP stdio bridge (`mcp`), and mesh operations |
| `side2` / `side2d tui` | Lean console rescue TUI |
| `side2d updater` | External supervised release swap and automatic rollback helper |
| `side2d --self-check` | Inert read-only checkpoint validator used before activating staged upgrades |

### Rust Workspace Layout

| Crate | Responsibility |
|---|---|
| `rust/crates/side2-proto` | Binary IPC wire codec, `"S2F2"` terminal frame packing, and shared protocol types |
| `rust/crates/side2-crypto` | Ed25519 host identities, X.509/mTLS helpers, and cryptographic primitives |
| `rust/crates/side2-vt` | `libghostty-vt` FFI wrapper, PTY management, dirty-row capture, and agent screen classifiers |
| `rust/crates/side2-core` | Workspaces, operation dispatch, capability auth, audit log, `agent.v1`, `TranscriptStream`, signed releases, and self-check |
| `rust/crates/side2-net` | Event loop, Unix/TCP `side2.v2` WebSocket gateway, detached holder runtime, and mTLS/SSH fleet mesh |
| `rust/crates/side2-cli` | `side2ctl` subcommands, resilient `mcp` stdio bridge, rescue `tui`, and `updater` |
| `rust/crates/side2d` | Multicall binary entry point with `mimalloc` global allocator |

## Quickstart

### Prerequisites

- Rust toolchain (`cargo`) with the `x86_64-unknown-linux-musl` (and/or `aarch64-unknown-linux-musl`) target installed.
- `curl`, `tar`, and `xz` — `tools/build-rust-static.sh` automatically bootstraps Zig `0.17.0` and builds a cached static `libghostty-vt.a` under `.tools/`.

### Build, Test, and Install

```sh
# Build 100% static musl binary -> dist/side2d (+ build/side2d and multicall links)
make build

# Build and run the Cargo workspace test suite
make test

# Run every tests/ integration suite against build/side2d in a scratch home
make test-integration

# Clippy: compiler warnings and correctness lints are errors
make lint

# Cross-build static x86_64 (dist/side2d) and aarch64 (dist/side2d-arm64) binaries
make static-all

# Install versioned release under ~/.local/share/side2/releases/ and link ~/.local/bin/{side2d,side2ctl,side2}
make install

# Install and enable the user systemd service (KillMode=process)
make install-service
```

### Everyday Operations

```sh
# Inspect daemon health, listeners, tokens, and mesh pins
side2ctl status
side2ctl doctor --json

# Reactor latency: loop p50/p99/max and the slowest sections
side2ctl stats

# Zero-downtime daemon restart (keeps detached side2d hold PTYs alive)
make restart-daemon

# Start the MCP stdio bridge or attach the rescue TUI
side2ctl mcp
side2
```

The state directory keeps two audit files, both mode 0600 and rotated at 4 MiB. `audit.jsonl` has one line per operation that changes something, written after it ran with its outcome. Terminal input is not logged per key press: what one caller sends to one terminal becomes a single `terminal.input` line with message and byte counts, written once the input has been quiet for a minute. `security.jsonl` repeats every denial and every token, mesh and peer change, so that ordinary activity cannot rotate them away.

The selected space and tab are saved within two seconds and at shutdown; every other workspace change is on disk before it is acknowledged.

For TLS 1.3 WebSocket deployment (`wss://`), install a private certificate chain and key under `~/.config/side2/wss/{chain.pem,key.pem}` or pass `--ws-v2-tls-listen`, `--ws-v2-tls-cert`, and `--ws-v2-tls-key`; see [docs/side2-v2.md](docs/side2-v2.md#tls-deployment).

### Updates and the mesh

An update that is interrupted is not held against the build. `side2d updater resume` looks at what is installed and running: a candidate that is serving with its sessions is committed, an upgrade that never switched is aborted, and only a candidate that is installed and not serving is rolled back and quarantined. A committed update reports `running_sha256` and `running_build_matches`, the digest of the executable the daemon is running; these are reported and not enforced. `side2d updater unquarantine --sha256 <hex>` lifts a quarantine. The daemon and the updater share `update_trust.json` under a lock, and a file that cannot be read stops every update until it is repaired.

A mesh config bundle that was rolled back with `side2ctl mesh config-rollback` is refused as `stale_revision` if a peer offers it again. Publish a newer revision, or apply the same one with force, to move on.

A pin records the scopes its invite granted. They are not enforced: every pinned peer can make every mesh request. A request outside the pin's scopes is served and written once a day per peer and request as a `mesh.scope_observed` line in `security.jsonl`, under these scopes: `fleet:read` for release requests, `config:read` for `config.latest` and `config:write` for `config.sync`.

When a fleet link drops, a request that had not left this host fails with "disconnected before the request was sent" and may be sent again. Any other fails with `outcome_unknown`, because the peer may have carried it out.

## Protocols & Clients

| Project / Client | Protocol | Role |
|---|---|---|
| **[Generix](https://github.com/cl-LILAC/generix)** (Super-Workbench) | `side2.v2` (Unix WS + desktop extensions) | Primary Lisp desktop workspace UI via `cl-side2` |
| **[cadrlet](https://github.com/cl-LILAC/cadrlet)** | `side2.v2` (`wss://`) | Console Lisp cyberdeck cockpit for low-RAM netbooks via `cl-side2` |
| **[cl-side2](https://github.com/cl-LILAC/cl-side2)** | `side2.v2` / `side2.phone.v1` | Pure Common Lisp client library (codec, reducer, Unix/TCP transports) |
| **[SIDE2 Remote](https://github.com/esko997/side2-remote)** | `side2.v2` (`wss://`) | Android companion app for agent inbox, prompts, chat, and live terminals |
| **[esko997/side2](https://github.com/esko997/side2)** | C++20 baseline / `archive/legacy-gui` | Original C++20 repository and archived SDL3/Vulkan/LuaJIT desktop client |
| **[Atom Matrix bridge](tools/atom-matrix/README.md)** | Read-only `.activity` Unix socket | USB/Wi-Fi 5×5 LED agent-status display for M5Stack Atom Matrix |

## Documentation

- **[docs/side2-v2.md](docs/side2-v2.md)** — Unified `side2.v2` WebSocket client contract, TLS deployment, auth, and binary frame rules
- **[docs/desktop-v2.md](docs/desktop-v2.md)** — Local desktop workspace extensions over `side2.v2`
- **[docs/agent-v1.md](docs/agent-v1.md)** — `agent.v1` structured session observation, round tracking, launching, and messaging API
- **[docs/nanocoder.md](docs/nanocoder.md)** — Nanocoder terminal integration, hooks, MCP setup, and saved chat streaming
- **[docs/ACTIVITY.md](docs/ACTIVITY.md)** — Read-only `.activity` socket and optional HTTPS delivery
- **[docs/rust-port-review.md](docs/rust-port-review.md)** — Rust port audit, compatibility notes, and local latency benchmarks
- **[docs/PHONE_PROTOCOL.md](docs/PHONE_PROTOCOL.md)** — Historical reference for the retired `side2.phone.v1` bridge
- **[ARCHITECTURE.md](ARCHITECTURE.md)** — How the daemon is built: processes, the event loop, interfaces, state on disk, and what is promised but not implemented
- **[docs/history/](docs/history/README.md)** — Original specification, the Phases 1–4 modernization plan, delegation briefs and spikes
- **[docs/architecture-visual-guide.html](docs/architecture-visual-guide.html)** — Interactive architecture diagram
