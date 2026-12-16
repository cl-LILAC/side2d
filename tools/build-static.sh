#!/usr/bin/env bash
set -euo pipefail

# Build a single standalone, mostly-static unified `dist/side2d` binary inside
# a cached Fedora 41 container (glibc 2.40).
#
# Output:
#   dist/side2d   (single binary: daemon + CLI + Vulkan GUI + embedded assets)
#
# Usage:
#   ./tools/build-static.sh
#   SIDE2_REBUILD_IMAGE=1 ./tools/build-static.sh

ROOT=$(cd -- "$(dirname -- "$0")/.." && pwd)
cd "$ROOT"

ENGINE=""
if command -v podman >/dev/null 2>&1; then
  ENGINE=podman
elif command -v docker >/dev/null 2>&1; then
  ENGINE=docker
else
  echo "error: podman or docker is required" >&2
  exit 1
fi

IMAGE="${SIDE2_STATIC_IMAGE:-localhost/side2-static-builder:fc41}"
if [[ "${SIDE2_REBUILD_IMAGE:-0}" == "1" ]] || ! "$ENGINE" image exists "$IMAGE" 2>/dev/null; then
  echo "=== Building cached mostly-static builder image ($IMAGE) ==="
  "$ENGINE" build -t "$IMAGE" -f "$ROOT/packaging/static/Containerfile" "$ROOT/packaging/static"
fi

mkdir -p "$ROOT/dist" "$ROOT/build-static"

"$ENGINE" run --rm \
  -v "$ROOT:/work:Z" \
  -w /work \
  "$IMAGE" \
  /bin/bash -euo pipefail -c '
    TOOLS=/work/.tools
    mkdir -p "$TOOLS/zig-cache" "$TOOLS/tmp" "$TOOLS/cache"
    export PATH="$TOOLS/bin:$TOOLS/cmake-3.31.6-linux-x86_64/bin:$TOOLS/zig-x86_64-linux-0.17.0:$PATH"
    export ZIG_GLOBAL_CACHE_DIR="$TOOLS/zig-cache"
    export TMPDIR="$TOOLS/tmp"
    export XDG_CACHE_HOME="$TOOLS/cache"

    echo "=== Configuring & building unified mostly-static side2d ==="
    cmake -S /work -B /work/build-static -G Ninja \
      -DCMAKE_BUILD_TYPE=Release \
      -DCMAKE_C_COMPILER=clang \
      -DCMAKE_CXX_COMPILER=clang++ \
      -DSIDE2_BUILD_CLIENT=ON \
      -DSIDE2_STATIC_DEPS=ON \
      -DSIDE2_STATIC_PREFIX=/opt/side2-static \
      -DBUILD_TESTING=ON

    cmake --build /work/build-static --parallel "$(nproc)"

    echo "=== Running headless CTest inside Fedora 41 container ==="
    ctest --test-dir /work/build-static --output-on-failure \
      -E "^(fuzzy_picker|inline_diff|lsp_ui|mcp_ui|multi_window|pane_modules|shader_effects|terminal_overlays|modal_editor|syntax_render|multi_view|dogfood_shell|multi_host|vim_grammar|pane_navigation|active_tab_resume|editor_playtest|theme_playtest|folding_playtest|pane_windows|pane_actions|hints_and_views|harness_view)$"

    TMP_BIN="/work/dist/.side2d.tmp.$$"
    trap 'rm -f "$TMP_BIN"' EXIT
    cp -f /work/build-static/side2d "$TMP_BIN"
    strip --strip-unneeded "$TMP_BIN" || true
    chmod +x "$TMP_BIN"
    mv -f "$TMP_BIN" /work/dist/side2d
    trap - EXIT

    echo "=== Direct DT_NEEDED entries (readelf -d dist/side2d) ==="
    readelf -d /work/dist/side2d | grep NEEDED
    echo "=== Full ldd dist/side2d ==="
    ldd /work/dist/side2d
    if readelf -d /work/dist/side2d | grep NEEDED | grep -E "libSDL3|libluajit|libshaderc|libharfbuzz|libfreetype|libSPIRV"; then
      echo "ERROR: non-core third-party shared library leaked into DT_NEEDED!" >&2
      exit 1
    fi
    ls -lh /work/dist/side2d
    sha256sum /work/dist/side2d
  '
