# Phase 1A review · headless daemon and local IPC

## Deliverables

| Deliverable | Implementation |
| --- | --- |
| Native build | [Root CMake](../CMakeLists.txt) and [guarded build runner](../tools/build.sh). C++20, Clang, Ninja and pinned Ghostty v1.4.0. Desktop-client option defaults off. |
| Shared library | [Message declarations](../shared/protocol.hpp), [binary codec](../shared/protocol.cpp) and [Unix socket helpers](../shared/io.hpp). |
| Daemon and CLI | [Event loop](../daemon/server.cpp), [PTY and Ghostty integration](../daemon/terminal.cpp), [durable buffer and layout store](../daemon/store.cpp), [inspection CLI](../tools/side2ctl.cpp). |
| Acceptance tests | [Headless test executable](../tests/daemon_tests.cpp). Each suite launches a real daemon in a private temporary directory. |

## Build and verification

On steam-machine, `tools/build.sh` exited 75 before compilation. The guard measured 3.6 GiB available against an 8.0 GiB minimum. The build ran on Chungus2 under a Switchyard compute lease with the same guard, a 6 GiB job limit, zero build swap and at most four workers.

From the leased scratch checkout, the following commands used the scratch-local copy of the guard. Times include configuration, build and CTest.

```sh
time env HOME="$PWD/../probe-home" tools/build.sh
time env HOME="$PWD/../probe-home" tools/build.sh
touch daemon/server.cpp
time env HOME="$PWD/../probe-home" tools/build.sh
```

| Chungus2 run | Wall time | Result |
| --- | ---: | --- |
| Clean build, empty build directory and Zig cache, portable tools already unpacked | 122.497 s | 5/5 passed. Observed cgroup memory peak was 2,514,178,048 bytes (2.34 GiB). |
| No source changes | 0.356 s | 5/5 passed |
| Recompile server translation unit and relink daemon | 1.996 s | 5/5 passed |

The daemon, CLI and test executable were copied to the workstation's ignored `.tools/phase1a/` directory. SHA-256 digests matched for all three. The following workstation run exited zero and printed `PASS` for each suite. The test harness checked child cleanup and the final check found no test directories.

```sh
cd .tools/phase1a
set -e
for suite in codec terminal buffers reconnect lag; do
    ./side2_daemon_tests "$suite" "$PWD/side2d"
done
test -z "$(find . -maxdepth 1 -name '.side2-test-*' -print -quit)"
```

An additional workstation CLI smoke run started a private daemon and ran `status`, `buf-open`, `term-new /bin/sh -c 'exit 0'`, `buf-list` and `term-list`. It reported an initially empty workspace, scratch buffer 1 at revision 1 and an exited 80×24 terminal. The daemon removed the socket on shutdown. The remote scratch directory was removed and Switchyard confirmed lease release.

## Phase 1B client integration

Link `side2_shared` and include `shared/io.hpp`. Call `connect_local(default_socket())`, then send a `Packet{RequestId{1}, Hello{protocol_version, "side2"}}`. Expect `Welcome` with a new incarnation ID on each daemon restart. Scope session, buffer and request state to that incarnation. Use the welcome summaries and layout to decide which terminal to attach and which buffer to fetch.

- **Framing.** Four big-endian length bytes, excluding the prefix. The payload contains a big-endian u16 opcode, u64 request ID and fields in the order in the declarations. Strings and arrays have u32 lengths. Booleans and optional presence flags use one byte. The maximum payload is 16 MiB. `encode` includes the prefix. `payload_size` validates it. Pass only the payload to `decode`. `send_packet` and `receive_packet` are blocking conveniences for CLI/tests. A GUI can accumulate partial frames on its socket reader and decode complete payloads.
- **Correlation.** Reserve request ID zero for server events and fatal framing errors. Match nonzero IDs to outstanding requests. Events can arrive before the reply to the operation that caused them. Apply an originating client's edit once by revision. `ErrorResponse` carries a structured code. A revision conflict specifically returns `BufferEditResult{ok=false, buffer_rev=current, error=RevisionConflict}`.
- **Terminals.** `TerminalCreate` uses direct argv execution, subscribes the creator and returns an initial full frame. `TerminalAttach` subscribes another connection. Send generation zero for first hydration. Otherwise supply the last fully applied generation. A retained interval yields the newest replacement for every affected row, plus current screen and cursor metadata. A lost interval, intervening full redraw or different geometry yields a full frame. Replace each listed row by its zero-based index, clear the previous grid for a full frame, and remember the new generation. History is a separate bounded query relative to the oldest retained row. Terminal signals are ephemeral pushes.
- **Input.** Send committed bytes through `TerminalInputBytes` or a physical event through `TerminalKeyEvent`. Key, action and modifier values come from the pinned public `<ghostty/vt/key/event.h>` header, available via the shared CMake target. Supply unmodified UTF-8 text for printable keys. The daemon owns mode-dependent encoding. `TerminalDetach` leaves the child running. `TerminalClose` signals a live child (default SIGHUP); after exit its final grid remains inspectable until a close removes it.
- **Buffers.** Open a canonical path or pass an empty string for scratch. `BufferGet` returns content, dirty flag, current revision and cursor byte offset. All edit ranges are half-open UTF-8 byte offsets. A cursor-only edit can use an empty replacement and an empty range. Saves also advance the revision. On an unexpected revision or a Save As notification, fetch the current snapshot. Explicit close discards the open buffer and its recovery state.
- **Layout.** The daemon accepts an opaque UTF-8 layout blob and assigns its revision. A successful set persists before replying or broadcasting. Each UI owns the meaning of its layout data.

## Evidence and operating limits

The tests cover fragmented framing, oversized-frame rejection, peer UID and socket modes; styled Unicode and erased cells; dirty-row replay; structured keys; PTY environment/cwd, handling exit and signals; scrollback; canonical file identity and revision conflicts; durable save, SIGKILL restart and torn journal-tail recovery; full client disconnect and response to the original waiting shell; stale-generation fallback and eviction of a slow reader while another client continues.

The v1 store bounds individual text buffers at 8 MiB and layouts at 1 MiB. Per-connection queued output is capped at 24 MiB and pending PTY input at 1 MiB. A screen may contain up to 32,768 cells and 512 rows or columns. Each terminal retains 32 frame deltas and 256 shell command-block records. The protocol exposes live shell markers and historical cells. The command-block index remains internal for Phase 1A.

Buffer journals persist acknowledged edits and cursor positions using synchronous writes. Save atomically replaces the text file, records the clean state and compacts the journal. A crash between the file rename and journal acknowledgement can conservatively recover the already-saved content as dirty. Storage latency on slow filesystems and simultaneous large-buffer workloads are relevant follow-up measurements for the single-threaded event loop. PTY continuity covers desktop disconnect and rebuild; daemon restart restores buffers/layout and starts a new terminal incarnation.
