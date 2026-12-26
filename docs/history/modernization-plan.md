# SIDE2 Architecture & Modernization Plan (Phases 1–4)

**Status:** Approved (Revised after Peer Review in [ARCH_RESPONSE.md](ARCH_RESPONSE.md))  
**Date:** 2026-12-16  
**Scope:** Rehoming and hardening `side2d` into `cl-LILAC/side2d`, extracting a shared Common Lisp `cl-LILAC/cl-side2` client library, promoting Side2 into Generix Super-Workbench core, introducing scoped capability authentication & distributed MCP, and enabling mesh config sync & Ed25519-signed self-updates.

---

## 1. Executive Summary & Locked Decisions

`side2d` has evolved from a standalone desktop IDE prototype into core personal infrastructure managing live PTYs, detached holders (`side2d hold`), agent harnesses (`claude`, `codex`, `agy`), workspaces, buffers, and cross-host federation across `steam-machine1`, `chungus2`, `pop-os`, `bazzite`, Generix Super-Workbench, CADRLET (Eee PC), Familiar (`.activity`), and SIDE2 Remote (Z Fold8).

A codebase audit + peer review ([ARCH_RESPONSE.md](ARCH_RESPONSE.md)) surfaced both structural drag and subtle live-infrastructure invariants:
1. **Unused embedded GUI bloat:** `client/` (9,790 LOC) + `lua/ui/` (19,812 LOC) + `shaders/` (124 LOC) account for **~29.7k LOC (>54% of the repo)** and pull in SDL3, Vulkan, volk, VMA, shaderc, FreeType, HarfBuzz, and Fontconfig — even though Generix, CADRLET, TUI, and SIDE2 Remote are now the sole UIs.
2. **Protocol & parser duplication:** `tools/ws_bridge.cpp` (4,221 LOC) duplicates every RPC twice (`handle_json` vs `handle_fleet_json`) and duplicates peer management on top of `daemon/fleet.cpp`. Meanwhile, Claude/Codex/Agy JSONL transcript parsing is implemented 4 separate times (Lua, Generix CL, CADRLET CL, Android Kotlin), and Generix carries 5,135 LOC of C++ FFI glue (`side2_shim.cpp` + `side2_mock.cpp`).
3. **Flat authorization & hidden reliability hazards:** A single `phone_token` and daemon-wide `--allow-mcp-terminal-read` cannot sandbox per-agent MCP capabilities; `HeldTerminal::reconnect_held()` currently unlinks holder sockets on *any* transient connect error; `with_holder_write()` can re-invoke a write callback after `ErrorCode::Io`; `daemon/fleet.cpp` reports `replay_gap=false` without replaying missed events; and `Store::Store` acquires locks + quarantines files on startup.

### Locked Decisions (Incorporating Peer Review Calibration)

| Decision | Choice |
|---|---|
| **Repository Rehome** | Move/create `cl-LILAC/side2d` (`~/Repos/lilac/side2d`) preserving full git history and cutting a verified, buildable `archive/legacy-gui` tag **before** GUI removal. Decouple running services from git checkouts via versioned release install paths (`~/.local/share/side2/releases/<id>/` + atomic `current` symlink). Keep `esko997/side2-remote` as-is. |
| **Client Library & Transport** | Pure-CL `cl-LILAC/cl-side2` with pluggable transports over unified **`side2.v2` WebSocket (WS-over-UDS for local sub-ms latency, WS-over-TCP/TLS for remote)**. Expose `side2.v2` **locally (UDS) first in Phase 2**; gate **network `side2.v2`** behind Phase 3 scoped auth & encrypted transport. In Generix, retire `side2_shim.cpp` socket/protocol control first while keeping a thin C ABI grid/painter adapter (`side2_term_painter.cpp` + preallocated cell buffers) until zero-alloc budgets are measured. |
| **Auth & Capability Posture** | Zero-friction local UID (`SO_PEERCRED`) full access by default (with optional named MCP profiles/tokens that attenuate the connection). **Mandatory scoped capability tokens + encrypted transport** for all network access. Auto-import legacy `phone_token` with a **frozen v1-only allowlist** (never admin/update/v2 rights). Keep Familiar on its narrower `.activity` projection rather than widening its reads. |
| **Mesh Binary Self-Update** | Operator-signed Ed25519 binaries (detached canonical manifest with `release_seq`, `min_state_schema`, `min_holder_rev`, target ABI, expiry) gossiped over the mesh, staged + read-only `--self-check`ed automatically on peers, and applied via an **external supervisor helper** with non-destructive holder recovery, verified holder reattachment, fast crash detection (~5s) + per-host readiness window, and automatic rollback + bad-SHA quarantine. Ship **stage-only signed releases** and **data-only config** (no auto-distributed executable Lua) first, then enable unattended apply per host in waves. |
| **Pacing & Guardrails** | Ship incrementally across 4 phases with canary + observation windows, preserving `side2.phone.v1`, `side2` TUI rescue alias, and live `side2d hold` sessions at every step. |

