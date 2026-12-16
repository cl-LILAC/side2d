#!/usr/bin/env bash
# Install a versioned SIDE2 release and enable the systemd --user services
# (`side2d.service` and companion `side2-ws.service` Phone Protocol v1 WS bridge).
#
# Installs `BIN_SRC` into:
#   ${SIDE2_RELEASE_ROOT:-${XDG_DATA_HOME:-$HOME/.local/share}/side2}/releases/<id>/side2d
# atomically flips `<release_root>/current`, records the previous release target
# in `<release_root>/last_good`, and points `$PREFIX_BIN/{side2d,side2ctl,side2}`
# at `<release_root>/current/side2d` (keeping the `side2` rescue TUI alias).
#
# Uses KillMode=process on `side2d.service` so `systemctl --user restart side2d`
# restarts ONLY `side2d daemon` (and linked `side2-ws.service`) and leaves every
# `side2d hold` terminal/agent PTY alive.
#
# Usage:
#   ./tools/install-service.sh                    # install release + symlinks + enable units
#   ./tools/install-service.sh --switch           # stop any manual daemon & start/restart services
#   ./tools/install-service.sh --release-id <id>  # override release directory ID (default: short sha256)
#   ./tools/install-service.sh --no-systemd       # install release + symlinks only (skip systemd)
#   ./tools/install-service.sh --with-mcp         # also install MCP config for agy/claude/codex
#   ./tools/install-service.sh --no-ws            # skip installing/enabling side2-ws.service
set -euo pipefail

REPO_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
BIN_SRC="${SIDE2_BIN:-$REPO_DIR/dist/side2d}"
PREFIX_BIN="${PREFIX_BIN:-$HOME/.local/bin}"
RELEASE_ROOT="${SIDE2_RELEASE_ROOT:-${XDG_DATA_HOME:-$HOME/.local/share}/side2}"
UNIT_DIR="${XDG_CONFIG_HOME:-$HOME/.config}/systemd/user"
UNIT_PATH="$UNIT_DIR/side2d.service"
WS_UNIT_PATH="$UNIT_DIR/side2-ws.service"

DO_SWITCH=0
DO_MCP=0
DO_WS=1
DO_SYSTEMD=1
RELEASE_ID=""

usage() {
  sed -n '2,21p' "$0"
}

while [ "$#" -gt 0 ]; do
  case "$1" in
    --switch|--restart)
      DO_SWITCH=1
      shift
      ;;
    --with-mcp)
      DO_MCP=1
      shift
      ;;
    --no-ws)
      DO_WS=0
      shift
      ;;
    --no-systemd)
      DO_SYSTEMD=0
      shift
      ;;
    --release-id)
      if [ "$#" -lt 2 ]; then
        echo "error: --release-id requires an argument" >&2
        exit 2
      fi
      RELEASE_ID="$2"
      shift 2
      ;;
    --release-id=*)
      RELEASE_ID="${1#--release-id=}"
      shift
      ;;
    -h|--help)
      usage
      exit 0
      ;;
    *)
      echo "Unknown option: $1" >&2
      exit 2
      ;;
  esac
done

if [ ! -x "$BIN_SRC" ]; then
  echo "error: binary not found or not executable: $BIN_SRC" >&2
  echo "Build or rsync dist/side2d first, or set SIDE2_BIN=/path/to/side2d." >&2
  exit 1
fi

BIN_SHA="$(sha256sum "$BIN_SRC" | awk '{print $1}')"
if [ -z "$RELEASE_ID" ]; then
  RELEASE_ID="${BIN_SHA:0:12}"
fi

if [[ ! "$RELEASE_ID" =~ ^[A-Za-z0-9._-]+$ ]] || [ "$RELEASE_ID" = "." ] || [ "$RELEASE_ID" = ".." ]; then
  echo "error: invalid release id: $RELEASE_ID" >&2
  exit 2
fi

