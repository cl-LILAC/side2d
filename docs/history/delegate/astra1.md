# Delegation Brief — Astra #1: SIDE2 Phase 0 Feasibility Spikes

**Repo:** `/home/swatson/Repos/side2`
**Context docs (read first, do not modify):**
- `/home/swatson/Repos/side2/SPEC.md`
- `/home/swatson/Repos/side2/IMPLEMENTATION_PLAN.md`

---

## Objective

Execute **Phase 0 (Feasibility Spikes)** of SIDE2 to de-risk the two external interfaces before Phase 1 implementation begins:

1. **Spike 0A (`spikes/phase0-vt/`):** Prove building and linking Ghostty's `libghostty-vt` (`ghostty-vt-static`) from a C++20 CMake project on `steam-machine`, and verify its exact C API surface against SIDE2's rendering, scrollback, and overlay requirements.
2. **Spike 0B (`spikes/phase0-hooks/`):** Verify the **strictly ToS-safe, official documented lifecycle hook contracts** for `claude`, `codex`, and `agy` on this machine, and produce a concrete payload/cancellation specification for `side2-hook` and `side2d`.

You are **only** doing Phase 0 research, isolated spikes, and findings documentation. A reviewer will inspect your output before Phase 1 begins.

---

## Hard Guardrails (Mandatory)

- **Workspace confinement:** Only create/edit files inside `/home/swatson/Repos/side2`. Do **not** edit anything in `~/` (especially `~/.claude/`, `~/.codex/`, `~/.gemini/`, `~/.local/bin/moshi*`, or `~/Documents/SilverBulletAiMemory/`).
- **Do NOT edit spec/plan docs or commit:** Leave `SPEC.md`, `IMPLEMENTATION_PLAN.md`, and `IN_PROGRESS_SPEC.md` untouched. Do **not** run `git commit` or `git push`. Put any proposed spec/plan refinements in your final report (`delegate/astra1-report.md`).
- **No `sudo` / no system package mutations:** Do not run `sudo`, `pacman`, or mutate `/usr` or `~/.local/bin`.
- **Host memory budget (`agent-heavy`):** Wrap all native CMake/Ninja/Zig/compiler builds in `~/.local/bin/agent-heavy` with bounded parallelism (`-j4` / `--parallel 4`), e.g.:
  ```sh
  ~/.local/bin/agent-heavy cmake --build build --parallel 4
  ```
  - If `agent-heavy` exits with code **75** (busy/memory pressure), do **not** retry in a loop and do **not** bypass it. Stop, document the deferral in `delegate/astra1-report.md`, and complete any non-build documentation work you can.
  - If a Zig build legitimately needs > 6 GiB (with observed OOM evidence), stop and report the exact peak/error rather than silently raising limits.
- **Strict Provider ToS & Credential Hygiene:**
  - Never read, inspect, log, or transmit API keys, OAuth tokens, cookies, auth files, or private/undocumented endpoints for Anthropic, OpenAI, or Google.
  - Only use installed official CLI help/versions (`--version`, `--help`), official public documentation, local official skill/docs files (e.g., `~/.gemini/antigravity-cli/builtin/skills/agy-customizations/docs/hooks.md`), and isolated project-local scratch configs inside `spikes/phase0-hooks/`.
- **Local-only:** Do not SSH, ADB, or access any other host/device on the network.

---

## Environment Notes (`steam-machine`, observed 2026-12-09)

