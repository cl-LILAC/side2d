# Phase 3B review handoff

Clean local and tracking main were both at `bd220fa`. Created the feature branch with `git switch -c feat/phase3b-editor-mcp`. The 13 baseline tests passed in 2.81 s on Wayland. The local `tools/build.sh` guard returned 75 with 4.2 GiB available against the 8 GiB admission threshold. Builds use the authorized Chungus2 compute lease, four workers and the cached pinned Ghostty artifact. Each build removes scratch and releases the lease before source work resumes.

## M1 · 2a38f88 · passed

`.tools/phase3b/build-cycle M1` built against the pinned runtime and six grammar archives. Remote CTest took 0.51 s with six display suites skipped. `switchyard lease status chungus2` confirmed free. `.tools/phase3b/gate M1` ran the returned binaries using the relocated CMake test descriptors, once with `SDL_VIDEO_DRIVER=wayland` and once with `SDL_VIDEO_DRIVER=x11`. All 15 suites passed in 2.96 s and 3.17 s respectively. The syntax fixture verified token ranges and definition movement before and after edits, undo and redo. The desktop fixture rendered C++, moved between definitions and changed a line with cc.

## M2 · 3508d0e · passed

`.tools/phase3b/build-cycle M2` completed its headless CTest run in 0.58 s. The lease returned to free. `.tools/phase3b/gate M2` passed 17/17 on Wayland (3.05 s) and X11 (3.32 s). The daemon fixture verified ignore rules, fuzzy file matches, Unicode grep columns and AST symbols. The GPU fixture sent Ctrl+P and Ctrl+Shift+F through the default UI and checked the open path and byte offset. Workspace scans are bounded, and the file index refreshes after two seconds.

## M3 · 70390f7 · passed

`.tools/phase3b/build-cycle M3` completed remote CTest in 0.58 s. Switchyard confirmed release. `.tools/phase3b/gate M3` passed 19/19 locally on Wayland (3.24 s) and X11 (3.33 s). New proposals require the current revision, including when a stale submission touches a disjoint range. The daemon test covered both stale cases, independent accept/reject, undo and offset adjustment, atomic external replacement of a clean file, and two separated disk reconciliation hunks against unsaved text. The desktop test exercised hunk navigation, rejection and acceptance on both displays. Pending proposals live for the daemon lifetime.

## M4 · d17ec49 · passed

`.tools/phase3b/build-cycle M4` exposed an incompatible implicit JSON/string comparison. After release, an explicit URI string conversion fixed it. `.tools/phase3b/build-cycle M4-fix` passed all 12 headless tests (0.90 s total). Switchyard reported free after both cycles. `.tools/phase3b/gate M4` passed 21/21 on Wayland (4.06 s) and X11 (4.44 s). The Python language server held a hover pending while another client completed a buffer listing. Tests also checked UTF-16 diagnostic conversion, definition and completion, and exercised the diagnostic indicator, hover popup, gd and Ctrl+Space through SDL.

## M5 · e624efc · passed

`.tools/phase3b/build-cycle M5` passed 14 headless suites (1.13 s including the ten display skips). `PYTHONDONTWRITEBYTECODE=1 .tools/phase3b/gate M5` passed on both workstation displays. The final cycle added a one-shot stdio pipe check, pointer input on the question overlay, and a navigation check against a running editor. `.tools/phase3b/build-cycle M5-final` passed remote CTest in 1.05 s. Switchyard reported the Chungus2 lease free after each build and scratch cleanup.

The first extended mouse fixture checked a copy of the prompt taken before the click handler ran. Checking the daemon acknowledgement fixed the assertion. The isolated Wayland rerun passed in 0.47 s. The final command `PYTHONDONTWRITEBYTECODE=1 .tools/phase3b/gate M5-review` passed **24/24 on Wayland in 4.51 s and 24/24 on X11 in 4.70 s**, with zero skips. Each run used the returned binaries on steam-machine1. The desktop fixture followed an MCP navigation request into a different file, highlighted a multibyte span, and read that selection back over MCP. It exercised number-key and mouse answers and Escape cancellation.

The stdio fixture verified negotiation, tool/resource discovery, unsaved selection reads, proposal submission, context, navigation, annotations and both terminal permission settings. A successful Lua reload announced a changed tool list. A syntax-invalid reload preserved the previously callable handler. Prompt checks covered stale epochs, duplicate answer IDs, competing answers, client cancellation and bridge disconnect. Pending prompts live in daemon memory and the replay cache keeps the most recent 1,024 resolutions. MCP terminal inspection requires the daemon flag `--allow-mcp-terminal-read`.

### Selection versus disk

Ran `PYTHONDONTWRITEBYTECODE=1 python3 tests/mcp_benchmark.py .tools/phase3b/side2d` on steam-machine1. Both trials changed one return value in the same 6,090-byte file and preserved a separate unsaved line. The fixture accepted the target edit, rejected the extra disk hunk where applicable, and checked the complete final buffer in both trials.

| Edit path | Agent operations | Bytes exchanged | Hunks to review |
| --- | ---: | ---: | ---: |
| Read selection and propose through MCP | 2 | 1,167 | 1 |
| Read and rewrite whole file on disk | 2 | 12,180 | 2 |

MCP bytes count newline-delimited JSON requests and responses, including both result representations. Disk bytes count file contents read and written. Both measurements exclude fixture setup, handshakes, review actions and verification reads. Results describe this edit and fixture.

### Review and reproduction

Compare `git diff bd220fa...feat/phase3b-editor-mcp`. All five implementation commits are local. The protected specification, implementation plan, spikes and earlier delegate files match the base. The build and display logs and returned binaries remain under the ignored `.tools/phase3b/` directory.

For a fresh local build with enough memory, run `tools/build.sh`. Then run the generated suites against each desktop driver:

```sh
for driver in wayland x11; do
  SDL_VIDEO_DRIVER="$driver" .tools/cmake-3.31.6-linux-x86_64/bin/ctest --test-dir build --output-on-failure || break
done
```

The stdio entry point for a native harness is `side2ctl --socket <daemon-socket> mcp`. The MCP gate exercised that executable directly. The LSP protocol gate used the checked-in deterministic mock.