---

## 2. Target System Topology

```mermaid
flowchart TB
  subgraph HostA["Host A (e.g. steam-machine1)"]
    H1["side2d hold (PTYs)\n(non-destructive recovery)"] --- D1["side2d daemon\n(UDS + WS-over-UDS + .activity + FleetMesh)"]
    D1 --- WS1["side2-ws adapter\n(v1 + v2 network WS, caller-attributed)"]
    D1 --- GW["Generix Super-Workbench\n(built-in mode + cl-side2 + thin C painter)"]
    D1 --- GL["Glish\n(cl-side2 live CLOS inspection)"]
    D1 --- MCP1["side2ctl mcp\n(stdio bridge w/ reconnect + read-only peer failover)"]
    D1 --- TUI["side2 / side2d tui\n(lean TTY rescue console)"]
  end

  subgraph HostB["Host B (chungus2 / pop-os / bazzite)"]
    H2["side2d hold (PTYs)"] --- D2["side2d daemon\n(mTLS/SSH peer + signed release stager)"]
    SUP2["side2-updater helper\n(atomic release swap + verified rollback)"] -.-> D2
    D2 --- MCP2["side2ctl mcp"]
  end

  subgraph Clients["Remote Clients"]
    CAD["CADRLET (Eee PC)\n(cl-side2 via WS-over-TCP/TLS)"]
    PH["SIDE2 Remote (Z Fold8)\n(side2.phone.v1 -> side2.v2 WS)"]
    FAM["Familiar\n(read-only .activity socket)"]
  end

  D1 <== "Authenticated Mesh\n(mTLS pinned peers / SSH carrier:\nRPC + Data Config + Signed Release Gossip)" ==> D2
  CAD <== "Scoped Token WS" ==> WS1
  PH <== "Scoped Token WS" ==> WS1
  D1 --- FAM
```

### Key Architectural Invariants
- **Live PTY survival & non-destructive recovery:** `KillMode=process` + detached `side2d hold` processes keep running Claude/Codex/Agy sessions alive across restarts. Startup holder discovery must **never** unlink a holder socket on transient connect failure; sockets are only cleaned up after proving the holder process is dead.
- **No silent write replay (end-to-end):** Reconnecting bridges (`side2ctl mcp`, `cl-side2`, `FleetMesh`) **and** internal daemon→holder writes (`with_holder_write`) must never silently re-send non-idempotent mutations after an I/O failure or timeout; uncertain outcomes are reported explicitly (`outcome_unknown`).
- **Backward wire compatibility (three frozen version spaces):**
  1. **Binary IPC & holder wire:** Opcode ordinals and field layouts are frozen with golden byte fixtures; new messages append only, and pushes as well as requests gate on negotiated caps. Old running holders remain compatible with newer daemons and vice versa.
  2. **Phone `side2.phone.v1`:** Stays 100% compatible on the legacy endpoint (text frames, legacy auth/envelopes, single+fleet welcome shapes, `image.data`, raw tail offsets) until all mobile/CADRLET builds migrate.
  3. **Unified `side2.v2`:** Explicit `Sec-WebSocket-Protocol: side2.v2` on a dedicated endpoint, lossless decimal strings for `uint64` IDs, explicit cursor/epoch resync contracts, and mandatory per-operation caller authorization.
- **Zero-GC hot path in Generix:** `cl-side2` feeds preallocated buffers into a thin C ABI grid/painter adapter (`side2_term_painter.cpp`) with per-view damage tracking and zero steady-state per-frame Lisp consing.
- **Minimal data boundaries:** Familiar keeps its narrow `.activity` projection; `side2-remote` pins host identity before disclosing tokens across endpoint races; `image.fetch` revalidates path jails and never treats arbitrary model-emitted paths as grants.

---

## 3. Repository Constellation & Rehome Strategy

