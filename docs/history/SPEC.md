# SIDE2 — Simon's Integrated Develop Environment 2

*Specification v1.0 — 2026-12-09 (evolved from `IN_PROGRESS_SPEC.md`).*

SIDE2 is a personal, native, live-hackable IDE for editing code, operating terminals, and collaborating with terminal-native AI coding agents (`claude`, `codex`, `agy`). It is built independently from scratch for Simon's home workflows (the proprietary work IDE that inspired it remains strictly on the work laptop).

---

## 1. Vision & Core Principles

1. **Native speed, zero sluggishness.** Typing, scrolling, terminal output, and custom UI rendering should feel instantaneous (targeting 120–240 Hz frame pacing when active, ~0% CPU/GPU when idle).
2. **Hackable at every layer, while running.** SIDE2 must support all three scales of live development:
   | Live-dev scale | Desired experience |
   | --- | --- |
   | **Command & keymap changes** | Write or edit a Lua command/binding and use it immediately in the live session (e.g., jump to a `file:line` referenced in terminal output). |
   | **Pane, overlay, MCP, & shader changes** | Revise a custom Lua pane, terminal overlay, MCP tool, or GLSL shader and watch it reload in place without dropping sessions or pane state. |
   | **Native C++ core rebuilds** | Edit `side2` renderer/UI code, rebuild from a terminal *inside* SIDE2, reopen the desktop client, and immediately resume with every running agent, unsaved buffer, cursor position, and window layout intact. |
3. **Native harnesses, ToS-clean integration.** Agents continue to run unmodified in their official CLIs inside ordinary PTYs. SIDE2 integrates exclusively through **official documented lifecycle hooks, MCP, and standard terminal signals (OSC/BEL)**—never private provider APIs, OAuth token extraction, or traffic interception.
4. **Expressive GPU-backed UI ("juice").** Custom Vulkan rendering exposes first-class hot-reloadable fragment/post-process shaders (CRT scanlines/curvature, phosphor persistence, cursor effects, custom pane shaders) directly to scripts.
5. **Phone-native companion.** A dedicated Kotlin/Compose Android app surfaces urgent agent prompts as large, stale-safe tap targets with haptics, with the full live terminal one tap away.

### North-Star Acceptance Test (Vertical Slice Gate)
From a terminal pane inside SIDE2, while an agent harness is waiting on a prompt and an editor buffer contains unsaved edits at a known cursor position:
1. Edit native C++ desktop client code and rebuild `side2`.
2. Close and reopen the rebuilt `side2` desktop client.
3. Confirm the waiting agent prompt is still live and answerable, the unsaved buffer contents and cursor position are intact, and typing resumes seamlessly.

---

## 2. Process & State Architecture

SIDE2 separates **durable session/workspace state** from **GPU presentation** so the desktop client can crash, restart, or be rebuilt without interrupting work—and so multiple desktop windows and the Android companion share one source of truth.

```text
┌─────────────────────────────────────────────────────────────────────────┐
│ side2d (Headless C++20 Daemon)                                          │
│                                                                         │
│  • PTY Manager (forkpty/epoll) + libghostty-vt instances (grid/scroll)  │
│  • Buffer Engine (piece table/rope, revisions, undo, crash journal)     │
│  • Workspace & Layout Snapshots + Filesystem Watcher                    │
│  • Tree-sitter & LSP Manager                                            │
│  • Daemon LuaJIT VM (scriptable MCP tools, hook routers, card builders) │
│  • MCP Server (stdio / Unix socket / HTTP)                              │
│  • Hook Ingress (Unix socket ← side2-hook)                              │
│  • Phone API Server (WebSocket + JSON over LAN / Tailscale)             │
└───────▲─────────────────────────▲──────────────────────────▲────────────┘
        │ Local Unix Socket       │ Unix Socket              │ LAN/Tailscale WS
        │ (binary RPC + diffs)    │ (hook event JSON)        │ (paired auth)
┌───────┴───────────────────┐ ┌───┴──────────────┐ ┌────────┴──────────────┐
│ side2 (Desktop C++20 GUI) │ │ side2-hook (CLI) │ │ side2-android         │
│ • Multi-OS-window (SDL3)  │ │ Invoked by       │ │ (Kotlin / Compose)    │
│ • Single Vulkan VkDevice  │ │ official claude/ │ │ • Agent Inbox & Cards │
│ • FreeType/HarfBuzz atlas │ │ codex/agy hooks  │ │ • Haptics & Keybar    │
│ • Hot-reload GLSL shaders │ │ • Tags session   │ │ • 1-tap Live Terminal │
│ • UI LuaJIT VM (panes,    │ │   via env var    │ └───────────────────────┘
│   overlays, keymaps)      │ └──────────────────┘
└───────────────────────────┘
```

