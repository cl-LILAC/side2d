# Autonomous milestone checkpoints

Base `121bdfb`, branch `feat/phase2-autonomous`. Local commits only.

## M1 · 2d3cafc · passed

The fast-forward pull reported up to date. `tools/build.sh` deferred with exit 75 (3.3 GiB available, 8 GiB required). `.tools/phase2/build-cycle M1` used Switchyard compute run on Chungus2, disposable scratch, the portable toolchain and guarded `tools/build.sh` with four workers. Remote CTest passed seven suites in 0.34 s and skipped the display test. Scratch was removed and the lease released. A quoting error while drafting this log repeated the verification. Switchyard confirmed release again and Git still showed the milestone commit at HEAD.

`.tools/phase2/local-gates multi_window` ran all seven Phase 1 suites and the new GPU test on steam-machine1. Seeded hydration took 0.562 ms. Both Wayland and X11 presented three frames on each of two windows with one device initialization. The next process restored both windows, closed the secondary and presented through frame seven on the primary. The third process restored just the primary. Ctrl+Shift+N opens another workspace view.


## M2 · f7bd436 · passed

`.tools/phase2/build-cycle M2` passed seven headless suites, with two GPU suites deferred to the workstation (0.35 s remote CTest). `.tools/phase2/local-gates multi_window pane_modules` passed on both display drivers. Seeded hydration was 0.760 ms. Five presented frames exercised the SDF primitives, a click selecting the second real PTY, a syntax-broken pane beside a working timeline, and successful reload with both state-table identities intact. Switchyard reported free after scratch cleanup.

## M3 · cd765f5 · passed

`.tools/phase2/build-cycle M3` built with system shaderc and a cached, pinned Ghostty library from the previous guarded build. Remote CTest passed seven headless tests (three display tests skipped) in 0.37 s. `.tools/phase2/local-gates multi_window pane_modules shader_effects` passed on steam-machine1. Both display drivers presented five CRT-enabled frames. Wayland readback changed from BGRA `bb4488ff` to `93356bff` with CRT. A probe of source texture, float uniform and cursor produced `bbaf4cff`, unchanged through a GLSL syntax error. Red then decayed 76 → 38 → 19 → 9 → 4 with history enabled. X11 showed the same decay. Both static windows used zero CPU ticks in 0.5 s. Switchyard confirmed release.

## M4 · 209f109 · passed

`.tools/phase2/build-cycle M4` passed seven headless suites in 0.52 s and returned the binaries and generated CTest descriptors. Scratch was removed and Switchyard reported free. On steam-machine1, `.tools/phase2/local-gates multi_window pane_modules shader_effects terminal_overlays` passed on Wayland and X11. A real shell produced completed blocks with exit codes 0 and 2. Both clients resolved a relative link and a simulated click moved the editor to UTF-8 byte 14 (line 3, column 5). The workstation CTest descriptors were relocated to the returned binaries and local source tree. `.tools/cmake-3.31.6-linux-x86_64/bin/ctest --test-dir .tools/phase2/ctest --output-on-failure` passed all 11 suites in 2.65 s, with zero skipped.

## M5 · c23853a · passed

The daemon stores inverse UTF-8 edits with a limit of 256 changes and 8 MiB of replacement bytes per buffer in each direction. Undo and redo advance the revision, restore the cursor, and compare the restored content version with the saved version. Journal compaction retains both stacks. File jumps use the daemon's updated line-start index. The default UI starts the editor in Normal mode. Press `i` to insert, Escape to return to Normal, `v` for a selection, and `:` for a file command. The Lua keymap and its mode pill reload with Ctrl+Shift+R.

`.tools/phase2/build-cycle M5` passed all eight headless tests on Chungus2 in a 0.47 s CTest run. Five desktop tests skipped on that headless host. Scratch was removed and `switchyard lease status chungus2` reported free. With the returned binaries and relocated descriptors, `.tools/cmake-3.31.6-linux-x86_64/bin/ctest --test-dir .tools/phase2/ctest --output-on-failure` passed **13/13** on steam-machine1 in **2.73 s**, with zero skipped. The new daemon test exercised stale revisions, UTF-8 line lookup, undo across save/compaction, two abrupt restarts and invalidation of redo after a new edit.

`.tools/phase2/local-gates multi_window pane_modules shader_effects terminal_overlays modal_editor` also passed. Ten modal editor frames on each of Wayland and X11 exercised insertion, Visual selection across a multibyte character, hot reload while selected, deletion, undo/redo, linewise yank/paste, motion, save and reopening the unsaved buffer. The Phase 1 hydration fixture took 0.719 ms. The workstation binaries and per-milestone local logs are under the ignored `.tools/phase2/` directory.

## Review handoff

Local branch `feat/phase2-autonomous` starts at `121bdfb`. To review all changes, run `git diff 121bdfb...feat/phase2-autonomous`. The repo's standard build and test entry point is `tools/build.sh`; GPU suites need a live desktop display. This run used the permitted Switchyard offload after the workstation memory guard deferred. The five implementation commits are listed above. Documentation checkpoints record the commit IDs after verification.