| Repository | Local Path | Role After Modernization |
|---|---|---|
| `cl-LILAC/side2d` *(rehomed from `esko997/side2`)* | `~/Repos/lilac/side2d` | Headless C++20 daemon (`side2d`, `side2d hold`, `side2ctl`, `side2d tui`), unified operation dispatcher, daemon-side `TranscriptStream`, scoped capabilities, signed release staging/rollback. |
| `cl-LILAC/cl-side2` *(new)* | `~/Repos/lilac/cl-side2` | Shared pure-CL ASDF client library: deterministic protocol codec & state reducer, WS-over-UDS & WS-over-TCP transports, reconnect/resync state machine, mock fixture transport. |
| `cl-LILAC/generix` | `~/Repos/lilac/generix` | Side2 registered as a built-in Super-Workbench mode (coexisting cleanly with `personal-generix-config/plugin.lisp`), backed by `cl-side2` + thin C ABI grid/painter adapter. |
| `cl-LILAC/cadrlet` | `~/Repos/lilac/cadrlet` | Thin 32-bit Alpine Eee PC presentation layer over `cl-side2` (retires duplicated `lisp/ws.lisp` & `lisp/side2.lisp` while respecting the 128 MB SBCL build heap). |
| `cl-LILAC/glish` | `~/Repos/lilac/glish` | Optional `cl-side2` integration (first read-only consumer) for interactive CLOS queries over fleet spaces, tabs, and agents. |
| `esko997/side2-remote` *(unchanged home)* | `~/Repos/side2-remote` | Android companion app; continues speaking `side2.phone.v1` and incrementally adopts `side2.v2` (`TranscriptStream`, scoped tokens, pinned host identity, `terminal.removed` push events). |

### Safe Git Rehome & Stable Install Procedure (Phase 1)
1. **Archive verified baseline first:** Commit `ARCHITECTURE.md` + Phase 1 pre-diet safety fixes (non-destructive holder recovery, golden wire fixtures, extracted parser/resume fixtures) on `esko997/side2` `main`, verify clean build + tests, and push tag `archive/legacy-gui` so the Vulkan/SDL3/Lua desktop client remains permanently buildable and recoverable.
2. **Decouple live binaries from git checkouts:** Introduce versioned release installs (`~/.local/share/side2/releases/<id>/side2d` + atomic `~/.local/share/side2/current` symlink, with `~/.local/bin/{side2d,side2ctl,side2}` pointing at `current/side2d`). Keep the `side2` basename alias opening the lean rescue TUI. Update `tools/install-service.sh` and `tools/deploy-host.sh` to deploy exact tested artifacts by digest (never `git pull main` on target hosts) and avoid overwriting a running executable in place.
3. **Create & rehome `cl-LILAC/side2d`:** Push full history (`main` + `archive/legacy-gui`) to `cl-LILAC/side2d`, clone at `/home/swatson/Repos/lilac/side2d`, rehearse a clean build with the old checkout absent, and pin `SIDE2_DIR` cleanly in Generix (`Makefile` + `scripts/build-container.sh`) before retiring the old checkout path.

---

## 4. Phase 1 — Compatibility Hardening, Daemon Diet, Rehome & Generix Built-in Mode

**Goal:** Eliminate the highest-risk live-daemon hazards first, cut ~30k LOC of unused desktop GUI via the headless build path, establish stable versioned install paths + `cl-LILAC/side2d`, refactor daemon God-files behind golden fixtures, and register Side2 as a built-in Generix Super-Workbench mode without breaking `personal-generix-config`.

### 1.1 Pre-Diet Safety & Fixture Baseline (Before Deleting Anything)
- **Non-destructive holder recovery ([daemon/holder.cpp](daemon/holder.cpp), [daemon/server.cpp](daemon/server.cpp)):**
  - Never unlink `term-<id>.sock` on transient `connect()` failure (`EAGAIN`, `EINTR`, busy/race). Only unlink a holder socket when `connect()` returns `ECONNREFUSED`/`ENOENT` **and** a liveness check confirms no live holder owns it (e.g., holder `.pid` / flock check or verified dead peer).
  - Run `recover_holders()` with bounded connect/handshake deadlines, and preserve non-reconnecting sockets for retry/inspection rather than silently deleting them.
- **Stop silent holder-write replay (`daemon/server.cpp`):**
  - Remove automatic callback re-invocation on `ErrorCode::Io` inside `with_holder_write` for non-idempotent PTY writes (`TerminalInput`, `TerminalKey`, `TerminalPaste`, `TerminalSignal`), returning an explicit I/O / uncertain-outcome error instead.
- **Golden fixtures & corpus capture:**
  - Add golden binary wire encode/decode regression tests (`tests/wire_golden.cpp`) freezing existing `shared/protocol.hpp` variant ordinals and serialized layouts.
  - Archive representative Lua transcript parser & session-resume fixtures (Claude, Codex, Antigravity `GENERIC` / step-index cases) under `tests/fixtures/` **before** deleting `lua/ui/`.
- **Stable versioned release install (`tools/install-service.sh`, `tools/deploy-host.sh`, `tools/build-static.sh`):**
  - Install into `~/.local/share/side2/releases/<release_id>/side2d`, atomically update `~/.local/share/side2/current`, point `~/.local/bin/{side2d,side2ctl,side2}` at `current/side2d`, and keep `side2` launching the lean TUI rescue console (`tools/side2_unified.cpp`).
  - Update `tools/deploy-host.sh` to stage tested artifacts + installer scripts by digest into the versioned release dir rather than running `git pull` on remote hosts.
  - Keep existing `KillMode=process`, `PartOf`, runtime/state paths, and `.activity` socket untouched.