### Process Ownership Rules
- **`side2d` owns all durable live state:** PTYs, `libghostty-vt` terminal state, open text buffers (including unsaved edits and monotonic `buffer_rev`), active agent prompt records (`prompt_id`, `prompt_epoch`), workspace layout snapshots, LSP clients, and the Daemon LuaJIT VM.
- **`side2` owns GPU & interactive UI state:** OS windows, Vulkan swapchains, glyph/texture atlases, shader pipelines, transient animations, and the UI LuaJIT VM. Reconnecting to `side2d` hydrates open windows, terminal grids, and buffers immediately without replaying raw PTY byte streams.
- **Local-first, multi-daemon-ready addressing:** Every addressable object carries a canonical daemon scope—e.g. `(daemon_id, session_id)`, `(daemon_id, buffer_id)`, `(daemon_id, prompt_id)`. Version 1 runs against a local `side2d` over Unix domain socket, while preserving clean addressing so desktop and Android clients can later attach to remote `side2d` instances across the Linux fleet over Tailscale/SSH.

---

## 3. Terminal Architecture

### Emulation Boundary (`libghostty-vt` v1.4.0)
- **`libghostty-vt`** (pinned to Ghostty `v1.4.0`, commit `83fb95624b0439ee660c2679b43b38c8b63769cd`, Zig `0.17.0`, linked statically via `ghostty-vt-static` and `<ghostty/vt.h>`) handles VT escape sequence parsing, screen grids, attributes, cursor, terminal modes, scrollback, and key encoding (`ghostty_key_encoder_*` synced to terminal modes) inside `side2d`.
- **SIDE2 owns everything around VT state:** PTY creation/resizing/signals, process lifecycle, Vulkan cell rendering, scriptable overlays, MCP exposure, and phone streaming.
- **Generation-tracked damage & reconnect:** `side2d` captures `ghostty_render_state_update` once per daemon generation, iterates changed rows (`ghostty_render_state_row_iterator_next_dirty`), clears damage (`ghostty_render_state_clean`), and retains recent deltas. Fast clients receive compact row diffs rendered via instanced Vulkan draw calls without invoking Lua per cell; slow or reconnecting clients automatically receive a full snapshot.
- **Native terminal signal callbacks:** `libghostty-vt` v1.4.0 natively surfaces **OSC 133** (`GHOSTTY_TERMINAL_OPT_SEMANTIC_PROMPT`, with kind + optional exit status), **OSC 9** (`GHOSTTY_TERMINAL_OPT_DESKTOP_NOTIFICATION`), and **standalone BEL** (`GHOSTTY_TERMINAL_OPT_BELL`, excluding BEL OSC terminators)—so no parallel OSC byte scanner is needed for these signals. `side2d` builds a bounded, history-scoped command-block index from OSC-133 callbacks, tolerating missing/repeated shell markers and treating all terminal signals as untrusted display data.

### Deeply Scriptable Overlays
While native C++ handles high-throughput cell rendering, UI LuaJIT scripts can inspect terminal semantics to draw custom interactive layers anchored to terminal coordinates:
- Query visible lines, bounded scrollback slices, cursor position, and **OSC-133 shell integration blocks** (prompt, command, output regions, exit status).
- Draw anchored overlays (clickable `file:line` jump links, command-block dividers, collapse/expand toggles, diff/status badges, custom buttons) and bind mouse/keyboard hit targets.
- Example: a **session timeline pane** draws activity marks for every running session, handles clicks to switch focus, and embeds a live `ctx:terminal(session_id, rect)` below—reloading the timeline script leaves every running terminal untouched.

### Multi-Client Terminal Sizing Policy
Because desktop and phone screens have radically different column counts, terminal sessions support explicit sizing policies (configurable per session or via Lua):
- **Desktop-primary (default):** The desktop pane controls PTY `(cols, rows)`; the phone renders with crisp reflow/panning or horizontal scroll without scrambling desktop TUIs.
- **Follow-active / Phone-fit (opt-in):** Allows the phone (or a dedicated mobile session) to resize the PTY cleanly when no desktop viewport is actively displaying it.

