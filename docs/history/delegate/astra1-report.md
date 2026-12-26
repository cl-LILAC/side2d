# Astra 1 handoff · SIDE2 Phase 0

**The VT build and all four PTY tests passed.** Chungus2 built the executable under a Switchyard compute lease. The same executable passed on steam-machine1. The hook spike demonstrated real Claude startup hooks in isolation. Live native question delivery, permission resolution and desktop/phone cancellation remain unverified.

| Deliverable | Status | Evidence |
| --- | --- | --- |
| Repo ignore rules | Pass | All 13 representative tool, build, scratch, log and editor paths tested with `git check-ignore` matched. |
| 0A · C++20 VT smoke | Pass · leased build and workstation runtime | [Build runner](../spikes/phase0-vt/run_smoke.sh) and [API table and measurements](../spikes/phase0-vt/FINDINGS.md). Static Ghostty linkage confirmed. |
| 0B · Harness hooks | Partial · documentary contract for all three | [Comparison, JSON examples, wire protocol and cancellation design](../spikes/phase0-hooks/FINDINGS.md). Two real Claude events; five synthetic logger cases passed. Codex project trust and Antigravity sign-in prevented live samples in the disposable profiles. |
| Reviewer handoff | Pass | This report records observed results, open gates and proposed spec changes. |

## 0A · Build and runtime verification

On steam-machine1 the initial build stopped at guard admission (exit 75, 4.4 GiB available, 8.0 GiB required). With the subsequent offload authorization, Switchyard granted Chungus2, where Bash timed `spikes/phase0-vt/run_smoke.sh` in a disposable home containing a copy of the workstation's guard. The clean run took **128.886 s**, the warm no-change run **0.122 s**, and a C++-only recompile, relink and smoke **0.421 s**. All exited 0. The observed clean-build cgroup peak was **2.73 GiB**, with a 6 GiB job limit. Local compilation timing remains open.

The archive measured **21,567,560 bytes**. The returned binary passed the same PTY checks on steam-machine1:

```text
$ .tools/chungus2/vt_smoke
PASS SGR, RGB, indexed palette, UTF-8 and wide cells
PASS damage, cursor, alternate screen and primary restoration
PASS scrollback length and history reads
PASS OSC 133 A/B/C/D;0, OSC 9 and BEL callbacks
```

Remote scratch was removed and the compute lease was released.

| Verification command | Observation |
| --- | --- |
| `command -v cmake ninja zig` before bootstrap | All absent from the original PATH. |
| `.tools/cmake-3.31.6-linux-x86_64/bin/cmake --version` | CMake 3.31.6 |
| `.tools/bin/ninja --version` | 1.12.1 |
| `.tools/zig-x86_64-linux-0.17.0/zig version` | 0.17.0 |
| `clang++ --version` | Clang 23.1.5 |
| `test -f /usr/include/vulkan/vulkan.h` | Absent. Vulkan pkg-config reports 1.4.363. |

Ghostty v1.4.0, commit `83fb95624b0439ee660c2679b43b38c8b63769cd`, exports the expected `ghostty-vt-static` target. The headers provide dirty-row iteration, a frame-clean call, history coordinates, OSC 133 semantic events with optional exit status, OSC 9 notifications, and BEL callbacks. The smoke exercised all three callbacks, including the command exit code and the distinction between a standalone bell and an OSC terminator.

## 0B · Verification

The installed official binaries reported `claude --version` → `2.1.340 (Claude Code)`, `codex --version` → `codex-cli 0.175.0`, and `agy --version` → `1.5.27`. Version/help checks used empty spike-local homes and a cleared environment.

```text
$ spikes/phase0-hooks/probe_claude.sh
Setup keys=cwd,hook_event_name,session_id,transcript_path,trigger
SessionStart keys=cwd,hook_event_name,session_id,source,transcript_path

$ python3 spikes/phase0-hooks/test_logger.py
PASS 5 fixture transports, replies, session tags and raw records
```

The first command runs the installed CLI's init-only mode offline. It verifies the environment tag on both events. The second runs the Python logger only. Neither test measures permission handling. The isolated Codex and Antigravity startup checks used these inner commands under an eight-second timeout and Bubblewrap with an empty home and private network:

```sh
codex exec --skip-git-repo-check --ephemeral "Phase 0 startup fixture"
agy -p "Phase 0 startup fixture" --print-timeout 3s
```

Codex reported that untrusted project-local configuration was disabled. Antigravity requested authentication in its empty profile. Both were stopped by the outer timeout (124), with zero tagged hook invocations. These results describe only the disposable profiles. All harness checks ran locally with disposable profiles, without signing in or running model inference.

## Proposed edits for review

- **SPEC §3.** Pin the verified Ghostty revision. Let the daemon capture damage once per generation, then retain deltas or send a full snapshot to clients that fall behind. Build OSC 133 blocks from callbacks and tolerate missing/repeated shell markers.
- **SPEC §7.** Split notification cards from actionable cards. Require an identifiable pending request with a single completion path for an automatic answer. PTY input and screen observation alone leave a race between digest validation and the child consuming a key. Preserve direct mobile terminal access.
- **IMPLEMENTATION_PLAN Phase 0/4.** Count startup hooks, interactive permission requests, synchronous questions and asynchronous question publication as separate evidence. In Codex, async post-tool success can mean the question was published. In Claude, PermissionRequest lacks a tool-use ID. In Antigravity, confirm the installed version's PreToolUse decision semantics before registering a passive observer.
- **Phase 4 gate.** Prove duplicate taps, desktop-first resolution, denial/Escape, disconnect, and consecutive visually identical prompts. Use a SIDE2-owned MCP question for the first end-to-end one-tap test. A named native adapter can become actionable after its own answer/cancel path passes.

## Phase 1 prerequisites

1. Reuse the verified static CMake target and the portable tools in `.tools/`. Keep Zig exactly at 0.17.0 for this pin.
2. Supply the Vulkan development headers (`vulkan-headers` on Arch) before compiling the renderer. The VT smoke itself needs only Clang, CMake/Ninja, Zig, libc/PTYS and upstream sources.
3. Keep interactive native-harness assertions open for separately authorized sessions. They need no credentials or provider integration in the Phase 1 daemon/GUI rebuild test; a local prompt-waiting process can exercise that gate.
