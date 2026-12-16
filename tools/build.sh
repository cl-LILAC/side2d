#!/usr/bin/env bash
set -euo pipefail
root=$(cd -- "$(dirname -- "$0")/.." && pwd)
tools="$root/.tools"
mkdir -p "$tools"/{downloads,bin,tmp,zig-cache}

SIDE2_RUN_TESTS="${SIDE2_RUN_TESTS:-1}"
SIDE2_INSTALL_DIST="${SIDE2_INSTALL_DIST:-1}"
SIDE2_JOBS="${SIDE2_JOBS:-4}"
SIDE2_CTEST_ARGS="${SIDE2_CTEST_ARGS:-}"
if [[ -n "${SIDE2_BUILD_DIR:-}" ]]; then
    if [[ "$SIDE2_BUILD_DIR" = /* ]]; then
        build_dir="$SIDE2_BUILD_DIR"
    else
        build_dir="$root/$SIDE2_BUILD_DIR"
    fi
else
    build_dir="$root/build"
fi

if ! command -v clang >/dev/null 2>&1 || ! command -v clang++ >/dev/null 2>&1; then
    echo "error: clang/clang++ not found on PATH." >&2
    echo "hint: install clang, or run 'make static' (./tools/build-static.sh) to build in the Fedora 41 container." >&2
    exit 1
fi

fetch() {
    local name=$1 url=$2 digest=$3
    local file="$tools/downloads/$name"
    if [[ ! -f "$file" ]]; then
        curl -qfLsS --retry 1 "$url" -o "$file.part"
        mv -- "$file.part" "$file"
    fi
    echo "$digest  $file" | sha256sum --check --status || { echo "Checksum mismatch: $file" >&2; return 1; }
}

export PATH="$tools/bin:$tools/cmake-3.31.6-linux-x86_64/bin:$tools/zig-x86_64-linux-0.17.0:$PATH"
if ! command -v cmake >/dev/null 2>&1 && [[ ! -x "$tools/cmake-3.31.6-linux-x86_64/bin/cmake" ]]; then
    fetch cmake.tar.gz https://github.com/Kitware/CMake/releases/download/v3.31.6/cmake-3.31.6-linux-x86_64.tar.gz 5a1133ff103c71eb5120e2cc3de922733e7d8a26a98ae716397e8676adb367bf
    tar -xzf "$tools/downloads/cmake.tar.gz" -C "$tools"
fi
if ! command -v ninja >/dev/null 2>&1 && [[ ! -x "$tools/bin/ninja" ]]; then
    fetch ninja.zip https://github.com/ninja-build/ninja/releases/download/v1.12.1/ninja-linux.zip 6f98805688d19672bd699fbbfa2c2cf0fc054ac3df1f0e6a47664d963d530255
    unzip -o "$tools/downloads/ninja.zip" -d "$tools/bin"
fi
if ! command -v zig >/dev/null 2>&1 && [[ ! -x "$tools/zig-x86_64-linux-0.17.0/zig" ]]; then
    fetch zig.tar.xz https://ziglang.org/download/0.17.0/zig-x86_64-linux-0.17.0.tar.xz 1cbe9df9f27e6b78d14ccbca43b6703a404ef79ef1c463de901d7f088d4e2026
    tar -xJf "$tools/downloads/zig.tar.xz" -C "$tools"
    hash -r
fi
export ZIG_GLOBAL_CACHE_DIR="$tools/zig-cache"

run_payload() {
    local src=$1 bdir=$2 jobs=$3 run_tests=$4 install_dist=$5 ctest_extra=$6
    cmake -S "$src" -B "$bdir" -G Ninja \
        -DCMAKE_BUILD_TYPE=Release \
        -DCMAKE_C_COMPILER=clang \
        -DCMAKE_CXX_COMPILER=clang++ \
        -DBUILD_TESTING=ON
    cmake --build "$bdir" --parallel "$jobs"
    if [[ "$install_dist" == "1" ]]; then
        mkdir -p "$src/dist"
        cp -f "$bdir/side2d" "$src/dist/side2d.new"
        chmod +x "$src/dist/side2d.new"
        mv -f "$src/dist/side2d.new" "$src/dist/side2d"
        echo "Updated $src/dist/side2d ($(stat -c '%s' "$src/dist/side2d") bytes)"
    fi
    if [[ "$run_tests" == "1" ]]; then
        if [[ -n "$ctest_extra" ]]; then
            # shellcheck disable=SC2086
            ctest --test-dir "$bdir" --output-on-failure $ctest_extra
        else
            ctest --test-dir "$bdir" --output-on-failure
        fi
    fi
}

# Keep the workstation guard's shared admission locks and cgroup when available.
# Redirect its payload's tool caches and compiler scratch to the project after admission.
cmd_env=(env TMPDIR="$tools/tmp" TMP="$tools/tmp" TEMP="$tools/tmp" XDG_CACHE_HOME="$tools/cache")
if [[ -x "$HOME/.local/bin/agent-heavy" ]]; then
    exec "$HOME/.local/bin/agent-heavy" "${cmd_env[@]}" \
        bash -eu -o pipefail -c "$(declare -f run_payload); run_payload \"\$@\"" \
        side2-build "$root" "$build_dir" "$SIDE2_JOBS" "$SIDE2_RUN_TESTS" "$SIDE2_INSTALL_DIST" "$SIDE2_CTEST_ARGS"
else
    exec "${cmd_env[@]}" \
        bash -eu -o pipefail -c "$(declare -f run_payload); run_payload \"\$@\"" \
        side2-build "$root" "$build_dir" "$SIDE2_JOBS" "$SIDE2_RUN_TESTS" "$SIDE2_INSTALL_DIST" "$SIDE2_CTEST_ARGS"
fi
