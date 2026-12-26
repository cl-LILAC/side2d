# SIDE2 — Dogfooding Plan (Spaces, Tabs, Lua GUI Toolkit & Multi-Host Daemon)

*Created 2026-12-09 after completing Phases 0–3 and verifying `side2-x86_64.AppImage` on desktop + laptop.*
*Status (2026-12-10): **Stages 1, 2, and 3 COMPLETE and verified (29/29 CTest green across headless + Wayland + X11 GPU gates).***

This plan bridges SIDE2 from a fast, verified bare-bones prototype into a **daily-driver `herdr`-inspired IDE** you can dogfood immediately on your laptop and desktop—before starting Phase 4 (Android companion).

---

## Design North Stars

1. **Daemon owns all durable state (`side2d`).** Spaces, Tabs, split trees, active selections, open/unsaved buffers, terminal PTYs, labels, and harness resume metadata all live in `side2d`'s durable journal. If the GUI crashes, reloads, or rebuilds, **nothing is lost**.
2. **Rare C++ restarts, maximal Lua composability.** Expose clean, general native primitives (multi-instance terminal/editor views, full pointer/drag/clipboard/cursor/timer events, Lua-owned commands & keymaps, auto-reload on save) so almost all UI chrome, workflows, templates, and custom panes are live-hackable in LuaJIT.
3. **Herdr-style Spaces + Tabs + Remote Hosts.** A **Space** is project-anchored (`name`, default `cwd`, optional host/repo, `labels`, extensible Lua metadata) and holds **Tabs**; each Tab holds either a single view (terminal, editor, custom Lua pane) or a **split tree** (e.g. `[editor | terminal]`). One SIDE2 GUI connects simultaneously to local `side2d` and remote `side2d` hosts over `ssh <host> side2ctl connect`.
4. **Layered live-hacking config.** Explicit `--ui`/`SIDE2_UI` or running inside a `side2` repo checkout edits repo `lua/` directly; running the AppImage anywhere else cleanly layers `~/.config/side2/` user overrides (themes, templates, keymaps, hosts, custom panes) on top of bundled defaults.
5. **ToS-clean crash auto-resume.** Track official `claude`/`codex`/`agy` session/conversation IDs via documented hooks, MCP (`side2_register_session`), or an agent skill so `side2d` can resume conversations via official CLI flags after a daemon crash or reboot.

---

## Current Codebase Constraints to Lift First

Before adding new chrome, three concrete Phase 1–3 simplifications in `client/` and `daemon/` need to be generalized:

| Current constraint | File(s) | Upgrade in this plan |
| --- | --- | --- |
| `Workspace` holds only **1** `screen` and **1** `buffer` | `client/workspace.hpp\|cpp`, `client/panes.cpp` | Multi-instance maps (`terminals[host, sid]`, `buffers[host, bid]`) + per-view scroll/selection state (`ViewId`), so splits & Mission Control render N live terminals/editors simultaneously. |
| Global shortcuts (`Ctrl+Tab`, `Alt+H/L`, `Ctrl+P`, `Ctrl+Shift+N/C/F/O`) are hardcoded in C++ | `client/main.cpp` | Move bindings into a Lua-owned command & keymap registry (`side2.commands`, `side2.keys`), leaving only an emergency failsafe reload chord (`Ctrl+Shift+R`) in C++. |
| `side2d` only stores an opaque `layout_blob` string | `daemon/store.hpp\|cpp`, `shared/protocol.hpp` | Add first-class journaled **Spaces**, **Tabs**, **Split Trees**, **Labels**, and **Resume Metadata** in `side2d` (keeping extensible JSON/key-value metadata for Lua). |

---

## Stage 1 — Multi-View Engine, First-Class Spaces/Tabs in `side2d`, Lua Primitives & Daily Table Stakes

**Goal:** Lift the single-view client limit, make Spaces/Tabs durable in `side2d`, expose the full Lua GUI primitive set, and add clipboard/selection/zoom/auto-reload so SIDE2 is immediately comfortable to type and hack in.