---

## 4. Programmable GUI & Vulkan Renderer

### Core Tech Stack (C++20)
- **Windowing & Multi-OS-Window:** `SDL3` (Wayland + X11 native multi-window, high-DPI, IME, clipboard, keyboard/pointer events).
- **Vulkan Loading & Memory:** `volk` + `VulkanMemoryAllocator (VMA)`.
- **Text Shaping & Glyph Atlas:** `FreeType` + `HarfBuzz` (subpixel/LCD or grayscale packed atlas, programming ligatures, fallback fonts, color emoji).
- **Live Shader Compilation:** `shaderc` (`libshaderc`) to compile GLSL → SPIR-V on the fly when shaders are edited.
- **Optional Vector Assets:** On-demand SVG rasterization into the texture atlas (e.g., `LunaSVG` or `ThorVG`) if custom icons outgrow SDF primitives—never replacing the custom Vulkan command buffer.
- **Future Portability:** Keep Vulkan backend calls behind a compact internal `GfxBackend` interface so a macOS/Metal backend (or MoltenVK) remains tractable later.

### Multi-OS-Window Architecture (Day One)
- One `side2` desktop process creates a single `VkDevice`, shared descriptor pools, shared glyph/icon atlas, and shared UI LuaJIT state, driving **N independent OS windows** (each with its own `VkSurfaceKHR` and swapchain).
- Users can tear off editors, terminals, or agent dashboards into separate OS windows across monitors or Linux WM tiles with zero VRAM duplication and instant cross-window state sharing.

### Vulkan 2D Primitives & First-Class Shader "Juice"
1. **Batched SDF 2D & Instanced Text Pipeline:** Rounded rectangles (per-corner radii), borders, linear/radial gradients, soft shadows, lines, arcs, scissor/clip stacks, and instanced glyph/terminal-cell runs rendered in minimal draw calls.
2. **Offscreen Pane Targets & Composable Shader Stack:** Any pane (editor, terminal, or custom Lua canvas) or the full window can render to an offscreen `VkImage` and apply one or more hot-reloadable GLSL fragment/post-process passes:
   - Example from LuaJIT: `ctx:push_shader("crt.frag", { curvature = 0.06, scanline_alpha = 0.25, bloom = 0.35, time = now })`.
   - Supports CRT emulation, phosphor persistence (previous-frame history texture), glow/bloom, animated shader backgrounds, and smooth cursor trails.
3. **Dirty-Driven Idle Behavior:** When no input, PTY damage, buffer update, or active shader animation requires a frame, the renderer sleeps completely (~0% GPU/CPU usage). Shaders that need continuous time (`ctx:request_animation_frame()`) opt in per pane.

### UI Scripting Model (UI LuaJIT)
- **Runtime:** LuaJIT 2.1 embedded directly in `side2`.
- **Stateful Panes + Immediate Draw/Layout Pass:**
  - Each pane module defines lifecycle hooks (`init()`, `on_event(state, ev)`, `draw(state, ctx, rect)`).
  - Reloading a pane script hot-swaps its functions while **preserving its `state` table** (with an optional `on_reload(state)` migration hook).
  - Inside `draw(state, ctx, rect)`, scripts use immediate-mode layout helpers, direct draw calls, clipping, hit-target registration, shader pushes, and native view embedding (`ctx:terminal(session_id, rect)`, `ctx:editor(buffer_id, rect)`).
- **Fault Isolation:** Lua errors inside a custom pane or shader compile errors are caught, rendered cleanly in an inline error banner/fallback view (with the last good shader preserved), and never crash `side2` or `side2d`.

---

## 5. Custom Modal Text Editor & Agent Editing

### Core Buffer Engine (in `side2d`)
- **Data Structure:** Piece table or rope with line/UTF-8 indexing, undo/redo tree, and a monotonic `buffer_rev` incremented on every edit.
- **Crash & Rebuild Durability:** Every unsaved buffer maintains a fast append-only recovery journal on disk, plus live state in `side2d`, guaranteeing zero data loss across GUI rebuilds and daemon restarts.

