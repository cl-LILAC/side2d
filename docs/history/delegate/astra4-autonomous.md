# Delegation Brief — Astra #4: SIDE2 Autonomous Phase 3B (Editor Intelligence, Inline Diffs, LSP & Scriptable MCP)

**Repo:** `/home/swatson/Repos/side2`
**Context docs (read first, do not modify):**
- `/home/swatson/Repos/side2/SPEC.md`
- `/home/swatson/Repos/side2/IMPLEMENTATION_PLAN.md`
- `/home/swatson/Repos/side2/delegate/astra3-progress.md`

---

## Objective & Operating Mode

Execute **Phase 3B** of SIDE2 autonomously across five clean, independently verified milestones (**M1 → M2 → M3 → M4 → M5**), turning SIDE2 into a full daily-driver coding editor with Tree-sitter, fuzzy search, revision-checked inline agent diff review + on-disk reconciliation, async LSP, and the **Daemon LuaJIT VM + extensible MCP server** (including SIDE2's atomic `side2_ask_user` question tool, which Phase 4's Android companion will consume directly).

You are authorized to run end-to-end across M1–M5 without waiting for intermediate human check-ins, following the strict checkpoint, verification, and stopping rules below.

---

## Branch, Checkpoint & Safety Guardrails (Mandatory)

1. **Feature branch only (never push to `main`):**
   - Start from clean `main` (which includes Phases 0, 1, 2, and 3A with 13/13 CTest green).
   - Create and work on branch **`feat/phase3b-editor-mcp`**.
   - Make **one clean, descriptive local git commit per completed milestone** after its exit gate passes on `steam-machine` (never commit broken or unverified code).
   - Update **`delegate/astra4-progress.md`** after every milestone commit with status, commit SHA, exact commands run, observed timings/outputs, and any open notes.
   - Do **not** merge into `main` or `git push origin main` (a reviewer will review `feat/phase3b-editor-mcp` and merge).
2. **Workspace & doc confinement:**
   - Only edit files inside `/home/swatson/Repos/side2`.
   - Leave `SPEC.md`, `IMPLEMENTATION_PLAN.md`, `IN_PROGRESS_SPEC.md`, `spikes/`, and prior `delegate/astra1*` / `astra2*` / `astra3*` files untouched. Record any proposed spec/plan refinements in `delegate/astra4-progress.md`.
   - Never run `sudo`, mutate system packages, or edit `~/.claude`/`~/.codex`/`~/.gemini`.
3. **Host memory budget (`agent-heavy`) & Switchyard compute offload:**
   - Wrap local builds in `~/.local/bin/agent-heavy` with bounded parallelism (`-j4` / `--parallel 4`).
   - If `agent-heavy` defers with exit **75** on `steam-machine`, offload compilation/CTest to **`chungus2`** (or another eligible Switchyard compute host via `switchyard compute run --ram 8G --cpus 4 --tool clang ...`) in a disposable remote scratch directory.
   - **Lease hygiene:** Never hold a Switchyard lease while writing code—lease only for the build/test step, pull back verified binaries to `.tools/phase3b/` (gitignored), remove remote scratch in a trap, and confirm lease release after every build cycle.
   - Run all returned CTest suites (including GPU suites on Wayland/X11) locally on `steam-machine` before committing each milestone.
4. **Protocol & test hygiene:**
   - Append new message types only at the **end** of `side2::Message` in `shared/protocol.hpp`.
   - All 13 existing Phase 1–3A CTest suites must continue passing at every milestone.
   - Pin every external dependency (`tree-sitter`, grammars, lightweight JSON lib if used) by exact commit/tag + SHA-256 + `DOWNLOAD_EXTRACT_TIMESTAMP TRUE`, supporting offline reuse from `.tools/downloads/`.

---

## Milestone M1 — Tree-sitter Incremental Syntax Highlighting, Structural Navigation & Small Phase 2 Polish

**Goal:** Add real incremental Tree-sitter syntax highlighting and structural code navigation in `side2d` + `side2`, plus two tiny quality-of-life cleanups from the Phase 2 audit.