RELEASES_DIR="$RELEASE_ROOT/releases"
RELEASE_DIR="$RELEASES_DIR/$RELEASE_ID"
RELEASE_BIN="$RELEASE_DIR/side2d"
CURRENT_LINK="$RELEASE_ROOT/current"
LAST_GOOD_FILE="$RELEASE_ROOT/last_good"
NEW_TARGET="releases/$RELEASE_ID"

mkdir -p "$RELEASE_DIR" "$PREFIX_BIN"

# Atomically install binary and sha256 metadata into the versioned release dir.
TMP_BIN="$RELEASE_DIR/.side2d.tmp.$$"
TMP_SHA="$RELEASE_DIR/.sha256.tmp.$$"
TMP_CUR="$RELEASE_ROOT/.current.tmp.$$"
TMP_LAST="$RELEASE_ROOT/.last_good.tmp.$$"
cleanup_tmp() {
  rm -f "$TMP_BIN" "$TMP_SHA" "$TMP_CUR" "$TMP_LAST" \
    "$PREFIX_BIN/.side2d.tmp.$$" "$PREFIX_BIN/.side2ctl.tmp.$$" "$PREFIX_BIN/.side2.tmp.$$"
}
trap cleanup_tmp EXIT

cp -f "$BIN_SRC" "$TMP_BIN"
chmod +x "$TMP_BIN"
mv -f "$TMP_BIN" "$RELEASE_BIN"

printf '%s  side2d\n' "$BIN_SHA" > "$TMP_SHA"
mv -f "$TMP_SHA" "$RELEASE_DIR/sha256"

# Record previous `current` target in `last_good` before flipping (if different).
if [ -L "$CURRENT_LINK" ]; then
  PREV_TARGET="$(readlink "$CURRENT_LINK" || true)"
  if [ -n "$PREV_TARGET" ] && [ "$PREV_TARGET" != "$NEW_TARGET" ]; then
    printf '%s\n' "$PREV_TARGET" > "$TMP_LAST"
    mv -f "$TMP_LAST" "$LAST_GOOD_FILE"
  fi
fi

# Atomically flip `<release_root>/current -> releases/<release_id>`.
ln -sfn "$NEW_TARGET" "$TMP_CUR"
mv -Tf "$TMP_CUR" "$CURRENT_LINK"

# Atomically point bin entrypoints at `<release_root>/current/side2d`.
for name in side2d side2ctl side2; do
  tmp_link="$PREFIX_BIN/.${name}.tmp.$$"
  ln -sfn "$CURRENT_LINK/side2d" "$tmp_link"
  mv -Tf "$tmp_link" "$PREFIX_BIN/$name"
done
trap - EXIT

echo "Installed release $RELEASE_ID ($BIN_SHA) -> $RELEASE_BIN"
echo "Current release: $CURRENT_LINK -> $NEW_TARGET"
echo "Symlinks updated in $PREFIX_BIN -> $CURRENT_LINK/side2d"

if [ "$DO_MCP" -eq 1 ]; then
  for harness in agy claude codex; do
    "$PREFIX_BIN/side2ctl" mcp-install "$harness" >/dev/null 2>&1 && \
      echo "Installed MCP config for $harness" || true
  done
fi

if [ "$DO_SYSTEMD" -eq 0 ]; then
  exit 0
fi

mkdir -p "$UNIT_DIR"

cat > "$UNIT_PATH" <<'EOF'
[Unit]
Description=SIDE2 Workspace Daemon
After=network.target

[Service]
Type=simple
Environment=PATH=%h/.local/bin:/usr/local/bin:/usr/bin:/bin
Environment=SIDE2_DAEMON_OPTS=--allow-mcp-terminal-read
EnvironmentFile=-%h/.config/side2/daemon.env
ExecStart=/bin/sh -lc 'exec "%h/.local/bin/side2d" daemon $SIDE2_DAEMON_OPTS'
KillMode=process
Restart=on-failure
RestartSec=2

[Install]
WantedBy=default.target
EOF
echo "Wrote $UNIT_PATH"

if [ "$DO_WS" -eq 1 ]; then
  cat > "$WS_UNIT_PATH" <<'EOF'
