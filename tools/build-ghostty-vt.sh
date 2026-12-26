#!/usr/bin/env bash
set -euo pipefail

# Build cached static libghostty-vt.a + headers via pinned Zig 0.17.0 for
# x86_64-linux-musl and/or aarch64-linux-musl into .tools/ghostty-vt/<target>/.
#
# Usage:
#   ./tools/build-ghostty-vt.sh [x86_64-linux-musl|aarch64-linux-musl|all]

ROOT=$(cd -- "$(dirname -- "$0")/.." && pwd)
TOOLS="${SIDE2_TOOLS_DIR:-$ROOT/.tools}"
mkdir -p "$TOOLS"/{downloads,bin,src,zig-cache,ghostty-vt}

GHOSTTY_REV="83fb95624b0439ee660c2679b43b38c8b63769cd"
GHOSTTY_SHA="7759929eadaddf602d6fd5ad6b3403d854b91b7083975cd984bb525bc8275187"
ZIG_VER="0.17.0"
ZIG_SHA="1cbe9df9f27e6b78d14ccbca43b6703a404ef79ef1c463de901d7f088d4e2026"
SIMD_FLAG="${SIDE2_GHOSTTY_SIMD:-auto}"

fetch() {
  local name=$1 url=$2 digest=$3
  local file="$TOOLS/downloads/$name"
  if [[ ! -f "$file" ]]; then
    curl -qfLsS --retry 2 "$url" -o "$file.part"
    mv -- "$file.part" "$file"
  fi
  echo "$digest  $file" | sha256sum --check --status || {
    echo "Checksum mismatch: $file" >&2
    return 1
  }
}

export PATH="$TOOLS/zig-x86_64-linux-$ZIG_VER:$TOOLS/bin:$PATH"
if ! command -v zig >/dev/null 2>&1; then
  fetch zig.tar.xz "https://ziglang.org/download/$ZIG_VER/zig-x86_64-linux-$ZIG_VER.tar.xz" "$ZIG_SHA"
  tar -xJf "$TOOLS/downloads/zig.tar.xz" -C "$TOOLS"
  hash -r
fi

# The source tree and each built library carry a stamp naming what they were
# made from. Without it, changing GHOSTTY_REV above left the old source and
# the old library in place and the build went on using them.
# A tree or library from before stamps existed has none. It is taken to be
# the current revision, once, and stamped: rebuilding every existing cache
# would cost a download and a full zig build for no change.
stamp_matches() {
  local file=$1 want=$2
  if [[ ! -f "$file" ]]; then
    echo "Note: $file missing; assuming the cache beside it is $want" >&2
    printf '%s\n' "$want" > "$file"
    return 0
  fi
  [[ "$(cat -- "$file")" == "$want" ]]
}

GHOSTTY_SRC="$TOOLS/src/ghostty"
if [[ -f "$GHOSTTY_SRC/build.zig" ]] && ! stamp_matches "$GHOSTTY_SRC/.side2-rev" "$GHOSTTY_REV"; then
  echo "Ghostty source is not revision $GHOSTTY_REV; fetching it again"
  rm -rf "$GHOSTTY_SRC"
fi
if [[ ! -f "$GHOSTTY_SRC/build.zig" ]]; then
  fetch "ghostty-$GHOSTTY_REV.tar.gz" "https://codeload.github.com/ghostty-org/ghostty/tar.gz/$GHOSTTY_REV" "$GHOSTTY_SHA"
  mkdir -p "$GHOSTTY_SRC"
  tar -xzf "$TOOLS/downloads/ghostty-$GHOSTTY_REV.tar.gz" --strip-components=1 -C "$GHOSTTY_SRC"
  printf '%s\n' "$GHOSTTY_REV" > "$GHOSTTY_SRC/.side2-rev"
fi

export ZIG_GLOBAL_CACHE_DIR="$TOOLS/zig-cache"

build_one() {
  local zig_target=$1
  local out_prefix="$TOOLS/ghostty-vt/$zig_target"
  local built_from="$GHOSTTY_REV zig-$ZIG_VER simd=$SIMD_FLAG"
  if [[ "${SIDE2_REBUILD_GHOSTTY:-0}" != "1" ]] && [[ -f "$out_prefix/lib/libghostty-vt.a" ]] && [[ -f "$out_prefix/include/ghostty/vt.h" ]]; then
    if stamp_matches "$out_prefix/.built-from" "$built_from"; then
      echo "Cached libghostty-vt.a already present for $zig_target ($out_prefix/lib/libghostty-vt.a)"
      return 0
    fi
    echo "Cached libghostty-vt.a for $zig_target was built from '$(cat -- "$out_prefix/.built-from")', not '$built_from'; rebuilding"
  fi

  local zig_args=(-Demit-lib-vt -Doptimize=ReleaseFast -Dcpu=baseline "-Dtarget=$zig_target" -j4)
  if [[ "$SIMD_FLAG" == "0" || "$SIMD_FLAG" == "false" ]]; then
    zig_args+=(-Dsimd=false)
  fi

  echo "=== Building libghostty-vt.a for $zig_target (${zig_args[*]}) ==="
  rm -rf "$GHOSTTY_SRC/zig-out"
  (cd "$GHOSTTY_SRC" && zig build "${zig_args[@]}")

  rm -rf "$out_prefix"
  mkdir -p "$out_prefix/lib" "$out_prefix/include"
  cp -f "$GHOSTTY_SRC/zig-out/lib/libghostty-vt.a" "$out_prefix/lib/libghostty-vt.a"
  cp -a "$GHOSTTY_SRC/zig-out/include/." "$out_prefix/include/"
  printf '%s\n' "$built_from" > "$out_prefix/.built-from"
  ls -lh "$out_prefix/lib/libghostty-vt.a"
}

TARGET_ARG="${1:-x86_64-linux-musl}"
if [[ "$TARGET_ARG" == "all" ]]; then
  build_one x86_64-linux-musl
  build_one aarch64-linux-musl
else
  build_one "$TARGET_ARG"
fi