### 1.1 First-Class Spaces, Tabs & Labels in `side2d` (`shared/protocol.hpp`, `daemon/store.*`, `daemon/server.cpp`)
- Append additive v1 opcodes to `side2::Message` for durable workspace structure (persisted in `side2d`'s state journal/atomic state file so daemon restarts preserve every Space and Tab):
  - `Space { space_id, name, cwd, active_tab_id, labels: map<string,string>, meta_json }`
  - `Tab { tab_id, space_id, title, pinned, layout_node, labels: map<string,string>, meta_json }`
  - `SplitNode` (recursive or flat indexed tree): `Leaf { kind = Terminal | Editor | CustomPane, session_id, buffer_id, pane_name, keep_spec }` or `Split { vertical: bool, ratio: float, first, second }`.
  - `KeepSpec { enabled: bool, template_name, cwd, argv, harness, external_session_id }` (used in Stage 3 for daemon-restart recovery & agent auto-resume).
  - RPCs + broadcasts:
    - `SpaceCreate`, `SpaceUpdate` (rename, cwd, labels, meta), `SpaceDelete`, `SpaceList`, `SpaceSelect`
    - `TabCreate`, `TabUpdate` (title, pinned, split tree, labels, meta), `TabReorder`, `TabClose`, `TabSelect`
    - Broadcast `WorkspaceStateUpdated` on changes; include initial `spaces` + `tabs` + `active_space_id` in `Welcome`.
- Track per-terminal live status in `TerminalSummary` / pushes:
  - `running` / `exited (code)` / `attention` (triggered by OSC-9 / BEL, cleared when focused) / `unread` (new output while tab/space not focused, cleared on focus).

### 1.2 Multi-Instance Native Views in `side2` (`client/workspace.*`, `client/panes.*`, `client/lua/ui.cpp`)
- Replace single `ws.screen` / `ws.buffer` with keyed caches (`std::map<SessionId, TerminalView>` and `std::map<BufferId, BufferView>`, later prefixed by `HostId` in Stage 3):
  - Subscribe (`TerminalAttach`) to all visible/active terminals; automatically detach or throttle hidden tabs if needed while preserving unread/attention pushes.
  - Per-view state: independent scroll offset, text selection anchor/extent, and editor viewport `(top, left)`.
- Update Lua draw API to embed any number of native views per frame:
  - `side2.draw.terminal(host_id, session_id, x, y, w, h, opts?)` (backwards-compatible 5-arg overload defaulting to local host)
  - `side2.draw.editor(host_id, buffer_id, x, y, w, h, opts?)`

### 1.3 Complete Native Lua Primitives (`client/main.cpp`, `client/lua/ui.cpp`, `lua/ui/toolkit.lua`)
- **Full pointer & OS UX primitives exposed to Lua:**
  - Mouse down/move/up/drag/double-click/triple-click/right-click (button + modifiers + coordinates) routed cleanly through hit targets and active drag capture (`side2.ui.capture(id)`).
  - OS cursor shapes (`side2.ui.set_cursor("default" | "pointer" | "text" | "ew-resize" | "ns-resize")`) via `SDL_CreateSystemCursor`.
  - Native clipboard (`side2.clipboard.get()`, `side2.clipboard.set(str)` via `SDL_GetClipboardText` / `SDL_SetClipboardText`, plus OSC 52 write support from `libghostty-vt`!).
  - Lightweight timers (`side2.ui.after(ms, fn)`) without breaking 0-CPU idle sleep when no timer or animation is active.
- **Lua-owned command & keybinding registry (`lua/ui/commands.lua`):**
  - `side2.commands.register(id, { title, category, shortcut, run })`
  - `side2.keys.bind(chord, command_id_or_fn, { when = "global" | "editor" | "terminal" | ... })`
  - Move all existing hardcoded C++ shortcuts (`Ctrl+Tab`, `Alt+H/L`, `Ctrl+Shift+N/C/F/O`, `Ctrl+P`, etc.) into Lua defaults, keeping only an emergency `Ctrl+Shift+R` failsafe in C++ if Lua fails to load.
- **Auto-reload on save (`inotify` on `lua/ui/` & `shaders/` in `client/`):**
  - Watch loaded Lua UI files and active shader files; debounce ~50 ms and trigger safe reload automatically on save (retaining last valid module/shader + inline error banner on syntax error; toggleable in config).
- **Config layering (`client/main.cpp`, `lua/ui/runtime.lua`):**
  - Resolution order: `--ui` / `SIDE2_UI` → repo CWD `./lua/ui/init.lua` → bundled defaults + automatic optional overlay of `~/.config/side2/init.lua` (which receives the built-in config/API table so users override only what they want).

### 1.4 Daily-Driver Table Stakes (`client/panes.cpp`, `client/main.cpp`)
- **Clipboard & mouse selection:**
  - Terminal: mouse drag cell selection, double-click word / triple-click line, `Ctrl+Shift+C` copy (reassign CRT toggle to e.g. `Ctrl+Alt+C` or command palette so terminal copy follows Linux muscle memory!), `Ctrl+Shift+V` paste (bracketed-paste aware via `libghostty-vt` mode!).
  - Editor: click-to-place cursor, mouse drag selection, double-click word, copy/paste (`y`/`p` + system clipboard sync option, `Ctrl+Shift+C/V`).
- **Live font-size zoom:** `Ctrl+=` / `Ctrl+-` / `Ctrl+0` adjusting base font pixel size smoothly (re-creating `Font` atlas and resizing PTYs automatically).
- **Subtle scrollbars:** Drawn cleanly for both terminal scrollback and long editor buffers (draggable thumb via hit capture).

**Stage 1 Acceptance Gate:**
- Automated daemon test verifying Space/Tab/SplitTree CRUD + reorder + labels + `SIGKILL` daemon restart recovery.
- Automated + live desktop test: two live terminals side-by-side in one split Tab, copy/paste in terminal and editor, font zoom, Lua command/keybinding live edit auto-reloading on save without touching C++.

---

## Stage 2 — Herdr-Style Visual Shell, Lua Widget Toolkit, Templates, Explorer & Mission Control

**Goal:** Make SIDE2 look, feel, and flow like a cohesive, super-fast personal IDE + agent cockpit—entirely composed in Lua on top of Stage 1's primitives.

### 2.1 Reusable Lua Layout & Widget Toolkit (`lua/ui/toolkit.lua`)
Build a small, clean, well-documented pure-Lua toolkit over `side2.draw` + `side2.ui` so custom panes stay concise:
- `ui.row(rect, items)` / `ui.col(rect, items)` (fixed px + flex weights + gap + padding)
- `ui.splitter(id, rect, vertical, ratio)` (draggable divider with `ew-resize`/`ns-resize` cursor + persisted ratio update)
- `ui.scroll_area(id, state, rect, content_h, draw_fn)` (clipped wheel + draggable scrollbar)
- `ui.text_input(id, state, rect, opts)` (reusable single-line text input with cursor, selection, paste, submit/cancel—shared by Command Palette, New Space modal, Rename Tab, Save As, and Picker)
- `ui.context_menu(id, items)` (right-click menus on Spaces and Tabs: Rename, Duplicate, Split Right/Down, Pin, Close, Copy CWD)

### 2.2 Spaces Sidebar + Top Tab Bar (`lua/ui/panes/sidebar.lua`, `lua/ui/panes/tabbar.lua`)
- **Collapsible Left Spaces Rail** (toggle via `Ctrl+B` or command palette):
  - Grouped by host (`Local`, plus remote hosts in Stage 3) with host connection dot.
  - Each Space shows name, short `cwd`/repo hint, live status badges (running count, attention bell/orange dot, unread output dot, exited badge), and active indicator.
  - `+ New Space` button (prompts for name + directory with fuzzy path completion).
  - Quick switch hotkeys (`Alt+1..9` or `Ctrl+1..9`, configurable in Lua).
- **Top Tab Bar (per active Space):**
  - Shows Tabs in the active Space with icon/kind indicator (terminal / agent template / editor / split), live status dot, close `×`, drag-to-reorder, and `+` New Tab menu.
  - Split controls on any Tab: Split Right (`Ctrl+\`), Split Down (`Ctrl+-` or configurable), Close Pane, Zoom Pane toggle (`Ctrl+Shift+Z` temporarily maximizes one split leaf!).

### 2.3 New-Tab Templates (`lua/ui/templates.lua` + `~/.config/side2/templates.lua`)
- Built-in Lua template definitions (user-extensible live!):
  - `shell` (default `$SHELL` in Space `cwd`)
  - `claude` (`claude` in Space `cwd`, `harness = "claude"`)
  - `codex` (`codex` in Space `cwd`, `harness = "codex"`)
  - `agy` (`agy` in Space `cwd`, `harness = "agy"`)
  - `editor` (scratch or fuzzy-pick file in Space `cwd`)
  - `dev-split` (example split Tab: `[editor | shell]` in Space `cwd`)
- Pressing `Ctrl+T` opens a crisp template picker (or instant default tab) anchored to the active Space's `cwd` and host.

### 2.4 Command Palette, File-Tree Sidebar & Mission-Control Overview
- **Command Palette (`Ctrl+Shift+P`, `lua/ui/panes/palette.lua`):** Fuzzy search over every command registered in `side2.commands`, showing category + active keybinding + instant execution.
- **Toggleable Space File Tree (`lua/ui/panes/explorer.lua`):** Anchored to the active Space's `cwd` (respecting `.gitignore`/skipping `.git`, `build`, `.tools`), collapsible folders, click/Enter opens file in the active Space's editor pane, refreshes cleanly.
- **Mission-Control Overview (`Ctrl+Shift+Space` or `Alt+O`, `lua/ui/panes/overview.lua`):**
  - Live grid of cards for all active terminals/agents across the current Space (or all Spaces), showing Space badge, Tab title, live tail lines (read straight from hydrated `ws.screen` with zero extra IPC!), attention/exit status, and 1-click jump straight to that Space & Tab.

**Stage 2 Acceptance Gate:**
- Live dogfooding run on Wayland + X11 (and AppImage on Bazzite): create 2 Spaces with distinct `cwd`s, launch Shell + agent + Editor tabs and a split Tab, drag split divider, reorder tabs, open a file from the File Tree, jump via Command Palette, toggle Mission Control overview, kill/reopen `side2` GUI and confirm every Space, Tab, split ratio, unsaved buffer, and running PTY restores intact.

---

## Stage 3 — Multi-Host SSH Bridge (`side2ctl connect`), CLI Parity & Harness Auto-Resume

**Goal:** Connect one SIDE2 desktop GUI on your laptop to your entire home fleet (`steam-machine`, `chungus2`, `inspiron`, etc.) just like `herdr`, expand `side2ctl`, and add ToS-clean conversation auto-resume after crashes/reboots.

### 3.1 Multi-Daemon Client & SSH Stdio Bridge (`tools/side2ctl.cpp`, `client/workspace.*`)
- **`side2ctl connect` (`tools/side2ctl.cpp`):**
  - Bridges `stdin`/`stdout` binary frames directly onto the local `side2d` Unix socket (mirroring `hc connect`—zero open TCP ports, zero custom TLS/firewall setup, works over LAN and Tailscale immediately via SSH keys!).
- **Multi-Host Connection Manager in `side2` (`client/hosts.*`):**
  - Manage a table of `HostConnection`s (`local` over Unix socket + N remote hosts spawned via `ssh -o BatchMode=yes -o ServerAliveInterval=10 -o ServerAliveCountMax=3 <target> side2ctl connect`).
  - Configured via `~/.config/side2/hosts.lua` (plus `side2: Add Remote Host` command in UI):
    ```lua
    return {
      { id = "steam-machine", ssh = "swatson@steam-machine", auto_connect = true },
      { id = "chungus2",      ssh = "swatson@chungus2",      auto_connect = true },
    }
    ```
  - **Sleep/wake resilience:** Each remote connection runs independently with nonblocking I/O and bounded exponential-backoff auto-reconnect (`1s → 2s → 5s → 15s`, plus instant retry click in sidebar). A disconnected remote host shows a dimmed/reconnecting dot in the sidebar and **never** blocks local Spaces or other healthy hosts!
  - Scope all UI IDs by `(host_id, space_id/tab_id/session_id/buffer_id)` cleanly (honoring `SPEC.md §2`'s multi-daemon-ready addressing).

### 3.2 `side2ctl` CLI Parity (`tools/side2ctl.cpp`)
Make `side2ctl` a genuinely ergonomic terminal companion (usable both by Simon and by shell scripts/agents):
- `side2ctl connect` — raw binary frame bridge over stdio (for SSH tunneling)
- `side2ctl space ls | new <name> [--cwd DIR] | rm <id>`
- `side2ctl tab ls [--space ID] | new [--space ID] [--title T] [--cmd ...]`
- `side2ctl run [--space ID] [--cwd DIR] [--label k=v] [--keep] [--bg] <cmd...>`
- `side2ctl read <session_id> [--lines N]` — print current screen + recent scrollback as plain text
- `side2ctl send <session_id> <text>` / `side2ctl interrupt <session_id>`
- `side2ctl register-session <session_id> --harness <claude|codex|agy> --external-id <id>` — CLI helper for hooks/skills!

### 3.3 Harness Session-ID Auto-Resume (`daemon/store.*`, `daemon/mcp.cpp`, optional SilverBullet skill)
Keep 100% strictly within official documented CLI & hook boundaries:
1. **Verify exact official resume CLI flags** on `steam-machine` / laptop before wiring defaults:
   - `claude --resume <session_id>`
   - `codex resume <session_id>`
   - `agy` (check `agy --help` for official resume/conversation flag)
2. **Three clean ways a Tab records its `{ harness, external_session_id }` on `side2d`:**
   - **Built-in MCP tool `side2_register_session`:** Agents connected to `side2ctl mcp` (instructed via a short optional SilverBullet skill) can register their own session/conversation ID against `SIDE2_SESSION_ID`.
   - **Official `SessionStart` hook shim (`side2ctl register-session`):** When Simon opts in to wiring official `SessionStart` hooks in `claude` / `codex` / `agy`, the hook reads the official `session_id` / `conversationId` from `stdin` JSON and calls `side2ctl register-session "$SIDE2_SESSION_ID" --harness ... --external-id ...` (100% passive, fail-open, zero credential access).
   - **Manual label/UI action:** Right-click Tab → "Set Resume Command / Session ID".
3. **Recovery behavior on `side2d` restart / reboot:**
   - Because `side2d` persists every Space + Tab + `KeepSpec { enabled, harness, external_session_id, cwd, argv }` in its state journal:
     - When `side2d` boots after a crash or reboot, persisted Spaces and Tabs reappear in the sidebar/tab bar marked as **Recoverable** (showing a clean 1-click **"Resume `claude` session `…`"** banner or automatically respawning when `keep = true`!).
     - Default to **explicit 1-click Resume banner** for agent harnesses (safe—never accidentally fires off unwanted agent turns on boot!) and optional auto-respawn for plain shells.

**Stage 3 Acceptance Gate:**
- Automated test: spawn two independent `side2d` instances (simulating local + remote via `side2ctl connect` over pipe/loopback), attach one `side2` GUI to both, verify Spaces from both hosts appear in the sidebar, kill remote bridge process and confirm local Spaces remain responsive and remote reconnects automatically when restored.
- Automated test: register `{ harness = "claude", external_session_id = "test-123" }` via `side2_register_session` MCP tool + `side2ctl register-session`, `SIGKILL` and restart `side2d`, verify Space/Tab + resume metadata recover intact and trigger the expected official resume command cleanly.

---

## Working Workflow for Your Laptop

1. **Pull latest `main`:** `git pull origin main` (brings down `DOGFOOD_PLAN.md`, `packaging/appimage/Containerfile`, and `tools/build-appimage.sh`).
2. **Fast AppImage rebuilds:** `tools/build-appimage.sh` now builds/reuses a cached `localhost/side2-appimage-builder:fc41` Podman image + incremental `build-appimage/` directory, so rebuilding the AppImage after C++ changes skips `dnf install` and Ghostty recompilation.
3. **Iterate stage-by-stage with your local agent:** Start with **Stage 1** (1.1 → 1.2 → 1.3 → 1.4), verify all existing 24 CTest suites + new Stage 1 tests stay green, then dogfood Stage 1 right away while building Stage 2 and Stage 3!
