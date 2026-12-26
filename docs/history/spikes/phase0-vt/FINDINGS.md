# 0A · Ghostty VT integration

**Passed on 2026-12-09.** The C++20 executable linked Ghostty statically on the leased Chungus2 host. All four real-PTY tests exited 0 there and again on steam-machine1 with the transferred binary. The original workstation build was deferred before configuration (guard exit 75, 4.4 GiB available against 8.0 GiB required). Workstation compile time remains unmeasured.

| Leased Chungus2 run | Elapsed | What was measured |
| --- | ---: | --- |
| Clean | 128.886 s | Full runner after archive transfer, including extraction of portable tools, fresh Ghostty source/dependency fetch, configuration, build and smoke. |
| Warm, unchanged | 0.122 s | Same runner, Ninja reported no work, smoke passed. |
| C++ incremental | 0.421 s | Updated the smoke source timestamp in scratch, recompiled its translation unit, relinked and ran the smoke. Ghostty stayed cached. |

The build used the same unmodified workstation guard staged in a disposable home, four workers, a 6 GiB job limit and zero build swap. Sampled clean-build cgroup memory peak was 2,928,168,960 bytes (2.73 GiB). The static archive measured 21,567,560 bytes. The executable defines `ghostty_terminal_vt_write` in its text section and has no Ghostty dynamic dependency. CMake emitted a nonfatal CMP0135 archive timestamp policy warning.

The returned executable is available in this checkout's ignored `.tools/chungus2/vt_smoke`. Its SHA-256 matched on both hosts: `43a364c2dad4120cedff25a80be0548dad609aad2d560c45fd3982386b9deefb`. Remote scratch was removed and Switchyard confirmed release.

## Reproduction

From the repository root, run the following on a workstation with sufficient memory available:

```bash
time spikes/phase0-vt/run_smoke.sh
# After a successful first run, repeat to measure the warm, no-change path.
time spikes/phase0-vt/run_smoke.sh
```

The runner uses CMake/Ninja and Clang, pins Ghostty and Zig, bounds both Ninja and nested Zig to four jobs and runs configuration, compilation and execution in one guarded scope. The bootstrap accepts installed CMake/Ninja and downloads official x86-64 Linux tools to the ignored `.tools/` directory when needed. The first successful configure/build needs network access for source and upstream dependencies. Keep the first run's network/bootstrap time separate from compiler timing when recording a benchmark.

| Item | Verification details |
| --- | --- |
| Ghostty | Tag `v1.4.0`, peeled commit `83fb95624b0439ee660c2679b43b38c8b63769cd`. Downloaded source archive SHA-256 `7759929eadaddf602d6fd5ad6b3403d854b91b7083975cd984bb525bc8275187`. |
| Zig | Manifest minimum `0.17.0`. Portable binary reported `0.17.0`. SHA-256 matches Zig's official download index. |
| CMake / Ninja / Clang | Portable CMake `3.31.6`, Ninja `1.12.1`, host Clang `23.1.5`. |
| Static target | Upstream CMake defines `ghostty-vt-static` as an imported target, runs `zig build -Demit-lib-vt`, and expects `zig-out/lib/libghostty-vt.a`. Link the CMake target to inherit the include path and `GHOSTTY_STATIC`. |
| Vulkan on steam-machine1 | `pkg-config --modversion vulkan` returned `1.4.363`; `/usr/include/vulkan/vulkan.h` is absent. The PTY smoke has no Vulkan dependency. |

