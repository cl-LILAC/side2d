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
#   ./tools/install-service.sh --switch           # switch the user service on its exact socket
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
DO_WS=0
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

mkdir -p "$RELEASES_DIR" "$PREFIX_BIN"
if [ -L "$RELEASE_ROOT/updater.lock" ]; then
  echo "error: linked updater lock" >&2
  exit 1
fi
exec 9>>"$RELEASE_ROOT/updater.lock"
flock -n 9 || { echo "error: another release update is active" >&2; exit 1; }
if [ -e "$RELEASE_ROOT/pending_tx.json" ]; then
  echo "error: finish the pending update before installing" >&2
  exit 1
fi
if [ -L "$RELEASE_DIR" ] || [ -L "$RELEASE_BIN" ]; then
  echo "error: refusing a linked release directory or binary" >&2
  exit 1
fi
mkdir -p "$RELEASE_DIR"
# Release names are immutable. Never overwrite the running or rollback
# executable in place when an operator reuses a custom release ID.
if [ -e "$RELEASE_BIN" ] && ! cmp -s "$BIN_SRC" "$RELEASE_BIN"; then
  echo "error: release ID already belongs to a different binary" >&2
  exit 1
fi

SERVICE_SOCKET="${SIDE2_SERVICE_SOCKET:-${XDG_RUNTIME_DIR:-/tmp}/side2/side2d.sock}"
STATE_DIR="${SIDE2_STATE_DIR:-${XDG_STATE_HOME:-$HOME/.local/state}/side2}"

# Inspect the listener itself. Never signal a process chosen by a command
# substring, by an inherited terminal's SIDE2_SOCKET, or by a stale PID.
service_owner() {
  python3 - "$SERVICE_SOCKET" "$1" "$2" "$CURRENT_LINK/side2d" <<'PYTHON'
import os, select, signal, socket, struct, sys
path, mode, expected, exe = sys.argv[1:]
with socket.socket(socket.AF_UNIX, socket.SOCK_STREAM) as client:
    client.settimeout(1)
    try:
        client.connect(path)
    except (FileNotFoundError, ConnectionRefusedError):
        if mode == "prepare" and expected == "0":
            sys.exit(0)
        raise SystemExit("service socket unavailable")
    pid, uid, _ = struct.unpack("3i", client.getsockopt(socket.SOL_SOCKET, socket.SO_PEERCRED, 12))
    if uid != os.geteuid() or pid <= 1:
        raise SystemExit("unexpected socket owner")
    if str(pid) == expected:
        if mode == "check" and not os.path.samefile(f"/proc/{pid}/exe", exe):
            raise SystemExit("unexpected service executable")
        sys.exit(0)
    if mode != "prepare" or expected != "0":
        raise SystemExit("service PID and socket owner disagree")
    handle = os.pidfd_open(pid)
    # Reconfirm the listener after acquiring the pidfd, then check that
    # this really is a manual daemon. A different service is left alone.
    with socket.socket(socket.AF_UNIX, socket.SOCK_STREAM) as again:
        again.settimeout(1)
        again.connect(path)
        if struct.unpack("3i", again.getsockopt(socket.SOL_SOCKET, socket.SO_PEERCRED, 12))[:2] != (pid, uid):
            raise SystemExit("listener changed")
    with open(f"/proc/{pid}/cmdline", "rb") as f:
        args = f.read().rstrip(b"\0").split(b"\0")
    if (os.path.basename(os.readlink(f"/proc/{pid}/exe")) != "side2d" or
            (len(args) > 1 and args[1] != b"daemon" and not args[1].startswith(b"--"))):
        raise SystemExit("refusing to stop unrelated listener")
    signal.pidfd_send_signal(handle, signal.SIGTERM)
    poller = select.poll()
    poller.register(handle, select.POLLIN)
    if not poller.poll(5000):
        raise SystemExit("manual daemon did not stop")
PYTHON
}

# Stage the exact bytes that will be installed. Staging and backups share
# the release filesystem. The exit trap covers every activation failure.
STAGE="$(mktemp -d "$RELEASES_DIR/.install.XXXXXX")"
TMP_BIN="$STAGE/side2d"
TMP_SHA="$STAGE/sha256"
TMP_CUR="$STAGE/current"
TMP_LAST="$STAGE/last_good"
RESTARTED=0
ACTIVATING=0
PREV_TARGET=""
backups=("$LAST_GOOD_FILE" "$PREFIX_BIN/side2d" "$PREFIX_BIN/side2ctl" "$PREFIX_BIN/side2")
if [ "$DO_SYSTEMD" -eq 1 ]; then
  backups+=("$UNIT_PATH")
  if [ "$DO_WS" -eq 1 ]; then backups+=("$WS_UNIT_PATH"); fi
