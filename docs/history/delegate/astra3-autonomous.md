# Delegation Brief — Astra #3: SIDE2 Autonomous Phase 2 (+ Phase 3A Stretch)

**Repo:** `/home/swatson/Repos/side2`
**Context docs (read first, do not modify):**
- `/home/swatson/Repos/side2/SPEC.md`
- `/home/swatson/Repos/side2/IMPLEMENTATION_PLAN.md`
- `/home/swatson/Repos/side2/delegate/astra2a-report.md`
- `/home/swatson/Repos/side2/delegate/astra2b-report.md`

---

## Objective & Operating Mode

Execute **Phase 2** of SIDE2 autonomously across four clean, independently verified milestones (**M1 → M2 → M3 → M4**), plus an optional **Stretch Milestone M5 (Phase 3A Foundation)** if M1–M4 are all green and time/quota remain.

You are authorized to run end-to-end across these milestones without waiting for intermediate human check-ins, provided you strictly follow the **checkpoint, verification, and stopping rules** below.

---

## Branch, Checkpoint & Safety Guardrails (Mandatory)

1. **Feature branch only (never push to `main`):**
   - Start from clean `main` (which includes Phase 0, Phase 1A + audit fixes, and Phase 1B).
   - Create and work on branch **`feat/phase2-autonomous`**.
   - Make **one clean, descriptive local git commit per completed milestone** after its exit gate passes (never commit broken or unverified code).
   - Update **`delegate/astra3-progress.md`** after every milestone commit with status, commit SHA, exact commands run, observed timings/outputs, and any open notes.
   - Do **not** merge into `main` or `git push origin main` (a reviewer will review `feat/phase2-autonomous` and merge).
2. **Workspace & doc confinement:**
   - Only edit files inside `/home/swatson/Repos/side2`.
   - Leave `SPEC.md`, `IMPLEMENTATION_PLAN.md`, `IN_PROGRESS_SPEC.md`, `spikes/`, and prior `delegate/astra1*` / `astra2*` files untouched. Record any proposed spec/plan refinements in `delegate/astra3-progress.md`.
   - Never run `sudo` or mutate system packages or `~/.claude`/`~/.codex`/`~/.gemini`.
3. **Host memory budget (`agent-heavy`) & Switchyard compute offload:**
   - Wrap all local builds in `~/.local/bin/agent-heavy` with bounded parallelism (`-j4` / `--parallel 4`).
   - If `agent-heavy` defers with exit **75** on `steam-machine`, you are pre-authorized to offload compilation/CTest to **`chungus2`** (or another eligible Switchyard compute host via `switchyard compute run --ram 8G --cpus 4 --tool clang ...`) in a disposable remote scratch directory.
   - **Lease hygiene:** Never hold a Switchyard compute lease while writing code—lease only for the build/test step, pull back verified binaries to `.tools/phase2/` (gitignored), remove remote scratch in a trap, and confirm lease release after every build cycle.
   - Always run the returned test binaries (and GPU `--smoke-frames` checks) locally on `steam-machine` before committing a milestone.
4. **Protocol compatibility:**
   - Append new message types only at the **end** of `side2::Message` in `shared/protocol.hpp` so existing v1 opcodes remain stable (or bump `protocol_version` only if truly required—prefer additive opcodes!).
   - All existing Phase 1 tests (`codec`, `terminal`, `buffers`, `reconnect`, `lag`, `client_input`, `client_hydration`) must keep passing at every single milestone.

---

## Milestone M1 — Multi-OS-Window Architecture (Shared `VkDevice`)

**Goal:** Deliver day-one multi-OS-window support where N independent `SDL_Window`s share one Vulkan `VkDevice`, `VmaAllocator`, `Font` atlas, descriptor pool, and UI LuaJIT runtime.

**Implementation:**
- Refactor `client/gfx/backend.hpp|cpp` so `GfxBackend` owns shared GPU state (`VkInstance`, `VkDevice`, `VmaAllocator`, `Font` atlas, pipeline layout, descriptor sets) and manages a table of per-window `Swapchain` instances keyed by `WindowId` (`uint32_t`).
- Ensure per-window synchronization (fence/semaphores/command buffer or serialized clean submission), resize/DPI handling, and clean `destroy_window(WindowId)` (`vkDeviceWaitIdle` before destroying a swapchain/surface).
- Wire multi-window SDL event routing (`e.window.windowID` → `WindowId`) for focus, mouse, wheel, keyboard, text input, resize, and close:
  - Closing a secondary window destroys only that OS window.
  - Closing the last open window exits `side2` cleanly while `side2d` keeps all sessions and buffers alive.
