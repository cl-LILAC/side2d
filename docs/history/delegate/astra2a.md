# Delegation Brief — Astra #2A: SIDE2 Phase 1A (`shared/` IPC + `side2d` Headless Daemon)

**Repo:** `/home/swatson/Repos/side2`
**Context docs (read first, do not modify):**
- `/home/swatson/Repos/side2/SPEC.md`
- `/home/swatson/Repos/side2/IMPLEMENTATION_PLAN.md`
- `/home/swatson/Repos/side2/spikes/phase0-vt/FINDINGS.md`

---

## Objective

Implement **Phase 1A** of SIDE2: the root CMake build, the `shared/` framed local IPC protocol, and the **`side2d`** headless C++20 daemon owning PTYs (`libghostty-vt` v1.4.0), revisioned text buffers with crash-journal recovery, and workspace layout snapshots.

Phase 1A has **no Vulkan or SDL3 dependency**. Phase 1B (`delegate/astra2b.md`) will build the `side2` Vulkan + LuaJIT desktop client directly against the `shared/` protocol and `side2d` you deliver here—so prioritize clean, well-typed headers, strict invariants, and thorough automated headless tests.

---

## Hard Guardrails (Mandatory)

- **Workspace confinement:** Only create/edit files inside `/home/swatson/Repos/side2`. Leave `SPEC.md`, `IMPLEMENTATION_PLAN.md`, `IN_PROGRESS_SPEC.md`, and `spikes/` untouched.
- **No git commits or pushes:** Leave all changes uncommitted for review.
- **No `sudo` / no system package mutations:** Reuse portable `cmake 3.31.6`, `ninja 1.12.1`, and `zig 0.17.0` from `.tools/` (identical to Phase 0).
- **Host memory budget (`agent-heavy`) & Switchyard offload:**
  - Wrap all CMake/Ninja/Zig builds in `~/.local/bin/agent-heavy` with bounded parallelism (`-j4` / `--parallel 4`).
  - If `agent-heavy` defers with exit **75** on `steam-machine` due to low `MemAvailable`, you are authorized to offload the build/test run to **`chungus2`** under a **Switchyard compute lease** (following `Skills/switchyard-compute-offload.md` and `Skills/switchyard-device-lease.md`), using the same `agent-heavy` limits in a disposable remote scratch directory, returning any built verification binaries only to `.tools/` (gitignored), cleaning up remote scratch, and releasing the lease before finishing. Also run the test binaries locally on `steam-machine` to confirm runtime pass here.
  - Never loop/retry on exit 75 and never bypass `agent-heavy`.
- **Clean code, no dead abstractions:** Keep dependencies minimal (C++20 stdlib + POSIX/Linux + `ghostty-vt-static`; no heavy frameworks). Do not start Phase 1B (`client/` Vulkan/SDL3/LuaJIT) or Phase 3/4 features (LSP, Tree-sitter, MCP, WebSocket, Android).

---

## Deliverables

