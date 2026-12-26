# Phase 1B desktop client

The `side2` executable runs the Lua-defined editor and terminal split against a running Phase 1A daemon. The daemon wire format is unchanged.

## Build and run

From the repository root, build with `tools/build.sh`. Fresh builds enable `SIDE2_BUILD_CLIENT` by default. An older build directory can retain the Phase 1A setting. To upgrade that cache, run the following with the portable tools available.

```sh
export PATH="$PWD/.tools/bin:$PWD/.tools/cmake-3.31.6-linux-x86_64/bin:$PWD/.tools/zig-x86_64-linux-0.17.0:$PATH"
~/.local/bin/agent-heavy cmake -S . -B build -DSIDE2_BUILD_CLIENT=ON
tools/build.sh
```

Start the daemon and client in separate shells at the repository root, or start the client against an existing daemon.

```sh
./build/side2d
./build/side2
```

The verified workstation binaries are also available under `.tools/phase1b/`. Both programs accept `--socket PATH`. Use `side2d --state-dir DIR` for an isolated workspace. The desktop reads `lua/ui/init.lua` from the working directory or beside the executable. Override it with `--ui FILE` or `SIDE2_UI`. Fontconfig selects the monospace face. Override it with `--font FILE` or `SIDE2_FONT`.

| Deliverable | Implementation |
| --- | --- |
| Client build | [CMake integration](../client/CMakeLists.txt) uses system SDL3, FreeType, HarfBuzz, Fontconfig and LuaJIT. Vulkan-Headers, volk and VMA have pinned archive checksums. The build uses glslc to embed SPIR-V in the binary. |
| Rendering and input | [Vulkan backend](../client/gfx/backend.cpp), [shaped glyph atlas](../client/gfx/font.cpp), [instanced draw list](../client/gfx/scene.hpp) and [pane rendering and editing](../client/panes.cpp). |
| UI and live reload | [Lua bindings](../client/lua/ui.cpp) and [default split](../lua/ui/init.lua). The same Lua state table survives module replacement. A load error retains the running module and shows an inline banner. |
| Reconnect and tests | [Client workspace](../client/workspace.cpp) handles the handshake, frame deltas, revisioned updates and hydration. [Tests](../tests/daemon_tests.cpp) exercise the desktop executable and rapid input against an isolated daemon. |

## Working with the default UI

Click a pane or press Ctrl+Tab to switch focus. Alt+H selects the editor and Alt+L selects the terminal. In the editor, type, use the arrow keys, and press Ctrl+S to save. Saving a scratch buffer prompts for a filename in the status strip. Enter accepts the path and Escape dismisses the prompt. The wheel scrolls the pane under the pointer. Ctrl+Shift+R reloads the selected Lua file.

The UI module returns `init(state)`, `draw(state, width, height)` and optional `on_reload(state)` and `on_focus(state, name)` functions. Coordinates are drawable pixels. Colors are numeric `0xRRGGBBAA`. The default layout blob records the session ID, buffer ID, focused pane and split ratio. To try a live layout change, edit `default_split` and press Ctrl+Shift+R.

| Lua API | Use |
| --- | --- |
| `side2.draw.rect(x,y,w,h,color[,radius])`, `text(x,y,str,color)`, `measure_text(str)` | Draw rectangles or shaped text, or obtain advance and line height. |
| `push_clip(x,y,w,h)`, `pop_clip()` on `side2.draw` | Intersect nested clips. Consecutive quads sharing a clip form one instanced Vulkan draw. |
| `side2.draw.terminal(id,x,y,w,h)`, `side2.draw.editor(id,x,y,w,h)` | Mount the active native views. Terminal geometry determines PTY columns, rows and cell size. |
| `side2.state.sessions()`, `buffers()` | List session IDs and buffer IDs on this daemon. |
| `side2.state.terminal([id])`, `buffer([id_or_path])` | Attach or create a shell. Select or open a file or scratch buffer. Each call returns the selected ID. |
| `side2.state.focus([name])`, `info()`, `layout_get()`, `layout_set(blob)` | Inspect or set focus, read status, and load or persist the opaque workspace layout. |

## Verification

The workstation build guard deferred `tools/build.sh` with exit 75 at 3.7 GiB available against an 8 GiB admission minimum. Native compilation ran in disposable Chungus2 scratch under Switchyard compute leases. The native guard capped each job at 6 GiB, four workers and zero build swap. A fresh client-enabled root configuration and the CTest suite ran via `env HOME="$PWD/home" tools/build.sh` with the guard copied into that scratch home.

Runtime checks used private socket and state directories on steam-machine1. The following commands reproduce the automated checks with the built files. The working directory must be writable for the isolated test fixtures.

