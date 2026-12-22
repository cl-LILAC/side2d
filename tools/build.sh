#!/usr/bin/env bash
set -euo pipefail

# Build the statically linked musl Rust side2d binary and optionally run tests.
#
# Output:
#   dist/side2d          (native static musl binary and multicall aliases)
#   build/side2d         (copy and aliases for downstream integration tests)
#
# Environment:
#   SIDE2_ARCH=x86_64|aarch64|all   Target architecture (default: host arch)
#   SIDE2_JOBS=4                    Parallel cargo jobs
#   SIDE2_RUN_TESTS=0|1             Run cargo test after build (default: 1)

ROOT=$(cd -- "$(dirname -- "$0")/.." && pwd)
SIDE2_RUN_TESTS="${SIDE2_RUN_TESTS:-1}"
SIDE2_JOBS="${SIDE2_JOBS:-4}"
HOST_ARCH="$(uname -m)"
ARCH="${SIDE2_ARCH:-$HOST_ARCH}"

export SIDE2_JOBS
export SIDE2_INSTALL_BUILD_ALIAS=1

"$ROOT/tools/build-rust-static.sh" "$ARCH"

if [[ "$SIDE2_RUN_TESTS" == "1" ]]; then
  TEST_ARCH="$HOST_ARCH"
  TOOLS="${SIDE2_TOOLS_DIR:-$ROOT/.tools}"
  ZIG_VER="0.17.0"
  export PATH="$TOOLS/zig-x86_64-linux-$ZIG_VER:$TOOLS/bin:$PATH"
  export ZIG_GLOBAL_CACHE_DIR="$TOOLS/zig-cache"
  RUST_TARGET="${TEST_ARCH}-unknown-linux-musl"
  ZIG_TARGET="${TEST_ARCH}-linux-musl"
  CARGO_ENV_TARGET=$(echo "$RUST_TARGET" | tr 'a-z-' 'A-Z_')
  CC_ENV_TARGET=$(echo "$RUST_TARGET" | tr '-' '_')
  env \
    "SIDE2_GHOSTTY_VT_DIR=$TOOLS/ghostty-vt/$ZIG_TARGET" \
    "CC_${CC_ENV_TARGET}=$TOOLS/bin/zig-cc-$ZIG_TARGET" \
    "AR_${CC_ENV_TARGET}=$TOOLS/bin/zig-ar" \
    "CARGO_TARGET_${CARGO_ENV_TARGET}_LINKER=$TOOLS/bin/zig-lld" \
    "CARGO_TARGET_${CARGO_ENV_TARGET}_RUSTFLAGS=-C linker-flavor=ld.lld -C target-feature=+crt-static" \
    cargo test --locked \
      --manifest-path "$ROOT/rust/Cargo.toml" \
      --workspace \
      --target "$RUST_TARGET" \
      --jobs "$SIDE2_JOBS"
fi