- Expose to UI LuaJIT:
  - `side2.window.open([opts])` → `win_id` (optional `title`, `width`, `height`, `role`/`tag`),
  - `side2.window.close(win_id)`,
  - `side2.window.list()` → array of open `win_id`s,
  - `side2.window.set_title(win_id, title)`.
  - Pass `win_id` into `draw(state, width, height, win_id)` (backwards-compatible with 3-arg `draw(state, width, height)`).
- Wire `Ctrl+Shift+N` in the default UI to tear off / open a secondary OS window (e.g., showing a terminal or workspace view) and persist open window descriptors in `side2d`'s layout blob so reopening `side2` restores them.

**M1 Exit Gate:**
1. All 7 existing CTest suites pass.
2. Add an automated multi-window test (`multi_window`) verifying `side2` opens 2 OS windows sharing one `VkDevice`, presents `--smoke-frames 3` on both windows cleanly on `steam-machine` (Wayland/X11), closes the secondary window without terminating the primary, and persists/hydrates multi-window layout state via `side2d`.
3. Commit M1 on `feat/phase2-autonomous` and update `delegate/astra3-progress.md`.

---

## Milestone M2 — Stateful Hot-Reloadable Pane Modules, Full SDF 2D Primitives & Session Timeline Pane

**Goal:** Upgrade the UI layer from one monolithic script to composable, fault-isolated stateful pane modules with rich SDF 2D drawing primitives and interactive hit targets—proven by building the **Session Timeline Pane** from `SPEC.md`.

**Implementation:**
1. **Rich SDF 2D Primitives (`client/gfx/scene.hpp`, `shaders/quad.vert|frag`):**
   - Extend the instanced quad/SDF pipeline (preserving paint order and single-batch efficiency where clips match) to support:
     - Rounded rectangles with **borders** (`border_width`, `border_color`),
     - **Linear gradients** (top-to-bottom or left-to-right secondary color),
     - **Soft drop shadows** (`shadow(x, y, w, h, radius, blur, color)`),
     - **Circles/discs** and **anti-aliased line segments** (`line(x1, y1, x2, y2, thickness, color)`).
   - Expose all new primitives cleanly on `side2.draw.*`.
2. **Immediate-Mode Hit Targets & Pane Events (`side2.ui`):**
   - Add hit-target registration during `draw`: `side2.ui.hit(id, x, y, w, h)` returning `{ hovered, pressed, clicked }` (scoped per window/pane and clipped to current clip rect!).
   - Deliver pointer hover/click/wheel and keyboard events to pane modules via `on_event(state, ev)`.
3. **Stateful Hot-Reloadable Pane Registry (`client/lua/`):**
   - Support mounting named pane modules (`lua/ui/panes/<name>.lua`) with lifecycle `init(state)`, `on_reload(state)`, `on_event(state, ev)`, `draw(state, ctx, rect)`.
   - On `Ctrl+Shift+R`, reload modified/all Lua modules while **preserving every pane's `state` table**.
   - **Per-pane error isolation:** A syntax or runtime error in one pane renders an inline error card inside *that* pane's rectangle without breaking sibling panes or dropping terminals.
4. **Session Timeline Pane (`lua/ui/panes/timeline.lua`):**
   - Draws a compact top timeline bar showing activity/status marks for every `side2d` terminal session (running/exited, active indicator, unread output/signal dot) plus a clickable `+` button to spawn a new shell session.
   - Clicking a session mark switches the embedded `ctx:terminal(session_id, rect)` below immediately.
   - Reloading `timeline.lua` leaves every running session and the selected session untouched.

**M2 Exit Gate:**
1. Automated test verifying: (a) stateful pane `state` table survives hot-reload, (b) injecting a Lua error into one pane isolates the error card to that pane while sibling panes keep drawing cleanly, and (c) Timeline pane switches cleanly between 2 real `side2d` terminal sessions and preserves both across reload.
2. Real GPU `--smoke-frames 3` on `steam-machine` exercising SDF borders/gradients/shadows/lines + Timeline pane.
3. Commit M2 on `feat/phase2-autonomous` and update `delegate/astra3-progress.md`.