### 1.2 Headless Build & Remove Embedded GUI from `side2d`
- First validate `SIDE2_BUILD_CLIENT=OFF` and update `packaging/static/Containerfile` + `tools/build-static.sh` to build headless (removing SDL3, Vulkan-Headers, volk, VMA, shaderc, FreeType, HarfBuzz, Fontconfig).
- Tag verified baseline `archive/legacy-gui` on `esko997/side2` and push to `cl-LILAC/side2d`.
- **Delete:**
  - `client/` (23 files, 9,790 LOC)
  - `lua/ui/` (38+ files, ~19,500 LOC) — *after* preserving transcript/resume fixtures in `tests/fixtures/`
  - `shaders/` (8 files, 124 LOC)
  - Desktop-only GPU/Lua UI tests in `tests/` (`*.lua` playtests, `desktop_gate.py`, `client_resilience.cpp`)
  - Client-only asset embedding from `tools/embed_assets.py` (keep daemon Lua scripts!)
- **Keep:** `daemon/`, `shared/`, `lua/daemon/`, `tools/` (`side2_unified.cpp`, `side2ctl.cpp`, `mcp_bridge.cpp`, `ws_bridge.cpp`, `tui.cpp`, `embed_assets.py`, `install-service.sh`, `deploy-host.sh`, `build-static.sh`), and all headless CTests.
- **Measure & record:** Actual binary size, `readelf -d` dynamic deps (zero graphics libs), startup latency, and exact CTest list run in both native and static container builds.

### 1.3 Daemon Code-Quality Refactor (Behavior-Preserving)
Split monolithic files incrementally **after** golden wire and holder-recovery tests are green:
- **Structured Logging (`daemon/log.hpp`):** Replace ad-hoc `std::cerr` with structured log macros (`SIDE2_LOG_INFO/WARN/ERROR`), `--log-level=debug|info|warn|error`, `--log-format=text|json`, with secret/token redaction at the source.
- **Show effective daemon Lua script origin & digest** on startup so source relocation never silently switches custom MCP tools.
- **Split `daemon/server.cpp` (2,928 LOC) into focused compilation units:**
  - `daemon/reaper.{hpp,cpp}` — `ReapConfig`, `dead_terminals` persistence, orphan/kept/auto-close sweep.
  - `daemon/config_store.{hpp,cpp}` — SHA-256 config manifest + file read/put.
  - `daemon/image_fetch.{hpp,cpp}` — path-jailed image fetching + MIME sniffing.
  - `daemon/rpc_terminal.cpp`, `daemon/rpc_workspace.cpp`, `daemon/rpc_buffer.cpp` — keeping transaction order, single-writer ownership, and event emission identical.
- **Split `daemon/store.cpp` (1,669 LOC):** Separate `daemon/buffer_store.cpp` from `daemon/workspace_store.cpp`, keeping the single state lock & recovery semantics intact.

### 1.4 Generix Super-Workbench Core Consolidation (Safe Plugin Coexistence)
- Keep existing five source paths (`generix/apps/side2/*.lisp`) and public packages intact for Phase 1 so load order in `generix.asd` (`side2-client` → front panel → Workbench eval → `side2-ui*` → `session.lisp`) has zero package/load cycles.
- Register the built-in `:side2` Workbench mode in a late ASDF component (after `workbench` and `side2-dialogs`) using the Workbench registry's built-in binding, preserving session wake/activity integration, jump/marginalia lookups, pop-out + embedded views, badge polling, and non-overlapping shortcut metadata.
- Update `personal-generix-config/plugin.lisp` so it checks whether built-in `:side2` is already registered, skips duplicate registration, and **only unregisters descriptors it registered itself** on unload (never deleting the built-in `:side2` mode, while keeping Switchyard Fleet working cleanly).
- Update `generix/Makefile` and `scripts/build-container.sh` to locate `SIDE2_DIR` cleanly at `../side2d` (falling back to `~/Repos/side2` if present) and fail migration checks if the native shim/mock test backend is unexpectedly skipped.

### Phase 1 Acceptance Criteria
- `archive/legacy-gui` tag pushed to both `esko997/side2` and `cl-LILAC/side2d`; `cl-LILAC/side2d` builds cleanly from a fresh clone with `/home/swatson/Repos/side2` absent.
- Static `dist/side2d` has zero `libSDL3`/`libvulkan`/`libfontconfig`/`libfreetype`/`libharfbuzz` dynamic deps (`readelf -d`).
- All headless CTests pass (100%), including new `wire_golden` and non-destructive holder-recovery tests, plus `holder_survives_restart`, `phone_ws_test.py`, `tui_test.py`, and `activity.py`.
- `generix` full `test-side2.lisp` suite passes (zero skipped required checks) + cold-start / plugin-reload / plugin-unload / plugin-absent Workbench mode verification.
- Canary deploy to `steam-machine1` first (verifying zero loss of running `side2d hold` sessions + stable `~/.local/share/side2/current` links), then `chungus2`, `pop-os` (and `bazzite` inventory/update or explicit deferral); `SilverBulletAiMemory/Projects/side2.md` updated.