fi
finish_install() {
  local result=$? i path
  trap - EXIT
  set +e
  if [ "$result" -ne 0 ] && [ "$ACTIVATING" -eq 1 ]; then
    echo "activation failed, restoring previous installation" >&2
    if [ -n "$PREV_TARGET" ]; then
      ln -s "$PREV_TARGET" "$STAGE/restore" && mv -Tf "$STAGE/restore" "$CURRENT_LINK"
    elif [ "$(readlink "$CURRENT_LINK")" = "$NEW_TARGET" ]; then
      rm -f -- "$CURRENT_LINK"
    fi
    for i in "${!backups[@]}"; do
      path="${backups[i]}"
      if [ -e "$STAGE/save.$i" ] || [ -L "$STAGE/save.$i" ]; then
        mv -Tf "$STAGE/save.$i" "$path"
      else
        rm -f -- "$path"
      fi
    done
    if [ "$DO_SYSTEMD" -eq 1 ]; then
      systemctl --user daemon-reload
      if [ "$RESTARTED" -eq 1 ]; then
        if [ -n "$PREV_TARGET" ]; then
          systemctl --user restart side2d.service || echo "rollback restart failed" >&2
        else
          systemctl --user stop side2d.service
        fi
      fi
    fi
  fi
  rm -f -- "$PREFIX_BIN/.side2d.tmp.$$" "$PREFIX_BIN/.side2ctl.tmp.$$" "$PREFIX_BIN/.side2.tmp.$$"
  rm -rf -- "$STAGE"
  exit "$result"
}
trap finish_install EXIT
cp "$BIN_SRC" "$TMP_BIN"
chmod 0700 "$TMP_BIN"
[ "$(sha256sum "$TMP_BIN" | awk '{print $1}')" = "$BIN_SHA" ]
timeout 15 "$TMP_BIN" --self-check --checkpoint "$STATE_DIR" >/dev/null || {
  echo "error: staged self-check failed, leaving current untouched" >&2
  exit 1
}
if [ ! -e "$RELEASE_BIN" ]; then mv -T "$TMP_BIN" "$RELEASE_BIN"; fi
printf '%s  side2d\n' "$BIN_SHA" > "$TMP_SHA"
mv -Tf "$TMP_SHA" "$RELEASE_DIR/sha256"

for i in "${!backups[@]}"; do
  path="${backups[i]}"
  if [ -e "$path" ] || [ -L "$path" ]; then
    if [ ! -f "$path" ] && [ ! -L "$path" ]; then
      echo "error: unexpected directory or special file at $path" >&2
      exit 1
    fi
    cp -a "$path" "$STAGE/save.$i"
  fi
done

# Record previous `current` target in `last_good` before flipping (if different).
if [ -L "$CURRENT_LINK" ]; then
  PREV_TARGET="$(readlink "$CURRENT_LINK")"
elif [ -e "$CURRENT_LINK" ]; then
  echo "error: expected current to be a symlink" >&2
  exit 1
fi
ACTIVATING=1
if [ -n "$PREV_TARGET" ] && [ "$PREV_TARGET" != "$NEW_TARGET" ]; then
    printf '%s\n' "$PREV_TARGET" > "$TMP_LAST"
    mv -Tf "$TMP_LAST" "$LAST_GOOD_FILE"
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

echo "Staged release $RELEASE_ID ($BIN_SHA) -> $RELEASE_BIN"
echo "Current release: $CURRENT_LINK -> $NEW_TARGET"
echo "Symlinks updated in $PREFIX_BIN -> $CURRENT_LINK/side2d"

install_mcp() {
  if [ "$DO_MCP" -eq 1 ]; then
    for harness in agy claude codex; do
      "$PREFIX_BIN/side2ctl" mcp-install "$harness" >/dev/null 2>&1 && \
        echo "Installed MCP config for $harness" || true
    done
  fi
}

if [ "$DO_SYSTEMD" -eq 0 ]; then
  install_mcp
  exit 0
fi

mkdir -p "$UNIT_DIR"

cat > "$STAGE/daemon-unit" <<'EOF'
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
mv -Tf "$STAGE/daemon-unit" "$UNIT_PATH"
echo "Wrote $UNIT_PATH"

if [ "$DO_WS" -eq 1 ]; then
  cat > "$STAGE/bridge-unit" <<'EOF'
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
  mv -Tf "$STAGE/bridge-unit" "$WS_UNIT_PATH"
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
  svc_pid="$(systemctl --user show -p MainPID --value side2d.service)"
  [[ "$svc_pid" =~ ^[0-9]+$ ]]
  service_owner prepare "$svc_pid"
  RESTARTED=1
  systemctl --user restart side2d.service
  healthy=0
  for _ in $(seq 1 50); do
    svc_pid="$(systemctl --user show -p MainPID --value side2d.service)"
    if [ "$svc_pid" != "0" ] && service_owner check "$svc_pid" 2>/dev/null &&
       timeout 2 "$PREFIX_BIN/side2ctl" --socket "$SERVICE_SOCKET" status >/dev/null 2>&1; then
      healthy=1
      break
    fi
    sleep 0.1
  done
  if [ "$healthy" -ne 1 ]; then
    echo "error: expected daemon did not become healthy on its service socket" >&2
    exit 1
  fi
  systemctl --user is-active --quiet side2d.service
  if [ "$DO_WS" -eq 1 ]; then
    systemctl --user restart side2-ws.service
    systemctl --user is-active --quiet side2-ws.service
  fi
  echo "Verified release $RELEASE_ID on $SERVICE_SOCKET"
fi
install_mcp
