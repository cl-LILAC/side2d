#include "daemon/config_store.hpp"
#include "shared/io.hpp"
#include <algorithm>
#include <array>
#include <bit>
#include <cerrno>
#include <climits>
#include <cstdlib>
#include <cstring>
#include <dirent.h>
#include <fcntl.h>
#include <filesystem>
#include <memory>
#include <optional>
#include <sys/file.h>
#include <sys/random.h>
#include <sys/stat.h>
#include <unistd.h>

namespace side2 {
namespace {
namespace fs = std::filesystem;

constexpr size_t config_file_limit = 256 * 1024;
constexpr std::array<const char *, 3> config_names = {
    "keybinds.lua", "preferences.lua", "fleet.lua"};

fs::path daemon_home() {
  const char *env = getenv("HOME");
  std::error_code ec;
  if (env && fs::path(env).is_absolute()) {
    auto home = fs::canonical(env, ec);
    if (!ec)
      return home;
  }
  throw Problem(ErrorCode::Io, "daemon HOME unavailable");
}

uint64_t file_mtime_ms(const struct stat &st) {
  return st.st_mtim.tv_sec < 0 ? 0
                               : uint64_t(st.st_mtim.tv_sec) * 1000 +
                                     st.st_mtim.tv_nsec / 1000000;
}

[[noreturn]] void config_error(const char *action) {
  int e = errno;
  auto code = e == ENOENT ? ErrorCode::Missing
              : e == ELOOP || e == ENOTDIR || e == ENAMETOOLONG || e == ENXIO
                  ? ErrorCode::Invalid
                  : ErrorCode::Io;
  throw Problem(code, std::string(action) + ": " + strerror(e));
}

Fd config_directory(int parent, const char *name, bool create) {
  if (create && mkdirat(parent, name, 0700) < 0 && errno != EEXIST)
    config_error("create config directory");
  Fd dir(openat(parent, name, O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW));
  if (dir.fd < 0)
    config_error("open config directory");
  return dir;
}

Fd config_root(bool create) {
  const char *xdg = getenv("XDG_CONFIG_HOME");
  fs::path base = xdg && fs::path(xdg).is_absolute()
                      ? fs::path(xdg)
                      : daemon_home() / ".config";
  if (create)
    fs::create_directories(base);
  Fd parent(open(base.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC));
  if (parent.fd < 0)
    config_error("open config home");
  return config_directory(parent.fd, "side2", create);
}

struct ConfigTarget {
  Fd dir;
  std::string name;
};

// Supply a byte count on writes so all validation precedes directory creation.
ConfigTarget config_target(const std::string &path,
                           std::optional<size_t> put_size = {}) {
  if (!allowed_config_path(path))
    throw Problem(ErrorCode::Invalid, "path outside config sync allowlist");
  if (put_size && *put_size > config_file_limit)
    throw Problem(ErrorCode::Limit, "config file exceeds 256 KiB");
  bool create = put_size.has_value();
  auto dir = config_root(create);
  if (path.starts_with("themes/"))
    return {config_directory(dir.fd, "themes", create), path.substr(7)};
  return {std::move(dir), path};
}

ConfigFileData read_config_from_dir(int dir, const std::string &name,
                                    const std::string &path) {
  struct stat st {};
  if (fstatat(dir, name.c_str(), &st, AT_SYMLINK_NOFOLLOW) < 0)
    config_error("stat config path");
  if (!S_ISREG(st.st_mode))
    throw Problem(ErrorCode::Invalid, "expected regular config file");
  Fd file(openat(dir, name.c_str(),
                 O_RDONLY | O_NONBLOCK | O_NOCTTY | O_CLOEXEC | O_NOFOLLOW));
  if (file.fd < 0)
    config_error("open config file");
  if (fstat(file.fd, &st) < 0)
    config_error("stat config file");
  if (!S_ISREG(st.st_mode))
    throw Problem(ErrorCode::Invalid, "expected regular config file");
  if (uint64_t(st.st_size) > config_file_limit)
    throw Problem(ErrorCode::Limit, "config file exceeds 256 KiB");
  ConfigFileData out{path, file_mtime_ms(st), {}, {}};
  out.content.reserve(st.st_size);
  char buf[8192];
  for (;;) {
    auto n = read(file.fd, buf, sizeof buf);
    if (n < 0 && errno == EINTR)
      continue;
    if (n < 0)
      config_error("read config file");
    if (!n)
      break;
    if (out.content.size() + n > config_file_limit)
      throw Problem(ErrorCode::Limit, "config file exceeds 256 KiB");
    out.content.append(buf, n);
  }
  struct stat final_stat {};
  if (fstat(file.fd, &final_stat) < 0)
    config_error("stat config file");
  if (out.content.size() != uint64_t(st.st_size) ||
      st.st_mtim.tv_sec != final_stat.st_mtim.tv_sec ||
      st.st_mtim.tv_nsec != final_stat.st_mtim.tv_nsec)
    throw Problem(ErrorCode::Io, "config file changed during read");
  out.sha256 = sha256_hex(out.content);
  return out;
}

} // namespace

// SHA-256 for bounded in-memory bytes. Keep the static daemon independent of
// a crypto DSO, external process, or optional kernel module.
std::string sha256_hex(std::string_view bytes) {
  static constexpr uint32_t k[] = {
      0x428a2f98, 0x71374491, 0xb5c0fbcf, 0xe9b5dba5, 0x3956c25b, 0x59f111f1,
      0x923f82a4, 0xab1c5ed5, 0xd807aa98, 0x12835b01, 0x243185be, 0x550c7dc3,
      0x72be5d74, 0x80deb1fe, 0x9bdc06a7, 0xc19bf174, 0xe49b69c1, 0xefbe4786,
      0x0fc19dc6, 0x240ca1cc, 0x2de92c6f, 0x4a7484aa, 0x5cb0a9dc, 0x76f988da,
      0x983e5152, 0xa831c66d, 0xb00327c8, 0xbf597fc7, 0xc6e00bf3, 0xd5a79147,
      0x06ca6351, 0x14292967, 0x27b70a85, 0x2e1b2138, 0x4d2c6dfc, 0x53380d13,
      0x650a7354, 0x766a0abb, 0x81c2c92e, 0x92722c85, 0xa2bfe8a1, 0xa81a664b,
      0xc24b8b70, 0xc76c51a3, 0xd192e819, 0xd6990624, 0xf40e3585, 0x106aa070,
      0x19a4c116, 0x1e376c08, 0x2748774c, 0x34b0bcb5, 0x391c0cb3, 0x4ed8aa4a,
      0x5b9cca4f, 0x682e6ff3, 0x748f82ee, 0x78a5636f, 0x84c87814, 0x8cc70208,
      0x90befffa, 0xa4506ceb, 0xbef9a3f7, 0xc67178f2};
  std::array<uint32_t, 8> hash{0x6a09e667, 0xbb67ae85, 0x3c6ef372, 0xa54ff53a,
                               0x510e527f, 0x9b05688c, 0x1f83d9ab, 0x5be0cd19};
  Bytes padded(bytes.begin(), bytes.end());
  padded.push_back(0x80);
  padded.resize((padded.size() + 8 + 63) / 64 * 64);
  uint64_t bits = bytes.size() * 8;
  for (size_t i = 0; i < 8; ++i)
    padded[padded.size() - 1 - i] = uint8_t(bits >> (8 * i));
  for (size_t pos = 0; pos < padded.size(); pos += 64) {
    uint32_t w[64]{};
    for (size_t i = 0; i < 16; ++i)
      for (size_t j = 0; j < 4; ++j)
        w[i] = (w[i] << 8) | padded[pos + i * 4 + j];
    for (size_t i = 16; i < 64; ++i) {
      auto x = w[i - 15], y = w[i - 2];
      w[i] = w[i - 16] + (std::rotr(x, 7) ^ std::rotr(x, 18) ^ (x >> 3)) +
             w[i - 7] + (std::rotr(y, 17) ^ std::rotr(y, 19) ^ (y >> 10));
    }
    auto [a, b, c, d, e, f, g, h] = hash;
    for (size_t i = 0; i < 64; ++i) {
      auto t1 = h + (std::rotr(e, 6) ^ std::rotr(e, 11) ^ std::rotr(e, 25)) +
                ((e & f) ^ (~e & g)) + k[i] + w[i];
      auto t2 = (std::rotr(a, 2) ^ std::rotr(a, 13) ^ std::rotr(a, 22)) +
                ((a & b) ^ (a & c) ^ (b & c));
      h = g;
      g = f;
      f = e;
      e = d + t1;
      d = c;
      c = b;
      b = a;
      a = t1 + t2;
    }
    std::array state{a, b, c, d, e, f, g, h};
    for (size_t i = 0; i < hash.size(); ++i)
      hash[i] += state[i];
  }
  std::string hex;
  hex.reserve(64);
  for (auto word : hash)
    for (int shift = 28; shift >= 0; shift -= 4)
      hex += "0123456789abcdef"[(word >> shift) & 15];
  return hex;
}

bool allowed_config_path(std::string_view path) {
  if (std::find(config_names.begin(), config_names.end(), path) !=
      config_names.end())
    return true;
  if (!path.starts_with("themes/") || !path.ends_with(".lua") ||
      path.find("..") != path.npos)
    return false;
  path.remove_prefix(std::string_view("themes/").size());
  path.remove_suffix(4);
  constexpr std::string_view allowed =
      "ABCDEFGHIJKLMNOPQRSTUVWXYZ"
      "abcdefghijklmnopqrstuvwxyz0123456789._-";
  return !path.empty() && path.front() != '.' &&
         path.find_first_not_of(allowed) == path.npos;
}

ConfigManifest read_config_manifest() {
  ConfigManifest out;
  auto collect = [&](int dir, const std::string &name,
                     const std::string &relpath) {
    try {
      auto file = read_config_from_dir(dir, name, relpath);
      out.files.push_back({relpath, file.mtime_ms, std::move(file.sha256),
                           file.content.size()});
    } catch (const Problem &e) {
      if (e.code != ErrorCode::Missing && e.code != ErrorCode::Invalid &&
          e.code != ErrorCode::Limit)
        throw;
    }
  };
  Fd root;
  try {
    root = config_root(false);
  } catch (const Problem &e) {
    if (e.code == ErrorCode::Missing)
      return out;
    throw;
  }
  for (auto name : config_names)
    collect(root.fd, name, name);
  try {
    auto themes = config_directory(root.fd, "themes", false);
    auto *stream = fdopendir(themes.fd);
    if (!stream)
      config_error("list config themes");
    auto close_dir = [](DIR *dir) { closedir(dir); };
    std::unique_ptr<DIR, decltype(close_dir)> entries(stream, close_dir);
    themes.fd = -1; // fdopendir owns it.
    for (;;) {
      errno = 0;
      auto *entry = readdir(stream);
      if (!entry) {
        if (errno)
          config_error("list config themes");
        break;
      }
      auto path = std::string("themes/") + entry->d_name;
      if (allowed_config_path(path))
        collect(dirfd(stream), entry->d_name, path);
    }
  } catch (const Problem &e) {
    if (e.code != ErrorCode::Missing && e.code != ErrorCode::Invalid)
      throw;
  }
  std::sort(out.files.begin(), out.files.end(),
            [](const auto &a, const auto &b) { return a.relpath < b.relpath; });
  return out;
}

ConfigFileData read_config_file(const std::string &relpath) {
  auto target = config_target(relpath);
  return read_config_from_dir(target.dir.fd, target.name, relpath);
}

bool write_config_file(const ConfigFilePut &m) {
  auto [dir, name] = config_target(m.relpath, m.content.size());
  // Serialize the compare-and-replace across daemon instances sharing this
  // root.
  if (flock(dir.fd, LOCK_EX) < 0)
    config_error("lock config directory");
  auto new_sha = sha256_hex(m.content);
  try {
    auto old = read_config_from_dir(dir.fd, name, m.relpath);
    if (old.sha256 == new_sha)
      return false;
    if (old.mtime_ms > m.mtime_ms ||
        (old.mtime_ms == m.mtime_ms && old.sha256 > new_sha))
      return false;
  } catch (const Problem &e) {
    if (e.code != ErrorCode::Missing)
      throw;
  }
  std::string tmp = name + ".tmp." + std::to_string(getpid());
  if (tmp.size() > NAME_MAX)
    tmp = ".side2.tmp." + std::to_string(getpid());
  auto create_temp = [&] {
    return Fd(openat(dir.fd, tmp.c_str(),
                     O_CREAT | O_EXCL | O_NOFOLLOW | O_WRONLY | O_CLOEXEC,
                     0600));
  };
  Fd file = create_temp();
  if (file.fd < 0 && errno == EEXIST) {
    // A crashed process may have left the pid-based name behind.
    uint64_t suffix{};
    if (getrandom(&suffix, sizeof suffix, 0) != sizeof suffix)
      config_error("choose temporary config name");
    tmp = ".side2.tmp." + std::to_string(suffix);
    file = create_temp();
  }
  if (file.fd < 0)
    config_error("create temporary config file");
  try {
    size_t pos = 0;
    while (pos < m.content.size()) {
      auto n = write(file.fd, m.content.data() + pos, m.content.size() - pos);
      if (n < 0 && errno == EINTR)
        continue;
      if (n <= 0)
        config_error("write temporary config file");
      pos += n;
    }
    timespec times[2]{
        {0, UTIME_OMIT},
        {time_t(m.mtime_ms / 1000), long(m.mtime_ms % 1000) * 1000000}};
    if (futimens(file.fd, times) < 0 || fchmod(file.fd, 0600) < 0)
      config_error("set config metadata");
    struct stat st {};
    if (fstat(file.fd, &st) < 0)
      config_error("stat temporary config file");
    if (file_mtime_ms(st) != m.mtime_ms)
      throw Problem(ErrorCode::Invalid, "mtime outside filesystem range");
    if (renameat(dir.fd, tmp.c_str(), dir.fd, name.c_str()) < 0)
      config_error("replace config file");
  } catch (...) {
    unlinkat(dir.fd, tmp.c_str(), 0);
    throw;
  }
  return true;
}

} // namespace side2