---

## 5. Phase 2 — Internal Operation Dispatcher, `TranscriptStream` & Opt-In `cl-side2`

**Goal:** Eliminate protocol/parser duplication with a real continuity & caller-context model, expose `side2.v2` **locally (UDS)** first, build daemon-side `TranscriptStream`, and roll out `cl-LILAC/cl-side2` incrementally without risking live network exposure before Phase 3 auth.

### 2.1 Single Operation Model & Continuity Fixes (Before New Network Listeners)
- **Unified Operation Dispatcher with `CallerContext`:**
  - Thin adapters (binary IPC, WS v1, WS v2, MCP, fleet-routed) translate envelopes into typed operations carrying `(principal, target_owner, conn_generation, req_id, auth_ctx, op_id)`.
  - Every operation has an explicit classification (read / idempotent-write / non-idempotent-write / lifecycle / admin); unknown methods are denied by default.
  - Keep `side2-ws` as an independently restartable adapter process during Phase 2 (forwarding authenticated caller identity upstream to `side2d` rather than impersonating full local UID rights), sharing the same peer registry and routing code with `daemon/fleet.cpp`. Co-locating WS into `side2d` is deferred until load/isolation benchmarks prove it safe for the PTY epoll loop.
- **Fix Fleet Continuity & Lifecycle Semantics:**
  - Fix `daemon/fleet.cpp:2003-2016` so routed reconnects never claim `replay_gap=false` without delivering missed events (force explicit snapshot resync when replay cannot be proven).
  - Distinguish stable `peer_id`, `boot_id`, `conn_generation`, and `session_id`; publish explicit lifecycle events (`terminal.created`, `terminal.exited`, `terminal.detached`, `terminal.removed` — tombstone only after actual destruction).
  - Filter both live and replayed fan-out per downstream subscriber/attachment so one lagging viewer or denied principal never breaks or leaks into another.
- **Local-only `side2.v2` WS-over-UDS (`--ws-unix <runtime_dir>/side2/ws.sock`, mode `0600`):**
  - Strict RFC 6455 framing, exact `Sec-WebSocket-Protocol: side2.v2`, lossless decimal-string `uint64` IDs, snapshot+watermark+cursor resume, and optional binary frames for terminal snapshots/diffs.
  - **Network `side2.v2` stays disabled until Phase 3 scoped auth & encrypted transport land.** Legacy `side2.phone.v1` stays 100% unchanged and tested against real `side2-remote` captures.

### 2.2 Daemon-Side `TranscriptStream` (Consistency Model)
- Move Claude Code / Codex / Antigravity JSONL normalization into `daemon/transcript_parser.{hpp,cpp}`, separating:
  1. **Session binding:** Pin to authorized `(session, harness, external_conversation_id)`; return ambiguity rather than guessing when multiple agents share one cwd. Split passive discovery from binding.
  2. **Race-free file watching:** Install directory/file watch *before* initial snapshot, drain dirty paths in bounded fair batches to a captured frontier, track inode/identity + continuity across truncation/rotation, and emit an explicit epoch reset on discontinuity.
  3. **Incremental parsing & entry identity:** Bounded line/UTF-8/JSON-depth limits; stable `(epoch, entry_uid, display_pos, entry_rev)` + separate monotonic `change_cursor` so late tool-result revisions (`RUNNING → DONE`) update earlier entries idempotently across reconnects and pagination. Reconcile all four consumers (Lua `agy` step-index correlation, Android FIFO unlabelled `GENERIC` pairing, Generix edit details, CADRLET).
  4. **Per-subscriber fan-out & scoped images:** Each downstream watcher gets its own subscription ID, cursor, and flow control. `images[]` carries opaque scoped references revalidated at fetch time against session/path-jail policy (never raw arbitrary model-emitted paths).

### 2.3 Extract Pure-CL `cl-LILAC/cl-side2` (Adapter-First Migration)
- Split `cl-side2` into clean subsystems:
  - `cl-side2/core` — pure-CL deterministic JSON/binary codec, CLOS model (`side2-fleet`, `side2-host`, `side2-space`, `side2-tab`, `side2-pane`, `side2-session`, `side2-question`, `side2-grid`, `side2-chat-entry`), state reducer, request correlation, resync/backoff, and `mock-transport` (verified against golden captures, never storing live sockets/tokens in dumped SBCL images).
  - `cl-side2/transport` — explicit readiness-handle, deadline, partial-I/O, backpressure, and generation-tracking contract for `ws-unix-transport` and `ws-tcp-transport` (with non-blocking Happy-Eyeballs LAN+Tailscale racing).
