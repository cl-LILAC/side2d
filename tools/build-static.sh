#!/usr/bin/env bash
set -euo pipefail

# Build 100% static musl side2d binaries (zero DT_NEEDED) via Rust + zig cc.
#
# Output:
#   dist/side2d          (x86_64-unknown-linux-musl)
#   dist/side2d-arm64    (aarch64-unknown-linux-musl, when passed `aarch64` or `all`)
#
# Usage:
#   ./tools/build-static.sh [x86_64|aarch64|all]

ROOT=$(cd -- "$(dirname -- "$0")/.." && pwd)
exec "$ROOT/tools/build-rust-static.sh" "${1:-x86_64}"