### Deliverable 1: Root CMake Build & Build Wrapper (`CMakeLists.txt`, `tools/build.sh`)
- Create root `/home/swatson/Repos/side2/CMakeLists.txt` (C++20, `clang`/`clang++`, Ninja):
  - Pin Ghostty `v1.4.0` (`83fb95624b0439ee660c2679b43b38c8b63769cd`, SHA-256 `7759929eadaddf602d6fd5ad6b3403d854b91b7083975cd984bb525bc8275187`) with `DOWNLOAD_EXTRACT_TIMESTAMP TRUE` (eliminating the `CMP0135` warning) and `GHOSTTY_ZIG_BUILD_FLAGS "-j4"`.
  - Support offline/cached source reuse via `FETCHCONTENT_SOURCE_DIR_GHOSTTY` (if `.tools/src/ghostty` exists, pass or default to it cleanly so rebuilds don't require network access).
  - Expose `option(SIDE2_BUILD_CLIENT "Build Vulkan desktop client" OFF)` (kept `OFF` in Phase 1A).
  - Build targets:
    - `side2_shared` (static library)
    - `side2d` (headless daemon executable)
    - `side2ctl` (small CLI client for manual smoke/inspection)
    - `side2_daemon_tests` (automated unit + end-to-end daemon test executable)
- Create `tools/build.sh` that prepends `.tools/` portable tools (bootstrapping them with SHA-256 checks if absent, reusing the Phase 0 pattern) and runs CMake configure/build/test under `~/.local/bin/agent-heavy`.

### Deliverable 2: `shared/` Framed Unix-Socket Protocol & Types
Design a compact, versioned, binary-framed C++20 protocol in `shared/` that `side2` (Phase 1B) will link directly:

1. **Transport & Security:**
   - `AF_UNIX` `SOCK_STREAM`, 4-byte big-endian length prefix + frame payload (enforce hard max frame size, e.g., 16 MiB).
   - Server creates socket parent directory `0700`, socket `0600`, and verifies `SO_PEERCRED` (`cred.uid == geteuid()`) on every accepted connection.
   - Default socket path: `${XDG_RUNTIME_DIR:-/tmp}/side2/side2d.sock` (overridable via `--socket` / `SIDE2_SOCKET`).
2. **Canonical Addressing (Multi-Daemon-Ready):**
   - Strong types/IDs: `daemon_id` (unique per daemon incarnation/host), `session_id`, `buffer_id`, `generation` (`uint64_t`), `buffer_rev` (`uint64_t`), `request_id` (`uint64_t`).
3. **Wire Messages (Phase 1 Scope):**
   - **Handshake:** `Hello` (protocol version, client name) → `Welcome` (`daemon_id`, protocol version, list of active `TerminalSummary`, list of active `BufferSummary`, current layout blob).
   - **Terminals:**
     - `TerminalCreate` (`cols`, `rows`, optional `cwd`, optional `argv` defaulting to user's `$SHELL`) → `TerminalCreated` (`session_id`, initial `TerminalFrame`).
     - `TerminalList` → list of `TerminalSummary` (`session_id`, `cols`, `rows`, `alive`, `exit_status`, `generation`).
     - `TerminalAttach` (`session_id`, `last_seen_generation`) → `TerminalFrame` (either incremental dirty rows if `last_seen_generation` is in daemon's delta ring, OR a full snapshot if `0` or too old).
     - `TerminalDetach` (`session_id`).
     - `TerminalInputBytes` (`session_id`, raw UTF-8/bytes) AND `TerminalKeyEvent` (structured key event encoded by `side2d` via `ghostty_key_encoder_*`).
     - `TerminalResize` (`session_id`, `cols`, `rows`, `cell_w_px`, `cell_h_px`).
     - `TerminalScrollbackRead` (`session_id`, `start_row`, `max_rows`) → bounded historical rows/cells (needed for Phase 2 overlays & verified here).
     - `TerminalClose` (`session_id`, optional signal).
     - **Server pushes (to attached clients):**
       - `TerminalFrame` (`session_id`, `generation`, `is_full_snapshot`, `cols`, `rows`, `active_screen`, cursor `{x, y, visible, style}`, and dirty/all rows with cells `{grapheme codepoints, fg/bg color tag+RGB/palette, bold/italic/underline/inverse/strikethrough/faint, wide/spacer tag}`).
       - `TerminalSignal` (`session_id`, `generation`, kind = `OSC133_PROMPT_START | INPUT_START | OUTPUT_START | COMMAND_END | OSC9 | BEL`, optional `exit_code`, optional `title`/`body`).
       - `TerminalExited` (`session_id`, `exit_code`, `term_signal`).
   - **Buffers:**
     - `BufferOpen` (`path` optional; if empty, opens scratch buffer; if already open for canonical path, returns existing `buffer_id`) → `BufferSnapshot`.
     - `BufferList` → list of `BufferSummary`.
     - `BufferGet` (`buffer_id`) → `BufferSnapshot` (`buffer_id`, `path`, `text`, `buffer_rev`, `dirty`, `cursor_byte_offset`).
     - `BufferEdit` (`buffer_id`, `base_rev`, `start_byte`, `end_byte`, `replacement_utf8`, `new_cursor_byte_offset`) → `BufferEditResult` (`ok` + new `buffer_rev`, OR `RevisionConflict` with current `buffer_rev`).
     - `BufferSave` (`buffer_id`, optional `path`) → atomic write (temp file + `fsync` + `rename`), clears `dirty` and compacts recovery journal.
     - `BufferClose` (`buffer_id`).
     - **Server push:** `BufferUpdated` (`buffer_id`, `buffer_rev`, `dirty`, `cursor_byte_offset`, range/text update).
   - **Workspace Layout:**
     - `LayoutGet` → `LayoutSnapshot` (`layout_rev`, UTF-8 blob).
     - `LayoutSet` (`layout_blob`) → persists atomically to `--state-dir` and broadcasts `LayoutUpdated`.
   - Clean error frame (`ErrorResponse` with request ID, structured error code, message).

### Deliverable 3: `daemon/` (`side2d`) & `side2ctl`
- **Event loop:** Single-threaded Linux `epoll` loop handling `signalfd` (`SIGCHLD`, `SIGTERM`, `SIGINT`), nonblocking Unix socket listener, nonblocking client sockets (with bounded per-client outbound write queues so a slow client never stalls `side2d` or other clients!), and nonblocking PTY master FDs.
- **PTY + `libghostty-vt` integration:**
  - Spawn children with `forkpty` (or `openpty` + `fork`/`setsid`/`TIOCSCTTY`), setting `SIDE2_SESSION_ID`, `SIDE2_DAEMON_ID`, `SIDE2_SOCKET`, and `TERM=xterm-256color`.
  - Feed PTY bytes to `ghostty_terminal_vt_write`.
  - Capture damage **once per generation** (`ghostty_render_state_update` → `ghostty_render_state_row_iterator_next_dirty` → `ghostty_render_state_clean`), retain the last 32 generation deltas per session, and send full snapshots to newly attached or fallen-behind clients.
  - Register `GHOSTTY_TERMINAL_OPT_SEMANTIC_PROMPT`, `GHOSTTY_TERMINAL_OPT_DESKTOP_NOTIFICATION`, and `GHOSTTY_TERMINAL_OPT_BELL`; maintain a bounded OSC-133 command-block ring per session (tolerant of missing/repeated markers; treat strings as untrusted display data).
  - Use `ghostty_key_encoder_*` (`ghostty_key_encoder_setopt_from_terminal`) for `TerminalKeyEvent`.
- **Buffer Engine + Crash Recovery Journal:**
  - Clean UTF-8 buffer store with monotonic `buffer_rev`, UTF-8/bounds validation on edits, strict `base_rev` conflict detection, and cursor tracking.
  - Append-only recovery journal in `--state-dir` (default `${XDG_STATE_HOME:-~/.local/state}/side2`) recording open buffer state + unsaved edits + cursor offset so that **both** client disconnects AND full `side2d` restarts restore unsaved buffers and cursor positions cleanly.
  - Persist layout snapshot atomically in `--state-dir`.
- **`side2ctl`:** Minimal CLI client (`side2ctl [--socket PATH] status | term-new | buf-list | ...`) useful for smoke testing and manual inspection.

### Deliverable 4: Automated Test Suite (`tests/` → `side2_daemon_tests`)
All tests must use isolated temporary `--socket` and `--state-dir` paths and clean up child processes on exit:
1. **Protocol & Codec Unit Tests:** Round-trip serialization/deserialization, oversized frame rejection, peer UID check verification.
2. **Terminal Lifecycle, Damage, Scrollback, Key Encoder & Signals:**
   - Create PTY session, emit ANSI SGR/UTF-8/wide chars, verify partial dirty-row delta on a 1-row edit, verify scrollback history read, verify OSC-133 (A/B/C/D;0), OSC-9, and standalone BEL events arrive as `TerminalSignal`, and verify `TerminalKeyEvent` encoding (e.g., Enter, Arrow Up, Ctrl+C).
3. **Buffer Revisions, Conflicts & Daemon-Restart Recovery:**
   - Open buffer, apply edits, verify stale `base_rev` returns `RevisionConflict` without mutating text, save cleanly, apply new unsaved edit + cursor move, **terminate and restart `side2d`** on the same `--state-dir`, and assert the unsaved text + cursor + layout snapshot recover intact.
4. **Headless North-Star Continuity Proof (Client Disconnect/Reconnect):**
   - Start a prompt-waiting process inside a `side2d` PTY (`sh -c 'printf "WAIT_PROMPT> "; read ans; printf "ANSWERED:%s\n" "$ans"'`), make unsaved edits at a specific cursor offset in a `side2d` buffer, and save a layout blob.
   - **Disconnect Client 1 completely.**
   - **Connect Client 2**, verify full hydration of the waiting `WAIT_PROMPT> ` screen, exact unsaved buffer text, cursor offset, and layout blob.
   - Send `"approved\n"` from Client 2 to the PTY and assert `"ANSWERED:approved"` appears in the terminal frame.
5. **Slow-Client / Reconnect Snapshot Fallback Test:**
   - Advance a terminal > 32 generations while a client is detached (or lags behind the delta ring), reattach with the stale `last_seen_generation`, and assert `side2d` automatically delivers a coherent full snapshot (`is_full_snapshot == true`).

### Deliverable 5: Handoff Report (`delegate/astra2a-report.md`)
Provide a concise review report with:
- Status per deliverable, exact build/test commands & observed outputs (including clean + incremental build timings, peak memory, and whether built locally or on leased `chungus2` + verified locally on `steam-machine`).
- Summary of the `shared/` wire protocol API (`side2` client integration notes for Phase 1B).
- Any edge cases, trade-offs, or suggested refinements before launching Phase 1B.

---

## Stopping Conditions

1. **Normal completion:** Root CMake build succeeds cleanly under `agent-heavy`, `side2_daemon_tests` passes 100% locally on `steam-machine` (all 5 test suites exit `0` with zero leaked child processes or temp sockets), `spikes/phase0-vt/` remains intact, and `delegate/astra2a-report.md` is written.
2. **Early stop (blocked):** If blocked by an unresolvable host/network/lease error, stop cleanly, release any Switchyard lease, and document the exact failure and smallest unblock step in `delegate/astra2a-report.md`.