- **Present on `PATH`:** `clang++`, `g++`, `lld`, `make`, `pkg-config`, `vulkan` (1.4.363), `sdl3` (3.4.20), `freetype2` (26.7.20), `harfbuzz` (15.2.0), `luajit` (2.1), `shaderc` (2026.4.1), `uv`, `podman`, `claude`, `codex`, `agy` (in `~/.local/bin/`).
- **Missing on `PATH` as of 2026-12-09:** `cmake`, `ninja`, `zig`, `vulkan-headers` (`/usr/include/vulkan/vulkan.h`).
- **How to handle missing build tools for Spike 0A:**
  1. First check `command -v cmake ninja zig` in case Simon installed them after this brief was written.
  2. For any tool still missing (`cmake`, `ninja`, and the **exact Zig version** pinned by Ghostty's `build.zig.zon`), download official Linux x86_64 portable release tarballs into `/home/swatson/Repos/side2/.tools/` (gitignored) and prepend `.tools/.../bin` to `PATH` inside your spike build script.
  3. Note: Spike 0A does **not** require `vulkan-headers` (no Vulkan rendering in Phase 0), though you should note in your report whether `/usr/include/vulkan/vulkan.h` is still absent so Simon knows before Phase 1.

---

## Deliverables

### Deliverable 1: Repo `.gitignore`
Create `/home/swatson/Repos/side2/.gitignore` ignoring:
- `.tools/`
- `build/`, `cmake-build-*/`, `spikes/*/build/`, `spikes/*/.zig-cache/`, `spikes/*/zig-out/`
- `spikes/phase0-hooks/logs/`, `spikes/phase0-hooks/sandbox/`
- Standard C++/editor swap/artifact files (`*.o`, `*.a`, `*.swp`, `.DS_Store`, `compile_commands.json` if generated in build dir)

### Deliverable 2: Spike 0A — `libghostty-vt` C++20 CMake Smoke (`spikes/phase0-vt/`)
Build a clean, minimal, reproducible C++20 project in `spikes/phase0-vt/`:

1. **Pinned Build Integration:**
   - Fetch or pin a specific Ghostty tag/commit (document the exact commit SHA and required Zig version).
   - Link `ghostty-vt-static` (or whatever exact CMake/Zig static target Ghostty exports in that pinned revision) into a C++20 executable `vt_smoke` built with `clang++` + Ninja/CMake (under `~/.local/bin/agent-heavy`).
   - Provide a small reproducible helper script `spikes/phase0-vt/run_smoke.sh` that configures (if needed), builds under `agent-heavy`, and runs `vt_smoke`.
2. **Real PTY + VT API Verification (`vt_smoke`):**
   - Spawn a real local PTY (`forkpty`) or drive deterministic byte streams through a real PTY so PTY + `libghostty-vt` integration is genuinely exercised.
   - Feed and verify all four scenarios:
     1. **SGR + Unicode:** 24-bit truecolor RGB, indexed palette colors, bold/italic/underline/inverse attributes, UTF-8 multibyte + wide characters (e.g., CJK/emoji).
     2. **Dynamic Screen & Damage Tracking:** Cursor positioning, screen edits, and alternate-screen enter/exit (like a TUI app); verify the exact `libghostty-vt` dirty-row / render-state API for incremental updates.
     3. **Scrollback:** Emit more lines than viewport rows and verify how `libghostty-vt` exposes scrollback length and historical row reads (needed for LuaJIT terminal overlays and phone scrollback).
     4. **Terminal Signals (OSC-133, OSC-9, BEL):** Emit `OSC 133;A/B/C/D;0` shell integration markers, `OSC 9;test notification`, and `BEL (\x07)`. Explicitly test whether `libghostty-vt`'s C API surfaces these via callbacks/query functions OR if `side2d` should tap/parse them on the PTY stream alongside `libghostty-vt`.
   - Exit `0` only if programmatic assertions pass for scenarios 1–3 and scenario 4's observed behavior is deterministically verified.
3. **Findings Document (`spikes/phase0-vt/FINDINGS.md`):**
   - Exact Ghostty commit/tag, Zig version, CMake/Ninja versions, and clean vs. incremental build timings.
   - Concrete C API reference table mapping each SIDE2 need (create/free, resize, `vt_write`, dirty rows/render state, cell codepoints/colors/attrs, cursor state, scrollback, OSC-133/OSC-9/BEL, key encoding if provided) to exact `<ghostty/vt.h>` symbols and signatures observed in the actual headers.
   - Any build caveats, memory peaks, static library size, or API gaps/workarounds needed for Phase 1.

### Deliverable 3: Spike 0B — ToS-Safe Official Harness Hooks Verification (`spikes/phase0-hooks/`)
Investigate and verify official hook integration for **`claude`**, **`codex`**, and **`agy`** without mutating any user-global configs:

1. **Hook Logger Prototype (`spikes/phase0-hooks/side2-hook-logger.py` or `.sh`):**
   - A tiny, self-contained executable that reads `stdin`, captures `SIDE2_SESSION_ID`, CLI args, UTC timestamp, and raw JSON payload into `spikes/phase0-hooks/logs/<harness>.jsonl`, and prints a valid fail-open/no-op response on `stdout` (respecting each harness's strict stdout schema—e.g., `agy`'s strict protojson!).
2. **Per-Harness Verification (`claude`, `codex`, `agy`):**
   - Record installed binary versions (`claude --version`, `codex --version`, `agy --version`).
   - Document exact official hook config locations (user-global vs. project-local), event names, matchers, timeout defaults, `stdin` JSON schemas, and `stdout` control contracts for:
     - **Permission prompts** (`PermissionRequest` / `PreToolUse`),
     - **Structured user questions** (`AskUserQuestion` in `claude`, `ask_question` in `agy`, equivalent in `codex` if any),
     - **Attention / turn-end signals** (`Notification`, `Stop`, `notify`, OSC-9/BEL).
   - **Empirical vs. Doc Clarity:** Where safely testable in an isolated scratch directory under `spikes/phase0-hooks/sandbox/` using project-local config **without** touching global user configs and **without** risking unwanted external side effects, capture real empirical hook invocations (e.g., verifying `SIDE2_SESSION_ID` env propagation and exact `stdin` JSON keys). If a harness requires interactive trust/approval or would consume nontrivial session setup to trigger a specific prompt type, test what is cleanly scriptable and **explicitly label** each schema detail as either `Verified empirically (this host)` or `Verified from official docs/source`. Never guess or blur the two.
   - **Stale-Tap & Cancellation Analysis:** For each harness, analyze the exact lifecycle when:
     - A prompt fires while Simon is away → phone card appears.
     - Simon answers at the desktop instead → how does `side2d` detect resolution immediately (e.g., `PostToolUse`, PTY input, VT screen change) and invalidate the phone card via `(prompt_epoch, vt_screen_digest)`?
     - Can `PermissionRequest` hooks safely block waiting for a phone answer with desktop-cancel fallback, or is passive notification + epoch-guarded PTY routing safer for v1? Give a concrete recommendation per harness with tradeoffs.
3. **Findings Document (`spikes/phase0-hooks/FINDINGS.md`):**
   - Unified comparison matrix across `claude`, `codex`, and `agy`.
   - Exact sanitized JSON payload examples (stdin + valid stdout) for each harness.
   - Recommended `side2-hook` CLI interface, Unix socket wire message schema, and per-harness answer-routing strategy for Phase 4.

### Deliverable 4: Executive Handoff Report (`delegate/astra1-report.md`)
Write a concise, high-signal review report containing:
- **Status summary** (Pass / Partial / Blocked per deliverable).
- **Exact verification commands & observed outputs** (build times, `vt_smoke` exit code & summary output, CLI versions, empirical hook test results).
- **Key findings & surprises** (especially anything about `libghostty-vt` API gaps, Zig version pinning, or harness hook quirks).
- **Proposed updates to `SPEC.md` / `IMPLEMENTATION_PLAN.md`** (bulleted diff suggestions for review—remember not to edit those files directly).
- **Explicit prerequisites for Phase 1** (e.g., exact `pacman` packages or `.tools/` reuse recommended before starting Phase 1).

---

## Stopping Conditions

1. **Normal completion:** All four deliverables exist, `spikes/phase0-vt/run_smoke.sh` runs cleanly and exits `0` under `agent-heavy`, `spikes/phase0-hooks/FINDINGS.md` covers all three harnesses with strict empirical-vs-docs labeling, and `delegate/astra1-report.md` is written.
2. **Early stop (blocked):** If you hit an unrecoverable blocker—such as `agent-heavy` returning exit 75, no network access to fetch Ghostty/Zig, or a Zig/Ghostty upstream build breakage that cannot be resolved cleanly within a pinned commit—stop immediately, do **not** hack around guardrails, and write a clear blocker section in `delegate/astra1-report.md` detailing the exact command, error output, and smallest unblock step needed from Simon.
