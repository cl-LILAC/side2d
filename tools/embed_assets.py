#!/usr/bin/env python3
"""Generate embedded_assets.cpp containing default lua/daemon/ files."""
import hashlib
from pathlib import Path
import sys


def main(root_str, out_str):
    root = Path(root_str).resolve()
    out = Path(out_str)
    files = []
    for pattern in ("lua/daemon/*.lua",):
        for p in sorted(root.glob(pattern)):
            if p.is_file():
                rel = p.relative_to(root).as_posix()
                files.append((rel, p.read_bytes()))
    h = hashlib.sha256()
    for rel, data in files:
        h.update(rel.encode("utf-8"))
        h.update(b"\0")
        h.update(data)
        h.update(b"\0")
    digest = h.hexdigest()[:16]

    lines = [
        '#include "shared/embedded_assets.hpp"',
        '#include <cstdint>',
        '#include <filesystem>',
        '#include <fstream>',
        '#include <sys/stat.h>',
        '#include <unistd.h>',
        'namespace side2 {',
        'namespace {',
        f'constexpr const char kAssetsHash[] = "{digest}";',
    ]
    for i, (rel, data) in enumerate(files):
        hex_bytes = ",".join(str(b) for b in data)
        lines.append(f"const uint8_t kAsset_{i}[] = {{{hex_bytes}}};")
    lines.append("struct EmbeddedFile { const char *rel; const uint8_t *data; size_t size; };")
    lines.append("constexpr EmbeddedFile kFiles[] = {")
    for i, (rel, data) in enumerate(files):
        lines.append(f'  {{"{rel}", kAsset_{i}, {len(data)}}},')
    lines.append("};")
    lines.append("""
} // namespace

std::string materialize_embedded_assets() {
  namespace fs = std::filesystem;
  const char *xdg = getenv("XDG_CACHE_HOME");
  const char *home = getenv("HOME");
  fs::path base = (xdg && *xdg) ? fs::path(xdg) / "side2"
                                : fs::path(home ? home : "/tmp") / ".cache" / "side2";
  fs::path dir = base / (std::string("assets-") + kAssetsHash);
  std::error_code ec;
  if (fs::is_regular_file(dir / ".ready", ec))
    return dir.string();
  fs::create_directories(base, ec);
  chmod(base.c_str(), 0700);
  fs::path tmp = dir.string() + ".tmp." + std::to_string(getpid());
  fs::remove_all(tmp, ec);
  for (const auto &f : kFiles) {
    fs::path dest = tmp / f.rel;
    fs::create_directories(dest.parent_path(), ec);
    std::ofstream out(dest, std::ios::binary | std::ios::trunc);
    out.write(reinterpret_cast<const char *>(f.data), f.size);
  }
  {
    std::ofstream ready(tmp / ".ready", std::ios::binary | std::ios::trunc);
    ready << kAssetsHash << "\\n";
  }
  fs::rename(tmp, dir, ec);
  if (ec) {
    fs::remove_all(tmp, ec);
    if (!fs::is_regular_file(dir / ".ready", ec))
      return {};
  }
  return dir.string();
}
} // namespace side2
""")
    content = "\n".join(lines)
    if out.exists() and out.read_text() == content:
        return
    out.parent.mkdir(parents=True, exist_ok=True)
    out.write_text(content)


if __name__ == "__main__":
    main(sys.argv[1], sys.argv[2])