[Pinned upstream CMake](https://github.com/ghostty-org/ghostty/blob/83fb95624b0439ee660c2679b43b38c8b63769cd/CMakeLists.txt) · [Zig requirement](https://github.com/ghostty-org/ghostty/blob/83fb95624b0439ee660c2679b43b38c8b63769cd/build.zig.zon) · [Zig release index](https://ziglang.org/download/index.json)

## Verified PTY behavior

All four scenarios write to the slave of a real Linux `openpty` pair in raw mode, read from its master in chunks of at most three bytes, and feed only those reads to Ghostty. Each scenario starts with a fresh terminal. Checks remain enabled in Release builds.

| Scenario | Required observation for exit 0 |
| --- | --- |
| Styles and width | A single cell has RGB foreground (19,71,127), palette background 202, bold, italic, single underline and inverse. The following CJK character occupies a wide cell and spacer. |
| Damage and screen switching | A clean frame follows consumption of the initial full frame. An edit produces partial damage on the intended row and advances the cursor. Entering the alternate screen replaces the visible contents; exiting restores both modified primary cells. |
| History | Seven numbered lines in a four-row viewport give three historical rows with the expected characters and a distinct first active row. |
| Effects | OSC 133 A/B/C/D yields four ordered callbacks and exit status zero. OSC 9 yields one notification with the supplied body. Exactly one standalone BEL rings despite the BEL-terminated OSCs. |

## Pinned header contract

These declarations are from the downloaded public headers included by `<ghostty/vt.h>`. They establish API availability. The scenarios above exercised the core rendering, scrollback and effect paths. Additional declarations such as resize and key encoding were inspected in the headers. [Header tree](https://github.com/ghostty-org/ghostty/tree/83fb95624b0439ee660c2679b43b38c8b63769cd/include/ghostty/vt)

| SIDE2 operation | Declarations |
| --- | --- |
| Allocate / free | `GhosttyResult ghostty_terminal_new(const GhosttyAllocator* allocator, GhosttyTerminal* terminal, uint16_t cols, uint16_t rows);`<br>`void ghostty_terminal_free(GhosttyTerminal terminal);` |
| Resize grid, set cell pixel metrics | `GhosttyResult ghostty_terminal_resize(GhosttyTerminal terminal, uint16_t cols, uint16_t rows, uint32_t cell_width_px, uint32_t cell_height_px);` |
| Feed PTY bytes | `void ghostty_terminal_vt_write(GhosttyTerminal terminal, const uint8_t* data, size_t len);` |
| Options, typed data queries | `GhosttyResult ghostty_terminal_set(GhosttyTerminal terminal, GhosttyTerminalOption option, const void* value);`<br>`GhosttyResult ghostty_terminal_get(GhosttyTerminal terminal, GhosttyTerminalData data, void *out);` |
| Frame lifetime and update | `GhosttyResult ghostty_render_state_new(const GhosttyAllocator* allocator, GhosttyRenderState* state);`<br>`GhosttyResult ghostty_render_state_update(GhosttyRenderState state, GhosttyTerminal terminal);`<br>`void ghostty_render_state_free(GhosttyRenderState state);` |
| Optional split update around terminal lock | `GhosttyResult ghostty_render_state_begin_update(GhosttyRenderState state, GhosttyTerminal terminal);`<br>`GhosttyResult ghostty_render_state_end_update(GhosttyRenderState state);` |
| Frame data and damage acknowledgement | `GhosttyResult ghostty_render_state_get(GhosttyRenderState state, GhosttyRenderStateData data, void* out);`<br>`GhosttyResult ghostty_render_state_clean(GhosttyRenderState state);` |
| Iterate dirty rows | `GhosttyResult ghostty_render_state_row_iterator_new( const GhosttyAllocator* allocator, GhosttyRenderStateRowIterator* out_iterator);`<br>`bool ghostty_render_state_row_iterator_next_dirty( GhosttyRenderStateRowIterator iterator, uint16_t* out_y);`<br>`GhosttyResult ghostty_render_state_row_get( GhosttyRenderStateRowIterator iterator, GhosttyRenderStateRowData data, void* out);`<br>`void ghostty_render_state_row_iterator_free(GhosttyRenderStateRowIterator iterator);` |
| Read render cells | `GhosttyResult ghostty_render_state_row_cells_new( const GhosttyAllocator* allocator, GhosttyRenderStateRowCells* out_cells);`<br>`bool ghostty_render_state_row_cells_next(GhosttyRenderStateRowCells cells);`<br>`GhosttyResult ghostty_render_state_row_cells_get( GhosttyRenderStateRowCells cells, GhosttyRenderStateRowCellsData data, void* out);`<br>`void ghostty_render_state_row_cells_free(GhosttyRenderStateRowCells cells);` |
| Grid, style, Unicode, history | `GhosttyResult ghostty_terminal_grid_ref(GhosttyTerminal terminal, GhosttyPoint point, GhosttyGridRef *out_ref);`<br>`GhosttyResult ghostty_grid_ref_cell(const GhosttyGridRef *ref, GhosttyCell *out_cell);`<br>`GhosttyResult ghostty_cell_get(GhosttyCell cell, GhosttyCellData data, void *out);`<br>`GhosttyResult ghostty_grid_ref_style(const GhosttyGridRef *ref, GhosttyStyle *out_style);`<br>`GhosttyResult ghostty_grid_ref_graphemes(const GhosttyGridRef *ref, uint32_t *buf, size_t buf_len, size_t *out_len);` |
| Key encoder | `GhosttyResult ghostty_key_encoder_new(const GhosttyAllocator *allocator, GhosttyKeyEncoder *encoder);`<br>`GhosttyResult ghostty_key_event_new(const GhosttyAllocator *allocator, GhosttyKeyEvent *event);`<br>`void ghostty_key_encoder_setopt_from_terminal(GhosttyKeyEncoder encoder, GhosttyTerminal terminal);`<br>`GhosttyResult ghostty_key_encoder_encode(GhosttyKeyEncoder encoder, GhosttyKeyEvent event, char *out_buf, size_t out_buf_size, size_t *out_len);`<br>`void ghostty_key_event_free(GhosttyKeyEvent event);`<br>`void ghostty_key_encoder_free(GhosttyKeyEncoder encoder);` |

| Effect registered via `ghostty_terminal_set` | Callback signature |
| --- | --- |
| `GHOSTTY_TERMINAL_OPT_BELL` | `typedef void (*GhosttyTerminalBellFn)(GhosttyTerminal terminal, void* userdata);` |
| `GHOSTTY_TERMINAL_OPT_DESKTOP_NOTIFICATION` | `typedef void (*GhosttyTerminalDesktopNotificationFn)( GhosttyTerminal terminal, void* userdata, const GhosttyTerminalDesktopNotification* notification);` |
| `GHOSTTY_TERMINAL_OPT_SEMANTIC_PROMPT` | `typedef void (*GhosttyTerminalSemanticPromptFn)( GhosttyTerminal terminal, void* userdata, const GhosttyTerminalSemanticPrompt* event);` |

**Damage and reconnect.** Query `GHOSTTY_RENDER_STATE_DATA_DIRTY` for false/partial/full, attach a row iterator via `GHOSTTY_RENDER_STATE_DATA_ROW_ITERATOR`, then read changed row cells. Query `GHOSTTY_RENDER_STATE_DATA_CURSOR` for the sized cursor struct, including viewport position and visibility. After consuming a complete frame, `ghostty_render_state_clean` clears global and row damage. Have the daemon assign its own generation to a captured frame before clearing it. Slow or reconnecting clients need a full snapshot if they miss retained generations.

**Cell and history access.** Render rows expose `GHOSTTY_RENDER_STATE_ROW_CELLS_DATA_STYLE`, `…_GRAPHEMES_LEN`, and `…_GRAPHEMES_BUF`. Allocate the actual reported number of codepoints for a cluster. For overlay reads use `GHOSTTY_TERMINAL_DATA_SCROLLBACK_ROWS` (size_t), `GHOSTTY_POINT_TAG_HISTORY` (historical y), and `GHOSTTY_POINT_TAG_ACTIVE` (live y). Use `GHOSTTY_CELL_DATA_CODEPOINT` for the first scalar, `GHOSTTY_CELL_DATA_WIDE` for width and spacer status, and `GhosttyStyle` for RGB/palette tags and flags. Copy bounded slices before mutating the terminal or releasing the lock. A coordinate can move or expire as history advances.

**Effects.** The semantic-prompt callback supplies a kind, optional exit code, and borrowed strings. The desktop-notification callback carries a title and body. BEL has a dedicated callback. The upstream source also exercises semantic-prompt callbacks in tests. Phase 1 should start with these registrations and build a daemon-side command-block index from observed events. Shells can omit events or redraw a prompt. Bound the index to retained history, and treat all terminal signals as untrusted display data. No parallel OSC scanner is indicated for the three requested signals at this pin. [Upstream callback implementation and tests](https://github.com/ghostty-org/ghostty/blob/83fb95624b0439ee660c2679b43b38c8b63769cd/src/terminal/c/terminal.zig)