- **Staged Client Migrations (each behind a selectable fallback during rollout):**
  1. **Read-only Glish/CLI consumer first** to battle-test `cl-side2/core` + `ws-unix-transport`.
  2. **CADRLET second:** Drop `cl-side2` reducer behind CADRLET's existing UI/transport first, then swap transport, then negotiate `side2.v2`. Gate on a clean **32-bit Alpine x86 build inside the 128 MB SBCL heap**, PAM greeter cold boot, S3 wake, and idle CPU check.
  3. **Generix Super-Workbench third:** Baseline current `side2_shim.cpp` latency, RSS, and paint allocations first. Migrate socket/protocol/workspace/chat/editor control onto `cl-side2` (`ws-unix-transport`) + daemon `TranscriptStream`, keeping a **thin versioned C ABI grid/painter adapter** (`side2_term_painter.cpp` + preallocated per-view cell buffers) so steady-state painting stays zero-alloc. Retire `side2_shim.cpp` & `side2_mock.cpp` only once read-only dual-run parity and zero-alloc/latency budgets are proven (if pure-CL grid decoding misses budget, keep the tiny native grid buffer permanently).

### Phase 2 Acceptance Criteria
- Local `side2.v2` WS-over-UDS + unified dispatcher pass all tests including scope denial checks, forced resync/replay-gap tests, and non-replay of failed writes.
- `TranscriptStream` differential tests pass against archived Claude, Codex, Antigravity, and Android fixtures (including mid-tool reconnect & truncation).
- `phone_ws_test.py` + sanitized real `side2-remote` exchange fixtures pass with zero regressions.
- `cl-side2` tests pass; clean 32-bit CADRLET image builds and runs; Generix meets measured zero-alloc paint and latency budgets.

---

## 6. Phase 3 — Scoped Network Auth, Encrypted Mesh & Distributed MCP

**Goal:** Enable network `side2.v2` safely with real cryptographic host identities, fine-grained capability enforcement at the owner, and resilient read-only MCP peer failover.

### 3.1 Trust Model & Encrypted Mesh Pairing
- **Local UDS (`--socket`, `--ws-unix`):** Two-way `SO_PEERCRED` UID verification before greeting; full local access (`*`) by default for convenience, or attenuated when an explicit profile/token is presented (rejecting invalid/expired explicit tokens without falling back to UID defaults). Note clearly that same-UID optional profiles guard cooperative tools against mistakes; hard containment requires a separate OS UID/broker.
- **Network listeners & Mesh:** Mandatory encrypted channel **plus** explicit capability grant (pairing identifies a machine, never automatically grants wildcard terminal/admin rights):
  - Prefer **mTLS with pinned peer keys** (Ed25519 certs, no TLS 1.3 0-RTT early data) over LAN/Tailscale, retaining existing SSH stdio carrier as a reachability fallback (never falling back on pin mismatch, denial, or revocation).
  - `side2ctl mesh invite` / `mesh join` verifies the inviter fingerprint before sending the single-use invite secret, requires inviter confirmation / short-code check, atomically consumes the invite, and supports `mesh list`, `mesh revoke`, and rekeying. No secrets in argv/logs/URLs (stdin or short-lived QR).
  - `side2-remote` (Android) pins host identity before disclosing tokens during endpoint races.

### 3.2 Scoped Capability Tokens & Legacy Migration
- **Authorization enforced at the owning daemon before Welcome, listings, subscriptions, replay, and execution:**
  - Scopes: `workspace:read|write`, `term:meta|read|write|signal|lifecycle`, `buffer:read|propose|write` (bounded to allowed roots), `transcript:read`, `prompt:read|answer`, `fleet:read|route`, `config:read|write`, `admin:tokens|mesh|update`.
  - Resource constraints bind to stable `(host/peer_id, space_id, session_id)` (display names resolved at issuance, ANDed across dimensions, rechecked on delivery/replay/deferred send).
  - Tokens stored as SHA-256 hashes with token IDs, constant-time verification, expiry, and revocation (invalidating active connections/queues locally; bounded TTL on disconnected peers).
  - **Legacy `phone_token` migration:** Auto-imported once with a durable migration marker and a **frozen `side2.phone.v1` allowlist** (never `admin:*`, `config:*`, `mesh`, or `v2` rights). Revoking it survives restart/rollback. Issue separate scoped tokens for Z Fold8 and CADRLET, then retire `phone_token`.
  - **Familiar:** Keeps its narrow `.activity` socket (or a dedicated activity-only projection); never granted general `term:read`.
  - **Structured Audit Log (`<state_dir>/audit.jsonl`, rotated):** Records `{ts, principal, token_id, host, scope, target, decision, outcome}` for mutations, sensitive reads, denials, and credential lifecycle without logging terminal content, arguments, or secrets.