```sh
repo=$PWD
cd .tools/phase1b
for suite in codec terminal buffers reconnect lag client_input; do
    ./side2_daemon_tests "$suite" "$PWD/side2d" || exit 1
done
./side2_daemon_tests client_hydration "$PWD/side2d" "$PWD/side2" "$repo/lua/ui/init.lua"
```

The display checks used `SDL_VIDEO_DRIVER=wayland` and `SDL_VIDEO_DRIVER=x11` with `side2 --socket "$sock" --ui lua/ui/init.lua --smoke-frames 3`. Both reported `Vulkan: AMD Steam Machine (RADV NAVI33)` and `presented=3`. The live keyboard and readback proof used an X11 window on the workstation's display.

| Final verification on steam-machine1 | Observed result |
| --- | --- |
| Automated tests | All seven passed locally. Chungus2 CTest also reported 7/7 in 0.31 s. The four returned executables matched the remote SHA-256 digests. |
| Incremental native rebuild initiated by the PTY | **1.031 s** including guard admission, compilation of `main.cpp` and linking. |
| Hydration on the rebuilt interactive window | **0.750 ms** from immediately before socket connection through the default Lua mount. The first launch took 4.180 ms. The automated seeded reconnect measured 0.431 ms. Window creation, GPU initialization and first presentation are outside this metric. |
| Window close and relaunch | Same PTY and dirty buffer, revision 17, exact text `unsaved draft`, cursor byte 10, terminal focus, layout and terminal grid fingerprints. The original shell read `approved` and its screen showed `ANSWERED:approved`. |
| Hot reload | Sampled editor background changed from `#171c22` to `#34464f`. A syntax error produced a red `#8d2638` banner; restoring the valid script cleared it on the next reload. The daemon state fingerprints matched before and after. |
| Input and viewport | Save As, arrow-key navigation, rapid End → type → Ctrl+S, and PTY resize from 38×15 to 27×9 passed. Scoped SDL button and wheel events selected the terminal and brought earlier green history cells back onto the displayed grid. |
| Idle observation | The client accumulated zero CPU ticks during a 0.5 s interval with the prompt waiting. GPU utilization was not instrumented. |

The rapid-input regression covers clean cursor moves after a save. The client applies each pushed revision before processing the next input and refreshes path metadata when a save notification omits it. Both remote scratch directories were removed and Switchyard confirmed both lease releases.

### Live rebuild and reload procedure

1. Start an isolated daemon and launch the desktop with a disposable copy of the default Lua file via `--ui`. Type `unsaved draft`, press Left three times, then Ctrl+Tab. The editor reports revision 17, byte offset 10.
2. In the terminal pane launch a shell fixture that starts the leased build helper in the background and waits for a trigger. In the foreground it prints `PROMPT> `, reads one line and prints `ANSWERED:` followed by the answer.
3. Change the editor background in the Lua copy from `0x171c22ff` to `0x34464fff` and press Ctrl+Shift+R. Replace the file with `return {` and reload, then restore the valid theme and reload again. Read back the actual X11 window pixels for each transition.
4. Trigger the terminal's helper while the prompt is waiting. It changes the native title from `SIDE2 · Workspace` to `SIDE2 · Editor & Terminal`, copies the changed translation unit to leased scratch, runs the following command there and atomically replaces the local executable with the build output. The original desktop process continues to run throughout.

   ```sh
   time env HOME="$PWD/home" home/.local/bin/agent-heavy ninja -C build -j4 side2
   ```

5. Close the first window through its window-manager close protocol. Launch the new binary against the same socket. Check the title, window contents, buffer and layout, then type `approved` and Enter in the restored terminal. The test samples the daemon's returned screen and separately checks the bytes read by the waiting shell. Key events target only the test window.

## Phase 2 integration notes

The device, allocator, descriptor set, pipeline layout and atlas belong to `GfxBackend`. Surface, extent, views, swapchain and per-image presentation semaphores are grouped in `Swapchain`. The current renderer uses Vulkan 1.3 dynamic rendering with one frame in flight. Rectangles and text share a pipeline so mixed UI elements preserve paint order while batching across primitive types. The draw-recording function accepts an image view, extent and compatible pipeline, allowing an offscreen attachment to consume the same draw list.

The 2048×2048 single-channel atlas stores glyph coverage, including monochrome emoji silhouettes. Bold and italic use synthetic weight and shear. The editor moves by UTF-8 codepoint and shapes displayed runs. Full grapheme editing, bidirectional caret placement and large-file line indexing are future editor work. The renderer uploads the atlas when new glyphs appear and redraws the visible panes when dirty. The main loop sleeps on SDL events. A socket reader wakes it for daemon pushes. Editing and layout requests currently wait for local daemon acknowledgement.