**Implementation:**
1. **Small Phase 2 Polish (2 quick fixes):**
   - Resolve relative shader paths in `client/gfx/shader_cache.cpp` against CWD first and then beside `/proc/self/exe` (matching how `main.cpp` finds `lua/ui/init.lua`) so `Ctrl+Shift+C` works from any working directory.
   - Add `c` (change: `cc` / Visual `c`) and `:q` (close window / quit when clean) to `lua/ui/keymap_modal.lua`.
2. **Tree-sitter Integration (`CMakeLists.txt`, `daemon/syntax.hpp|cpp`):**
   - Fetch pinned `tree-sitter` C runtime + pinned C grammars for **C/C++**, **Lua**, **JSON**, **Markdown**, and **Bash** (pure C sources compiled cleanly with `clang`—no Rust/node build step needed!).
   - Detect language by file extension (`*.c|h|cc|cpp|hpp`, `*.lua`, `*.json`, `*.md`, `*.sh`).
   - Maintain a `TSTree*` per open buffer in `side2d`, updated incrementally (`ts_tree_edit` + `ts_tree_parse`) on `BufferEdit`, `BufferUndo`, `BufferRedo`, and `BufferOpen`.
   - Add additive protocol RPCs:
     - `BufferHighlightsRead { buffer_id, start_line, line_count }` → `BufferHighlights { buffer_id, buffer_rev, spans: [{ start_byte, end_byte, kind }] }` (token kinds: `Keyword`, `Type`, `Function`, `String`, `Comment`, `Number`, `Operator`, `Property`, `Constant`).
     - `BufferAstMove { buffer_id, cursor_byte, op }` (`NextDef`, `PrevDef`, `ParentNode`, `NextSibling`, `PrevSibling`) → `BufferOffset` / range.
3. **Editor Syntax Rendering & Structural Motions (`client/panes.cpp`, `lua/ui/keymap_modal.lua`):**
   - Render syntax-colored token runs in `Panes::editor` (preserving HarfBuzz alignment, tab expansion, selection background, and cursor visibility) with a cohesive dark theme palette matching SIDE2's slate/mint aesthetic.
   - Bind `]f` / `[f` (next/prev function or definition) in `lua/ui/keymap_modal.lua` via `side2.editor.ast_move(...)`.

**M1 Exit Gate:**
1. Automated daemon test (`syntax`) verifying C++ and Lua buffers emit expected `Keyword`/`Function`/`String`/`Comment` spans, update incrementally across edits + undo/redo, and navigate definitions via `BufferAstMove`.
2. GPU test (`syntax_render`) verifying highlighted C++ buffer renders cleanly on Wayland/X11 and `]f`/`[f` + `cc` work in modal mode.
3. All 13 prior tests pass. Commit M1 on `feat/phase3b-editor-mcp` and update `delegate/astra4-progress.md`.

---

## Milestone M2 — Fast Fuzzy File, Ripgrep & Symbol Picker

**Goal:** Deliver an instant floating fuzzy picker for files, live grep, symbols, open buffers, and running terminal sessions.

**Implementation:**
1. **Daemon Workspace Index & Search RPCs (`daemon/search.hpp|cpp`, `shared/protocol.hpp`):**
   - Add additive RPCs:
     - `WorkspaceSearch { root_dir, mode = Files | Grep | Symbols | Buffers | Sessions, query, max_results }` → `WorkspaceSearchResult { items: [{ label, detail, path, line, col, session_id, buffer_id, score }] }`.
   - `Files`: fast directory walk skipping `.git`, `.tools`, `build`, `node_modules` (and honoring `.gitignore` basics), scored with subsequence/prefix/boundary fuzzy matching.
   - `Grep`: invoke `rg --vimgrep --no-heading --smart-case --max-count ...` (with clean bounded output/timeout) or fast C++ fallback if `rg` is absent.
   - `Symbols`: extract function/class/struct/method definitions from open buffers' Tree-sitter trees (plus quick scan of workspace files if requested, bounded).
2. **Floating Fuzzy Picker Pane (`lua/ui/panes/picker.lua`):**
   - Triggered from `lua/ui/init.lua` via `Ctrl+P` (files), `Ctrl+Shift+F` (grep), and `Ctrl+Shift+O` (symbols/buffers/sessions).
   - Renders a centered floating SDF panel (shadow, border, input box, highlighted match list, live result count) over the current workspace.
   - Supports typing to filter, `Up`/`Down`/`Ctrl+N`/`Ctrl+P` to move selection, `Enter` to open/jump (`side2.editor.jump` or `side2.state.terminal`), and `Escape` to dismiss.