### 3.3 Distributed MCP Advertising & Safe Failover
- **Primary carrier stays stdio `side2ctl mcp`** (deferring native Streamable HTTP MCP until a concrete client requires it).
- **Cold-start + warm-disconnect resilience:** `side2ctl mcp` starts stdio independently of local `side2d` availability, owns the client-facing `initialize` contract, establishes separate upstream sessions per destination/profile, and carries explicit verified profiles across Codex/Claude/Agy installers without embedding bearer secrets in harness configs.
- **Mesh MCP Directory & Read-Only Failover:**
  - Peers advertise signed/pinned MCP capability summaries (`side2://fleet/mcp-directory`, `side2_fleet_status`); `side2ctl mcp` caches a profile-scoped directory snapshot.
  - When local `side2d` is unavailable, `side2ctl mcp` may route **new, explicitly targeted, side-effect-free reads** to the owning peer using that peer's scoped token. Local, implicit-focus, mutating, approval, Lua, and in-flight calls **fail explicitly** — never retried across routes.
  - Cross-host routing enforces the intersection of caller + route + destination policy at the destination (never forwarding raw caller bearers unchanged).

### Phase 3 Acceptance Criteria
- Multi-principal integration tests: `readonly` token reads terminals and gets `permission_denied` on send/create/close; `--space <id>` token is denied on foreign spaces; legacy `phone_token` works on v1 and is denied on v2/admin; live revocation drops active streams.
- `mesh invite` / `join` / `revoke` pass over mTLS between two daemons; route substitution / pin mismatch denied.
- `side2ctl mcp` cold-start offline + warm-disconnect tests pass with zero write replay and verified remote read failover.

---

## 7. Phase 4 — Signed Data Config Sync & Supervised Mesh Self-Update

**Goal:** Distribute validated fleet config and operator-signed `side2d` releases across meshed hosts with provable recoverability and zero lost PTYs.

### 4.1 Signed Data-Only Mesh Config Sync (Opt-In First)
- Distribute **schema-validated data config only** in Phase 4a (shared themes/keybinds, non-destructive UI/display defaults, harness metadata templates) — **explicitly excluding** host secrets (`host.key`, `tokens.json`), trust stores, update policy, destructive reap overrides, and executable Lua (`lua/daemon/*.lua` stays local or requires release-grade signing later).
- Signed monotonic revision + parent digest (detecting divergent concurrent edits instead of silent LWW/Lamport overwrites), atomic bundle apply, visible effective origin (`side2ctl mesh config-status`), and per-host opt-out (`SIDE2_MESH_CONFIG_SYNC=0`).

### 4.2 Ed25519-Signed Releases & Supervised Activation / Rollback
- **Cryptographic Trust Model (Operator Release Key, Separate from Peer Keys):**
  - Generate an operator release keypair stored outside `side2d`'s runtime directory (passphrase-protected / offline-friendly, never readable by remote peers); pin public verification key(s) in `<config_dir>/trusted_release_keys.pub` with key IDs for rotation.
  - **Canonical signed manifest (`side2d.manifest.json` + detached Ed25519 sig):**
    - `product`, `channel`, `release_seq` (strictly monotonic, persisted independently of the active slot to block rollback/freeze attacks), `version`, `git_sha`, `target_os`, `target_arch`, `abi_floor`, `size`, `sha256`, `min_state_schema`, `min_holder_rev`, `issued_at`, `expires_at`.
- **Stage-Only First → Supervised Activation → Per-Host Unattended Waves:**
  1. **Publish & Gossip (Untrusted Discovery):** Build host signs and publishes; `FleetMesh` peers gossip `(channel, target_arch, release_seq, sha256)` and pull chunks with strict size/disk/rate caps, verifying final SHA-256 + Ed25519 signature + `release_seq` monotonicity + quarantine list.
  2. **Pure Read-Only `--self-check`:** Executes the staged binary in an inert mode (`side2d --self-check --checkpoint <dir>`) that decodes a read-only checkpoint of `workspace`, `buffers.journal`, `dead_terminals`, `tokens.json`, and `known_peers.json` **without** taking `state.lock`, binding sockets, touching holders, running Lua, or quarantining files.
  3. **External Supervisor Activation (`side2-updater` helper):**
     - **Prepare:** Captures expected live holder IDs/identities and current `last_good` release pointer; persists transaction intent; freezes reaping/destructive cleanup during probation.
     - **Atomic Switch:** Writes versioned dir `~/.local/share/side2/releases/<sha256>/` on the same filesystem, fsyncs, and atomically updates `~/.local/share/side2/current` symlink (all launch names follow it).
     - **Restart & Verified Probe:** Restarts `side2d.service` (`KillMode=process`) via systemd, then verifies: new PID + expected build digest + authenticated RPC round-trip + workspace read + **every expected live holder reattached by identity** + event loop ticking. Fast crash detection (~5s) paired with a host-appropriate readiness deadline and post-start stability window.
     - **Rollback & Quarantine:** On crash, hang, or missing holder reattachment, stops the candidate, durably quarantines its `sha256` (surviving reboot/gossip), restores `last_good` symlink (only if state format remained backward-compatible; irreversible schema migrations block unattended apply), restarts, and verifies recovery. Resumes unfinished transactions on boot; stops cycling with local diagnostics if both slots fail.
  4. **Operator Escape Hatches:** Default new hosts to `SIDE2_AUTO_UPDATE=stage` (download + verify + `--self-check` only) until canary soak completes, then enable `SIDE2_AUTO_UPDATE=apply` per host in waves (or `off` anytime). Always keep `side2ctl mesh update-status` and local rescue TUI available.

