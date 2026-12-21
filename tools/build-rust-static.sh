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
    cargo build \
      --manifest-path "$ROOT/rust/Cargo.toml" \
      --release \
      --target "$rust_target" \
      -p side2d \
      --jobs "${SIDE2_JOBS:-4}"

  local built="$ROOT/rust/target/$rust_target/release/side2d"
  local out="$ROOT/dist/side2d-rs-$arch"
  cp -f "$built" "$out.tmp.$$"
  chmod +x "$out.tmp.$$"
  mv -f "$out.tmp.$$" "$out"

  echo "=== Verifying static ELF: $out ==="
  file "$out" || true
  if command -v readelf >/dev/null 2>&1; then
    if readelf -d "$out" 2>/dev/null | grep -q NEEDED; then
      echo "ERROR: dynamic NEEDED entries found in $out!" >&2
      readelf -d "$out" | grep NEEDED >&2
      exit 1
    fi
    echo "readelf -d: zero DT_NEEDED entries (100% static)"
  fi
  ls -lh "$out"
  sha256sum "$out"
}

ARCH_ARG="${1:-x86_64}"
if [[ "$ARCH_ARG" == "all" ]]; then
  build_arch x86_64
  build_arch aarch64
else
  build_arch "$ARCH_ARG"
fi