---

## Milestone M3 — Live `shaderc` GLSL Shader Juice (Offscreen Pane Targets + History Texture + `crt.frag`)

**Goal:** Deliver SIDE2's signature expressive GPU shader pipeline—allowing any pane or full window to render to an offscreen Vulkan target and apply hot-reloadable GLSL fragment shaders from LuaJIT while keeping idle CPU at ~0% when static.

**Implementation:**
1. **Runtime GLSL → SPIR-V Compilation (`client/gfx/shader_cache.hpp|cpp`):**
   - Prefer linking system `shaderc` (`pkg_check_modules(shaderc ...)` / `libshaderc`; verified `2026.4.1` on `steam-machine`). If a remote compute host lacks `shaderc.pc`, provide a clean CMake check falling back to invoking `glslc`—never break builds.
   - Cache compiled `VkPipeline`s by `(path, mtime, target_format)`; recompile live on `Ctrl+Shift+R`.
   - **Error resilience:** On GLSL compile error, keep rendering with the last valid pipeline (or passthrough if never compiled) and surface the compiler diagnostic in `ws.notice` / inline error banner without crashing.
2. **Offscreen Pane Targets & Previous-Frame History (`client/gfx/backend.cpp`):**
   - Allocate reusable offscreen `VkImage` + `VkImageView` render targets per shader scope (resized on demand) plus an optional previous-frame history texture (`binding = 1`, `sampler2D prev_tex`) so shaders can implement phosphor persistence or smooth trails.
   - Composite shaded offscreen results back into the parent target/swapchain cleanly with proper Vulkan layout transitions and scissor clipping.
3. **Lua Shader & Animation API:**
   - `side2.draw.push_shader(path, uniforms_table)` / `side2.draw.pop_shader()` — binds a fullscreen/pane-quad post-process fragment shader receiving:
     - `binding = 0`: `sampler2D src_tex` (rendered pane),
     - `binding = 1`: `sampler2D prev_tex` (previous frame of this target, or black on frame 0),
     - Push constants / UBO: `vec2 resolution`, `float time`, `float dt`, `vec4 cursor` (`x, y, w, h` in pane UV/px), plus up to 8 named/indexed float uniforms (`u0..u7` or small UBO mapped from `uniforms_table`).
   - `side2.ui.request_animation_frame()` — opts the window into timed refresh (~60–120 Hz / vsync) only while active; when no pane requests animation, the event loop returns to blocking `SDL_WaitEvent` (~0% idle CPU).
4. **Starter Juice Shaders (`shaders/effects/`):**
   - `shaders/effects/crt.frag`: tasteful CRT curvature, subtle scanlines, vignette, and gentle phosphor glow (toggleable via `Ctrl+Shift+C`, off by default so standard coding stays razor-sharp until toggled).
   - `shaders/effects/phosphor.frag`: subtle persistence / glow shader exercising `prev_tex` and `time`.

**M3 Exit Gate:**
1. Automated test verifying: (a) valid GLSL compiles to SPIR-V cleanly, (b) invalid GLSL fails gracefully and retains the last valid pipeline / error diagnostic, and (c) uniform binding passes cleanly.
2. Real GPU `--smoke-frames 5` on `steam-machine` with `crt.frag` enabled, plus pixel readback confirming shaded output visibly differs from unshaded output, compile-error fallback keeps presenting cleanly, and idle CPU ticks remain ~0 when shaders are off/static.
3. Commit M3 on `feat/phase2-autonomous` and update `delegate/astra3-progress.md`.

---

## Milestone M4 — Deeply Scriptable Terminal Overlays (OSC-133 Blocks + Scrollback + Clickable `file:line` Links)

**Goal:** Enable LuaJIT scripts to inspect terminal semantics (visible lines, bounded scrollback, and OSC-133 command blocks) and render interactive overlays anchored to terminal rows—proven with clickable `file:line` jump links and OSC-133 exit badges.