[Unit]
Description=SIDE2 Phone WebSocket Bridge (Protocol v1)
After=side2d.service network-online.target
Wants=side2d.service
PartOf=side2d.service

[Service]
Type=simple
Environment=PATH=%h/.local/bin:/usr/local/bin:/usr/bin:/bin
Environment=SIDE2_WS_PORT=8782
Environment=SIDE2_WS_OPTS=--fleet
EnvironmentFile=-%h/.config/side2/ws.env
ExecStart=/bin/sh -lc 'addr="${SIDE2_WS_LISTEN:-}"; if [ -z "$addr" ]; then ts=""; if command -v tailscale >/dev/null 2>&1; then for _ in 1 2 3 4 5 6 7 8 9 10; do ts="$(tailscale ip -4 2>/dev/null | head -n1)"; [ -n "$ts" ] && break; sleep 0.5; done; fi; addr="${ts:-127.0.0.1}:${SIDE2_WS_PORT:-8782}"; fi; exec "%h/.local/bin/side2ctl" ws-serve --listen "$addr" $SIDE2_WS_OPTS'
Restart=on-failure
RestartSec=3

[Install]
WantedBy=default.target side2d.service
EOF
  echo "Wrote $WS_UNIT_PATH"
fi

systemctl --user daemon-reload
systemctl --user enable side2d.service
if [ "$DO_WS" -eq 1 ]; then
  systemctl --user enable side2-ws.service
fi

# Enable lingering so remote/headless hosts keep side2d running across logouts.
linger="$(loginctl show-user "$USER" -p Linger --value 2>/dev/null || true)"
if [ "$linger" != "yes" ]; then
  if loginctl enable-linger "$USER" 2>/dev/null; then
    echo "Enabled systemd user lingering for $USER"
  else
    echo "Note: could not auto-enable lingering (run 'loginctl enable-linger $USER' if needed)."
  fi
fi

if [ "$DO_SWITCH" -eq 1 ]; then
  # Find any non-systemd manual `side2d daemon` process (never touch `side2d hold`/`ui`/`connect`).
  svc_pid="$(systemctl --user show -p MainPID --value side2d.service 2>/dev/null || echo 0)"
  manual_pids=()
  while read -r pid cmd; do
    [ -n "$pid" ] || continue
    [ "$pid" = "$svc_pid" ] && continue
    # Match `side2d` with no subcommand or `side2d daemon ...` only (never `hold`, `ui`, `connect`, `mcp`).
    if [[ "$cmd" =~ (^|/)side2d([[:space:]]+daemon([[:space:]]|$)|[[:space:]]+--|$) ]]; then
      manual_pids+=("$pid")
    fi
  done < <(ps -eo pid=,args= -u "$USER")

  if [ "${#manual_pids[@]}" -gt 0 ]; then
    echo "Stopping manual side2d daemon PID(s): ${manual_pids[*]} (held terminals stay alive)"
    kill -TERM "${manual_pids[@]}" 2>/dev/null || true
    for _ in $(seq 1 50); do
      still=0
      for p in "${manual_pids[@]}"; do
        kill -0 "$p" 2>/dev/null && still=1
      done
      [ "$still" -eq 0 ] && break
      sleep 0.1
    done
  fi

  systemctl --user restart side2d.service
  for _ in $(seq 1 50); do
    if "$PREFIX_BIN/side2ctl" status >/dev/null 2>&1; then
      break
    fi
    sleep 0.1
  done
  echo "Service state: $(systemctl --user is-active side2d.service)"
  "$PREFIX_BIN/side2ctl" status
  if [ "$DO_WS" -eq 1 ]; then
    systemctl --user restart side2-ws.service
    sleep 0.3
    echo "WS bridge state: $(systemctl --user is-active side2-ws.service)"
    journalctl --user -u side2-ws.service -n 3 --no-pager -o cat 2>/dev/null | grep -E "listening|phone bridge" | tail -n 1 || true
  fi
fi
