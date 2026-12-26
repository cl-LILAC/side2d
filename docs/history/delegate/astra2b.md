# Delegation Brief — Astra #2B: SIDE2 Phase 1B (`side2` SDL3/Vulkan Client + UI LuaJIT + North-Star Rebuild Proof)

> **Prerequisite:** Do **NOT** start this brief until Phase 1A (`delegate/astra2a.md`) has been reviewed and approved. Build directly on top of Phase 1A's `shared/` protocol, `side2d` daemon, and root `CMakeLists.txt`.

**Repo:** `/home/swatson/Repos/side2`
**Context docs (read first, do not modify):**
- `/home/swatson/Repos/side2/SPEC.md`
- `/home/swatson/Repos/side2/IMPLEMENTATION_PLAN.md`
- `/home/swatson/Repos/side2/delegate/astra2a-report.md`

---

## Objective

Implement **Phase 1B** of SIDE2: the native C++20 **SDL3 + Vulkan** desktop client (`side2`) with a `FreeType`/`HarfBuzz` monospace glyph atlas, batched 2D rect/text rendering, embedded **UI LuaJIT** layout mounting one live terminal and one live editor pane, and verify the **Phase 1 North-Star Acceptance Test** (rebuilding `side2` from inside SIDE2's own terminal while a prompt-waiting process runs and an editor buffer has unsaved edits, then reopening `side2` with everything intact).

---

## Hard Guardrails (Mandatory)

- **Workspace confinement:** Only create/edit files inside `/home/swatson/Repos/side2`. Leave `SPEC.md`, `IMPLEMENTATION_PLAN.md`, `IN_PROGRESS_SPEC.md`, and `spikes/` untouched.
- **No git commits or pushes:** Leave all changes uncommitted for review.
- **No `sudo` / no system package mutations:**
  - `sdl3` (3.4.20), `freetype2` (26.7.20), `harfbuzz` (15.2.0), `luajit` (2.1), `shaderc` (2026.4.1), and `vulkan` loader (`libvulkan`) are already installed on `steam-machine`.
  - If `/usr/include/vulkan/vulkan.h` is absent, fetch pinned `KhronosGroup/Vulkan-Headers` (matching `1.4.x`) alongside pinned `volk` and `VulkanMemoryAllocator` via CMake `FetchContent` (with SHA-256 / pinned tag + `DOWNLOAD_EXTRACT_TIMESTAMP TRUE`) so the client builds cleanly with **zero `sudo`** on both `steam-machine` and `chungus2`.
- **Host memory budget (`agent-heavy`) & Switchyard offload:**
  - Wrap all CMake/Ninja builds in `~/.local/bin/agent-heavy` with bounded parallelism (`-j4` / `--parallel 4`).
  - If `agent-heavy` defers with exit **75** on `steam-machine`, offload compilation to `chungus2` under a Switchyard compute lease (cleaning remote scratch and releasing the lease afterward), and verify runtime execution locally on `steam-machine`.
- **Keep Phase 1B tight:** Do **not** pull in Phase 2/3/4 scope (no CRT/custom pane shaders, no multi-OS-window yet, no Tree-sitter/LSP, no modal Vim keymap yet, no MCP/Android). Keep the architecture cleanly structured so Phase 2 layers multi-window and offscreen shader passes directly onto your Vulkan backend.

---

## Deliverables

### Deliverable 1: CMake Client Integration (`CMakeLists.txt`, `client/`, `shaders/`)
- Enable `SIDE2_BUILD_CLIENT` (default `ON` once Phase 1B is wired in) building `side2` linked against `side2_shared`, `SDL3`, `freetype2`, `harfbuzz`, `luajit`, `volk`, `VMA`, and `shaderc` (or compiling starter GLSL → SPIR-V via `glslc`/`libshaderc`).
- Keep `GfxBackend` / Vulkan device + swapchain abstractions cleanly separated so Phase 2 can add multiple `SDL_Window` + `VkSurfaceKHR` swapchains and offscreen pane `VkImage` targets without refactoring the core.

### Deliverable 2: Vulkan 2D Renderer + Text Atlas (`client/gfx/`)
1. **Window & Swapchain (`SDL3` + `volk` + `VMA`):**
   - Create an `SDL3` Vulkan window supporting Wayland/X11, high-DPI scale, resize/swapchain recreation, and clean shutdown.
   - Support graceful headless/smoke diagnostics flag (e.g. `--smoke-frames N` or `--headless-check` if needed for CI/automated verification when no display is attached, while verifying real Vulkan presentation on `steam-machine`'s display if available).
2. **Monospace Font Shaping & Glyph Atlas (`FreeType` + `HarfBuzz`):**
   - Load a crisp system monospace font (discoverable via `fontconfig` or clean fallback list of common Linux monospace fonts like JetBrains Mono / DejaVu Sans Mono / Liberation Mono, plus `--font` / env override).
   - Pack rasterized glyphs dynamically into a single-channel/RGBA Vulkan atlas texture with HarfBuzz shaping for clean cell/editor rendering.
3. **Batched 2D & Cell Pipelines (`shaders/rect.vert|frag`, `shaders/text.vert|frag`):**
   - Draw solid/rounded rectangles with scissor clipping (pane backgrounds, split dividers, focus borders, cursor bar/block, status strip).
   - Draw batched glyphs / terminal cells (foreground RGB, background RGB, bold/italic/underline/inverse styling, wide CJK/emoji cell handling) in minimal Vulkan draw calls.
4. **Dirty-Driven Event Loop:**
   - Wait efficiently on SDL events + `side2d` socket readability (e.g., `poll`/`SDL_WaitEventTimeout` woken cleanly by socket events) so idle GPU/CPU usage is near zero when nothing is dirty.

### Deliverable 3: Embedded UI LuaJIT Runtime (`client/lua/`, `lua/ui/init.lua`)
- Embed **LuaJIT 2.1** in `side2`.
- Expose a clean minimal Phase 1 Lua API matching `SPEC.md §4`:
  - `side2.draw`: `rect(x, y, w, h, color, radius?)`, `text(x, y, str, color)`, `measure_text(str)`, `push_clip(x, y, w, h)` / `pop_clip()`, `terminal(session_id, x, y, w, h)`, `editor(buffer_id, x, y, w, h)`.
  - `side2.state`: query connected sessions/buffers, active focus, create/attach terminal or buffer, persist/restore layout blob via `side2d`'s `LayoutGet`/`LayoutSet`.
  - **Live hot-reload (`Ctrl+Shift+R`):** Reload `lua/ui/init.lua` in place while preserving Lua pane state table and keeping every `side2d` terminal and buffer untouched; catch Lua errors cleanly and render an inline red error banner instead of crashing `side2`.
- Ship default `lua/ui/init.lua` that:
  - Hydrates existing terminal/buffer/layout from `side2d` on startup (or creates 1 default shell terminal + 1 scratch editor buffer if `side2d` has none).
  - Draws a clean horizontal split (editor left, terminal right) with a thin status bar showing daemon connection, buffer path/dirty/rev/cursor, focused pane, and reload counter.
  - Supports keyboard focus toggle (`Ctrl+Tab` or `Alt+H/L`), mouse click to focus a pane, typing directly into the editor (insert, backspace, Enter, arrow keys, `Ctrl+S` save), typing directly into the terminal (forwarded via `TerminalKeyEvent` / `TerminalInputBytes`, with automatic PTY resize when the terminal pane rect changes), and scrolling.

### Deliverable 4: North-Star Rebuild-and-Reattach Verification
Verify **both** automated and live reconnect behavior:
1. **Automated Reconnect Hydration Timing Test:** Measure `side2` connect → `Welcome` → hydrated terminal frame + unsaved buffer + cursor + layout restore time against the **< 200 ms** target in `SPEC.md §8`.
2. **North-Star Rebuild-and-Reattach Proof:**
   - Start `side2d` and `side2` (on an isolated `--socket` / `--state-dir` or verified local instance).
   - Confirm:
     1. A prompt-waiting process is live in the terminal pane (`PROMPT> ` waiting on `read`).
     2. Unsaved edits exist in the editor pane at a known non-zero cursor offset.
     3. From the terminal pane (or documented build command), touch a visible C++ constant in `client/` (e.g., default title or status badge), rebuild `side2` incrementally (`ninja -C build -j4 side2` under `agent-heavy`), close `side2`, and relaunch the rebuilt `side2` against the same running `side2d`.
     4. Confirm the rebuilt client starts cleanly with the updated constant, reconnects in < 200 ms, displays the waiting `PROMPT> ` terminal intact and answerable, preserves the unsaved editor text and exact cursor position, and preserves the layout.
   - Also verify **Lua hot-reload (`Ctrl+Shift+R`)**: edit `lua/ui/init.lua` (e.g., split ratio or accent color), reload live, confirm visual update with zero dropped PTY or lost buffer state, and verify syntax-error recovery displays the inline error banner without crashing.

### Deliverable 5: Handoff Report (`delegate/astra2b-report.md`)
Provide a concise review report with:
- Status per deliverable, exact build/run commands, incremental C++ rebuild time for `side2`, reconnect hydration latency, and observed outputs (noting whether Vulkan presentation ran on `steam-machine`'s real display or headless/offscreen if no display session was attached to your shell).
- Clean overview of the `client/` module structure and `lua/ui/init.lua` API for Phase 2 (multi-OS-window + `shaderc` shader stack).
- Any issues, compromises, or proposed refinements for review.

---

## Stopping Conditions

1. **Normal completion:** `side2` builds cleanly under `agent-heavy`, connects to `side2d`, renders the LuaJIT split (editor + terminal), passes Lua hot-reload + error-recovery checks, passes the reconnect/rebuild verification with < 200 ms hydration, and `delegate/astra2b-report.md` is written.
2. **Early stop (blocked):** If blocked by display/Vulkan environment limits (e.g., headless shell lacking `DISPLAY`/`WAYLAND_DISPLAY` for interactive window verification, or `agent-heavy` exit 75 with no compute host available), complete all buildable/testable parts cleanly, do **not** claim interactive display checks passed if they couldn't run, and document the exact blocker and smallest step for Simon to run locally in `delegate/astra2b-report.md`.
