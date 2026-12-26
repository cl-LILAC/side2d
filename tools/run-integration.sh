#!/usr/bin/env bash
# Run every Python/Node integration suite in tests/ against a built side2d.
#
# Usage:
#   tools/run-integration.sh [path-to-side2d] [suite ...]
#
# With no suite names, every suite runs. Each suite gets its own log and a
# time limit; the script exits non-zero if any suite fails or times out.
#
# Environment:
#   SIDE2_SUITE_TIMEOUT=900   Seconds allowed per suite
#   SIDE2_KEEP_LOGS=1         Keep the scratch directory (logs) on success
#
# The suites start disposable daemons. They never talk to a running side2d:
# HOME and the XDG directories point at a scratch directory, and every
# SIDE2_* variable inherited from the calling shell is removed.
set -uo pipefail

ROOT=$(cd -- "$(dirname -- "$0")/.." && pwd)
BIN=${1:-$ROOT/build/side2d}
[[ $# -gt 0 ]] && shift
ONLY=("$@")
TIMEOUT=${SIDE2_SUITE_TIMEOUT:-900}

[[ -x $BIN ]] || { echo "Missing executable: $BIN (run make build first)" >&2; exit 2; }
BIN=$(realpath -- "$BIN")
UPDATER=$(dirname -- "$BIN")/side2_updater_harness

scratch=$(mktemp -d /tmp/s2it.XXXXXX)
keep=${SIDE2_KEEP_LOGS:-0}
cleanup() { [[ $keep == 1 ]] || rm -rf -- "$scratch"; }
trap cleanup EXIT

for name in $(compgen -e); do
  [[ $name == SIDE2_* ]] && unset "$name"
done
export HOME="$scratch/home" XDG_RUNTIME_DIR="$scratch/run" XDG_CONFIG_HOME="$scratch/config"
export XDG_CACHE_HOME="$scratch/cache" XDG_STATE_HOME="$scratch/state" XDG_DATA_HOME="$scratch/data"
export PYTHONDONTWRITEBYTECODE=1
mkdir -m 700 "$HOME" "$XDG_RUNTIME_DIR" "$XDG_CONFIG_HOME" "$XDG_CACHE_HOME" \
  "$XDG_STATE_HOME" "$XDG_DATA_HOME" "$scratch/logs" "$scratch/cwd"

# name | command. $BIN, $UPDATER, $INERT and $scratch are expanded at run time.
suites=(
  "activity|python3 tests/activity.py \$BIN"
  "agent_resume_test|python3 tests/agent_resume_test.py \$BIN"
  "agent_ws_test|python3 tests/agent_ws_test.py \$BIN \$INERT"
  "capture_v2_fixture|python3 tests/capture_v2_fixture.py \$BIN --out \$scratch/wide-glyph.s2f2"
  "cli_and_resume|python3 tests/cli_and_resume.py \$BIN"
  "event_pressure_test|python3 tests/event_pressure_test.py \$BIN"
  "image_upload_test|python3 tests/image_upload_test.py \$BIN"
  "install_release_test|python3 tests/install_release_test.py \$BIN"
  "mcp_failover_test|python3 tests/mcp_failover_test.py \$BIN"
  "mcp_server|python3 tests/mcp_server.py \$BIN"
  "mesh_update_test|python3 tests/mesh_update_test.py \$BIN"
  "phase3_auth_mesh_test|python3 tests/phase3_auth_mesh_test.py \$BIN"
  "reboot_recovery_test|python3 tests/reboot_recovery_test.py \$BIN"
  "tui_test|python3 tests/tui_test.py \$BIN"
  "updater_test|python3 tests/updater_test.py \$BIN \$UPDATER"
  "ws_tls_test|python3 tests/ws_tls_test.py \$BIN"
  "ws_v2_test|python3 tests/ws_v2_test.py \$BIN"
  "nanocoder_chat|node --test tests/nanocoder-chat.test.mjs"
)
# Not run here: phase0_mtls_interop and phase1_holder_interop need a binary of
# the retired C++ daemon; mcp_benchmark and terminal_benchmark are benchmarks;
# mcp_test_client is a helper module.

wanted() {
  [[ ${#ONLY[@]} -eq 0 ]] && return 0
  local s
  for s in "${ONLY[@]}"; do [[ $s == "$1" ]] && return 0; done
  return 1
}

INERT=
build_inert() {
  [[ -n $INERT ]] && return 0
  local cxx=${CXX:-c++}
  command -v "$cxx" >/dev/null || return 1
  "$cxx" -std=c++17 "$ROOT/tests/agent_pty_fixture.cpp" -o "$scratch/inert" || return 1
  INERT=$scratch/inert
}

passed=() failed=() skipped=()
for entry in "${suites[@]}"; do
  name=${entry%%|*}
  cmd=${entry#*|}
  wanted "$name" || continue
  case $name in
    agent_ws_test) build_inert || { skipped+=("$name (no C++ compiler)"); continue; } ;;
    nanocoder_chat) command -v node >/dev/null || { skipped+=("$name (no node)"); continue; } ;;
    updater_test) [[ -x $UPDATER ]] || { skipped+=("$name (no $UPDATER)"); continue; } ;;
  esac
  log=$scratch/logs/$name.log
  cmd=${cmd//tests\//$ROOT/tests/}
  cmd=${cmd//\$BIN/$BIN}
  cmd=${cmd//\$UPDATER/$UPDATER}
  cmd=${cmd//\$INERT/$INERT}
  cmd=${cmd//\$scratch/$scratch}
  start=$SECONDS
  # shellcheck disable=SC2086
  (cd "$scratch/cwd" && timeout --kill-after=10 "$TIMEOUT" $cmd) >"$log" 2>&1
  status=$?
  took=$((SECONDS - start))
  if [[ $status -eq 0 ]]; then
    printf 'PASS  %-24s %4ss\n' "$name" "$took"
    passed+=("$name")
  else
    reason="exit $status"
    [[ $status -eq 124 || $status -eq 137 ]] && reason="timed out after ${TIMEOUT}s"
    printf 'FAIL  %-24s %4ss  (%s)\n' "$name" "$took" "$reason"
    tail -n 40 "$log" | sed 's/^/      /'
    failed+=("$name")
  fi
done

echo
echo "passed: ${#passed[@]}  failed: ${#failed[@]}  skipped: ${#skipped[@]}"
for s in "${skipped[@]}"; do echo "  skipped: $s"; done
if [[ ${#failed[@]} -gt 0 ]]; then
  keep=1
  echo "  failed: ${failed[*]}"
  echo "  logs: $scratch/logs"
  exit 1
fi
if [[ ${#passed[@]} -eq 0 ]]; then
  echo "no suite matched" >&2
  exit 2
fi