**M2 Exit Gate:**
1. Automated daemon test (`search`) verifying fuzzy file ranking, grep line/col accuracy, and Tree-sitter symbol extraction on a temp fixture workspace.
2. GPU test (`fuzzy_picker`) verifying `Ctrl+P` → typing query → `Enter` opens the matched file in the editor, and `Ctrl+Shift+F` jumps to the exact matched line.
3. Commit M2 on `feat/phase3b-editor-mcp` and update `delegate/astra4-progress.md`.

---

## Milestone M3 — Inline Diff / Hunk Review UI & On-Disk Reconciliation

**Goal:** Deliver SIDE2's dual agent-editing UX from `SPEC.md §5`: revision-checked inline diff proposals AND automatic `inotify` reconciliation when an agent edits files directly on disk.

**Implementation:**
1. **Revision-Checked Diff Proposals (`daemon/store.hpp|cpp`, `shared/protocol.hpp`):**
   - Add additive RPCs & pushes:
     - `BufferProposeDiff { buffer_id, base_rev, label, hunks: [{ start_byte, end_byte, replacement_utf8 }] }` → `ProposalCreated { proposal_id, hunks }` (or `RevisionConflict` if `base_rev` mismatches and hunks overlap intervening edits; cleanly rebase non-overlapping hunks if `base_rev` is older or reject with `RevisionConflict` cleanly—document exact rule and test both!).
     - `BufferListProposals { buffer_id }` → `ProposalListing`.
     - `BufferResolveHunk { buffer_id, proposal_id, hunk_index, accept: bool }` → applies hunk via revisioned `BufferEdit` (preserving undo!) or dismisses it, updating remaining hunk offsets atomically.
     - Push `ProposalsUpdated { buffer_id, proposals }`.
