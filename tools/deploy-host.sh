#!/usr/bin/env bash
# Digest-verified, versioned deployment of dist/side2d to a remote host.
# Never runs `git pull` on the target host: stages the tested binary and
# install-service.sh into a temporary directory, verifies sha256sum remotely,
# installs into ~/.local/share/side2/releases/<id>/side2d, and cleans up.
# Note: on Switchyard-managed hosts, run under `switchyard lease run <host> --scope "..." -- ...`.
#
# Usage:
#   ./tools/deploy-host.sh [options] <user@host>
#
# Options:
#   --no-switch          Stage & install release without restarting side2d.service
#   --release-id <id>    Override release directory ID (default: short sha256)
#   --with-mcp           Pass --with-mcp to install-service.sh
#   --no-ws              Pass --no-ws to install-service.sh
#   --no-systemd         Pass --no-systemd to install-service.sh
#   -h, --help           Show this help
set -euo pipefail

REPO_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
LOCAL_BIN="${SIDE2_BIN:-$REPO_DIR/dist/side2d}"
LOCAL_INSTALLER="$REPO_DIR/tools/install-service.sh"

DO_SWITCH=1
INSTALL_ARGS=()
TARGET=""

usage() {
  sed -n '2,17p' "$0"
}

while [ "$#" -gt 0 ]; do
  case "$1" in
    --no-switch)
      DO_SWITCH=0
      shift
      ;;
    --release-id)
      if [ "$#" -lt 2 ]; then
        echo "error: --release-id requires an argument" >&2
        exit 2
      fi
      INSTALL_ARGS+=(--release-id "$2")
      shift 2
      ;;
    --release-id=*)
      INSTALL_ARGS+=("$1")
      shift
      ;;
    --with-mcp|--no-ws|--no-systemd)
      INSTALL_ARGS+=("$1")
      shift
      ;;
    -h|--help)
      usage
      exit 0
      ;;
    --)
      shift
      if [ "$#" -gt 0 ] && [ -z "$TARGET" ]; then
        TARGET="$1"
        shift
      fi
      break
      ;;
    -*)
      echo "Unknown option: $1" >&2
      exit 2
      ;;
    *)
      if [ -z "$TARGET" ]; then
        TARGET="$1"
      else
        echo "Unexpected extra argument: $1" >&2
        exit 2
      fi
      shift
      ;;
  esac
done

if [ -z "$TARGET" ]; then
  usage >&2
  exit 2
fi

if [ "$DO_SWITCH" -eq 1 ]; then
  INSTALL_ARGS+=(--switch)
fi

if [ ! -x "$LOCAL_BIN" ]; then
  echo "error: local binary missing or not executable: $LOCAL_BIN" >&2
  exit 1
fi

if [ ! -r "$LOCAL_INSTALLER" ]; then
  echo "error: installer script missing: $LOCAL_INSTALLER" >&2
  exit 1
fi

LOCAL_SHA="$(sha256sum "$LOCAL_BIN" | awk '{print $1}')"
echo "=== Staging $LOCAL_BIN (sha256=$LOCAL_SHA) -> $TARGET ==="

REMOTE_STAGE="$(ssh "$TARGET" "sh -c 'mktemp -d \"\${TMPDIR:-/tmp}/side2-deploy.XXXXXX\"'")"
if [ -z "$REMOTE_STAGE" ]; then
  echo "error: failed to create remote staging directory on $TARGET" >&2
  exit 1
fi

cleanup_remote() {
  case "${REMOTE_STAGE:-}" in
    */side2-deploy.*)
      ssh "$TARGET" "sh -c 'rm -rf -- \"\$1\"' _ '$REMOTE_STAGE'" >/dev/null 2>&1 || true
      ;;
  esac
}
trap cleanup_remote EXIT

if [ "$(basename "$LOCAL_BIN")" = "side2d" ]; then
  rsync -a "$LOCAL_BIN" "$LOCAL_INSTALLER" "$TARGET:$REMOTE_STAGE/"
else
  rsync -a "$LOCAL_BIN" "$TARGET:$REMOTE_STAGE/side2d"
  rsync -a "$LOCAL_INSTALLER" "$TARGET:$REMOTE_STAGE/install-service.sh"
fi

echo "=== Verifying sha256 & installing release on $TARGET ==="
ssh "$TARGET" bash -s -- "$REMOTE_STAGE" "$LOCAL_SHA" "${INSTALL_ARGS[@]}" <<'EOF'
set -euo pipefail
STAGE="$1"
EXPECT_SHA="$2"
shift 2

cleanup() {
  case "$STAGE" in
    */side2-deploy.*) rm -rf -- "$STAGE" ;;
  esac
}
trap cleanup EXIT

ACTUAL_SHA="$(sha256sum "$STAGE/side2d" | awk '{print $1}')"
if [ "$ACTUAL_SHA" != "$EXPECT_SHA" ]; then
  echo "error: sha256 mismatch on target host (expected $EXPECT_SHA, got $ACTUAL_SHA)" >&2
  exit 1
fi

chmod +x "$STAGE/side2d" "$STAGE/install-service.sh"
SIDE2_BIN="$STAGE/side2d" "$STAGE/install-service.sh" "$@"
EOF

REMOTE_STAGE=""
trap - EXIT
