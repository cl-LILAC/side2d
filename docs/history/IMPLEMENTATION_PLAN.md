# SIDE2 — Phased Implementation Plan

*Companion to [SPEC.md](./SPEC.md) — 2026-12-09.*

This plan sequences SIDE2 as an **end-to-end thin vertical slice first** (proving the daemon/client split, `libghostty-vt`, Vulkan rendering, LuaJIT panes, and the rebuild-and-reattach north-star test early), then layers on shader juice, multi-OS-window, the daily-driver modal editor, scriptable MCP, official agent hooks, and the native Kotlin/Compose Android companion.

---

## 0. Toolchain & Environment Baseline (`steam-machine`)

Observed on `steam-machine` on 2026-12-09:
- **Already installed:** `clang++`, `g++`, `lld`, `make`, `pkg-config`, `vulkan` (1.4.363), `sdl3` (3.4.20), `freetype2` (26.7.20), `harfbuzz` (15.2.0), `luajit` (2.1), `shaderc` (2026.4.1, `glslc`, `glslangValidator`).
- **Packages to install before Phase 0:**
  - `cmake`, `ninja` (fast incremental C++20 builds)
  - `vulkan-headers` (`/usr/include/vulkan/vulkan.h`)
  - `zig` (required by Ghostty's CMake wrapper to build `ghostty-vt-static`; no Zig code written by SIDE2)
  - Optional quality-of-life: `ccache` or `mold` for sub-3-second rebuilds.
- **Fetched/vendored via CMake `FetchContent` (pinned tags/commits):**
  - `ghostty` (`v1.4.0`, commit `83fb95624b0439ee660c2679b43b38c8b63769cd`, `ghostty-vt-static` target for `libghostty-vt`; support `FETCHCONTENT_SOURCE_DIR_GHOSTTY` for offline reuse + `DOWNLOAD_EXTRACT_TIMESTAMP TRUE`)
  - `Vulkan-Headers` (pinned `1.4.x` fallback when `/usr/include/vulkan/vulkan.h` is not installed system-wide) + `volk` + `VulkanMemoryAllocator`
  - `tree-sitter` (core C runtime + initial language grammars: C++, Lua, Kotlin, JSON, Markdown, Bash)
  - Lightweight JSON/WebSocket libs (e.g., `nlohmann/json` or `yyjson` + minimal WebSocket server—selected in Phase 3/4).
- **Portable bootstrap tools in `.tools/` (verified in Phase 0):** CMake `3.31.6`, Ninja `1.12.1`, Zig `0.17.0` (exact pin for Ghostty v1.4.0). If `steam-machine` has < 8 GiB `MemAvailable` and `agent-heavy` defers (exit 75), offload builds to `chungus2` under a Switchyard compute lease.

---

## 1. Proposed Repository Structure

```text
side2/
├── CMakeLists.txt
├── SPEC.md
├── IMPLEMENTATION_PLAN.md
├── shared/                # Wire protocol (daemon ↔ client ↔ hook), IDs, ring buffers, logging
├── daemon/                # side2d: PTYs, libghostty-vt, buffers, Tree-sitter, LSP, MCP, WS API, Daemon LuaJIT
├── client/                # side2: SDL3 multi-window, Vulkan 2D/shader engine, FreeType/HarfBuzz, UI LuaJIT
├── hook/                  # side2-hook: tiny fast binary invoked by official claude/codex/agy hooks
├── lua/
│   ├── ui/                # Built-in panes (terminal, editor, timeline, picker, diff review), modal keymaps
│   └── daemon/            # Built-in MCP extensions, hook normalizers, phone card builders
├── shaders/               # Core SDF/text/cell GLSL shaders + optional juice shaders (crt.frag, cursor.frag)
├── android/               # side2-android: Kotlin + Jetpack Compose companion app (Gradle project)
└── tests/                 # Unit tests (buffer/revisions/epoch guards) + headless daemon/IPC integration tests
```

---

## 2. Phase 0 — Feasibility Spikes *(Completed 2026-12-09)*

1. **Spike 0A — `libghostty-vt` CMake + C++20 Smoke (`spikes/phase0-vt/`): PASSED.**
   - Ghostty `v1.4.0` (`83fb95624b0439ee660c2679b43b38c8b63769cd`) + Zig `0.17.0` built statically (`libghostty-vt.a`, 21.6 MB) under `agent-heavy` on leased `chungus2` (peak 2.73 GiB; clean 128.9 s; C++ incremental recompile/relink/run **0.421 s**).
   - Real `openpty()` smoke passed on both `chungus2` and `steam-machine`: SGR/RGB/palette/UTF-8/wide cells, dirty-row iteration + `ghostty_render_state_clean` + alternate screen restore, scrollback history reads, and native callbacks for OSC 133 (`A/B/C/D;0`), OSC 9, and standalone BEL. Also confirmed `ghostty_key_encoder_*` is exported.
2. **Spike 0B — Official Harness Hooks (`spikes/phase0-hooks/`): DOCUMENTARY CONTRACT COMPLETE + CLAUDE STARTUP VERIFIED.**
   - Verified installed versions: `claude 2.1.340`, `codex-cli 0.175.0`, `agy 1.5.27`.
   - Empirically verified offline `claude --init-only` `Setup` & `SessionStart` hooks propagate `SIDE2_SESSION_ID` in Bubblewrap isolation; verified 5 synthetic logger cases.
   - Identified critical design constraints folded into `SPEC.md §7`: actionable 1-tap cards require an atomic single-resolver path (SIDE2-MCP first; native hooks start informational + 1-tap terminal); Codex async `PostToolUse` marks publication not answer; Claude `PermissionRequest` omits `tool_use_id`; Antigravity `1.5.27` `PreToolUse` `allow` doc conflict must be verified in a separately authorized interactive test before registering a passive observer.
   - **Deferred interactive gate (to Phase 4):** Live interactive capture of permission request, synchronous/async question, desktop answer, Escape/denial, repeated identical prompts, and disconnect across authorized sessions of `claude`, `codex`, and `agy`.

---

## 3. Phase 1 — Thin Vertical Slice (The Rebuild-and-Reattach Proof) *(Completed 2026-12-09)*

- **Phase 1A (`shared/`, `daemon/`, `tools/side2ctl.cpp`):** Framed Unix-socket binary IPC (`SO_PEERCRED`, canonical multi-daemon-ready IDs), single-threaded `epoll` `side2d` with `libghostty-vt` v1.4.0 generation-tracked damage + 32-generation delta ring + OSC-133/OSC-9/BEL/`ghostty_key_encoder_*`, revisioned UTF-8 buffers with crash-recovery journal (including torn 4-byte/zero-extended tail recovery), layout snapshots, and full headless disconnect/reconnect tests.
- **Phase 1B (`client/`, `shaders/quad.*`, `lua/ui/init.lua`):** Native C++20 `SDL3` + Vulkan 1.3 dynamic-rendering client (`volk`, `VMA`, pinned `Vulkan-Headers`, `FreeType`/`HarfBuzz`/`Fontconfig`, `LuaJIT 2.1`) with unified instanced SDF-rect + text pipeline, dirty-driven sleep loop, live `Ctrl+Shift+R` Lua reload with error banner, and reconciled onto `main`.
- **Verified Results (2026-12-09):** 7/7 CTest suites passed on both `chungus2` (0.15 s) and `steam-machine`; desktop hydration **0.57–0.75 ms** (< 200 ms target); PTY-initiated incremental `side2` rebuild **1.031 s** (< 5 s target); live Vulkan presentation verified on `AMD Steam Machine (RADV NAVI33)` (Wayland + X11) with 0 CPU ticks over 0.5 s idle and full live rebuild-and-reattach continuity (`PROMPT> ` → `ANSWERED:approved`, unsaved buffer + cursor intact).

---

## 4. Phase 2 — Programmable GUI, Multi-OS-Window & Shader Juice *(Completed 2026-12-09)*

- **Multi-OS-Window (`2d3cafc`):** Shared `VkDevice`, `VmaAllocator`, descriptor pool, and `Font` atlas across N `SDL_Window` swapchains (`side2.window.*`, `Ctrl+Shift+N` tear-off, multi-window layout persistence).
- **Stateful Panes, Full SDF 2D & Session Timeline (`f7bd436`):** SDF borders, gradients, shadows, circles, anti-aliased lines, clipped immediate-mode hit targets (`side2.ui.hit`), per-pane fault isolation across `Ctrl+Shift+R` reloads, and `lua/ui/panes/timeline.lua` with `+` spawn and session switching.
- **Live `shaderc` GLSL Shader Juice (`cd765f5`):** Nested offscreen `VkImage` targets with 3-image ping-pong `prev_tex` history textures, runtime `libshaderc` (with `memfd_create` `glslc` fallback) hot-reloading, compile-error retention of last valid pipeline, starter `shaders/effects/crt.frag` (`Ctrl+Shift+C`) + `phosphor.frag`, and 0 idle CPU ticks when static.
- **Scriptable Terminal Overlays (`209f109`):** `ghostty_terminal_grid_ref_track` command-block anchors in `side2d` (`TerminalBlocksRead`), zero-IPC `side2.terminal.visible_lines`, `side2.editor.jump`, and `lua/ui/overlays/terminal_links.lua` clickable `file:line[:col]` links + exit-code pills.
- **Phase 3A Stretch Completed Early (`c23853a`):** Bounded journaled buffer undo/redo (`256` ops / `8 MiB` per direction) + live line-start index in `daemon/store.cpp`, and live-reloadable modal Vim keymap (`lua/ui/keymap_modal.lua`: Normal/Insert/Visual/Command).
- **Verified Results (2026-12-09):** **13/13 CTest passed in 2.78 s** on `steam-machine` (both Wayland and X11), including pixel-verified CRT + phosphor history decay (`76 → 38 → 19 → 9 → 4`) and 0 idle CPU ticks.

---

## 5. Phase 3 — Daily-Driver Modal Editor & Scriptable MCP *(Completed 2026-12-09)*

- **Phase 3A (`c23853a`):** Bounded journaled buffer undo/redo (`256` ops / `8 MiB` per direction), live line-start index, and live-reloadable LuaJIT modal Vim keymap (`lua/ui/keymap_modal.lua`).
- **Phase 3B (`2a38f88`–`7bce919`):**
  - **Tree-sitter (`2a38f88`):** Incremental C/C++, Lua, JSON, Markdown, and Bash highlighting + `]f`/`[f` definition jumps + exe-relative shader path resolution + modal `cc`/`:q`.
  - **Fuzzy Picker (`3508d0e`):** Floating SDF picker for files (`Ctrl+P`), ripgrep (`Ctrl+Shift+F`), and symbols/buffers/sessions (`Ctrl+Shift+O`).
  - **Inline Diffs & Disk Reconciliation (`70390f7`):** Revision-checked hunk proposals (`]h`/`[h`, accept/reject with undo preserved) + `inotify` watcher auto-reloading clean files and generating `"disk-change"` reconciliation hunks on dirty files.
  - **Async LSP (`d17ec49`):** Nonblocking `epoll`-driven stdio JSON-RPC LSP client (diagnostics, `K` hover, `gd` go-to-definition, `Ctrl+Space` completions), verified with `tests/mock_lsp.py`.
  - **Daemon LuaJIT & Extensible MCP (`e624efc`):** Candidate-VM hot-reloaded Daemon LuaJIT + full-duplex `side2ctl mcp` stdio bridge with all 6 v1 built-in tool families (`side2_read_buffer`, `side2_propose_edit`, `side2_workspace_context`, `side2_navigate`, atomic `side2_ask_user`, `side2_annotate`, and default-denied `side2_terminal_read`) + `side2.mcp.register_tool` emitting `notifications/tools/list_changed`.
- **Verified Results (2026-12-09):** **24/24 CTest passed** on `steam-machine` (Wayland + X11, zero skips). Selection-vs-disk benchmark (`tests/mcp_benchmark.py`): MCP selection+propose used **2 ops / 1,167 bytes / 1 hunk** vs. whole-file disk rewrite **2 ops / 12,180 bytes / 2 hunks**.

---

## 6. Phase 4 — Official Agent Hooks & Native Android Companion

Bring the ToS-safe agent inbox and mobile terminal workflow online:

- **`side2-hook` & `side2d` Prompt State Machine:**
  - Installable official hook configs for `claude`, `codex`, and `agy` (plus generic OSC-9/BEL watcher for ordinary shells).
  - Daemon LuaJIT normalizers converting each harness's hook JSON into unified structured prompt cards.
  - Enforce `(daemon_id, session_id, prompt_id, prompt_epoch, vt_screen_digest)` stale-tap rejection and immediate desktop-answer cancellation.
- **`side2d` Phone WebSocket API:**
  - Authenticated WebSocket server reachable over LAN (`watson.lan`) and Tailscale.
  - Streams Agent Inbox updates, structured prompt cards, and compact `libghostty-vt` grid snapshots/diffs; handles card responses and terminal keystrokes.
  - Implements desktop-primary vs. opt-in phone-fit terminal sizing policy.
- **`side2-android` (Kotlin + Jetpack Compose):**
  - Paired connection flow (QR / manual Tailscale host + token).
  - **Agent Inbox + Large Tap-Target Prompt Cards** with haptic feedback and stale-card dismissal.
  - **1-Tap Live Terminal** with crisp monospace canvas rendering, scrollback, and a phone-ergonomic modifier/navigation/macro keybar (`Esc`, `Ctrl`, `Tab`, arrows, custom buttons).

**Phase 4 Exit Gate:**
1. **SIDE2-owned MCP 1-tap question (first actionable card):** Trigger a 3-option MCP question, confirm it renders simultaneously in desktop overlay and on Android over Tailscale, and prove all six safety cases: (a) 1-tap phone answer delivers once, (b) duplicate tap returns stored idempotent result, (c) desktop-first answer dismisses card and late phone tap returns `already_resolved`, (d) Escape/denial cancels cleanly, (e) client disconnect cancels/recovers cleanly, and (f) consecutive visually identical prompts never collide.
2. **Native harness cards (`claude`, `codex`, `agy`):** Verify informational prompt/attention cards appear promptly on Android with 1-tap jump into the live terminal; run the deferred interactive empirical probe per harness before enabling any native 1-tap answer adapter.

---

## 7. Phase 5 — Fleet Multi-Daemon, Background Push & Polish

- **Multi-Daemon Attachment:** Connect `side2` desktop and `side2-android` simultaneously to multiple `side2d` instances across the home fleet (`steam-machine`, `bazzite`, `chungus2`, `inspiron`) over Tailscale/SSH.
- **Optional Background Push Wake-Ups:** Self-hosted Android foreground service or `ntfy` / UnifiedPush wake alerts (with desktop-active suppression so the phone stays quiet while Simon is typing at the desk).
- **Performance & Profiling Pass:** Measure typing-to-photon latency, frame pacing under heavy PTY flood (`yes` / compile logs), and memory footprint.
- **Optional macOS / Metal Backend:** Implement `GfxBackend` over Metal/MoltenVK once Linux Vulkan is mature.

---

## 8. Immediate Next Action

Phases 0, 1, 2, and 3 are complete and merged on `main` (`https://github.com/esko997/side2`, 24/24 CTest green on Wayland & X11), and a portable Fedora 41 AppImage (`tools/build-appimage.sh` + cached `packaging/appimage/Containerfile`) is live-verified across Wayland and X11.

Next active track before Phase 4 (Android companion): **`DOGFOOD_PLAN.md`** — turning SIDE2 into a daily-driver `herdr`-inspired multi-host IDE:
- **Stage 1:** Multi-instance native views, first-class durable Spaces/Tabs/Split-Trees/Labels in `side2d`, Lua command/keymap registry, full pointer/drag/cursor/clipboard/timer primitives, auto-reload on save, and clipboard/selection/font-zoom table stakes.
- **Stage 2:** Collapsible Spaces sidebar + top Tab bar + draggable splitters + Lua widget toolkit + new-tab templates (`shell`/`claude`/`codex`/`agy`/`editor`) + Command Palette (`Ctrl+Shift+P`) + Space File Tree + Mission-Control overview grid.
- **Stage 3:** Multi-host SSH stdio bridge (`side2ctl connect`) with sleep/wake auto-reconnect, `side2ctl` CLI parity, and ToS-clean harness session-ID registration & crash auto-resume (`claude`/`codex`/`agy`).
