#!/usr/bin/env bash
set -euo pipefail

# Build 100% static musl Rust side2d binary via cargo + zig cc + cached libghostty-vt.a.
#
# Usage:
#   ./tools/build-rust-static.sh [x86_64|aarch64|all]

ROOT=$(cd -- "$(dirname -- "$0")/.." && pwd)
TOOLS="${SIDE2_TOOLS_DIR:-$ROOT/.tools}"
ZIG_VER="0.17.0"
export PATH="$TOOLS/zig-x86_64-linux-$ZIG_VER:$TOOLS/bin:$PATH"
export ZIG_GLOBAL_CACHE_DIR="$TOOLS/zig-cache"

# Keep a source checkout traceable, but do not label a dirty build as a
# clean commit. Release builders can pass the revision with an archive.
if [[ -z "${SIDE2_GIT_SHA:-}" && -e "$ROOT/.git" ]] && command -v git >/dev/null; then
  if changes=$(git -C "$ROOT" status --porcelain -- rust tools) && [[ -z "$changes" ]]; then
    SIDE2_GIT_SHA=$(git -C "$ROOT" rev-parse HEAD)
    export SIDE2_GIT_SHA
  fi
fi

# The multicall binary dispatches on argv[0]. Keep these real directory
# entries even for clients that resolve symlinks before invoking the tool.
link_clients() {
  local directory=$1 client
  for client in side2ctl side2 side2_updater_harness; do
    ln -fT "$directory/side2d" "$directory/$client"
  done
}

make_zig_wrappers() {
  local zig_target=$1
  local zig_bin
  zig_bin=$(command -v zig)
  mkdir -p "$TOOLS/bin"
  cat > "$TOOLS/bin/zig-cc-$zig_target" <<EOF
#!/usr/bin/env bash
args=()
skip_next=0
for arg in "\$@"; do
  if [[ "\$skip_next" == "1" ]]; then
    skip_next=0
    continue
  fi
  case "\$arg" in
    --target=*) continue ;;
    -target|--target) skip_next=1; continue ;;
    *) args+=("\$arg") ;;
  esac
done
exec "$zig_bin" cc -target $zig_target -fno-sanitize=undefined "\${args[@]}"
EOF
  chmod +x "$TOOLS/bin/zig-cc-$zig_target"

  cat > "$TOOLS/bin/zig-ar" <<EOF
#!/usr/bin/env bash
exec "$zig_bin" ar "\$@"
EOF
  chmod +x "$TOOLS/bin/zig-ar"

  cat > "$TOOLS/bin/zig-lld" <<EOF
#!/usr/bin/env bash
if [[ "\${1:-}" == "-flavor" && "\${2:-}" == "gnu" ]]; then
  shift 2
fi
exec "$zig_bin" ld.lld "\$@"
EOF
  chmod +x "$TOOLS/bin/zig-lld"
}

build_arch() {
  local arch=$1
  local rust_target="${arch}-unknown-linux-musl"
  local zig_target="${arch}-linux-musl"
  local cargo_env_target
  cargo_env_target=$(echo "$rust_target" | tr 'a-z-' 'A-Z_')
  local cc_env_target
  cc_env_target=$(echo "$rust_target" | tr '-' '_')

  "$ROOT/tools/build-ghostty-vt.sh" "$zig_target"
  make_zig_wrappers "$zig_target"

  local vt_dir="$TOOLS/ghostty-vt/$zig_target"
  local cc_wrap="$TOOLS/bin/zig-cc-$zig_target"
  local ar_wrap="$TOOLS/bin/zig-ar"
  local lld_wrap="$TOOLS/bin/zig-lld"

  echo "=== Building static musl side2d for $rust_target ==="
  mkdir -p "$ROOT/dist"

  env \
    "SIDE2_GHOSTTY_VT_DIR=$vt_dir" \
    "CC_${cc_env_target}=$cc_wrap" \
    "AR_${cc_env_target}=$ar_wrap" \
    "CARGO_TARGET_${cargo_env_target}_LINKER=$lld_wrap" \
    "CARGO_TARGET_${cargo_env_target}_RUSTFLAGS=-C linker-flavor=ld.lld -C target-feature=+crt-static" \
    cargo build --locked \
      --manifest-path "$ROOT/rust/Cargo.toml" \
      --release \
      --target "$rust_target" \
      -p side2d \
      --jobs "${SIDE2_JOBS:-4}"

  local built="$ROOT/rust/target/$rust_target/release/side2d"
  local canonical_out
  if [[ "$arch" == "x86_64" ]]; then
    canonical_out="$ROOT/dist/side2d"
  elif [[ "$arch" == "aarch64" ]]; then
    canonical_out="$ROOT/dist/side2d-arm64"
  else
    canonical_out="$ROOT/dist/side2d-$arch"
  fi
  local alias_out="$ROOT/dist/side2d-rs-$arch"
  cp -f "$built" "$canonical_out.tmp.$$"
  chmod +x "$canonical_out.tmp.$$"
  mv -f "$canonical_out.tmp.$$" "$canonical_out"
  cp -f "$canonical_out" "$alias_out.tmp.$$"
  chmod +x "$alias_out.tmp.$$"
  mv -f "$alias_out.tmp.$$" "$alias_out"
  if [[ "$arch" == "$(uname -m)" ]]; then
    if [[ "$canonical_out" != "$ROOT/dist/side2d" ]]; then
      ln -fT "$canonical_out" "$ROOT/dist/side2d"
    fi
    link_clients "$ROOT/dist"
    if [[ "${SIDE2_INSTALL_BUILD_ALIAS:-0}" == "1" ]]; then
      mkdir -p "$ROOT/build"
      cp -f "$canonical_out" "$ROOT/build/side2d.tmp.$$"
      chmod +x "$ROOT/build/side2d.tmp.$$"
      mv -f "$ROOT/build/side2d.tmp.$$" "$ROOT/build/side2d"
      link_clients "$ROOT/build"
    fi
  fi

  echo "=== Verifying static ELF: $canonical_out ==="
  if command -v file >/dev/null 2>&1; then file "$canonical_out"; fi
  if command -v readelf >/dev/null 2>&1; then
    if readelf -d "$canonical_out" 2>/dev/null | grep -q NEEDED; then
      echo "ERROR: dynamic NEEDED entries found in $canonical_out!" >&2
      readelf -d "$canonical_out" | grep NEEDED >&2
      exit 1
    fi
    echo "readelf -d: zero DT_NEEDED entries (100% static)"
  fi
  ls -lh "$canonical_out"
  sha256sum "$canonical_out"
}

ARCH_ARG="${1:-x86_64}"
if [[ "$ARCH_ARG" == "all" ]]; then
  build_arch x86_64
  build_arch aarch64
else
  build_arch "$ARCH_ARG"
fi
