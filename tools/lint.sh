#!/usr/bin/env bash
set -euo pipefail

# Run clippy with the same musl/zig environment as the build (run a build
# first: it prepares libghostty-vt and the zig wrappers).
#
# Compiler warnings and clippy's correctness lints are errors. The style,
# complexity, perf and suspicious groups are not enforced yet: the tree has
# about 55 such findings and fixing them belongs in its own change.

ROOT=$(cd -- "$(dirname -- "$0")/.." && pwd)
TOOLS="${SIDE2_TOOLS_DIR:-$ROOT/.tools}"
ZIG_VER="0.17.0"
ARCH="$(uname -m)"
export PATH="$TOOLS/zig-x86_64-linux-$ZIG_VER:$TOOLS/bin:$PATH"
export ZIG_GLOBAL_CACHE_DIR="$TOOLS/zig-cache"
RUST_TARGET="${ARCH}-unknown-linux-musl"
ZIG_TARGET="${ARCH}-linux-musl"
CARGO_ENV_TARGET=$(echo "$RUST_TARGET" | tr 'a-z-' 'A-Z_')
CC_ENV_TARGET=$(echo "$RUST_TARGET" | tr '-' '_')

[[ -d "$TOOLS/ghostty-vt/$ZIG_TARGET" ]] || { echo "Run make build first (no $TOOLS/ghostty-vt/$ZIG_TARGET)" >&2; exit 2; }

cd "$ROOT"
env \
  "SIDE2_GHOSTTY_VT_DIR=$TOOLS/ghostty-vt/$ZIG_TARGET" \
  "CC_${CC_ENV_TARGET}=$TOOLS/bin/zig-cc-$ZIG_TARGET" \
  "AR_${CC_ENV_TARGET}=$TOOLS/bin/zig-ar" \
  "CARGO_TARGET_${CARGO_ENV_TARGET}_LINKER=$TOOLS/bin/zig-lld" \
  "CARGO_TARGET_${CARGO_ENV_TARGET}_RUSTFLAGS=-C linker-flavor=ld.lld -C target-feature=+crt-static" \
  cargo clippy --locked \
    --manifest-path "$ROOT/rust/Cargo.toml" \
    --workspace --all-targets \
    --target "$RUST_TARGET" \
    --jobs "${SIDE2_JOBS:-4}" \
    -- -D warnings -A clippy::style -A clippy::complexity -A clippy::perf -A clippy::suspicious