### Phase 4 Acceptance Criteria
- Recovery matrix tests (`tests/mesh_update_test.py`) using real holder processes and disposable state:
  - Signed publish → peer gossip/pull → inert `--self-check` → supervised swap → verified reattachment of live `side2d hold` PTYs (same child PID + preserved scrollback + subsequent input works) + MCP bridge reconnect.
  - Tampered binary, wrong key, expired manifest, or downgraded `release_seq` rejected immediately.
  - Candidate that crashes on boot, hangs after binding socket, or fails to reattach an expected holder triggers automatic rollback to `last_good` and durable `sha256` quarantine.
  - Upgrade + rollback after new journal/session writes preserves state without `Store::Store` quarantining data.
  - Canary host soaks through a full work cycle in `stage` then `apply` mode before enabling fleet-wide.

---

## 8. Risk Register & Release Gates

| Risk | Mitigation & Stop Condition |
|---|---|
| **Losing a live `side2d hold` PTY on restart/upgrade** | Non-destructive holder discovery (never unlink live sockets on transient error), expected-holder verification during upgrade probe, `KillMode=process`, old-daemon↔new-holder compatibility tests. **Stop promotion immediately on any missing holder.** |
| **Breaking Z Fold8 (`side2-remote`) or CADRLET mid-migration** | Freeze `side2.phone.v1` + legacy `phone_token` (v1 allowlist) across all phases; gate on `phone_ws_test.py`, sanitized real-client captures, and 32-bit Alpine CADRLET build. |
| **Network privilege escalation or cross-client data leaks** | Gate network `side2.v2` behind Phase 3 scoped auth; carry `CallerContext` through every adapter + replay + fan-out; keep Familiar on `.activity`; pin host identity before sending tokens. |
| **Duplicate PTY writes on disconnect** | Remove `with_holder_write` silent retry for non-idempotent writes; expose `outcome_unknown`; test mid-write disconnects end-to-end. |
| **Generix Workbench rendering / plugin breakage** | Update `personal-generix-config/plugin.lisp` to only clean up its own descriptors; keep thin C ABI grid/painter adapter; gate shim retirement on measured zero-alloc & latency budgets + 459+ tests. |
| **Bricking a remote host via self-update** | Signed canonical manifests (`release_seq` + ABI/schema bounds), inert read-only `--self-check`, external supervisor + atomic release pointer + rollback + quarantine, `stage`-only default → canary soak → wave rollout. |

---

## 9. Execution Milestones

1. **Milestone 1 (Phase 1):** Pre-diet safety fixes (non-destructive holder recovery, stop silent `with_holder_write` replay, golden wire fixtures, archive parser/resume fixtures), versioned release install paths, verify headless build, tag `archive/legacy-gui`, remove embedded GUI, rehome to `cl-LILAC/side2d`, split `server.cpp`/`store.cpp` + structured logging, register Generix built-in Side2 mode cleanly.
2. **Milestone 2 (Phase 2a):** Unified operation dispatcher with `CallerContext`, fix fleet replay/fan-out + lifecycle events, add local-only `--ws-unix` `side2.v2`, build daemon-side `TranscriptStream`.
3. **Milestone 3 (Phase 2b):** Create `cl-LILAC/cl-side2`, battle-test via Glish/CLI → migrate CADRLET (32-bit verified) → migrate Generix Workbench control onto `cl-side2` + thin C ABI grid/painter adapter (retiring `side2_shim.cpp` + `side2_mock.cpp` after budget proof).
4. **Milestone 4 (Phase 3):** Scoped capability tokens + v1-capped legacy migration + audit log, mTLS/SSH mesh pairing (`mesh invite/join/revoke`), enable scoped network `side2.v2`, resilient cold-start `side2ctl mcp` read-only peer failover.
5. **Milestone 5 (Phase 4):** Signed data-only config sync, Ed25519 release signing + inert `--self-check` + `side2-updater` supervised swap/rollback (`stage`-only canary → per-host `apply` waves).
