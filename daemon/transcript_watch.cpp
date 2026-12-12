#include "daemon/transcript_watch.hpp"
#include <algorithm>
#include <cerrno>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <filesystem>
#include <sys/inotify.h>
#include <sys/stat.h>
#include <unistd.h>

namespace side2 {
namespace {
namespace fs = std::filesystem;

const fs::path claude_root = ".claude/projects";
const fs::path codex_root = ".codex/sessions";
const fs::path agy_root = ".gemini/antigravity-cli/brain";

constexpr uint32_t watch_mask =
    IN_MODIFY | IN_CLOSE_WRITE | IN_MOVED_TO | IN_CREATE;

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

bool inside(const fs::path &path, const fs::path &root) {
  auto rel = path.lexically_relative(root);
  return !rel.empty() && rel != "." && *rel.begin() != "..";
}

fs::path canonicalize_transcript(const fs::path &home,
                                 const std::string &raw_path) {
  fs::path path(raw_path);
  if (raw_path.empty() || !path.is_absolute() ||
      raw_path.find('\0') != std::string::npos)
    throw Problem(ErrorCode::Invalid, "invalid transcript path");
  std::error_code ec;
  auto real = fs::weakly_canonical(path, ec);
  if (ec || !(inside(real, home / claude_root) ||
              inside(real, home / codex_root) ||
              inside(real, home / agy_root)))
    throw Problem(ErrorCode::Invalid, "path outside transcript roots");
  return real;
}

Fd open_dir_pinned(const fs::path &home, const fs::path &dir) {
  Fd fd(open(home.c_str(), O_DIRECTORY | O_RDONLY | O_CLOEXEC | O_NOFOLLOW));
  if (fd.fd < 0)
    throw Problem(ErrorCode::Io, "cannot open daemon HOME");
  auto rel = dir.lexically_relative(home);
  if (rel.empty() || *rel.begin() == "..")
    throw Problem(ErrorCode::Invalid, "path outside transcript roots");
  if (rel == ".")
    return fd;
  for (const auto &part : rel) {
    Fd next(openat(fd.fd, part.c_str(),
                   O_DIRECTORY | O_RDONLY | O_CLOEXEC | O_NOFOLLOW));
    if (next.fd < 0) {
      auto code = errno == ENOENT                      ? ErrorCode::Missing
                  : errno == ELOOP || errno == ENOTDIR ? ErrorCode::Invalid
                                                       : ErrorCode::Io;
      throw Problem(code, "cannot open transcript directory");
    }
    fd = std::move(next);
  }
  return fd;
}

struct OpenedTranscript {
  Fd fd;
  struct stat info{};
};

OpenedTranscript open_transcript_pinned(const fs::path &home,
                                        const fs::path &real) {
  // Pin each directory during descent so a rename or symlink substitution
  // between canonicalization and open can never redirect the read.
  Fd dir_fd = open_dir_pinned(home, real.parent_path());
  auto name = real.filename();
  if (name.empty() || name == "." || name == "..")
    throw Problem(ErrorCode::Invalid, "invalid transcript path");
  Fd file_fd(openat(dir_fd.fd, name.c_str(),
                    O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK));
  if (file_fd.fd < 0) {
    auto code = errno == ENOENT                      ? ErrorCode::Missing
                : errno == ELOOP || errno == ENOTDIR ? ErrorCode::Invalid
                                                     : ErrorCode::Io;
    throw Problem(code, "cannot open transcript path");
  }
  OpenedTranscript out{std::move(file_fd), {}};
  if (fstat(out.fd.fd, &out.info) != 0)
    throw Problem(ErrorCode::Io, "cannot stat transcript");
  if (!S_ISREG(out.info.st_mode))
    throw Problem(ErrorCode::Invalid, "expected regular transcript file");
  return out;
}

TranscriptUpdate read_incremental(int fd, uint64_t file_size, uint64_t offset,
                                  uint32_t max_bytes,
                                  const std::string &client_path) {
  TranscriptUpdate out;
  out.path = client_path;
  out.file_size = file_size;
  out.truncated = file_size < offset;
  uint64_t read_off = out.truncated ? 0 : offset;
  uint64_t avail = file_size > read_off ? (file_size - read_off) : 0;
  uint64_t want = std::min<uint64_t>(max_bytes, avail);
  out.data.resize(size_t(want));
  size_t used = 0;
  uint64_t cur = read_off;
  while (used < out.data.size()) {
    auto n = pread(fd, out.data.data() + used, out.data.size() - used,
                   static_cast<off_t>(cur));
    if (n < 0 && errno == EINTR)
      continue;
    if (n < 0)
      throw Problem(ErrorCode::Io, "cannot read transcript");
    if (n == 0)
      break;
    cur += uint64_t(n);
    used += size_t(n);
  }
  out.data.resize(used);
  out.next_offset = read_off + used;
  return out;
}

} // namespace

TranscriptWatcher::TranscriptWatcher()
    : inotify_fd(inotify_init1(IN_CLOEXEC | IN_NONBLOCK)) {}

void TranscriptWatcher::acquire_dir_watch(const std::string &dir) {
  auto it = dir_watches.find(dir);
  if (it != dir_watches.end()) {
    if (it->second.wd < 0) {
      if (inotify_fd.fd < 0)
        throw Problem(ErrorCode::Io, "inotify unavailable");
      int wd = inotify_add_watch(inotify_fd.fd, dir.c_str(), watch_mask);
      if (wd < 0)
        throw Problem(ErrorCode::Io, "cannot watch transcript directory");
      it->second.wd = wd;
      wd_to_dirs[wd].insert(dir);
    }
    ++it->second.refs;
    return;
  }
  if (inotify_fd.fd < 0)
    throw Problem(ErrorCode::Io, "inotify unavailable");
  int wd = inotify_add_watch(inotify_fd.fd, dir.c_str(), watch_mask);
  if (wd < 0)
    throw Problem(ErrorCode::Io, "cannot watch transcript directory");
  dir_watches[dir] = DirWatch{wd, 1};
  wd_to_dirs[wd].insert(dir);
}

void TranscriptWatcher::release_dir_watch(const std::string &dir) {
  auto it = dir_watches.find(dir);
  if (it == dir_watches.end())
    return;
  if (it->second.refs > 1) {
    --it->second.refs;
    return;
  }
  int wd = it->second.wd;
  dir_watches.erase(it);
  if (auto wit = wd_to_dirs.find(wd); wit != wd_to_dirs.end()) {
    wit->second.erase(dir);
    if (wit->second.empty()) {
      wd_to_dirs.erase(wit);
      if (inotify_fd.fd >= 0 && wd >= 0)
        inotify_rm_watch(inotify_fd.fd, wd);
    }
  }
}

void TranscriptWatcher::remove_subscription(uint64_t client_cookie,
                                            const std::string &canonical_path) {
  if (auto cit = client_paths.find(client_cookie); cit != client_paths.end()) {
    cit->second.erase(canonical_path);
    if (cit->second.empty())
      client_paths.erase(cit);
  }
  auto pit = path_subs.find(canonical_path);
  if (pit == path_subs.end())
    return;
  pit->second.erase(client_cookie);
  if (pit->second.empty()) {
    std::string dir = fs::path(canonical_path).parent_path().string();
    path_subs.erase(pit);
    release_dir_watch(dir);
  }
}

TranscriptUpdate TranscriptWatcher::watch(uint64_t client_cookie,
                                          const std::string &path,
                                          uint64_t offset, uint32_t max_bytes) {
  if (inotify_fd.fd < 0)
    throw Problem(ErrorCode::Io, "inotify unavailable");
  auto home = daemon_home();
  auto real = canonicalize_transcript(home, path);
  std::string canonical = real.string();
  uint32_t limit = std::clamp(max_bytes, min_chunk_bytes, max_chunk_bytes);

  auto &cset = client_paths[client_cookie];
  bool already_watching_this = cset.contains(canonical);
  if (!already_watching_this && cset.size() >= max_watches_per_client) {
    if (cset.empty())
      client_paths.erase(client_cookie);
    throw Problem(ErrorCode::Limit, "too many watched transcripts");
  }

  TranscriptUpdate initial;
  try {
    auto file = open_transcript_pinned(home, real);
    initial = read_incremental(file.fd.fd, uint64_t(file.info.st_size), offset,
                               limit, path);
  } catch (const Problem &e) {
    if (e.code != ErrorCode::Missing) {
      if (cset.empty())
        client_paths.erase(client_cookie);
      throw;
    }
    // File does not exist yet: verify its parent directory exists and is safe,
    // then watch for IN_CREATE / IN_MOVED_TO.
    try {
      (void)open_dir_pinned(home, real.parent_path());
    } catch (...) {
      if (cset.empty())
        client_paths.erase(client_cookie);
      throw;
    }
    initial.path = path;
    initial.file_size = 0;
    initial.next_offset = 0;
    initial.truncated = offset > 0;
  }

  bool path_is_new = !path_subs.contains(canonical);
  if (path_is_new) {
    try {
      acquire_dir_watch(real.parent_path().string());
    } catch (...) {
      if (cset.empty())
        client_paths.erase(client_cookie);
      throw;
    }
  }

  cset.insert(canonical);
  path_subs[canonical][client_cookie] =
      Subscription{path, initial.next_offset, limit};
  return initial;
}

void TranscriptWatcher::unwatch(uint64_t client_cookie,
                                const std::string &path) {
  auto cit = client_paths.find(client_cookie);
  if (cit == client_paths.end())
    return;
  try {
    auto canonical = canonicalize_transcript(daemon_home(), path).string();
    if (cit->second.contains(canonical)) {
      remove_subscription(client_cookie, canonical);
      return;
    }
  } catch (const Problem &) {
  }
  // Fallback: match by original client_path or stored canonical path in case
  // the file/directory vanished before unwatch.
  std::vector<std::string> matched;
  for (const auto &canonical : cit->second) {
    if (canonical == path) {
      matched.push_back(canonical);
      continue;
    }
    if (auto pit = path_subs.find(canonical); pit != path_subs.end()) {
      if (auto sit = pit->second.find(client_cookie);
          sit != pit->second.end() && sit->second.client_path == path)
        matched.push_back(canonical);
    }
  }
  for (const auto &canonical : matched)
    remove_subscription(client_cookie, canonical);
}

void TranscriptWatcher::remove_client(uint64_t client_cookie) {
  auto cit = client_paths.find(client_cookie);
  if (cit == client_paths.end())
    return;
  std::vector<std::string> paths(cit->second.begin(), cit->second.end());
  for (const auto &canonical : paths)
    remove_subscription(client_cookie, canonical);
}

std::vector<std::pair<uint64_t, TranscriptUpdate>> TranscriptWatcher::drain() {
  std::vector<std::pair<uint64_t, TranscriptUpdate>> out;
  if (inotify_fd.fd < 0)
    return out;

  std::set<std::string> dirty;
  bool overflow = false;
  alignas(inotify_event) char buf[16384];
  for (int batch = 0; batch < 64; ++batch) {
    auto n = read(inotify_fd.fd, buf, sizeof buf);
    if (n < 0) {
      if (errno == EINTR)
        continue;
      break; // EAGAIN / EWOULDBLOCK
    }
    if (n == 0)
      break;
    for (size_t off = 0; off + sizeof(inotify_event) <= size_t(n);) {
      const auto &ev = *reinterpret_cast<const inotify_event *>(buf + off);
      size_t step = sizeof(inotify_event) + ev.len;
      if (off + step > size_t(n))
        break;
      off += step;
      if (ev.mask & IN_Q_OVERFLOW) {
        overflow = true;
        continue;
      }
      if (ev.mask & IN_IGNORED) {
        if (auto wit = wd_to_dirs.find(ev.wd); wit != wd_to_dirs.end()) {
          for (const auto &dir : wit->second) {
            if (auto dit = dir_watches.find(dir);
                dit != dir_watches.end() && dit->second.wd == ev.wd)
              dit->second.wd = -1;
          }
          wd_to_dirs.erase(wit);
        }
        continue;
      }
      if (!ev.len)
        continue;
      auto wit = wd_to_dirs.find(ev.wd);
      if (wit == wd_to_dirs.end())
        continue;
      size_t namelen = strnlen(ev.name, ev.len);
      if (!namelen)
        continue;
      std::string name(ev.name, namelen);
      for (const auto &dir : wit->second) {
        std::string candidate = (fs::path(dir) / name).string();
        if (path_subs.contains(candidate))
          dirty.insert(std::move(candidate));
      }
    }
  }

  if (overflow) {
    for (const auto &[canonical, _] : path_subs)
      dirty.insert(canonical);
  }
  if (dirty.empty())
    return out;

  fs::path home;
  try {
    home = daemon_home();
  } catch (const Problem &) {
    return out;
  }

  for (const auto &canonical : dirty) {
    auto pit = path_subs.find(canonical);
    if (pit == path_subs.end() || pit->second.empty())
      continue;
    OpenedTranscript file;
    try {
      file = open_transcript_pinned(home, fs::path(canonical));
    } catch (const Problem &) {
      // File vanished or transiently unreadable: skip safely without crashing.
      continue;
    }
    uint64_t file_size = uint64_t(file.info.st_size);
    for (auto &[cookie, sub] : pit->second) {
      try {
        auto upd = read_incremental(file.fd.fd, file_size, sub.offset,
                                    sub.max_bytes, sub.client_path);
        sub.offset = upd.next_offset;
        if (!upd.data.empty() || upd.truncated)
          out.emplace_back(cookie, std::move(upd));
      } catch (const Problem &) {
      }
    }
  }
  return out;
}

} // namespace side2