2. **On-Disk Filesystem Watcher (`daemon/watcher.hpp|cpp`, Linux `inotify` in `side2d`'s `epoll` loop):**
   - Watch parent directories of open file-backed buffers (`IN_CLOSE_WRITE | IN_MOVED_TO`, ignoring `side2d`'s own atomic saves!).
   - When an open file changes externally on disk:
     - **Clean buffer (`!dirty`):** reload text from disk, advance `buffer_rev`, re-parse Tree-sitter, and push `BufferUpdated`.
     - **Dirty buffer (`dirty`):** preserve Simon's unsaved edits untouched, compute line-level diff hunks between current unsaved buffer and new on-disk content, and publish a reconciliation proposal (`label = "disk-change"`) so Simon can accept or reject each disk hunk inline!
3. **Inline Hunk Rendering & Controls (`client/panes.cpp`, `lua/ui/keymap_modal.lua`):**
   - Render pending proposal hunks inline inside `Panes::editor`: subtle red tint for replaced/deleted lines, subtle green tint for proposed replacement lines, plus a compact hunk header badge (`[proposal: label] a:accept  x:reject`).
   - Expose `side2.editor.proposals()`, `side2.editor.resolve_hunk(pid, idx, accept)` to LuaJIT and bind `]h`/`[h` (next/prev hunk), `<Space>ha` (accept hunk), `<Space>hr` (reject hunk) in Normal mode.

**M3 Exit Gate:**
1. Automated daemon test (`proposals_and_disk`) verifying:
   - Revision-checked proposal accepts hunk #1 and rejects hunk #2 while keeping undo intact; stale conflicting `base_rev` returns `RevisionConflict`.
   - External write to a clean file auto-reloads the buffer cleanly.
   - External write to a dirty file preserves unsaved edits and creates a `"disk-change"` reconciliation proposal whose hunks can be accepted/rejected.
2. GPU test (`inline_diff`) rendering an active inline proposal with red/green hunks and resolving it cleanly on Wayland/X11.
3. Commit M3 on `feat/phase3b-editor-mcp` and update `delegate/astra4-progress.md`.

---

## Milestone M4 — Async LSP Client (`side2d` JSON-RPC over stdio)

**Goal:** Bring real diagnostics, go-to-definition, hover, and completions into SIDE2 without blocking the `epoll` loop.

**Implementation:**
1. **Async LSP Manager (`daemon/lsp.hpp|cpp`):**
   - Spawn language server subprocesses lazily per `(workspace_root, language)` with nonblocking `stdin`/`stdout` pipes registered in `side2d`'s `epoll` loop (framing `Content-Length: N\r\n\r\n<json>`).
   - Configurable server command map (default `cpp` → `clangd`, `lua` → `lua-language-server`, overridable via `--lsp-cmd lang=cmd` or env `SIDE2_LSP_MAP` so tests can wire a deterministic mock LSP cleanly!).
   - Lifecycle: `initialize` → `initialized`, `textDocument/didOpen`, `didChange` (full text sync for v1 simplicity & reliability), `didSave`, `didClose`, graceful `shutdown`/`exit` on daemon stop.
   - Handle:
     - `textDocument/publishDiagnostics` → store per-buffer diagnostics and push `BufferDiagnostics { buffer_id, items: [{ line, col, end_line, end_col, severity, message }] }`.
     - `LspHover { buffer_id, line, col }` → `LspHoverResult { markdown }`.
     - `LspDefinition { buffer_id, line, col }` → `LspLocations { locations: [{ path, line, col }] }`.
     - `LspComplete { buffer_id, line, col }` → `LspCompletions { items: [{ label, detail, insert_text }] }`.
2. **Client LSP UX (`client/panes.cpp`, `lua/ui/`):**
   - Render subtle error/warning underlines in `Panes::editor` + diagnostic count pill in the status bar.
   - Bind `K` (hover card popup), `gd` (go-to-definition via `side2.editor.jump`), and `Ctrl+Space` (completion popup with `Enter` accept / `Esc` dismiss) in LuaJIT.

**M4 Exit Gate:**
1. Ship a tiny deterministic Python mock LSP server (`tests/mock_lsp.py`) and automated CTest (`lsp`) proving diagnostics push, hover, go-to-definition (`gd`), and completion round-trips through `side2d` without stalling the event loop.
2. GPU test (`lsp_ui`) verifying diagnostic underlines + hover popup render cleanly on Wayland/X11.
3. Commit M4 on `feat/phase3b-editor-mcp` and update `delegate/astra4-progress.md`.

---

## Milestone M5 — Daemon LuaJIT VM & Extensible Scriptable MCP Server

**Goal:** Deliver SIDE2's agent-collaboration backbone from `SPEC.md §6`: embed **LuaJIT 2.1** inside `side2d`, expose all six v1 MCP capability families (including the atomic `side2_ask_user` question tool!), and allow Daemon LuaJIT scripts to register live-reloaded custom MCP tools.

**Implementation:**
1. **Daemon LuaJIT VM (`daemon/lua_daemon.hpp|cpp`, `lua/daemon/init.lua`):**
   - Link `luajit` into `side2d` and load `lua/daemon/init.lua` (overridable via `--daemon-lua` / `SIDE2_DAEMON_LUA`).
   - Support hot-reload (`DaemonReload` RPC + `Ctrl+Shift+M` from client) with strict `pcall` error isolation (never crashing `side2d`).
   - Expose daemon scripting APIs:
     - `side2.mcp.register_tool(spec, handler)` / `register_resource(spec, handler)`,
     - `side2.on(event_name, handler)` (`buffer_updated`, `terminal_signal`, `prompt_created`),
     - Safe accessors to buffers, proposals, diagnostics, terminals, and prompts.
2. **MCP Server & `side2ctl mcp` Stdio Bridge (`daemon/mcp.hpp|cpp`, `tools/side2ctl.cpp`):**
   - Implement JSON-RPC 2.0 MCP server (`initialize`, `notifications/initialized`, `tools/list`, `tools/call`, `resources/list`, `resources/read`, and `notifications/tools/list_changed` when Daemon LuaJIT reloads!).
   - Expose via `side2ctl [--socket PATH] mcp`, bridging standard MCP stdio cleanly onto `side2d` over Unix socket so `claude`, `codex`, and `agy` can register `side2ctl mcp` directly in their official `mcp_config.json` / settings!
3. **All Six Built-In v1 MCP Tool Families:**
   1. **Buffer & Selection Editing:** `side2_read_buffer` (returns `{ buffer_id, path, text, slice, buffer_rev, dirty, cursor_byte_offset, selection }`), `side2_propose_edit` (takes `buffer_id`, `base_rev`, `label`, `hunks` → opens inline diff proposal in the editor!).
   2. **Live Workspace Context:** `side2_workspace_context` (active window/focus, open buffers, active file/cursor, current LSP diagnostics, bounded git status summary).
   3. **UI Navigation:** `side2_navigate` (opens/focuses `path:line:col` in Simon's editor and highlights optional span).
   4. **Native Structured Questions (`side2_ask_user`):**
      - Creates a `side2d`-owned pending prompt stamped with `(daemon_id, session_id, prompt_id, prompt_epoch)` and broadcasts `PromptOpened` to attached clients (rendering an interactive desktop overlay card with large option buttons/number keys `1..9` + `Esc` cancel!).
      - Resolves **atomically once** via `PromptAnswer { prompt_id, prompt_epoch, request_id, option_index }`: first valid answer completes the MCP tool call; duplicate `request_id` returns the stored idempotent result; stale `prompt_epoch` or already-resolved prompt returns `already_resolved`; disconnect/cancel fails cleanly without hanging.
   5. **Visual Annotations:** `side2_annotate` (attach/clear gutter badges or inline virtual-text review notes on `(buffer_id, line)`, rendered cleanly in `Panes::editor`).
   6. **Permission-Gated Terminal Inspection:** `side2_terminal_read` (returns recent visible lines, bounded scrollback, and OSC-133 command blocks ONLY when `side2d` is started with `--allow-mcp-terminal-read` or explicit per-session policy; returns structured permission-denied error by default!).
4. **Selection-vs-Disk Agent Edit Benchmark (`tests/mcp_benchmark.py`):**
   - Run the concrete comparison from `SPEC.md §5`: execute the same small targeted function edit both ways (via `side2_read_buffer` + `side2_propose_edit` vs. simulated whole-file disk write + `inotify` reconciliation) and record tool calls, bytes exchanged, and review hunks in `delegate/astra4-progress.md`.

**M5 Exit Gate:**
1. Automated MCP end-to-end test (`mcp_server`) driving `side2ctl mcp` over stdio:
   - `initialize` → `tools/list` verifies all built-in tools + a custom Lua-registered tool from `lua/daemon/init.lua`.
   - Calls `side2_read_buffer`, `side2_propose_edit`, `side2_workspace_context`, `side2_navigate`, `side2_annotate`, and tests `side2_terminal_read` denied-by-default + allowed when enabled.
   - Hot-reloads `lua/daemon/init.lua` with a new tool and verifies `notifications/tools/list_changed` + calling the new tool succeeds.
   - Exercises `side2_ask_user` end-to-end: first answer resolves the pending MCP call, duplicate `request_id` is idempotent, stale `prompt_epoch` returns `already_resolved`, and Escape/cancel resolves cleanly.
2. GPU test (`mcp_ui`) verifying inline annotation note + `side2_ask_user` desktop overlay card render and respond cleanly on Wayland/X11.
3. Run the selection-vs-disk edit comparison script and include its table in `delegate/astra4-progress.md`.
4. All CTest suites pass locally on `steam-machine`. Commit M5 on `feat/phase3b-editor-mcp` and finalize `delegate/astra4-progress.md`.

---

## Stopping & Escalation Rules

1. **Full success:** M1–M5 are committed cleanly on `feat/phase3b-editor-mcp`, every milestone's automated tests + local `steam-machine` GPU checks passed, no Switchyard leases remain held, and `delegate/astra4-progress.md` has the complete review handoff (including the selection-vs-disk comparison table).
2. **Partial completion / blocker stop:** If a later milestone hits an unresolvable blocker (e.g., upstream grammar fetch/build issue or sustained Switchyard unavailability), **stop at the last clean green milestone commit**, release any Switchyard lease, document the exact blocker and smallest unblock step in `delegate/astra4-progress.md`, and hand off cleanly.
3. **Never silently skip verification** or claim a GPU/display check passed if it didn't actually execute on `steam-machine`.
