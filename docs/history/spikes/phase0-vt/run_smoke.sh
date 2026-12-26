#!/usr/bin/env bash
set -euo pipefail
spike=$(cd -- "$(dirname -- "$0")" && pwd)
root=$(cd "$spike/../.." && pwd)
tools="$root/.tools"
mkdir -p "$tools"/{downloads,bin,tmp,zig-cache}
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
if ! command -v cmake >/dev/null; then
    fetch cmake.tar.gz https://github.com/Kitware/CMake/releases/download/v3.31.6/cmake-3.31.6-linux-x86_64.tar.gz 5a1133ff103c71eb5120e2cc3de922733e7d8a26a98ae716397e8676adb367bf
    tar -xzf "$tools/downloads/cmake.tar.gz" -C "$tools"
fi
if ! command -v ninja >/dev/null; then
    fetch ninja.zip https://github.com/ninja-build/ninja/releases/download/v1.12.1/ninja-linux.zip 6f98805688d19672bd699fbbfa2c2cf0fc054ac3df1f0e6a47664d963d530255
    unzip -o "$tools/downloads/ninja.zip" -d "$tools/bin"
fi
if ! command -v zig >/dev/null || [[ $(zig version) != 0.17.0 ]]; then
    fetch zig.tar.xz https://ziglang.org/download/0.17.0/zig-x86_64-linux-0.17.0.tar.xz 1cbe9df9f27e6b78d14ccbca43b6703a404ef79ef1c463de901d7f088d4e2026
    tar -xJf "$tools/downloads/zig.tar.xz" -C "$tools"
    hash -r
fi
export ZIG_GLOBAL_CACHE_DIR="$tools/zig-cache"
# Keep the guard's shared admission locks and cgroup. Redirect its payload's
# tool caches and compiler scratch to the project after admission.
exec "$HOME/.local/bin/agent-heavy" env TMPDIR="$tools/tmp" TMP="$tools/tmp" TEMP="$tools/tmp" XDG_CACHE_HOME="$tools/cache" \
    bash -eu -o pipefail -c '
        cmake -S "$1" -B "$1/build" -G Ninja -DCMAKE_BUILD_TYPE=Release -DCMAKE_C_COMPILER=clang -DCMAKE_CXX_COMPILER=clang++
        cmake --build "$1/build" --parallel 4 --target vt_smoke
        exec "$1/build/vt_smoke"
    ' side2-build "$spike"