### v1 Daily-Driver Capabilities
- **Modal Editing (Vim/Helix-style default):** Core motions, operators, selections, registers, and modes implemented as clean commands bound in LuaJIT so keymaps are completely customizable live.
- **Tree-sitter:** Incremental syntax highlighting and structural navigation (functions, blocks, parameters, text objects).
- **LSP Integration:** Managed by `side2d` for diagnostics, go-to-definition, hover, references, and completions.
- **Fast Fuzzy Picker:** Files, live ripgrep search, buffers, symbols, commands, and running agent sessions.
- **Inline Diff / Hunk Review UI:** First-class inline proposed-change hunks with per-hunk accept, reject, edit-in-place, and next/prev hunk navigation.

### Dual Agent Editing Workflows
Agents choose (or Simon directs) whichever workflow fits the task best:

1. **Selection / Buffer-Aware Inline Proposals (via SIDE2 MCP):**
   - Agent calls SIDE2 to read the active selection or buffer slice, receiving `{ text, range, buffer_rev, path, dirty }`.
   - Agent proposes edits tagged with `base_rev = buffer_rev`.
   - `side2d` validates `base_rev` (rebasing non-overlapping edits cleanly or flagging overlapping conflicts) and surfaces an **inline diff proposal** in the editor for Simon to accept, adjust, or reject.
2. **Direct On-Disk Repository Edits (via Native Harness Tools):**
   - For multi-file refactors or repo-wide renames, the agent uses its native file/search tools on disk.
   - `side2d`'s filesystem watcher detects changes immediately, computes clean diffs against open buffers, auto-reloads clean buffers, and opens an inline reconciliation view wherever on-disk edits overlap unsaved local edits.

*Planned validation experiment:* Run the same small edit both ways and compare tool calls, text exchanged, and human review effort.

---

## 6. Scriptable MCP / API Surface (Daemon LuaJIT)

To make SIDE2 maximally hackable for agent collaboration, **`side2d` embeds a Daemon LuaJIT VM** alongside its built-in C++ MCP core:

