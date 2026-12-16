#include "daemon/activity.hpp"
#include "daemon/fleet.hpp"
#include "daemon/holder.hpp"
#include "daemon/lsp.hpp"
#include "daemon/mcp.hpp"
#include "daemon/search.hpp"
#include "daemon/store.hpp"
#include "daemon/terminal.hpp"
#include "daemon/transcript_watch.hpp"
#include "daemon/watcher.hpp"
#include "shared/embedded_assets.hpp"
#include <algorithm>
#include <array>
#include <bit>
#include <cerrno>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <dirent.h>
#include <fcntl.h>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <memory>
#include <set>
#include <sstream>
#include <sys/epoll.h>
#include <sys/file.h>
#include <sys/random.h>
#include <sys/signalfd.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/wait.h>

namespace side2 {
namespace {
constexpr size_t queue_limit = 24 * 1024 * 1024;
namespace fs = std::filesystem;
const fs::path claude_root = ".claude/projects";
const fs::path codex_root = ".codex/sessions";
const fs::path agy_root = ".gemini/antigravity-cli/brain";
const fs::path agy_history = ".gemini/antigravity-cli/history.jsonl";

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

constexpr size_t config_file_limit = 256 * 1024;
constexpr std::array<const char *, 3> config_names = {
    "keybinds.lua", "preferences.lua", "fleet.lua"};

bool allowed_config(std::string_view path) {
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

// SHA-256 for the bounded in-memory config bytes. Keep the static daemon
// independent of a crypto DSO, external process, or optional kernel module.
std::string config_sha256(std::string_view bytes) {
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
  for (auto word : hash)
    for (int shift = 28; shift >= 0; shift -= 4)
      hex += "0123456789abcdef"[(word >> shift) & 15];
  return hex;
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
  if (!allowed_config(path))
    throw Problem(ErrorCode::Invalid, "path outside config sync allowlist");
  if (put_size && *put_size > config_file_limit)
    throw Problem(ErrorCode::Limit, "config file exceeds 256 KiB");
  bool create = put_size.has_value();
  auto dir = config_root(create);
  if (path.starts_with("themes/"))
    return {config_directory(dir.fd, "themes", create), path.substr(7)};
  return {std::move(dir), path};
}

uint64_t file_mtime_ms(const struct stat &st) {
  return st.st_mtim.tv_sec < 0 ? 0
                               : uint64_t(st.st_mtim.tv_sec) * 1000 +
                                     st.st_mtim.tv_nsec / 1000000;
}
ConfigFileData read_config(int dir, const std::string &name,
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
  out.sha256 = config_sha256(out.content);
  return out;
}

ConfigManifest config_manifest() {
  ConfigManifest out;
  auto collect = [&](int dir, const std::string &name,
                     const std::string &relpath) {
    try {
      auto file = read_config(dir, name, relpath);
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
      if (allowed_config(path))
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

bool put_config(const ConfigFilePut &m) {
  auto [dir, name] = config_target(m.relpath, m.content.size());
  // Serialize the compare-and-replace across daemon instances sharing this
  // root.
  if (flock(dir.fd, LOCK_EX) < 0)
    config_error("lock config directory");
  auto new_sha = config_sha256(m.content);
  try {
    auto old = read_config(dir.fd, name, m.relpath);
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

bool inside(const fs::path &path, const fs::path &root) {
  auto rel = path.lexically_relative(root);
  return !rel.empty() && rel != "." && *rel.begin() != "..";
}

struct TranscriptFile {
  fs::path path;
  Fd fd;
  struct stat info{};
};

TranscriptFile open_transcript(const fs::path &home, const fs::path &path,
                               bool history = false) {
  if (!path.is_absolute() || path.native().find('\0') != std::string::npos)
    throw Problem(ErrorCode::Invalid, "invalid transcript path");
  std::error_code ec;
  auto real = fs::weakly_canonical(path, ec);
  if (ec || (history ? real != home / agy_history
                     : !(inside(real, home / claude_root) ||
                         inside(real, home / codex_root) ||
                         inside(real, home / agy_root))))
    throw Problem(ErrorCode::Invalid, "path outside transcript roots");

  // Pin each directory during descent. A rename or symlink substitution
  // between canonicalization and open must never redirect the final read.
  Fd fd(open(home.c_str(), O_DIRECTORY | O_RDONLY | O_CLOEXEC | O_NOFOLLOW));
  if (fd.fd < 0)
    throw Problem(ErrorCode::Io, "cannot open daemon HOME");
  auto rel = real.lexically_relative(home);
  for (auto it = rel.begin(); it != rel.end(); ++it) {
    int flags = O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK;
    if (std::next(it) != rel.end())
      flags |= O_DIRECTORY;
    Fd next(openat(fd.fd, it->c_str(), flags));
    if (next.fd < 0) {
      auto code = errno == ENOENT                      ? ErrorCode::Missing
                  : errno == ELOOP || errno == ENOTDIR ? ErrorCode::Invalid
                                                       : ErrorCode::Io;
      throw Problem(code, "cannot open transcript path");
    }
    fd = std::move(next);
  }
  TranscriptFile file{real, std::move(fd)};
  if (fstat(file.fd.fd, &file.info) != 0)
    throw Problem(ErrorCode::Io, "cannot stat transcript");
  if (!S_ISREG(file.info.st_mode))
    throw Problem(ErrorCode::Invalid, "expected regular transcript file");
  return file;
}

TranscriptChunk tail_transcript(const TranscriptTail &req) {
  auto file = open_transcript(daemon_home(), req.path);
  auto limit = std::clamp(req.max_bytes, 1u, 1048576u);
  TranscriptChunk out;
  out.file_size = uint64_t(file.info.st_size);
  out.truncated = req.offset > out.file_size;
  out.next_offset =
      out.truncated ? out.file_size - std::min<uint64_t>(limit, out.file_size)
                    : req.offset;
  out.data.resize(std::min<uint64_t>(limit, out.file_size - out.next_offset));
  size_t used = 0;
  while (used < out.data.size()) {
    auto n = pread(file.fd.fd, out.data.data() + used, out.data.size() - used,
                   static_cast<off_t>(out.next_offset));
    if (n < 0 && errno == EINTR)
      continue;
    if (n < 0)
      throw Problem(ErrorCode::Io, "cannot read transcript");
    if (!n)
      break;
    out.next_offset += n;
    used += n;
  }
  out.data.resize(used);
  return out;
}

// Read only the metadata line for a rollout. History may contain several
// entries, so stream it with bounded memory and skip oversized records.
using LookupClock = std::chrono::steady_clock;
using LookupDeadline = LookupClock::time_point;
template <class Visit>
void json_lines(const Fd &fd, bool first_only, LookupDeadline deadline,
                Visit visit) {
  constexpr size_t max_line = 4 * 1024 * 1024;
  std::array<char, 8192> chunk;
  std::string line;
  bool oversized = false;
  auto finish_line = [&] {
    if (!oversized && !line.empty()) {
      auto record = Json::parse(line, nullptr, false);
      if (record.is_object())
        visit(record);
    }
    line.clear();
    oversized = false;
  };
  while (LookupClock::now() < deadline) {
    auto n = read(fd.fd, chunk.data(), chunk.size());
    if (n < 0 && errno == EINTR)
      continue;
    if (n <= 0) {
      if (n == 0)
        finish_line();
      return;
    }
    std::string_view rest(chunk.data(), size_t(n));
    while (!rest.empty()) {
      auto end = rest.find('\n');
      auto part = rest.substr(0, end);
      if (line.size() + part.size() > max_line) {
        if (first_only)
          return;
        oversized = true;
      }
      if (!oversized)
        line.append(part);
      if (end == rest.npos)
        break;
      finish_line();
      if (first_only)
        return;
      rest.remove_prefix(end + 1);
    }
  }
}

std::string string_field(const Json &j, const char *key) {
  auto it = j.find(key);
  return it != j.end() && it->is_string() ? it->get<std::string>() : "";
}

std::string workspace_path(const fs::path &path) {
  if (!path.is_absolute())
    return {};
  auto s = path.lexically_normal().string();
  while (s.size() > 1 && s.back() == '/')
    s.pop_back();
  if (s == "/var/home" || s.starts_with("/var/home/"))
    s.erase(0, 4);
  return s;
}

bool single_name(const std::string &id) {
  return !id.empty() && id != "." && id != ".." && id.find('/') == id.npos &&
         id.find('\0') == id.npos;
}

template <class Visit>
void entries(const fs::path &dir, LookupDeadline deadline, Visit visit) {
  std::error_code ec;
  if (fs::symlink_status(dir, ec).type() != fs::file_type::directory)
    return;
  fs::directory_iterator it(dir, fs::directory_options::skip_permission_denied, ec);
  for (fs::directory_iterator end;
       !ec && it != end && LookupClock::now() < deadline; it.increment(ec))
    visit(*it);
}

struct Candidate {
  fs::path path;
  std::string id;
  fs::file_time_type mtime;
};

TranscriptPath
find_transcript(const TranscriptFind &req, uint64_t earliest_ms = 0,
                LookupDeadline deadline = LookupDeadline::max()) {
  const auto &h = req.harness, &id = req.external_session_id;
  auto cwd = workspace_path(req.cwd);
  if ((!id.empty() && !single_name(id)) || (id.empty() && cwd.empty()) ||
      (h != "claude" && h != "codex" && h != "agy"))
    return {};
  auto home = daemon_home();
  std::vector<Candidate> candidates;
  auto add = [&](const fs::path &p, const std::string &candidate_id) {
    std::error_code ec;
    auto mtime = fs::last_write_time(p, ec);
    if (!ec)
      candidates.push_back({p, candidate_id, mtime});
  };
  if (h == "claude") {
    auto project_key = [](std::string s) {
      for (char &c : s)
        if (!((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
              (c >= '0' && c <= '9')))
          c = '-';
      return s;
    };
    auto key = project_key(cwd);
    auto alias = cwd == "/home" || cwd.starts_with("/home/")
                     ? project_key("/var" + cwd)
                     : key;
    entries(home / claude_root, deadline, [&](const auto &project) {
      if (!id.empty()) {
        add(project.path() / (id + ".jsonl"), id);
      } else if (project.path().filename() == key ||
                 project.path().filename() == alias) {
        entries(project.path(), deadline, [&](const auto &file) {
          if (file.path().extension() == ".jsonl")
            add(file.path(), file.path().stem().string());
        });
      }
    });
  } else if (h == "codex") {
    std::vector<fs::path> dirs{home / codex_root};
    for (size_t digits : {4, 2, 2}) {
      std::vector<fs::path> next;
      for (const auto &dir : dirs)
        entries(dir, deadline, [&](const auto &e) {
          auto name = e.path().filename().string();
          if (name.size() == digits &&
              name.find_first_not_of("0123456789") == name.npos)
            next.push_back(e.path());
        });
      dirs = std::move(next);
    }
    for (const auto &day : dirs)
      entries(day, deadline, [&](const auto &file) {
        auto p = file.path();
        auto stem = p.stem().string();
        constexpr std::string_view prefix = "rollout-";
        constexpr size_t stamp_end =
            prefix.size() + sizeof("YYYY-MM-DDTHH-MM-SS") - 1;
        if (p.extension() != ".jsonl" || !stem.starts_with(prefix))
          return;
        // Normal rollout names encode the complete ID after a timestamp.
        // An exact ID needs no metadata read, even while the file is new.
        std::string cid;
        if (stem.size() > stamp_end && stem[stamp_end] == '-')
          cid = stem.substr(stamp_end + 1);
        if (id.empty() || cid == id ||
            (cid.empty() && stem.ends_with("-" + id)))
          add(p, cid);
      });
  } else {
    auto conversation = [&](const std::string &cid) {
      if (single_name(cid))
        add(home / agy_root / cid / ".system_generated/logs/transcript.jsonl",
            cid);
    };
    if (!id.empty())
      conversation(id);
    else {
      std::set<std::string> seen;
      try {
        auto file = open_transcript(home, home / agy_history, true);
        json_lines(file.fd, false, deadline, [&](const Json &line) {
          auto cid = string_field(line, "conversationId");
          if (workspace_path(string_field(line, "workspace")) == cwd &&
              seen.insert(cid).second)
            conversation(cid);
        });
      } catch (const Problem &) {
        return {};
      }
    }
  }

  if (LookupClock::now() >= deadline)
    return {};
  std::sort(candidates.begin(), candidates.end(),
            [](const auto &a, const auto &b) {
              return std::tie(a.mtime, a.path) > std::tie(b.mtime, b.path);
            });
  for (auto &candidate : candidates) {
    if (LookupClock::now() >= deadline)
      return {};
    try {
      auto file = open_transcript(home, candidate.path);
      if (file_mtime_ms(file.info) < earliest_ms)
        break;
      if (h == "codex" && (id.empty() || candidate.id != id)) {
        std::string matched;
        json_lines(file.fd, true, deadline, [&](const Json &meta) {
          auto payload = meta.find("payload");
          if (string_field(meta, "type") != "session_meta" ||
              payload == meta.end() || !payload->is_object())
            return;
          auto cid = string_field(*payload, "id");
          if (cid.empty())
            cid = candidate.id;
          if (id.empty() ? workspace_path(string_field(*payload, "cwd")) == cwd
                         : cid == id)
            matched = std::move(cid);
        });
        if (matched.empty())
          continue;
        candidate.id = std::move(matched);
      }
      return {file.path.string(), h, candidate.id};
    } catch (const Problem &) {
      // A candidate may disappear or be a symlink out of the allowed roots.
    }
  }
  return {};
}

bool is_allowed_image_path(const fs::path &real, const fs::path &home,
                           const fs::path &tmp_root,
                           const fs::path &var_tmp_root,
                           const std::optional<fs::path> &cwd_root) {
  for (const char *forbidden : {"/etc", "/proc", "/sys", "/dev"}) {
    fs::path fp(forbidden);
    if (real == fp || inside(real, fp))
      return false;
  }
  bool in_root = inside(real, home) || inside(real, tmp_root) ||
                 inside(real, var_tmp_root) ||
                 (cwd_root && inside(real, *cwd_root));
  if (!in_root)
    return false;
  if (inside(real, home)) {
    static constexpr std::array<const char *, 11> sensitive = {
        ".ssh",           ".gnupg", ".aws",    ".kube",
        ".docker",        ".netrc", ".npmrc",  ".pypirc",
        ".git-credentials", ".password-store", ".pki"};
    auto rel = real.lexically_relative(home);
    if (!rel.empty()) {
      auto first = rel.begin()->string();
      for (const char *s : sensitive)
        if (first == s)
          return false;
    }
    auto keyrings = home / ".local/share/keyrings";
    if (real == keyrings || inside(real, keyrings))
      return false;
  }
  return true;
}

std::string sniff_image_mime(std::string_view bytes) {
  if (bytes.size() >= 8 &&
      std::memcmp(bytes.data(), "\x89PNG\r\n\x1a\n", 8) == 0)
    return "image/png";
  if (bytes.size() >= 3 && uint8_t(bytes[0]) == 0xff &&
      uint8_t(bytes[1]) == 0xd8 && uint8_t(bytes[2]) == 0xff)
    return "image/jpeg";
  if (bytes.size() >= 6 &&
      (bytes.substr(0, 6) == "GIF87a" || bytes.substr(0, 6) == "GIF89a"))
    return "image/gif";
  if (bytes.size() >= 2 && bytes[0] == 'B' && bytes[1] == 'M')
    return "image/bmp";
  if (bytes.size() >= 12 && bytes.substr(0, 4) == "RIFF" &&
      bytes.substr(8, 4) == "WEBP")
    return "image/webp";
  return {};
}

ImageData fetch_image(const ImageFetch &m) {
  if (m.path.empty() || m.path.size() > 4096 ||
      m.path.find('\0') != std::string::npos)
    throw Problem(ErrorCode::Invalid, "invalid image path");
  if (m.cwd.size() > 4096 || m.cwd.find('\0') != std::string::npos)
    throw Problem(ErrorCode::Invalid, "invalid image cwd");

  std::string raw = m.path;
  if (raw.starts_with("file://"))
    raw.erase(0, 7);
  if (raw.empty())
    throw Problem(ErrorCode::Invalid, "empty image path");

  auto home = daemon_home();
  std::error_code root_ec;
  fs::path tmp_root = fs::canonical("/tmp", root_ec);
  if (root_ec)
    tmp_root = "/tmp";
  root_ec.clear();
  fs::path var_tmp_root = fs::canonical("/var/tmp", root_ec);
  if (root_ec)
    var_tmp_root = "/var/tmp";

  std::optional<fs::path> cwd_root;
  if (!m.cwd.empty()) {
    std::error_code cwd_ec;
    auto canon_cwd = fs::canonical(m.cwd, cwd_ec);
    if (!cwd_ec && (canon_cwd == home || inside(canon_cwd, home) ||
                    canon_cwd == tmp_root || inside(canon_cwd, tmp_root) ||
                    canon_cwd == var_tmp_root ||
                    inside(canon_cwd, var_tmp_root))) {
      cwd_root = std::move(canon_cwd);
    }
  }

  fs::path candidate;
  if (raw == "~" || raw.starts_with("~/")) {
    candidate = raw.size() > 2 ? home / raw.substr(2) : home;
  } else {
    fs::path p(raw);
    if (p.is_absolute()) {
      candidate = std::move(p);
    } else if (!m.cwd.empty()) {
      fs::path base(m.cwd);
      if (!base.is_absolute())
        throw Problem(ErrorCode::Invalid, "image cwd must be absolute");
      candidate = base / p;
    } else {
      throw Problem(ErrorCode::Invalid, "image path must be absolute");
    }
  }

  std::error_code ec;
  auto weak = fs::weakly_canonical(candidate, ec);
  if (ec)
    throw Problem(ErrorCode::Invalid, "cannot resolve image path");
  if (!is_allowed_image_path(weak, home, tmp_root, var_tmp_root, cwd_root))
    throw Problem(ErrorCode::Invalid, "image path outside allowed roots");

  auto real = fs::canonical(candidate, ec);
  if (ec) {
    if (ec == std::errc::no_such_file_or_directory)
      throw Problem(ErrorCode::Missing, "image file not found");
    if (ec == std::errc::too_many_symbolic_link_levels ||
        ec == std::errc::not_a_directory ||
        ec == std::errc::filename_too_long)
      throw Problem(ErrorCode::Invalid, "invalid image path");
    throw Problem(ErrorCode::Io,
                  "cannot canonicalize image path: " + ec.message());
  }
  if (!is_allowed_image_path(real, home, tmp_root, var_tmp_root, cwd_root))
    throw Problem(ErrorCode::Invalid, "image path outside allowed roots");

  constexpr uint32_t default_image_max_bytes = 2 * 1024 * 1024;
  constexpr uint32_t min_image_max_bytes = 1024;
  constexpr uint32_t max_image_max_bytes = 4 * 1024 * 1024;
  uint32_t limit = m.max_bytes == 0
                       ? default_image_max_bytes
                       : std::clamp(m.max_bytes, min_image_max_bytes,
                                    max_image_max_bytes);

  struct stat st {};
  if (lstat(real.c_str(), &st) < 0) {
    int e = errno;
    auto code = e == ENOENT ? ErrorCode::Missing
                : e == ELOOP || e == ENOTDIR || e == ENAMETOOLONG
                    ? ErrorCode::Invalid
                    : ErrorCode::Io;
    throw Problem(code, std::string("stat image: ") + strerror(e));
  }
  if (!S_ISREG(st.st_mode))
    throw Problem(ErrorCode::Invalid, "expected regular image file");

  Fd fd(open(real.c_str(),
             O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK | O_NOCTTY));
  if (fd.fd < 0) {
    int e = errno;
    auto code = e == ENOENT ? ErrorCode::Missing
                : e == ELOOP || e == ENOTDIR || e == ENAMETOOLONG || e == ENXIO
                    ? ErrorCode::Invalid
                    : ErrorCode::Io;
    throw Problem(code, std::string("open image: ") + strerror(e));
  }
  if (fstat(fd.fd, &st) < 0)
    throw Problem(ErrorCode::Io,
                  std::string("fstat image: ") + strerror(errno));
  if (!S_ISREG(st.st_mode))
    throw Problem(ErrorCode::Invalid, "expected regular image file");
  if (st.st_size < 0 || uint64_t(st.st_size) > limit)
    throw Problem(ErrorCode::Limit, "image file exceeds max_bytes");

  std::string bytes;
  bytes.reserve(size_t(st.st_size));
  char buf[16384];
  for (;;) {
    auto n = read(fd.fd, buf, sizeof buf);
    if (n < 0 && errno == EINTR)
      continue;
    if (n < 0)
      throw Problem(ErrorCode::Io,
                    std::string("read image: ") + strerror(errno));
    if (n == 0)
      break;
    if (bytes.size() + size_t(n) > limit)
      throw Problem(ErrorCode::Limit, "image file exceeds max_bytes");
    bytes.append(buf, size_t(n));
  }

  auto mime = sniff_image_mime(bytes);
  if (mime.empty())
    throw Problem(ErrorCode::Invalid, "not a supported image file");

  return ImageData{real.string(), std::move(mime), std::move(bytes),
                   file_mtime_ms(st)};
}

enum class AutoCloseExited : uint8_t { Clean, All, Off };

struct ReapConfig {
  uint64_t dead_orphan_ttl_s{60};
  uint64_t dead_kept_ttl_s{48 * 3600};
  AutoCloseExited auto_close_exited{AutoCloseExited::Clean};
  uint64_t auto_close_grace_s{5};
};

uint64_t parse_ttl_seconds(std::string_view raw, const char *name) {
  if (raw.empty())
    throw std::runtime_error(std::string("empty value for ") + name);
  for (char ch : raw)
    if (ch < '0' || ch > '9')
      throw std::runtime_error(
          std::string("expected non-negative integer seconds for ") + name);
  try {
    return std::stoull(std::string(raw));
  } catch (const std::exception &) {
    throw std::runtime_error(std::string("invalid seconds for ") + name);
  }
}

AutoCloseExited parse_auto_close_mode(std::string_view raw, const char *name) {
  std::string lower;
  lower.reserve(raw.size());
  for (char ch : raw)
    lower.push_back(ch >= 'A' && ch <= 'Z' ? char(ch - 'A' + 'a') : ch);
  if (lower == "clean")
    return AutoCloseExited::Clean;
  if (lower == "all")
    return AutoCloseExited::All;
  if (lower == "off" || lower == "none" || lower == "false" || lower == "0")
    return AutoCloseExited::Off;
  throw std::runtime_error(std::string("expected clean|all|off for ") + name);
}

bool is_clean_exit_status(int32_t exit_status) {
  return exit_status == 0 || exit_status == 128 + SIGHUP ||
         exit_status == 128 + SIGTERM;
}

struct Client {
  Fd socket;
  uint64_t cookie{};
  bool bridge{}, config_capable{}, fleet_bound{};
  SessionId bound_session_id{};
  bool ready{}, drop{}, closing{};
  Bytes incoming;
  std::deque<std::shared_ptr<const Bytes>> outgoing;
  size_t offset{}, queued{};
  std::set<SessionId> attached;
  std::map<SessionId, Generation> last_sent;
  std::set<SessionId> pending_frames;
  uint64_t last_frame_ms{};
  uint64_t capabilities{WireCapNone};
  uint16_t min_frame_interval_ms{16};
  uint32_t max_queued_bytes{1024 * 1024};
};
class Server {
  static constexpr size_t max_event_ring = 512;
  static constexpr uint64_t supported_wire_caps =
      WireCapCompactFrames | WireCapEventReplay | WireCapTranscriptPush |
      WireCapFleetMesh | WireCapHeartbeat | WireCapImageFetch |
      WireCapTerminalRename;
  Store store;
  Search search;
  Watcher watcher;
  TranscriptWatcher transcript_watcher;
  std::unique_ptr<FleetMesh> fleet;
  std::string path, state_dir;
  bool use_holders{true};
  ReapConfig reap_cfg;
  Fd socket_lock, listener, loop, signals;
  Activity activity;
  bool bound{}, running{true};
  DaemonId id;
  std::map<int, Client> clients;
  std::unique_ptr<Lsp> lsp;
  std::unique_ptr<Mcp> mcp;
  uint64_t next_client{};
  uint64_t next_event_seq{0};
  std::deque<std::pair<uint64_t, Message>> event_ring;
  std::map<SessionId, std::unique_ptr<HeldTerminal>> terminals;
  struct IdentityProbe {
    ForegroundAgent process;
    uint64_t next_probe_ms{}, next_lookup_ms{};
    std::optional<uint64_t> checked_workspace_rev;
    std::string checked_cwd;
    // Recovered holders use the creation time of their private socket.
    uint64_t created_ms =
        std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::system_clock::now().time_since_epoch())
            .count();
    std::string launch_cwd;
    TranscriptPath discovered;
    AgentState previous_state{AgentState::Unknown};
    std::optional<Generation> screen_generation;
    std::string screen_harness;
    AgentStatusUpdate screen_status;
    std::pair<std::string, std::string> published;
    bool has_published_status{};
    AgentState published_state{AgentState::Unknown};
    std::string published_source;
    std::string published_detail;
  };
  std::map<SessionId, IdentityProbe> probes;
  uint64_t identity_tick_ms{};
  std::map<int, SessionId> masters;
  std::map<SessionId, TerminalExited> pending_exit;
  std::map<SessionId, uint64_t> dead_since_ms;
  struct QueuedSubmit {
    std::string text;
    bool append_cr{};
    bool body_sent{};
    uint64_t due_ms{};
    uint64_t delay_ms{60};
  };
  std::map<SessionId, std::deque<QueuedSubmit>> submit_queues;
  void enqueue_terminal_send(SessionId sid, std::string text, bool append_cr,
                             uint64_t delay_ms) {
    auto &t = term(sid);
    auto &q = submit_queues[sid];
    if (q.empty()) {
      if (!append_cr) {
        if (!text.empty())
          with_holder_write(t, [&] { t.queue(text); });
        submit_queues.erase(sid);
      } else if (text.empty()) {
        with_holder_write(t, [&] { t.queue("\r"); });
        submit_queues.erase(sid);
      } else {
        with_holder_write(t, [&] { t.queue(text); });
        q.push_back(QueuedSubmit{"", true, true, now_ms() + delay_ms, delay_ms});
      }
      return;
    }
    q.push_back(
        QueuedSubmit{std::move(text), append_cr, false, 0, delay_ms});
  }
  void drain_submit_queues() {
    if (submit_queues.empty())
      return;
    uint64_t now = now_ms();
    for (auto it = submit_queues.begin(); it != submit_queues.end();) {
      auto tit = terminals.find(it->first);
      if (tit == terminals.end() || !tit->second->summary.alive) {
        it = submit_queues.erase(it);
        continue;
      }
      auto &t = *tit->second;
      auto &q = it->second;
      while (!q.empty()) {
        auto &front = q.front();
        if (front.body_sent) {
          if (front.due_ms > now)
            break;
          try {
            with_holder_write(t, [&] { t.queue("\r"); });
          } catch (...) {
            q.clear();
            break;
          }
          q.pop_front();
        } else {
          if (!front.append_cr) {
            if (!front.text.empty()) {
              try {
                with_holder_write(t, [&] { t.queue(front.text); });
              } catch (...) {
                q.clear();
                break;
              }
            }
            q.pop_front();
          } else if (front.text.empty()) {
            try {
              with_holder_write(t, [&] { t.queue("\r"); });
            } catch (...) {
              q.clear();
              break;
            }
            q.pop_front();
          } else {
            try {
              with_holder_write(t, [&] { t.queue(front.text); });
            } catch (...) {
              q.clear();
              break;
            }
            front.text.clear();
            front.body_sent = true;
            front.due_ms = now + front.delay_ms;
            break;
          }
        }
      }
      if (q.empty())
        it = submit_queues.erase(it);
      else
        ++it;
    }
  }
  void watch(int fd, uint32_t events, int op = EPOLL_CTL_MOD) {
    epoll_event e{};
    e.events = events;
    e.data.fd = fd;
    sys_check(epoll_ctl(loop.fd, op, fd, &e) == 0, "epoll_ctl");
  }
  void arm(Client &c) {
    watch(c.socket.fd, (c.closing ? 0u : (EPOLLIN | EPOLLRDHUP)) |
                           (!c.outgoing.empty() ? EPOLLOUT : 0u));
  }
  void enqueue(Client &c, std::shared_ptr<const Bytes> data) {
    if (c.drop || c.closing)
      return;
    if (data->size() > queue_limit - c.queued) {
      c.drop = true;
      return;
    }
    c.queued += data->size();
    bool first = c.outgoing.empty();
    c.outgoing.push_back(std::move(data));
    if (first)
      arm(c);
  }
  static bool is_replayable_event(const Message &m) {
    return std::holds_alternative<WorkspaceStateUpdated>(m) ||
           std::holds_alternative<TerminalStatusUpdate>(m) ||
           std::holds_alternative<AgentStatusUpdate>(m) ||
           std::holds_alternative<PromptOpened>(m) ||
           std::holds_alternative<PromptResult>(m) ||
           std::holds_alternative<ConfigChanged>(m) ||
           std::holds_alternative<TerminalExited>(m);
  }
  void replay_events(Client &c, uint64_t resume_event_seq) {
    for (const auto &[seq, ev] : event_ring) {
      if (seq <= resume_event_seq)
        continue;
      if (!c.config_capable && std::holds_alternative<ConfigChanged>(ev))
        continue;
      enqueue(c, std::make_shared<const Bytes>(encode({{}, ev})));
      enqueue(c, std::make_shared<const Bytes>(
                     encode({{}, EventSeqMarker{seq}})));
      if (c.drop || c.closing)
        break;
    }
  }
  void emit(const Message &m, std::optional<SessionId> session = {}) {
    if (auto *b = std::get_if<BufferUpdated>(&m);
        b && (b->end_byte > b->start_byte || !b->replacement_utf8.empty()))
      lsp->sync(b->buffer_id);
    if (mcp)
      mcp->event(m);
    uint64_t seq = 0;
    if (is_replayable_event(m)) {
      seq = ++next_event_seq;
      event_ring.emplace_back(seq, m);
      while (event_ring.size() > max_event_ring)
        event_ring.pop_front();
    }
    std::shared_ptr<const Bytes> blob;
    std::shared_ptr<const Bytes> seq_blob;
    for (auto &[fd, c] : clients)
      if (c.ready && !c.drop && !c.fleet_bound &&
          (c.config_capable || !std::holds_alternative<ConfigChanged>(m)) &&
          c.bridge == std::holds_alternative<McpNotification>(m) &&
          (!session || c.attached.contains(*session))) {
        if (!blob)
          blob = std::make_shared<const Bytes>(encode({{}, m}));
        enqueue(c, blob);
        if (seq && (c.capabilities & WireCapEventReplay) != 0) {
          if (!seq_blob)
            seq_blob = std::make_shared<const Bytes>(
                encode({{}, EventSeqMarker{seq}}));
          enqueue(c, seq_blob);
        }
      }
  }
  HeldTerminal &term(SessionId sid) {
    auto it = terminals.find(sid);
    if (it == terminals.end())
      throw Problem(ErrorCode::Missing, "unknown terminal");
    return *it->second;
  }
  auto list() const {
    std::vector<TerminalSummary> out;
    for (auto &[sid, t] : terminals)
      out.push_back(t->summary);
    return out;
  }
  std::string activity_snapshot() const {
    // Use already published state. Do not probe processes, attach to panes,
    // clear unread marks or issue fresh RPCs to other hosts for observers.
    std::vector<AgentStatusUpdate> reports;
    for (const auto &[sid, probe] : probes) {
      if (!probe.has_published_status)
        continue;
      AgentStatusUpdate item{};
      item.session_id = sid;
      item.state = probe.published_state;
      item.harness = probe.published.first;
      reports.push_back(std::move(item));
    }
    return activity_json(now_ms(), fleet->local_label(), store.workspace(),
                         list(), reports, mcp->prompts(), fleet->list_peers());
  }
  void arm(HeldTerminal &t) {
    if (t.fd.fd >= 0)
      watch(t.fd.fd, EPOLLIN | (t.wants_write() ? EPOLLOUT : 0u));
  }
  static uint64_t now_ms() {
    return uint64_t(std::chrono::duration_cast<std::chrono::milliseconds>(
                        std::chrono::steady_clock::now().time_since_epoch())
                        .count());
  }
  static uint64_t wall_now_ms() {
    return uint64_t(std::chrono::duration_cast<std::chrono::milliseconds>(
                        std::chrono::system_clock::now().time_since_epoch())
                        .count());
  }
  std::string dead_since_path() const { return state_dir + "/dead_terminals"; }
  void load_dead_since() {
    dead_since_ms.clear();
    std::ifstream in(dead_since_path());
    if (!in)
      return;
    uint64_t sid{}, ts{};
    while (in >> sid >> ts)
      if (sid && ts)
        dead_since_ms[SessionId{sid}] = ts;
  }
  void save_dead_since() const {
    auto target = dead_since_path();
    if (dead_since_ms.empty()) {
      std::error_code ec;
      fs::remove(target, ec);
      return;
    }
    auto tmp = target + ".tmp";
    Fd fd(open(tmp.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600));
    if (fd.fd < 0)
      return;
    std::ostringstream out;
    for (const auto &[sid, ts] : dead_since_ms)
      out << sid.value << ' ' << ts << '\n';
    auto s = out.str();
    const char *p = s.data();
    size_t rem = s.size();
    while (rem > 0) {
      auto n = write(fd.fd, p, rem);
      if (n < 0 && errno == EINTR)
        continue;
      if (n <= 0) {
        unlink(tmp.c_str());
        return;
      }
      p += n;
      rem -= size_t(n);
    }
    (void)fsync(fd.fd);
    fd = Fd{};
    if (rename(tmp.c_str(), target.c_str()) != 0)
      unlink(tmp.c_str());
  }
  bool record_terminal_dead(SessionId sid, bool persist = true) {
    auto [it, inserted] = dead_since_ms.emplace(sid, wall_now_ms());
    if (inserted && persist)
      save_dead_since();
    return inserted;
  }
  enum class ReapPaneAction : uint8_t { None, DetachKeep, ClosePane };
  bool destroy_terminal(SessionId sid,
                        ReapPaneAction pane_action = ReapPaneAction::None,
                        bool persist_dead = true) {
    auto it = terminals.find(sid);
    if (it == terminals.end())
      return false;
    auto &t = *it->second;
    if (t.fd.fd >= 0) {
      epoll_ctl(loop.fd, EPOLL_CTL_DEL, t.fd.fd, nullptr);
      masters.erase(t.fd.fd);
    }
    t.close_holder();
    for (auto &[fd, p] : clients) {
      p.attached.erase(sid);
      p.last_sent.erase(sid);
      p.pending_frames.erase(sid);
    }
    terminals.erase(it);
    probes.erase(sid);
    submit_queues.erase(sid);
    pending_exit.erase(sid);
    bool removed_dead = dead_since_ms.erase(sid) > 0;
    if (removed_dead && persist_dead)
      save_dead_since();
    bool ws_changed = false;
    if (pane_action == ReapPaneAction::ClosePane)
      ws_changed = store.close_terminal_pane(sid);
    else if (pane_action == ReapPaneAction::DetachKeep)
      ws_changed = store.detach_reaped_terminal(sid);
    if (ws_changed)
      emit(WorkspaceStateUpdated{store.workspace()});
    return true;
  }
  void reap_dead_terminals() {
    if (terminals.empty())
      return;
    if (reap_cfg.dead_orphan_ttl_s == 0 && reap_cfg.dead_kept_ttl_s == 0 &&
        reap_cfg.auto_close_exited == AutoCloseExited::Off)
      return;
    std::set<SessionId> referenced;
    for (const auto &tab : store.workspace().tabs)
      for (const auto &node : tab.nodes)
        if (!node.is_split && node.kind == PaneKind::Terminal &&
            node.session_id.value)
          referenced.insert(node.session_id);
    uint64_t now = wall_now_ms();
    bool dead_dirty = false;
    std::vector<std::pair<SessionId, ReapPaneAction>> to_reap;
    auto secs_to_ms = [](uint64_t s) -> uint64_t {
      return s > (UINT64_MAX / 1000) ? UINT64_MAX : s * 1000;
    };
    for (const auto &[sid, t] : terminals) {
      if (t->summary.alive)
        continue;
      auto [dit, inserted] = dead_since_ms.emplace(sid, now);
      if (inserted)
        dead_dirty = true;
      if (dit->second > now + 60000) {
        dit->second = now;
        dead_dirty = true;
      }
      uint64_t age_ms = now > dit->second ? now - dit->second : 0;
      bool is_ref = referenced.contains(sid);
      if (!is_ref) {
        if (reap_cfg.dead_orphan_ttl_s > 0 &&
            age_ms >= secs_to_ms(reap_cfg.dead_orphan_ttl_s))
          to_reap.emplace_back(sid, ReapPaneAction::None);
        continue;
      }
      bool auto_close =
          reap_cfg.auto_close_exited == AutoCloseExited::All ||
          (reap_cfg.auto_close_exited == AutoCloseExited::Clean &&
           is_clean_exit_status(t->summary.exit_status));
      if (auto_close) {
        if (age_ms >= secs_to_ms(reap_cfg.auto_close_grace_s))
          to_reap.emplace_back(sid, ReapPaneAction::ClosePane);
        continue;
      }
      if (reap_cfg.dead_kept_ttl_s > 0 &&
          age_ms >= secs_to_ms(reap_cfg.dead_kept_ttl_s))
        to_reap.emplace_back(sid, ReapPaneAction::DetachKeep);
    }
    for (const auto &[sid, action] : to_reap) {
      if (destroy_terminal(sid, action, /*persist_dead=*/false))
        dead_dirty = true;
    }
    if (dead_dirty)
      save_dead_since();
  }
  // Keep guesses outside the holder's tracker. Its registered identity is
  // authoritative and participates in stale-hook rejection.
  AgentStatusUpdate resolved_status(HeldTerminal &t) {
    auto &probe = probes[t.summary.session_id];
    auto now = now_ms();
    if (t.summary.alive && now >= probe.next_probe_ms) {
      pid_t root = t.is_held() ? holder_pty_child(t.fd.fd) : t.local_pid();
      auto process = inspect_pty_foreground(root);
      if (process.pid != probe.process.pid ||
          process.harness != probe.process.harness)
        probe.discovered = {};
      probe.process = std::move(process);
      probe.next_probe_ms = now + 1000;
    }
    if (probe.screen_generation != t.summary.generation) {
      auto lines = frame_plain_lines(t.current_screen());
      probe.screen_harness = visible_agent_harness(lines);
      if (t.is_held() && t.summary.alive) {
        AgentStatusTracker local_screen(t.summary.session_id);
        std::string h = !t.current_agent_status().harness.empty()
                            ? t.current_agent_status().harness
                            : (!probe.process.harness.empty()
                                   ? probe.process.harness
                                   : probe.screen_harness);
        if (!h.empty())
          local_screen.set_identity(h, "");
        local_screen.observe_screen(lines);
        probe.screen_status = local_screen.status();
      } else {
        probe.screen_status = {};
      }
      probe.screen_generation = t.summary.generation;
    }
    auto ag = with_detected_identity(t.current_agent_status(), probe.process,
                                     probe.screen_harness);
    if (t.is_held() && t.summary.alive &&
        probe.screen_status.state != AgentState::Unknown) {
      bool holder_is_explicit =
          !ag.source.empty() && ag.source != "unknown" &&
          ag.source != "hook" && !ag.source.starts_with("screen:");
      bool daemon_high_priority =
          probe.screen_status.source == "screen:approval" ||
          probe.screen_status.source == "screen:question";
      if (!holder_is_explicit &&
          (daemon_high_priority || ag.source.empty() ||
           ag.source == "unknown" || ag.source.starts_with("screen:"))) {
        ag.state = probe.screen_status.state;
        ag.source = probe.screen_status.source;
        ag.detail = probe.screen_status.detail;
      }
    }
    if (ag.harness.empty())
      ag.harness = probe.discovered.harness;
    if (ag.external_session_id.empty() &&
        ag.harness == probe.discovered.harness)
      ag.external_session_id = probe.discovered.external_session_id;
    return ag;
  }
  bool transcript_conflicts(SessionId sid, const TranscriptPath &found,
                            const std::string &matched_cwd) {
    for (const auto &tab : store.workspace().tabs)
      for (const auto &node : tab.nodes)
        if (!node.is_split && node.kind == PaneKind::Terminal &&
            node.session_id != sid &&
            node.keep.external_session_id == found.external_session_id)
          return true;
    for (auto &[other, t] : terminals) {
      if (other == sid || !t->summary.alive)
        continue;
      const auto ag = resolved_status(*t);
      if (ag.external_session_id == found.external_session_id)
        return true;
      // Two unidentified agents in the same directory cannot be distinguished
      // by mtime. Wait for a hook or an explicit ID to disambiguate them.
      if (!matched_cwd.empty() && ag.harness == found.harness &&
          ag.external_session_id.empty() &&
          workspace_path(probes[other].process.cwd) ==
              workspace_path(matched_cwd))
        return true;
    }
    return false;
  }
  bool persist_identity(const AgentStatusUpdate &ag, const std::string &cwd) {
    if (ag.harness.empty() || ag.external_session_id.empty())
      return true;
    try {
      if (store.register_terminal_session(
              {ag.session_id, ag.harness, ag.external_session_id, cwd}))
        emit(WorkspaceStateUpdated{store.workspace()});
    } catch (const std::exception &e) {
      std::cerr << "persist session identity: " << e.what() << '\n';
      return false;
    }
    return true;
  }
  AgentStatusUpdate publish_agent(HeldTerminal &t,
                                  bool only_if_changed = false) {
    auto ag = resolved_status(t);
    auto sid = t.summary.session_id;
    auto &probe = probes[sid];
    auto &published = probe.published;
    auto &cwd =
        probe.process.cwd.empty() ? probe.launch_cwd : probe.process.cwd;
    if (t.summary.alive && !ag.harness.empty() &&
        ag.external_session_id.empty() && !cwd.empty() &&
        now_ms() >= probe.next_lookup_ms) {
      probe.next_lookup_ms = now_ms() + 5000;
      try {
        auto found =
            find_transcript({sid, ag.harness, cwd, {}}, probe.created_ms - 5000,
                            LookupClock::now() + std::chrono::milliseconds(40));
        if (!found.external_session_id.empty() &&
            !transcript_conflicts(sid, found, cwd)) {
          ag.external_session_id = found.external_session_id;
          probe.discovered = std::move(found);
        }
      } catch (const Problem &) {
        // HOME or the transcript directory can be temporarily unavailable.
      }
    }
    auto identity = std::make_pair(ag.harness, ag.external_session_id);
    if (probe.checked_workspace_rev != store.workspace().workspace_rev ||
        identity != published || cwd != probe.checked_cwd) {
      if (persist_identity(ag, cwd)) {
        probe.checked_workspace_rev = store.workspace().workspace_rev;
        probe.checked_cwd = cwd;
      } else {
        probe.checked_workspace_rev.reset();
      }
    }
    bool unread = t.unread;
    if (ag.state == AgentState::Working)
      t.unread = false;
    else if (probe.previous_state == AgentState::Working &&
             (ag.state == AgentState::Idle || ag.state == AgentState::Unknown ||
              (ag.state == AgentState::Exited && ag.source == "hook")))
      t.unread = true;
    bool newly_blocked = ag.state == AgentState::Blocked &&
                         probe.previous_state != AgentState::Blocked &&
                         !t.attention;
    probe.previous_state = ag.state;
    t.attention |= newly_blocked;
    if (unread != t.unread || newly_blocked)
      emit(TerminalStatusUpdate{sid, t.attention, t.unread, t.summary.alive,
                                t.summary.exit_status});
    bool status_changed = !probe.has_published_status ||
                          ag.state != probe.published_state ||
                          ag.source != probe.published_source ||
                          ag.detail != probe.published_detail;
    if (!only_if_changed || identity != published || status_changed) {
      published = std::move(identity);
      probe.has_published_status = true;
      probe.published_state = ag.state;
      probe.published_source = ag.source;
      probe.published_detail = ag.detail;
      emit(ag);
    }
    return ag;
  }
  // Terminal creation and tab creation are separate RPCs. A short-lived agent
  // can report its identity (and exit) before its first pane exists.
  void seed_pane_identities(std::vector<SplitNode> &nodes) {
    for (auto &node : nodes) {
      if (node.is_split || node.kind != PaneKind::Terminal ||
          !node.keep.external_session_id.empty())
        continue;
      auto it = probes.find(node.session_id);
      if (it == probes.end())
        continue;
      const auto &probe = it->second;
      const auto &[harness, external_id] = probe.published;
      if (harness.empty() || external_id.empty() ||
          (!node.keep.harness.empty() && node.keep.harness != harness))
        continue;
      const auto &cwd =
          probe.process.cwd.empty() ? probe.launch_cwd : probe.process.cwd;
      if (harness.size() > 64 || external_id.size() > 256 ||
          !valid_utf8(harness) || !valid_utf8(external_id))
        continue;
      node.keep.enabled = true;
      node.keep.harness = harness;
      node.keep.external_session_id = external_id;
      if (!cwd.empty() && cwd.size() <= 4096 && valid_utf8(cwd))
        node.keep.cwd = cwd;
    }
  }
  void flush_client_frames(Client &c, bool force = false) {
    if (c.pending_frames.empty() || c.drop || c.closing || !c.ready)
      return;
    // Never overflow a slow client with terminal frames: hold pending until
    // its send queue drains below max_queued_bytes, then catch up with a
    // coalesced diff/snapshot!
    if (c.queued >= c.max_queued_bytes)
      return;
    uint64_t now = now_ms();
    if (!force && (c.queued > 0 || c.min_frame_interval_ms > 16) &&
        c.last_frame_ms > 0 && now >= c.last_frame_ms &&
        now - c.last_frame_ms < c.min_frame_interval_ms)
      return;
    auto todo = std::exchange(c.pending_frames, {});
    for (auto it_sid = todo.begin(); it_sid != todo.end(); ++it_sid) {
      if (c.queued >= c.max_queued_bytes) {
        c.pending_frames.insert(it_sid, todo.end());
        break;
      }
      auto sid = *it_sid;
      auto it = terminals.find(sid);
      if (it == terminals.end() || !c.attached.contains(sid))
        continue;
      auto seen = c.last_sent.contains(sid) ? c.last_sent[sid] : Generation{0};
      if (seen == it->second->summary.generation)
        continue;
      auto frame = it->second->attach(seen);
      std::shared_ptr<const Bytes> blob;
      if ((c.capabilities & WireCapCompactFrames) != 0)
        blob = std::make_shared<const Bytes>(encode({{}, pack_frame(frame)}));
      else
        blob = std::make_shared<const Bytes>(encode({{}, frame}));
      // Never drop a slow client due to terminal frames alone.
      if (blob->size() > queue_limit - c.queued) {
        c.pending_frames.insert(it_sid, todo.end());
        break;
      }
      c.last_sent[sid] = frame.generation;
      enqueue(c, std::move(blob));
    }
    c.last_frame_ms = now;
  }
  void notify_frame(HeldTerminal &t) {
    auto sid = t.summary.session_id;
    for (auto &[fd, c] : clients) {
      if (c.ready && !c.drop && !c.bridge && c.attached.contains(sid)) {
        c.pending_frames.insert(sid);
        if (c.queued == 0)
          flush_client_frames(c, c.min_frame_interval_ms <= 16);
      }
    }
  }
  void drain_holder_pushes(HeldTerminal &t) {
    if (!t.has_pending_pushes())
      return;
    auto res = t.drain_pushes();
    apply_pump_result(t, res);
  }
  void apply_pump_result(HeldTerminal &t, HeldTerminal::PumpResult &res) {
    bool status_changed = false;
    auto sid = t.summary.session_id;
    if (res.frame_updated)
      notify_frame(t);
    for (auto &s : res.signals) {
      emit(s, sid);
      if ((s.kind == SignalKind::Notification || s.kind == SignalKind::Bell) &&
          !t.attention) {
        t.attention = true;
        status_changed = true;
      }
    }
    if (res.agent_updated)
      publish_agent(t);
    else if (res.frame_updated && t.is_held())
      publish_agent(t, true);
    if (res.exited) {
      record_terminal_dead(sid);
      emit(*res.exited, sid);
      status_changed = true;
    }
    if (status_changed)
      emit(TerminalStatusUpdate{sid, t.attention, t.unread, t.summary.alive,
                                t.summary.exit_status});
    for (auto &[reply, msg] : res.rpc_replies)
      if (reply)
        reply(std::move(msg));
  }
  void mark_holder_gone(HeldTerminal &t) {
    auto sid = t.summary.session_id;
    if (t.fd.fd >= 0) {
      epoll_ctl(loop.fd, EPOLL_CTL_DEL, t.fd.fd, nullptr);
      masters.erase(t.fd.fd);
      t.fd = Fd{};
    }
    t.fail_pending_rpcs(ErrorCode::Io, "holder disconnected");
    if (!t.summary.alive)
      return;
    t.summary.alive = false;
    t.summary.exit_status = -1;
    record_terminal_dead(sid);
    emit(TerminalExited{sid, -1, 0}, sid);
    emit(TerminalStatusUpdate{sid, t.attention, t.unread, false, -1});
    publish_agent(t);
  }
  bool try_reconnect_holder(HeldTerminal &t) {
    if (!t.is_held())
      return false;
    if (t.fd.fd >= 0) {
      epoll_ctl(loop.fd, EPOLL_CTL_DEL, t.fd.fd, nullptr);
      masters.erase(t.fd.fd);
    }
    bool gone = false;
    if (!t.reconnect(&gone)) {
      if (gone)
        mark_holder_gone(t);
      else
        t.fail_pending_rpcs(ErrorCode::Io, "holder disconnected");
      return false;
    }
    int hfd = t.fd.fd;
    watch(hfd, EPOLLIN | (t.wants_write() ? EPOLLOUT : 0u), EPOLL_CTL_ADD);
    masters.emplace(hfd, t.summary.session_id);
    notify_frame(t);
    drain_holder_pushes(t);
    publish_agent(t, true);
    if (!t.summary.alive) {
      record_terminal_dead(t.summary.session_id);
      emit(TerminalStatusUpdate{t.summary.session_id, t.attention, t.unread,
                                false, t.summary.exit_status});
    }
    if (t.has_pending_rpcs()) {
      t.replay_pending_rpcs(now_ms());
      arm(t);
    }
    return true;
  }
  template <class F> auto with_holder_rpc(HeldTerminal &t, F &&fn) {
    if (t.is_held() && t.fd.fd < 0)
      try_reconnect_holder(t);
    try {
      return fn();
    } catch (const Problem &e) {
      if (t.is_held() && e.code == ErrorCode::Io && try_reconnect_holder(t))
        return fn();
      throw;
    }
  }
  template <class F>
  void with_holder_write(HeldTerminal &t, F &&fn,
                         bool allow_retry_after_io = false) {
    if (t.is_held() && t.fd.fd < 0) {
      if (!try_reconnect_holder(t))
        throw Problem(ErrorCode::Io, "holder disconnected");
    }
    int before_fd = t.fd.fd;
    auto cleanup_dead_fd = [&] {
      if (before_fd >= 0 && t.fd.fd < 0) {
        epoll_ctl(loop.fd, EPOLL_CTL_DEL, before_fd, nullptr);
        masters.erase(before_fd);
      }
    };
    try {
      fn();
    } catch (const Problem &e) {
      if (t.is_held() && e.code == ErrorCode::Io) {
        cleanup_dead_fd();
        if (allow_retry_after_io) {
          if (try_reconnect_holder(t)) {
            fn();
            arm(t);
            return;
          }
          throw;
        }
        // Reconnect only to restore future visibility (or mark a dead holder
        // exited); never silently replay a non-idempotent write.
        (void)try_reconnect_holder(t);
        throw Problem(ErrorCode::Io,
                      "holder write outcome unknown after disconnect");
      }
      throw;
    }
    if (t.is_held() && t.fd.fd < 0) {
      cleanup_dead_fd();
      if (allow_retry_after_io) {
        if (try_reconnect_holder(t)) {
          fn();
          arm(t);
          return;
        }
        throw Problem(ErrorCode::Io, "holder disconnected");
      }
      (void)try_reconnect_holder(t);
      throw Problem(ErrorCode::Io,
                    "holder write outcome unknown after disconnect");
    }
    arm(t);
  }
  bool dispatch_async_holder(Message &message, HeldTerminal::RpcReply respond) {
    auto start_on = [&](SessionId sid, Message req,
                        HeldTerminal::RpcReply cb) -> bool {
      auto &t = term(sid);
      if (!t.is_held())
        return false;
      if (t.fd.fd < 0 && !try_reconnect_holder(t))
        throw Problem(ErrorCode::Io, "holder disconnected");
      int before_fd = t.fd.fd;
      try {
        t.start_rpc(req, now_ms() + 2500, cb);
      } catch (const Problem &e) {
        if (e.code == ErrorCode::Io) {
          if (before_fd >= 0 && t.fd.fd < 0) {
            epoll_ctl(loop.fd, EPOLL_CTL_DEL, before_fd, nullptr);
            masters.erase(before_fd);
          }
          if (try_reconnect_holder(t)) {
            t.start_rpc(std::move(req), now_ms() + 2500, std::move(cb));
            arm(t);
            return true;
          }
        }
        throw;
      }
      arm(t);
      return true;
    };
    if (auto *r = std::get_if<TerminalScrollbackRead>(&message))
      return start_on(r->session_id, *r, std::move(respond));
    if (auto *r = std::get_if<TerminalBlocksRead>(&message))
      return start_on(r->session_id, *r, std::move(respond));
    if (auto *r = std::get_if<AgentReport>(&message)) {
      SessionId sid = r->session_id;
      auto wrapped = [this, sid,
                      respond = std::move(respond)](Message reply) mutable {
        if (std::holds_alternative<AgentStatusUpdate>(reply)) {
          if (auto it = terminals.find(sid); it != terminals.end()) {
            auto &t = *it->second;
            respond(publish_agent(t));
            return;
          }
        }
        respond(std::move(reply));
      };
      return start_on(sid, *r, std::move(wrapped));
    }
    return false;
  }
  void publish_proposals(BufferId id) {
    emit(ProposalsUpdated{store.listing(id)});
  }
  void reconcile() {
    for (auto &path : watcher.changes())
      for (auto &s : store.list())
        if (s.path == path) {
          try {
            auto cur = Store::disk_state(path);
            auto cur_fp = cur.fingerprint();
            if (!watcher.changed(path, cur.text)) {
              auto base = store.disk_baseline(s.buffer_id);
              if (!base || *base == cur_fp)
                continue;
            }
            const auto &b = store.get(s.buffer_id);
            auto old_size = b.text.size();
            store.clear_disk_proposals(b.buffer_id);
            if (b.text != cur.text) {
              if (b.dirty) {
                store.note_disk_state(b.buffer_id, cur_fp);
                store.propose({b.buffer_id, b.buffer_rev, "disk-change",
                               line_diff(b.text, cur.text)});
              } else {
                store.reload_disk({b.buffer_id, cur.text});
                if (!cur.exists)
                  store.set_disk_baseline(b.buffer_id, cur_fp);
                emit(BufferUpdated{b.buffer_id, b.buffer_rev, false,
                                   b.cursor_byte_offset, 0, old_size, b.text});
              }
            } else if (cur.exists || !b.dirty) {
              store.set_disk_baseline(b.buffer_id, cur_fp);
            }
            publish_proposals(b.buffer_id);
          } catch (const std::exception &e) {
            std::cerr << "disk reconciliation: " << e.what() << '\n';
          }
        }
  }
  void flush_transcript_updates() {
    auto updates = transcript_watcher.drain();
    for (auto &[cookie, upd] : updates) {
      auto blob = std::make_shared<const Bytes>(encode({{}, std::move(upd)}));
      for (auto &[fd, c] : clients) {
        if (c.cookie == cookie && c.ready && !c.drop && !c.closing &&
            !c.fleet_bound) {
          enqueue(c, blob);
          break;
        }
      }
    }
  }
  void flush_fleet_updates() {
    if (!fleet)
      return;
    for (auto &peer : fleet->take_dirty_peers()) {
      auto blob = std::make_shared<const Bytes>(
          encode({{}, FleetPeerUpdated{std::move(peer)}}));
      for (auto &[fd, c] : clients) {
        if (c.ready && !c.drop && !c.closing && !c.bridge && !c.fleet_bound &&
            (c.capabilities & WireCapFleetMesh) != 0) {
          enqueue(c, blob);
        }
      }
    }
  }
  Message handle(Client &c, Message &message) {
    if (auto *fb = std::get_if<FleetBind>(&message)) {
      if (c.ready || c.fleet_bound)
        throw Problem(ErrorCode::Invalid, "FleetBind must precede Hello");
      if (!fleet)
        throw Problem(ErrorCode::Missing, "fleet mesh unavailable");
      int cfd = c.socket.fd;
      uint64_t cookie = c.cookie;
      fleet->bind_client(
          cookie, fb->peer_id,
          [this, cfd, cookie](std::shared_ptr<const Bytes> blob) {
            auto it = clients.find(cfd);
            if (it != clients.end() && it->second.cookie == cookie &&
                !it->second.drop && !it->second.closing)
              enqueue(it->second, std::move(blob));
          },
          [this, cfd, cookie](std::string) {
            auto it = clients.find(cfd);
            if (it != clients.end() && it->second.cookie == cookie) {
              it->second.drop = true;
              if (it->second.socket.fd >= 0)
                shutdown(it->second.socket.fd, SHUT_RDWR);
            }
          });
      c.fleet_bound = true;
      return Ack{};
    }
    if (auto *h = std::get_if<Hello>(&message)) {
      if (h->version < protocol_version ||
          h->version > terminal_rename_server_revision)
        throw Problem(ErrorCode::Version, "unsupported protocol version");
      if (c.ready)
        throw Problem(ErrorCode::Invalid, "duplicate Hello");
      c.bridge = h->client_name == "side2-mcp" ||
                 h->client_name.starts_with("side2-mcp:");
      c.bound_session_id = {};
      if (h->client_name.starts_with("side2-mcp:sid=")) {
        auto sid_str = h->client_name.substr(std::strlen("side2-mcp:sid="));
        try {
          size_t pos = 0;
          uint64_t sid = std::stoull(sid_str, &pos);
          if (sid > 0 && pos == sid_str.size())
            c.bound_session_id = SessionId{sid};
        } catch (...) {
        }
      }
      c.config_capable = h->version >= config_server_revision;
      c.ready = true;
      return Welcome{id, terminal_rename_server_revision, list(), store.list(),
                     store.layout()};
    }
    if (!c.ready)
      throw Problem(ErrorCode::Version, "send Hello first");
    return std::visit(
        [&]<class T>(T &m) -> Message {
          if constexpr (std::is_same_v<T, DaemonReload>) {
            mcp->reload();
            return Ack{};
          } else if constexpr (std::is_same_v<T, EditorContext>) {
            if (m.buffer_id.value)
              store.get(m.buffer_id);
            mcp->set_context(m);
            return Ack{};
          } else if constexpr (std::is_same_v<T, PromptAnswer>)
            return mcp->answer(m);
          else if constexpr (std::is_same_v<T, PromptsRead>)
            return mcp->prompts();
          else if constexpr (std::is_same_v<T, AnnotationsRead>)
            return mcp->annotations(m.buffer_id);
          else if constexpr (std::is_same_v<T, WorkspaceSearch>)
            return search.run(m, store, list());
          else if constexpr (std::is_same_v<T, TerminalCreate>) {
            if (terminals.size() >= 128)
              throw Problem(ErrorCode::Limit, "terminal limit reached");
            SessionId sid{store.allocate_session_id()};
            std::unique_ptr<HeldTerminal> obj;
            if (use_holders)
              obj = HeldTerminal::spawn_held(sid, m, id, path,
                                             state_dir + "/holders");
            else
              obj = std::make_unique<HeldTerminal>(
                  std::make_unique<Terminal>(sid, m, id, path));
            auto &t = *obj;
            watch(t.fd.fd, EPOLLIN, EPOLL_CTL_ADD);
            masters.emplace(t.fd.fd, sid);
            terminals.emplace(sid, std::move(obj));
            probes[sid].launch_cwd = m.cwd;
            auto initial = t.attach({});
            c.attached.insert(sid);
            c.last_sent[sid] = initial.generation;
            emit(TerminalStatusUpdate{sid, false, false, true, -1});
            publish_agent(t);
            return TerminalCreated{sid, std::move(initial)};
          } else if constexpr (std::is_same_v<T, TerminalBlocksRead>) {
            auto &t = term(m.session_id);
            auto out = with_holder_rpc(t, [&] { return t.blocks(m.max_blocks); });
            drain_holder_pushes(t);
            return out;
          } else if constexpr (std::is_same_v<T, TerminalList>)
            return TerminalListing{list()};
          else if constexpr (std::is_same_v<T, TerminalAttach>) {
            auto &t = term(m.session_id);
            if (t.is_held() && t.fd.fd < 0)
              try_reconnect_holder(t);
            drain_holder_pushes(t);
            auto frame = t.attach(m.last_seen_generation);
            c.attached.insert(m.session_id);
            c.last_sent[m.session_id] = frame.generation;
            c.pending_frames.erase(m.session_id);
            return frame;
          } else if constexpr (std::is_same_v<T, TerminalDetach>) {
            c.attached.erase(m.session_id);
            c.last_sent.erase(m.session_id);
            c.pending_frames.erase(m.session_id);
            return Ack{};
          } else if constexpr (std::is_same_v<T, TerminalInputBytes> ||
                               std::is_same_v<T, TerminalKeyEvent> ||
                               std::is_same_v<T, TerminalPaste>) {
            auto &t = term(m.session_id);
            with_holder_write(t, [&] {
              if constexpr (std::is_same_v<T, TerminalKeyEvent>)
                t.key(m);
              else if constexpr (std::is_same_v<T, TerminalPaste>)
                t.paste(m.utf8);
              else
                t.queue(m.bytes);
            });
            return Ack{};
          } else if constexpr (std::is_same_v<T, TerminalScrollbackRead>) {
            auto &t = term(m.session_id);
            auto out = with_holder_rpc(t, [&] { return t.history(m); });
            drain_holder_pushes(t);
            return out;
          } else if constexpr (std::is_same_v<T, TerminalResize>) {
            auto &t = term(m.session_id);
            bool changed = false;
            with_holder_write(
                t, [&] { changed = t.resize(m); },
                /*allow_retry_after_io=*/true);
            if (changed)
              notify_frame(t);
            return Ack{};
          } else if constexpr (std::is_same_v<T, TerminalClose>) {
            auto &t = term(m.session_id);
            if (m.signal < 0 || m.signal >= NSIG)
              throw Problem(ErrorCode::Invalid, "invalid signal");
            if (t.is_held() && t.summary.alive && t.fd.fd < 0)
              try_reconnect_holder(t);
            if (t.summary.alive) {
              try {
                with_holder_write(
                    t, [&] { t.send_signal(m.signal ? m.signal : SIGHUP); });
              } catch (const Problem &e) {
                if (!t.summary.alive)
                  goto remove_dead_terminal;
                throw;
              }
            } else {
            remove_dead_terminal:
              destroy_terminal(m.session_id, ReapPaneAction::None);
            }
            return Ack{};
          } else if constexpr (std::is_same_v<T, BufferOpen>) {
            auto &b = store.open_buffer(m.path);
            if (!b.path.empty() && !watcher.tracks(b.path))
              watcher.track(b.path,
                            b.dirty ? Store::disk_text(b.path) : b.text);
            lsp->sync(b.buffer_id);
            return b;
          } else if constexpr (std::is_same_v<T, DiagnosticsRead>) {
            store.get(m.buffer_id);
            return lsp->diagnostics(m.buffer_id);
          } else if constexpr (std::is_same_v<T, BufferProposeDiff>) {
            auto p = store.propose(m);
            publish_proposals(m.buffer_id);
            return p;
          } else if constexpr (std::is_same_v<T, BufferListProposals>)
            return store.listing(m.buffer_id);
          else if constexpr (std::is_same_v<T, BufferResolveHunk>) {
            if (auto u = store.resolve(m))
              emit(*u);
            publish_proposals(m.buffer_id);
            return Ack{};
          } else if constexpr (std::is_same_v<T, BufferGet>)
            return store.get(m.buffer_id);
          else if constexpr (std::is_same_v<T, BufferList>)
            return BufferListing{store.list()};
          else if constexpr (std::is_same_v<T, BufferSetCursor>)
            return store.set_cursor(m);
          else if constexpr (std::is_same_v<T, BufferEdit>) {
            bool had = store.has_proposals(m.buffer_id);
            auto result = store.edit(m);
            if (result.ok)
              emit(BufferUpdated{m.buffer_id, result.buffer_rev,
                                 store.get(m.buffer_id).dirty,
                                 m.new_cursor_byte_offset, m.start_byte,
                                 m.end_byte, m.replacement_utf8});
            if (had && result.ok)
              publish_proposals(m.buffer_id);
            return result;
          } else if constexpr (std::is_same_v<T, BufferHighlightsRead>) {
            return store.syntax(m.buffer_id)
                .highlights(store.get(m.buffer_id), m.start_line, m.line_count);
          } else if constexpr (std::is_same_v<T, BufferFoldsRead>) {
            return store.syntax(m.buffer_id).folds(store.get(m.buffer_id));
          } else if constexpr (std::is_same_v<T, BufferAstMove>) {
            auto &b = store.get(m.buffer_id);
            return BufferOffset{b.buffer_rev,
                                store.syntax(m.buffer_id).move(b, m)};
          } else if constexpr (std::is_same_v<T, BufferAstRange>) {
            auto &b = store.get(m.buffer_id);
            return store.syntax(m.buffer_id).function_range(b, m);
          } else if constexpr (std::is_same_v<T, BufferPosition>) {
            return store.position(m);
          } else if constexpr (std::is_same_v<T, BufferUndo> ||
                               std::is_same_v<T, BufferRedo>) {
            bool had = store.has_proposals(m.buffer_id);
            auto size = store.get(m.buffer_id).text.size();
            const auto &b = store.step(m.buffer_id, m.base_rev,
                                       std::is_same_v<T, BufferRedo>);
            emit(BufferUpdated{b.buffer_id, b.buffer_rev, b.dirty,
                               b.cursor_byte_offset, 0, size, b.text});
            if (had)
              publish_proposals(m.buffer_id);
            return b;
          } else if constexpr (std::is_same_v<T, BufferSave>) {
            auto old = store.get(m.buffer_id).path;
            const BufferSnapshot *saved = nullptr;
            try {
              saved = &store.save(m);
            } catch (const Problem &e) {
              if (e.code == ErrorCode::RevisionConflict && !old.empty() &&
                  (m.path.empty() || old == m.path) &&
                  !store.has_disk_proposals(m.buffer_id)) {
                try {
                  auto cur = Store::disk_state(old);
                  const auto &cur_b = store.get(m.buffer_id);
                  if (cur_b.text != cur.text) {
                    store.note_disk_state(cur_b.buffer_id, cur.fingerprint());
                    auto hunks = line_diff(cur_b.text, cur.text);
                    if (!hunks.empty()) {
                      store.propose({cur_b.buffer_id, cur_b.buffer_rev,
                                     "disk-change", std::move(hunks)});
                      publish_proposals(cur_b.buffer_id);
                    }
                  }
                } catch (...) {
                }
              }
              throw;
            }
            auto &b = *saved;
            lsp->sync(b.buffer_id, true);
            if (old != b.path)
              watcher.forget(old);
            watcher.track(b.path, b.text);
            store.clear_disk_proposals(b.buffer_id);
            publish_proposals(b.buffer_id);
            emit(BufferUpdated{b.buffer_id,
                               b.buffer_rev,
                               false,
                               b.cursor_byte_offset,
                               0,
                               0,
                               {}});
            return b;
          } else if constexpr (std::is_same_v<T, BufferClose>) {
            watcher.forget(store.get(m.buffer_id).path);
            mcp->closed(m.buffer_id);
            lsp->close(m.buffer_id);
            store.close_buffer(m.buffer_id);
            return Ack{};
          } else if constexpr (std::is_same_v<T, LayoutGet>)
            return store.layout();
          else if constexpr (std::is_same_v<T, LayoutSet>) {
            store.layout_set(m.blob);
            emit(LayoutUpdated{store.layout()});
            return store.layout();
          } else if constexpr (std::is_same_v<T, WorkspaceGet>) {
            return store.workspace();
          } else if constexpr (std::is_same_v<T, SpaceCreate>) {
            auto s = store.space_create(m);
            emit(WorkspaceStateUpdated{store.workspace()});
            return s;
          } else if constexpr (std::is_same_v<T, SpaceUpdate>) {
            auto s = store.space_update(m);
            emit(WorkspaceStateUpdated{store.workspace()});
            return s;
          } else if constexpr (std::is_same_v<T, SpaceDelete>) {
            store.space_delete(m.space_id);
            emit(WorkspaceStateUpdated{store.workspace()});
            return Ack{};
          } else if constexpr (std::is_same_v<T, SpaceSelect>) {
            auto ws_state = store.space_select(m.space_id);
            emit(WorkspaceStateUpdated{ws_state});
            return ws_state;
          } else if constexpr (std::is_same_v<T, TabCreate>) {
            seed_pane_identities(m.nodes);
            auto tab = store.tab_create(m);
            emit(WorkspaceStateUpdated{store.workspace()});
            return tab;
          } else if constexpr (std::is_same_v<T, TabUpdate>) {
            seed_pane_identities(m.nodes);
            auto tab = store.tab_update(m);
            emit(WorkspaceStateUpdated{store.workspace()});
            return tab;
          } else if constexpr (std::is_same_v<T, TabReorder>) {
            auto s = store.tab_reorder(m);
            emit(WorkspaceStateUpdated{store.workspace()});
            return s;
          } else if constexpr (std::is_same_v<T, TabClose>) {
            store.tab_close(m.tab_id);
            emit(WorkspaceStateUpdated{store.workspace()});
            return Ack{};
          } else if constexpr (std::is_same_v<T, TabSelect>) {
            auto s = store.tab_select(m);
            emit(WorkspaceStateUpdated{store.workspace()});
            return s;
          } else if constexpr (std::is_same_v<T, TerminalSessionRegister>) {
            if (store.register_terminal_session(m))
              emit(WorkspaceStateUpdated{store.workspace()});
            if (auto it = terminals.find(m.session_id); it != terminals.end()) {
              if (it->second->summary.alive) {
                try {
                  with_holder_write(
                      *it->second,
                      [&] {
                        it->second->set_agent_identity(m.harness,
                                                       m.external_session_id);
                      },
                      /*allow_retry_after_io=*/true);
                } catch (const Problem &) {
                }
              }
              // A detached holder publishes its new identity asynchronously.
              if (!it->second->is_held())
                publish_agent(*it->second);
            }
            return Ack{};
          } else if constexpr (std::is_same_v<T, AgentReport>) {
            auto &t = term(m.session_id);
            with_holder_rpc(t, [&] { t.apply_agent_report(m); });
            drain_holder_pushes(t);
            return publish_agent(t);
          } else if constexpr (std::is_same_v<T, ConfigManifestGet>) {
            c.config_capable = true;
            return config_manifest();
          } else if constexpr (std::is_same_v<T, ConfigFileGet>) {
            c.config_capable = true;
            auto target = config_target(m.relpath);
            return read_config(target.dir.fd, target.name, m.relpath);
          } else if constexpr (std::is_same_v<T, ConfigFilePut>) {
            c.config_capable = true;
            if (put_config(m))
              emit(ConfigChanged{m.relpath, m.mtime_ms});
            return Ack{};
          } else if constexpr (std::is_same_v<T, TranscriptFind>) {
            auto req = m;
            auto it = terminals.find(req.session_id);
            if (it == terminals.end())
              return find_transcript(req);
            auto &t = *it->second;
            auto ag = resolved_status(t);
            auto &probe = probes[req.session_id];
            auto cwd = probe.process.cwd.empty() ? probe.launch_cwd
                                                 : probe.process.cwd;
            if (req.harness.empty())
              req.harness = ag.harness;
            if (req.external_session_id.empty() && req.harness == ag.harness)
              req.external_session_id = ag.external_session_id;
            if (req.cwd.empty() && req.external_session_id.empty()) {
              if (cwd.empty() && t.summary.alive) {
                try {
                  cwd = with_holder_rpc(t, [&] { return t.blocks(1); }).cwd;
                  drain_holder_pushes(t);
                } catch (const Problem &) {
                }
              }
              req.cwd = cwd;
            }
            bool fallback = req.external_session_id.empty();
            bool bind =
                t.summary.alive &&
                (ag.harness.empty() || ag.harness == req.harness) &&
                ag.external_session_id.empty() &&
                (!fallback || (!cwd.empty() &&
                               workspace_path(cwd) == workspace_path(req.cwd)));
            auto found = find_transcript(
                req, bind && fallback ? probe.created_ms - 5000 : 0);
            if (found.path.empty() && fallback && !cwd.empty() &&
                workspace_path(cwd) != workspace_path(req.cwd)) {
              // If the caller supplied a stale space/local cwd, retry using the
              // terminal's actual live foreground process cwd.
              req.cwd = cwd;
              bind = t.summary.alive &&
                     (ag.harness.empty() || ag.harness == req.harness) &&
                     ag.external_session_id.empty();
              found = find_transcript(
                  req, bind ? probe.created_ms - 5000 : 0);
            }
            if (bind && !found.external_session_id.empty()) {
              if (transcript_conflicts(req.session_id, found,
                                       fallback ? cwd : ""))
                return TranscriptPath{};
              probe.discovered = found;
              publish_agent(t);
            }
            return found;
          } else if constexpr (std::is_same_v<T, TranscriptTail>) {
            return tail_transcript(m);
          } else if constexpr (std::is_same_v<T, AgentStatusList>) {
            AgentStatusListing out;
            for (auto &[sid, t] : terminals) {
              out.items.push_back(resolved_status(*t));
              if (!c.bridge && c.socket.fd >= 0 && (t->attention || t->unread))
                enqueue(c,
                        std::make_shared<const Bytes>(encode(
                            {{},
                             TerminalStatusUpdate{sid, t->attention, t->unread,
                                                  t->summary.alive,
                                                  t->summary.exit_status}})));
            }
            return out;
          } else if constexpr (std::is_same_v<T, ClientNegotiate>) {
            c.capabilities = m.capabilities & supported_wire_caps;
            c.min_frame_interval_ms =
                m.min_frame_interval_ms == 0
                    ? uint16_t{16}
                    : std::min<uint16_t>(m.min_frame_interval_ms, 500);
            c.max_queued_bytes =
                m.max_queued_bytes == 0
                    ? uint32_t{1024 * 1024}
                    : std::clamp<uint32_t>(m.max_queued_bytes, 64 * 1024,
                                           8 * 1024 * 1024);
            uint64_t oldest_event_seq =
                event_ring.empty() ? 0 : event_ring.front().first;
            bool replay_gap = false;
            if (m.resume_event_seq > 0 &&
                (c.capabilities & WireCapEventReplay) != 0) {
              if (m.resume_event_seq > next_event_seq ||
                  (oldest_event_seq > 0 &&
                   m.resume_event_seq < oldest_event_seq - 1)) {
                replay_gap = true;
              }
            }
            return ServerCapabilities{c.capabilities, next_event_seq,
                                      oldest_event_seq, replay_gap};
          } else if constexpr (std::is_same_v<T, Ping>) {
            return Pong{m.nonce, m.sent_ms, now_ms(), next_event_seq};
          } else if constexpr (std::is_same_v<T, TranscriptWatch>) {
            return transcript_watcher.watch(c.cookie, m.path, m.offset,
                                            m.max_bytes);
          } else if constexpr (std::is_same_v<T, TranscriptUnwatch>) {
            transcript_watcher.unwatch(c.cookie, m.path);
            return Ack{};
          } else if constexpr (std::is_same_v<T, FleetPeersList>) {
            return fleet ? fleet->list_peers() : FleetPeersListing{};
          } else if constexpr (std::is_same_v<T, FleetPeerUpsert>) {
            if (!fleet)
              throw Problem(ErrorCode::Missing, "fleet mesh unavailable");
            fleet->upsert_peer(m.spec);
            flush_fleet_updates();
            return Ack{};
          } else if constexpr (std::is_same_v<T, FleetPeerRemove>) {
            if (!fleet)
              throw Problem(ErrorCode::Missing, "fleet mesh unavailable");
            fleet->remove_peer(m.id);
            flush_fleet_updates();
            return Ack{};
          } else if constexpr (std::is_same_v<T, FleetPeerReconnect>) {
            if (!fleet)
              throw Problem(ErrorCode::Missing, "fleet mesh unavailable");
            fleet->reconnect_peer(m.id);
            flush_fleet_updates();
            return Ack{};
          } else if constexpr (std::is_same_v<T, ImageFetch>) {
            return fetch_image(m);
          } else if constexpr (std::is_same_v<T, TerminalRename>) {
            if (!m.session_id.value)
              throw Problem(ErrorCode::Invalid, "session_id is required");
            if (m.name.size() > 256 || !valid_utf8(m.name))
              throw Problem(ErrorCode::Invalid, "invalid terminal name");
            if (store.terminal_rename(m))
              emit(WorkspaceStateUpdated{store.workspace()});
            return Ack{};
          } else if constexpr (std::is_same_v<T, TerminalClearFlags>) {
            auto &t = term(m.session_id);
            if (t.attention || t.unread) {
              t.attention = false;
              t.unread = false;
              emit(TerminalStatusUpdate{t.summary.session_id, false, false,
                                        t.summary.alive,
                                        t.summary.exit_status});
            }
            return Ack{};
          } else
            throw Problem(ErrorCode::Invalid, "expected request opcode");
        },
        message);
  }
  void read_client(Client &c) {
    uint8_t block[32768];
    auto n = recv(c.socket.fd, block, sizeof block, 0);
    if (n < 0 && (errno == EINTR || errno == EAGAIN))
      return;
    if (n <= 0) {
      c.closing = true;
      if (n < 0 || c.outgoing.empty())
        c.drop = true;
      else
        arm(c);
      return;
    }
    c.incoming.insert(c.incoming.end(), block, block + n);
    size_t offset = 0;
    try {
      while (!c.drop && c.incoming.size() - offset >= 4) {
        auto data = std::span(c.incoming).subspan(offset);
        size_t size = payload_size(data);
        if (data.size() < size + 4)
          break;
        auto packet = decode(data.subspan(4, size));
        offset += 4 + size;
        if (c.fleet_bound) {
          if (fleet)
            fleet->forward_from_client(c.cookie, std::move(packet));
          continue;
        }
        uint64_t replay_resume_seq = 0;
        if (auto *neg = std::get_if<ClientNegotiate>(&packet.message))
          replay_resume_seq = neg->resume_event_seq;
        try {
          if (!packet.request_id.value)
            throw Problem(ErrorCode::Invalid, "request ID zero reserved");
          auto respond = [this, fd = c.socket.fd, cookie = c.cookie,
                          id = packet.request_id](Message response) {
            auto it = clients.find(fd);
            if (it != clients.end() && it->second.cookie == cookie)
              enqueue(it->second, std::make_shared<const Bytes>(
                                      encode({id, std::move(response)})));
          };
          if (c.ready && c.bridge) {
            auto req = std::get_if<McpRequest>(&packet.message);
            if (!req)
              throw Problem(ErrorCode::Invalid, "expected MCP request");
            mcp->rpc(c.cookie, c.bound_session_id, req->json, respond);
            continue;
          }
          if (c.ready) {
            if (auto req = std::get_if<McpRequest>(&packet.message)) {
              mcp->rpc(c.cookie, c.bound_session_id, req->json, respond);
              continue;
            }
          }
          if (c.ready && lsp->request(packet.message, respond))
            continue;
          if (c.ready && dispatch_async_holder(packet.message, respond))
            continue;
          packet.message = handle(c, packet.message);
        } catch (const Problem &e) {
          packet.message = ErrorResponse{e.code, e.what()};
        } catch (const std::exception &e) {
          packet.message = ErrorResponse{ErrorCode::Io, e.what()};
        }
        enqueue(c, std::make_shared<const Bytes>(encode(packet)));
        if (replay_resume_seq > 0 &&
            (c.capabilities & WireCapEventReplay) != 0) {
          if (auto *caps = std::get_if<ServerCapabilities>(&packet.message);
              caps && !caps->replay_gap) {
            replay_events(c, replay_resume_seq);
          }
        }
      }
    } catch (const Problem &e) {
      enqueue(c, std::make_shared<const Bytes>(
                     encode({{}, ErrorResponse{e.code, e.what()}})));
      c.closing = true;
      arm(c);
    }
    c.incoming.erase(c.incoming.begin(), c.incoming.begin() + offset);
  }
  void write_client(Client &c) {
    size_t budget = 256 * 1024;
    while (budget && !c.outgoing.empty()) {
      auto &b = *c.outgoing.front();
      auto n = send(c.socket.fd, b.data() + c.offset,
                    std::min(budget, b.size() - c.offset), MSG_NOSIGNAL);
      if (n < 0 && (errno == EAGAIN || errno == EINTR))
        break;
      if (n <= 0) {
        c.drop = true;
        return;
      }
      budget -= n;
      c.offset += n;
      c.queued -= n;
      if (c.offset == b.size()) {
        c.offset = 0;
        c.outgoing.pop_front();
      }
    }
    if (c.closing && c.outgoing.empty())
      c.drop = true;
    else {
      if (!c.pending_frames.empty() && c.queued < c.max_queued_bytes / 2)
        flush_client_frames(c);
      arm(c);
    }
  }
  void accept_client() {
    Fd s(accept4(listener.fd, nullptr, nullptr, SOCK_NONBLOCK | SOCK_CLOEXEC));
    if (s.fd < 0 && (errno == EINTR || errno == EAGAIN))
      return;
    sys_check(s.fd >= 0, "accept");
    if (clients.size() >= 64 || !peer_is(s.fd, geteuid()))
      return;
    int fd = s.fd;
    watch(fd, EPOLLIN | EPOLLRDHUP, EPOLL_CTL_ADD);
    clients.emplace(fd, Client{std::move(s), ++next_client});
  }
  void finish(HeldTerminal &t) {
    auto sid = t.summary.session_id;
    auto it = pending_exit.find(sid);
    if (t.fd.fd >= 0 || it == pending_exit.end())
      return;
    int32_t exit_status = it->second.term_signal ? 128 + it->second.term_signal
                                                 : it->second.exit_code;
    t.mark_local_exited(exit_status);
    record_terminal_dead(sid);
    emit(it->second, sid);
    emit(TerminalStatusUpdate{sid, t.attention, t.unread, false, exit_status});
    publish_agent(t);
    pending_exit.erase(it);
  }
  void handle_pty(int fd, uint32_t events) {
    auto sid = masters.at(fd);
    auto &t = term(sid);
    if (events & (EPOLLIN | EPOLLHUP | EPOLLERR)) {
      auto res = t.pump_read();
      apply_pump_result(t, res);
      if (res.eof) {
        epoll_ctl(loop.fd, EPOLL_CTL_DEL, fd, nullptr);
        masters.erase(fd);
        if (!t.is_held())
          finish(t);
        else
          try_reconnect_holder(t);
        return;
      }
    }
    if ((events & EPOLLOUT) && t.fd.fd >= 0) {
      if (!t.pump_write()) {
        epoll_ctl(loop.fd, EPOLL_CTL_DEL, fd, nullptr);
        masters.erase(fd);
        if (t.is_held())
          try_reconnect_holder(t);
        return;
      }
    }
    arm(t);
  }
  void handle_signal() {
    signalfd_siginfo s{};
    if (read(signals.fd, &s, sizeof s) != sizeof s)
      return;
    if (s.ssi_signo != SIGCHLD) {
      running = false;
      return;
    }
    int status;
    pid_t pid;
    while ((pid = waitpid(-1, &status, WNOHANG)) > 0) {
      activity.reaped(pid, status);
      lsp->reaped(pid);
      if (fleet)
        fleet->reaped(pid);
      for (auto &[sid, t] : terminals)
        if (t->local_pid() == pid) {
          t->clear_local_pid();
          pending_exit[sid] =
              TerminalExited{sid, WIFEXITED(status) ? WEXITSTATUS(status) : -1,
                             WIFSIGNALED(status) ? WTERMSIG(status) : 0};
          finish(*t);
          break;
        }
    }
  }
  void recover_holders() {
    if (!use_holders)
      return;
    std::filesystem::path hdir = std::filesystem::path(state_dir) / "holders";
    std::error_code ec;
    if (!std::filesystem::exists(hdir, ec))
      return;
    for (auto &entry : std::filesystem::directory_iterator(hdir, ec)) {
      auto name = entry.path().filename().string();
      if (!name.starts_with("term-") || !name.ends_with(".sock"))
        continue;
      auto id_str = name.substr(5, name.size() - 10);
      uint64_t raw_id = 0;
      try {
        size_t pos = 0;
        raw_id = std::stoull(id_str, &pos);
        if (pos != id_str.size())
          continue;
      } catch (...) {
        continue;
      }
      if (!raw_id)
        continue;
      SessionId sid{raw_id};
      std::string sock_path = entry.path().string();
      std::string reason;
      if (auto ht = HeldTerminal::reconnect_held(sid, sock_path, &reason)) {
        store.reserve_session_id(raw_id);
        auto &probe = probes[sid];
        struct stat st{};
        if (lstat(entry.path().c_str(), &st) == 0)
          probe.created_ms = file_mtime_ms(st);
        // A holder can outlive side2d and its transcript may now be cold.
        // Restore the association before attempting any cwd-based discovery.
        probe.process = inspect_pty_foreground(holder_pty_child(ht->fd.fd));
        for (const auto &tab : store.workspace().tabs)
          for (const auto &node : tab.nodes)
            if (!node.is_split && node.kind == PaneKind::Terminal &&
                node.session_id == sid &&
                !node.keep.external_session_id.empty()) {
              probe.discovered = {
                  {}, node.keep.harness, node.keep.external_session_id};
              probe.launch_cwd = node.keep.cwd;
            }
        int hfd = ht->fd.fd;
        watch(hfd, EPOLLIN, EPOLL_CTL_ADD);
        masters.emplace(hfd, sid);
        terminals.emplace(sid, std::move(ht));
      } else {
        struct stat st{};
        if (lstat(sock_path.c_str(), &st) == 0) {
          store.reserve_session_id(raw_id);
          std::cerr << "side2d: failed to recover holder term-" << raw_id
                    << " (" << sock_path << "): "
                    << (reason.empty() ? "unavailable" : reason)
                    << " (preserved on disk; session id reserved)\n";
        } else {
          std::cerr << "side2d: skipped stale holder term-" << raw_id << " ("
                    << sock_path << "): "
                    << (reason.empty() ? "removed" : reason) << "\n";
        }
      }
    }
  }

public:
  Server(std::string socket_path, std::string state,
         std::map<std::string, std::string> commands, bool allow,
         std::string script, bool holders = true, ReapConfig reap = {})
      : store(state), path(std::move(socket_path)), state_dir(std::move(state)),
        use_holders(holders), reap_cfg(reap) {
    sys_check(getrandom(&id.value, sizeof id.value, 0) == sizeof id.value,
              "daemon id");
    auto address_ = address(path);
    private_directory(std::filesystem::path(path).parent_path().string());
    socket_lock = lock_file(path + ".lock");
    struct stat s{};
    if (lstat(path.c_str(), &s) == 0) {
      if (!S_ISSOCK(s.st_mode) || s.st_uid != geteuid())
        throw Problem(ErrorCode::Invalid,
                      "existing path is not an owned socket");
      sys_check(unlink(path.c_str()) == 0, "remove stale socket");
    }
    listener =
        Fd(socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0));
    sys_check(listener.fd >= 0, "socket");
    sys_check(bind(listener.fd, (sockaddr *)&address_, sizeof address_) == 0,
              "bind");
    bound = true;
    sys_check(chmod(path.c_str(), 0600) == 0 && listen(listener.fd, 32) == 0,
              "listen");
    sigset_t mask;
    sigemptyset(&mask);
    for (int sig : {SIGTERM, SIGINT, SIGCHLD})
      sigaddset(&mask, sig);
    sys_check(sigprocmask(SIG_BLOCK, &mask, nullptr) == 0, "mask signals");
    signals = Fd(signalfd(-1, &mask, SFD_CLOEXEC | SFD_NONBLOCK));
    sigemptyset(&mask);
    sigaddset(&mask, SIGPIPE);
    sigprocmask(SIG_BLOCK, &mask, nullptr);
    loop = Fd(epoll_create1(EPOLL_CLOEXEC));
    sys_check(loop.fd >= 0 && signals.fd >= 0, "event loop");
    lsp = std::make_unique<Lsp>(store, loop.fd, std::move(commands),
                                [this](auto &d) { emit(d); });
    McpHostOps host_ops;
    host_ops.create_space = [this](const SpaceCreate &req, bool focus) {
      auto s = store.space_create(req, focus);
      emit(WorkspaceStateUpdated{store.workspace()});
      return s;
    };
    host_ops.create_tab = [this](const TabCreate &req, bool focus) {
      TabCreate copy = req;
      seed_pane_identities(copy.nodes);
      auto t = store.tab_create(copy, focus);
      emit(WorkspaceStateUpdated{store.workspace()});
      return t;
    };
    host_ops.list_fleet_peers = [this]() {
      return fleet ? fleet->list_peers() : FleetPeersListing{};
    };
    host_ops.local_host_label = [this]() {
      return fleet ? fleet->local_label() : std::string("local");
    };
    host_ops.is_local_host = [this](const std::string &h) {
      return fleet ? fleet->is_local_host(h) : (h.empty() || h == "local");
    };
    host_ops.call_fleet_peer = [this](const std::string &host, Message msg,
                                      std::function<void(Message)> reply) {
      if (!fleet)
        throw Problem(ErrorCode::Io, "fleet mesh unavailable");
      return fleet->call_peer(host, std::move(msg), std::move(reply));
    };
    mcp = std::make_unique<Mcp>(
        id,
        [this](Message message) {
          Client local;
          local.ready = true;
          return handle(local, message);
        },
        [this](Message message) { emit(message); }, allow, std::move(script),
        [this](SessionId sid, std::string bytes, bool append_cr,
               uint64_t delay_ms) {
          enqueue_terminal_send(sid, std::move(bytes), append_cr, delay_ms);
        },
        std::move(host_ops));
    activity.open(path);
    if (activity.fd() >= 0)
      watch(activity.fd(), EPOLLIN, EPOLL_CTL_ADD);
    watch(listener.fd, EPOLLIN, EPOLL_CTL_ADD);
    watch(signals.fd, EPOLLIN, EPOLL_CTL_ADD);
    watch(watcher.fd.fd, EPOLLIN, EPOLL_CTL_ADD);
    watch(transcript_watcher.fd(), EPOLLIN, EPOLL_CTL_ADD);
    fleet = std::make_unique<FleetMesh>(loop.fd);
    fleet->load_default_config();
    load_dead_since();
    recover_holders();
    {
      bool dead_dirty = false;
      for (const auto &[sid, t] : terminals) {
        if (!t->summary.alive)
          dead_dirty |= record_terminal_dead(sid, false);
      }
      for (auto it = dead_since_ms.begin(); it != dead_since_ms.end();) {
        auto tit = terminals.find(it->first);
        if (tit == terminals.end() || tit->second->summary.alive) {
          it = dead_since_ms.erase(it);
          dead_dirty = true;
        } else {
          ++it;
        }
      }
      if (dead_dirty)
        save_dead_since();
    }
    for (auto &s : store.list())
      if (!s.path.empty()) {
        try {
          auto cur = Store::disk_state(s.path);
          auto cur_fp = cur.fingerprint();
          const auto &b = store.get(s.buffer_id);
          auto base = store.disk_baseline(s.buffer_id);
          bool diverged = base ? (*base != cur_fp) : (b.text != cur.text);
          if (diverged) {
            if (!b.dirty) {
              if (b.text != cur.text)
                store.reload_disk({b.buffer_id, cur.text});
              if (!cur.exists || b.text == cur.text)
                store.set_disk_baseline(b.buffer_id, cur_fp);
            } else {
              if (b.text != cur.text) {
                store.note_disk_state(b.buffer_id, cur_fp);
                auto hunks = line_diff(b.text, cur.text);
                if (!hunks.empty())
                  store.propose({b.buffer_id, b.buffer_rev, "disk-change",
                                 std::move(hunks)});
              } else if (cur.exists) {
                store.set_disk_baseline(b.buffer_id, cur_fp);
              }
            }
          }
          watcher.track(s.path, cur.text);
          lsp->sync(s.buffer_id);
        } catch (const std::exception &e) {
          std::cerr << e.what() << '\n';
        }
      }
  }
  ~Server() {
    if (bound)
      unlink(path.c_str());
  }
  void run() {
    std::array<epoll_event, 64> events;
    while (running) {
      drain_submit_queues();
      bool any_pending = false;
      int pending_wait_ms = 50;
      uint64_t loop_now = now_ms();
      if (fleet) {
        fleet->tick(loop_now);
        flush_fleet_updates();
      }
      for (auto &[fd, c] : clients) {
        if (!c.pending_frames.empty() && !c.drop && !c.closing) {
          flush_client_frames(c);
          if (!c.pending_frames.empty()) {
            any_pending = true;
            if (c.queued < c.max_queued_bytes) {
              uint64_t elapsed =
                  loop_now >= c.last_frame_ms ? loop_now - c.last_frame_ms : 0;
              uint64_t rem = elapsed < c.min_frame_interval_ms
                                 ? c.min_frame_interval_ms - elapsed
                                 : 1;
              int delay = int(std::clamp<uint64_t>(rem, 1, 50));
              pending_wait_ms = std::min(pending_wait_ms, delay);
            }
          }
        }
      }
      int timeout = lsp->timeout();
      if (!terminals.empty()) {
        auto now = now_ms();
        uint64_t rpc_soonest = UINT64_MAX;
        for (auto &[sid, t] : terminals) {
          if (t->is_held() && t->has_pending_rpcs()) {
            t->expire_rpcs(now);
            rpc_soonest = std::min(rpc_soonest, t->next_rpc_deadline_ms());
          } else if (!t->is_held()) {
            uint64_t hdl = t->next_local_hold_deadline_ms();
            if (hdl > 0) {
              if (now >= hdl) {
                auto hres = t->flush_local_hold_if_expired(now);
                apply_pump_result(*t, hres);
              } else {
                rpc_soonest = std::min(rpc_soonest, hdl);
              }
            }
          }
        }
        if (now >= identity_tick_ms) {
          identity_tick_ms = now + 1000;
          for (auto &[sid, t] : terminals) {
            if (!t->summary.alive)
              continue;
            if (t->is_held() && t->fd.fd < 0)
              try_reconnect_holder(*t);
            if (t->summary.alive) {
              publish_agent(*t, true);
              identity_tick_ms =
                  std::min(identity_tick_ms, probes[sid].next_probe_ms);
            }
          }
          reap_dead_terminals();
        }
        int wait = static_cast<int>(identity_tick_ms - now);
        timeout = timeout < 0 ? wait : std::min(timeout, wait);
        if (rpc_soonest != UINT64_MAX) {
          int wait_ms = rpc_soonest <= now
                            ? 1
                            : int(std::min<uint64_t>(rpc_soonest - now, 1000));
          timeout = timeout < 0 ? wait_ms : std::min(timeout, wait_ms);
        }
      }
      if (activity.timeout(loop_now) == 0)
        activity.publish(activity_snapshot(), loop_now);
      if (int wait = activity.timeout(loop_now); wait >= 0)
        timeout = timeout < 0 ? wait : std::min(timeout, wait);
      if (any_pending)
        timeout =
            timeout < 0 ? pending_wait_ms : std::min(timeout, pending_wait_ms);
      if (fleet) {
        int ft = fleet->next_timeout_ms(now_ms());
        if (ft >= 0)
          timeout = timeout < 0 ? ft : std::min(timeout, ft);
      }
      if (!submit_queues.empty()) {
        uint64_t now = now_ms();
        uint64_t soonest = UINT64_MAX;
        for (const auto &[_, q] : submit_queues)
          if (!q.empty() && q.front().body_sent)
            soonest = std::min(soonest, q.front().due_ms);
        if (soonest != UINT64_MAX) {
          int wait_ms = soonest <= now
                            ? 1
                            : int(std::min<uint64_t>(soonest - now, 1000));
          timeout = timeout < 0 ? wait_ms : std::min(timeout, wait_ms);
        }
      }
      int n = epoll_wait(loop.fd, events.data(), events.size(), timeout);
      if (n < 0 && errno == EINTR)
        continue;
      sys_check(n >= 0, "epoll_wait");
      for (int i = 0; i < n && running; i++) {
        int fd = events[i].data.fd;
        auto flags = events[i].events;
        if (fd == listener.fd)
          accept_client();
        else if (fd == activity.fd())
          activity.serve(activity_snapshot());
        else if (fd == watcher.fd.fd)
          reconcile();
        else if (fd == transcript_watcher.fd())
          flush_transcript_updates();
        else if (fd == signals.fd)
          handle_signal();
        else if (lsp->event(fd, flags))
          continue;
        else if (fleet && fleet->owns_fd(fd)) {
          fleet->handle_fd(fd, flags);
          flush_fleet_updates();
        } else if (masters.contains(fd))
          handle_pty(fd, flags);
        else if (auto it = clients.find(fd); it != clients.end()) {
          auto &c = it->second;
          if (!c.drop && !c.closing && (flags & (EPOLLIN | EPOLLRDHUP)))
            read_client(c);
          if (!c.drop && (flags & EPOLLOUT))
            write_client(c);
          if (flags & (EPOLLHUP | EPOLLERR))
            c.drop = true;
        }
      }
      lsp->tick();
      for (auto &[fd, c] : clients) {
        if (c.drop) {
          mcp->disconnected(c.cookie);
          if (c.fleet_bound && fleet)
            fleet->unbind_client(c.cookie);
          transcript_watcher.remove_client(c.cookie);
        }
      }
      std::erase_if(clients,
                    [](const auto &entry) { return entry.second.drop; });
    }
  }
};
} // namespace
} // namespace side2
#ifdef SIDE2_UNIFIED_BINARY
int side2_daemon_main(int argc, char **argv) {
#else
int main(int argc, char **argv) {
#endif
  try {
    auto path = side2::default_socket(), state = side2::default_state();
    std::map<std::string, std::string> commands{
        {"cpp", "clangd -j=2 --log=error"}, {"lua", "lua-language-server"}};
    bool allow = false;
    bool holders = !(getenv("SIDE2_NO_HOLDERS") &&
                     std::string_view(getenv("SIDE2_NO_HOLDERS")) == "1");
    side2::ReapConfig reap;
    if (auto env = getenv("SIDE2_DEAD_ORPHAN_TTL"))
      reap.dead_orphan_ttl_s =
          side2::parse_ttl_seconds(env, "SIDE2_DEAD_ORPHAN_TTL");
    if (auto env = getenv("SIDE2_DEAD_KEPT_TTL"))
      reap.dead_kept_ttl_s =
          side2::parse_ttl_seconds(env, "SIDE2_DEAD_KEPT_TTL");
    if (auto env = getenv("SIDE2_AUTO_CLOSE_EXITED"))
      reap.auto_close_exited =
          side2::parse_auto_close_mode(env, "SIDE2_AUTO_CLOSE_EXITED");
    if (auto env = getenv("SIDE2_AUTO_CLOSE_GRACE_S"))
      reap.auto_close_grace_s =
          side2::parse_ttl_seconds(env, "SIDE2_AUTO_CLOSE_GRACE_S");
    std::string script = "lua/daemon/init.lua";
    if (auto env = getenv("SIDE2_DAEMON_LUA"))
      script = env;
    else if (!std::filesystem::exists(script)) {
      auto exe_rel =
          std::filesystem::read_symlink("/proc/self/exe").parent_path() /
          script;
      if (std::filesystem::exists(exe_rel))
        script = exe_rel.string();
      else {
        auto emb = side2::materialize_embedded_assets();
        if (!emb.empty())
          script = (std::filesystem::path(emb) / script).string();
      }
    }
    auto configure = [&](std::string value) {
      auto eq = value.find('=');
      if (eq == value.npos)
        throw std::runtime_error("expected language=command");
      commands[value.substr(0, eq)] = value.substr(eq + 1);
    };
    if (auto env = getenv("SIDE2_LSP_MAP")) {
      std::istringstream in(env);
      for (std::string entry; std::getline(in, entry, ';');)
        configure(entry);
    }
    for (int i = 1; i < argc; i++) {
      std::string opt = argv[i];
      if (opt == "--allow-mcp-terminal-read") {
        allow = true;
        continue;
      }
      if (opt == "--no-holders") {
        holders = false;
        continue;
      }
      if (opt == "--holders") {
        holders = true;
        continue;
      }
      if (opt.starts_with("--auto-close-exited=")) {
        reap.auto_close_exited = side2::parse_auto_close_mode(
            std::string_view(opt).substr(20), "--auto-close-exited");
        continue;
      }
      if (opt.starts_with("--auto-close-grace-s=")) {
        reap.auto_close_grace_s = side2::parse_ttl_seconds(
            std::string_view(opt).substr(21), "--auto-close-grace-s");
        continue;
      }
      if (opt.starts_with("--dead-orphan-ttl=")) {
        reap.dead_orphan_ttl_s = side2::parse_ttl_seconds(
            std::string_view(opt).substr(18), "--dead-orphan-ttl");
        continue;
      }
      if (opt.starts_with("--dead-kept-ttl=")) {
        reap.dead_kept_ttl_s = side2::parse_ttl_seconds(
            std::string_view(opt).substr(16), "--dead-kept-ttl");
        continue;
      }
      if (i + 1 >= argc)
        throw std::runtime_error("expected value for " + opt);
      if (opt == "--socket")
        path = argv[++i];
      else if (opt == "--daemon-lua")
        script = argv[++i];
      else if (opt == "--lsp-cmd")
        configure(argv[++i]);
      else if (opt == "--state-dir")
        state = argv[++i];
      else if (opt == "--dead-orphan-ttl")
        reap.dead_orphan_ttl_s =
            side2::parse_ttl_seconds(argv[++i], "--dead-orphan-ttl");
      else if (opt == "--dead-kept-ttl")
        reap.dead_kept_ttl_s =
            side2::parse_ttl_seconds(argv[++i], "--dead-kept-ttl");
      else if (opt == "--auto-close-exited")
        reap.auto_close_exited =
            side2::parse_auto_close_mode(argv[++i], "--auto-close-exited");
      else if (opt == "--auto-close-grace-s")
        reap.auto_close_grace_s =
            side2::parse_ttl_seconds(argv[++i], "--auto-close-grace-s");
      else
        throw std::runtime_error("unknown option " + opt);
    }
    sigset_t boot_mask;
    sigemptyset(&boot_mask);
    for (int sig : {SIGTERM, SIGINT, SIGCHLD, SIGPIPE})
      sigaddset(&boot_mask, sig);
    side2::sys_check(sigprocmask(SIG_BLOCK, &boot_mask, nullptr) == 0,
                     "mask signals");
    side2::Server server(std::filesystem::absolute(path),
                         std::filesystem::absolute(state), std::move(commands),
                         allow, script, holders, reap);
    server.run();
    return 0;
  } catch (const std::exception &e) {
    std::cerr << "side2d: " << e.what() << '\n';
    return 1;
  }
}