**Implementation:**
1. **Additive Daemon Protocol (`shared/protocol.hpp`, `daemon/`):**
   - Append `TerminalBlocksRead` (`session_id`, `max_blocks`) and `TerminalBlocks` (`session_id`, vector of `CommandBlockInfo { start_gen, end_gen, has_exit_code, exit_code, complete, command_row_hint }` or row-anchored metadata) to `side2::Message`.
   - Ensure `daemon/terminal.cpp` records approximate viewport/history row anchor or line text summary safely bounded to retained history, treating all shell strings as untrusted display data.
2. **Client Lua Terminal & Editor Navigation API:**
   - `side2.terminal.visible_lines(session_id)` → returns `{ { y = 0, text = "..." }, ... }` directly from client's hydrated `ws.screen` (**zero IPC round-trip**!).
   - `side2.terminal.scrollback(session_id, start, count)` → queries `TerminalScrollbackRead`.
   - `side2.terminal.blocks(session_id)` → queries `TerminalBlocksRead`.
   - `side2.editor.jump(path, line, col?)` → opens `path` via `BufferOpen`, computes the UTF-8 byte offset for 1-based `(line, col)` clamped safely to file bounds, moves cursor via `BufferEdit`, focuses the editor pane, and scrolls cursor into view.
3. **Starter Terminal Overlay (`lua/ui/overlays/terminal_links.lua`):**
   - Scans visible terminal rows for `path:line` and `path:line:col` patterns (verifying the candidate file exists before turning it into an active link).
   - Registers hit targets on each matched span, draws an underline/hover highlight using `side2.draw`, and on click calls `side2.editor.jump(path, line, col)`!
   - Renders compact OSC-133 status pills (`0` green / non-zero red) for completed command blocks.

**M4 Exit Gate:**
1. Automated daemon + client test verifying:
   - `TerminalBlocksRead` returns both `OSC 133;D;0` and `OSC 133;D;2` command blocks with exact exit codes.
   - `side2.editor.jump(temp_file, 3, 5)` opens `temp_file` and positions cursor at the exact expected byte offset on line 3, col 5.
   - `terminal_links.lua` detects `temp_file:3:5` from terminal output and resolves it cleanly.
2. All CTest suites pass locally on `steam-machine`.
3. Commit M4 on `feat/phase2-autonomous` and update `delegate/astra3-progress.md`.

---

## Stretch Milestone M5 (Optional — Only After M1–M4 Are Green & Committed) — Phase 3A Foundation

Only start M5 if M1–M4 all passed, are cleanly committed on `feat/phase2-autonomous`, and you still have runway:

1. **Daemon Buffer Undo/Redo + Line Index (`daemon/store.cpp`, additive opcodes `BufferUndo` / `BufferRedo`):**
   - Add per-buffer undo/redo stack (bounded, revision-advancing, journaled cleanly) and fast line-offset lookup.
2. **Live-Reloadable Modal Keymap in LuaJIT (`lua/ui/keymap_modal.lua`):**
   - Implement clean Vim/Helix-style modal editing in LuaJIT (Normal, Insert, Visual, Command modes; `hjkl`, `w`/`b`/`e`, `0`/`$`, `gg`/`G`, `i`/`a`/`o`/`O`, `x`/`dd`/`yy`/`p`, `u`/`Ctrl+R`, `:w`, `:e <path>`) over native editor primitive commands (`side2.editor.*`), displaying the current mode pill (`NORMAL` / `INSERT` / `VISUAL`) in the status bar and surviving `Ctrl+Shift+R` hot-reload.
3. **M5 Exit Gate:** Automated tests for daemon undo/redo + modal Normal/Insert/Visual editing transitions + hot-reload survival. Commit M5 and update `delegate/astra3-progress.md`.

---

## Stopping & Escalation Rules

1. **Full success:** M1–M4 (and optionally M5) are committed cleanly on `feat/phase2-autonomous`, every milestone's automated tests + local `steam-machine` GPU checks passed, no Switchyard leases remain held, and `delegate/astra3-progress.md` has the complete review handoff.
2. **Partial completion / time or blocker stop:** If a later milestone hits an unresolvable blocker (e.g., missing system library on compute hosts, sustained Switchyard unavailability, or Vulkan driver/extension issue), **stop at the last clean green milestone commit** (revert or do not commit broken partial work—or stash/document clearly), record the exact blocker and reproduction command in `delegate/astra3-progress.md`, and hand off cleanly.
3. **Never silently skip verification** or claim a GPU/display check passed if it didn't actually execute on `steam-machine`.