### Built-In MCP Capabilities (v1)
1. **Buffer & Selection Editing:** Read open buffers/unsaved edits/selections with `buffer_rev`; submit revision-checked inline diff proposals; inspect pending hunks.
2. **Live Workspace Context:** Active window/pane, focused file, cursor/selection, open tabs, LSP diagnostics, symbols, and git status/diff.
3. **UI Navigation & Focus:** Open files, jump to `file:line:col` or symbol, highlight spans, open diff/review views.
4. **Native Structured Questions & Approvals:** Let agents present a structured question or approval prompt that appears simultaneously in a desktop overlay and as a phone card (returning the user's choice cleanly).
5. **Visual Annotations & Custom Panels:** Push gutter markers, inline virtual-text notes, diagnostics overlays, or populate/trigger custom Lua panes.
6. **Gated Terminal Inspection:** Read recent output/OSC-133 command blocks or interact with sibling terminal panes under explicit user-configurable permission policies.

### Dynamic Extensibility
- Daemon LuaJIT scripts can call `side2.mcp.register_tool(spec, handler)`, `side2.mcp.register_resource(...)`, and subscribe to daemon events (`buffer_changed`, `terminal_command_done`, `hook_event`, `phone_connected`).
- Editing a daemon script hot-reloads its tools/handlers live and emits MCP `tools/list_changed` notifications—allowing Simon to invent new agent workflows while sessions stay alive.

---

## 7. ToS-Safe Harness Integration & Native Android Companion

### Strict Provider ToS Boundary
- Agents (`claude`, `codex`, `agy`) run as official user-invoked CLIs inside standard PTYs.
- SIDE2 integrates **only** via:
  1. **Official documented lifecycle hooks** (`side2-hook` configured in each harness's supported config):
     - **Claude Code:** `PermissionRequest`, `Notification` (`permission_prompt`, `idle_prompt`), `PreToolUse` (e.g., `AskUserQuestion`), `Stop`.
     - **Codex CLI:** `hooks.json` (`PermissionRequest`, `Stop`), `config.toml` `notify`, and built-in TUI `OSC 9` / `BEL`.
     - **Antigravity (`agy`):** `hooks.json` (`SessionStart`, `PreToolUse` including `ask_question`, `PostToolUse`, `Stop`) and official MCP.
  2. **Standard terminal signals:** `OSC 9` / `OSC 777` / `BEL` / `OSC 133` for plain shells and any other CLI tools.
  3. **User-owned PTY I/O** and **SIDE2's own MCP server**.
- Explicitly forbidden: private/undocumented provider endpoints, OAuth/session cookie harvesting, or MITM API proxying.

### Session Tagging, Card Tiers & Stale-Tap Protection
- `side2d` injects `SIDE2_SESSION_ID` and `SIDE2_SOCKET` into every spawned PTY environment.
- When an official hook invokes `side2-hook <claude|codex|agy> event` (or `codex notify`), it sends a length-prefixed UTF-8 JSON message (max 64 KiB, ~100 ms local deadline) to `side2d` over a user-owned Unix socket with peer UID verification. Production ingress retains only allowlisted fields (omitting transcripts and arbitrary tool arguments), never waits on the phone, and always returns that event's normal passive/fail-open response if `side2d` is offline.
- **Two explicit card tiers (preserving the zero-misfire invariant):**
  1. **Actionable 1-tap cards:** Require an identifiable pending request with a **single atomic completion path** serialized by `side2d` against `(daemon_id, session_id, prompt_id, prompt_epoch, vt_screen_digest)` and idempotent `request_id`. **SIDE2-owned MCP questions** are the first 1-tap actionable cards (desktop and phone race cleanly against the same pending request; answering on either side immediately resolves it and returns `already_resolved` to any stale tap).
  2. **Informational / attention cards (native harness hooks & terminal alerts):** Native CLIs running in an independent PTY can transition state between a VT digest check and the child consuming synthetic keystrokes, so guarded PTY key injection alone cannot prove zero misfires. Native hook events (`claude`, `codex`, `agy`) and OSC-9/BEL alerts therefore open as rich informational cards with **1-tap jump straight into the live terminal** for direct human input. A native harness adapter only graduates to 1-tap automatic answers after an official correlated reply and desktop-cancellation path is empirically verified.
- **Observed harness contract nuances (Phase 0, 2026-12-09):**
  - **Claude Code (`2.1.340`):** `PermissionRequest` omits `tool_use_id`; `PreToolUse` (`AskUserQuestion`) carries `tool_use_id` and `tool_input.questions`. Manual denials can lack a completion hook, so `side2d` conservatively invalidates cards on desktop input or context loss.
  - **Codex CLI (`0.175.0`):** `request_user_input` blocks for a response, whereas `request_user_input_async` returns `{"accepted": true}` on publication—so `PostToolUse` on the async call must **not** retire a card on the assumption that the human answered.
  - **Antigravity (`1.5.27`):** Public docs vs. the installed local manual disagree on whether `PreToolUse` `"allow"` defers to normal approval policy or auto-grants. Keep passive observers off `agy PreToolUse` until an isolated authorized test verifies normal approval prompts still appear; start with `PostToolUse`, `Stop`, and terminal attention signals.

### Native Android Companion (`side2-android`)
- **Stack:** Kotlin + Jetpack Compose (Android).
- **Transport (v1):** Direct WebSocket + JSON connection to `side2d` over LAN (`watson.lan`) or Tailscale while the app is open, authenticated with a locally paired device token. *(Background wake push via Android foreground service or self-hosted `ntfy`/UnifiedPush is planned as a follow-on phase once card and terminal UX feel great.)*
- **Core Phone UX:**
  - **Agent Inbox:** Prioritized list of active sessions and waiting prompts across agents and plain shells.
  - **Structured Prompt Cards:** Immediate large tap targets (e.g., 3-option questions, Allow/Deny approvals) with haptic confirmation, session/repo badge, and snippet of context.
  - **1-Tap Live Terminal:** Full interactive terminal view backed by `side2d`'s `libghostty-vt` grid, with a phone-ergonomic accessory bar (`Esc`, `Ctrl`, `Alt`, `Tab`, arrow keys, scroll-lock, and user-customizable macro buttons).

---

## 8. Performance & Reliability Targets

| Dimension | Target |
| --- | --- |
| Typing-to-photon latency (local editor/terminal) | < 1 frame (< 8 ms on 120 Hz display) |
| Idle CPU / GPU usage (no active animations or PTY output) | ~0% GPU, < 1% CPU |
| Incremental C++ client rebuild (`side2`) | < 5 seconds |
| Desktop client reconnect + state hydration after rebuild | < 200 ms |
| Lua script / GLSL shader hot-reload | < 50 ms, zero dropped PTYs or lost pane state |
| Stale phone prompt misfire rate | **0** (hard invariant via `prompt_epoch` + `vt_screen_digest`) |
