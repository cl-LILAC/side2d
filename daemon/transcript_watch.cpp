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

constexpr uint32_t watch_mask = IN_MODIFY | IN_CLOSE_WRITE | IN_MOVED_TO |
                                IN_CREATE | IN_DELETE | IN_MOVED_FROM |
                                IN_DELETE_SELF | IN_MOVE_SELF;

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
  struct stat info {};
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
                                  const std::string &client_path,
                                  bool force_reset, uint32_t recent_window,
                                  bool &skipping_fragment) {
  TranscriptUpdate out;
  out.path = client_path;
  out.file_size = file_size;
  bool tail = recent_window && offset == TranscriptWatcher::recent_offset;
  out.truncated = force_reset || (!tail && file_size < offset);
  uint64_t read_off = out.truncated || tail ? 0 : offset;
  if (out.truncated || tail) {
    skipping_fragment = false;
    if (recent_window && file_size > recent_window) {
      read_off = file_size - recent_window;
      char previous{};
      skipping_fragment = pread(fd, &previous, 1, off_t(read_off - 1)) != 1 ||
                          previous != '\n';
    }
  }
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
  if (skipping_fragment) {
    size_t newline = out.data.find('\n');
    if (newline == std::string::npos)
      out.data.clear();
    else {
      out.data.erase(0, newline + 1);
      skipping_fragment = false;
    }
  }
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

void TranscriptWatcher::mark_dir_paths_dirty(const std::string &dir,
                                             bool mark_replaced) {
  for (auto &[canonical, subs] : path_subs) {
    if (fs::path(canonical).parent_path().string() == dir) {
      pending_dirty.insert(canonical);
      if (mark_replaced) {
        for (auto &[_, sub] : subs) {
          if (sub.has_identity)
            sub.saw_missing = true;
        }
      }
    }
  }
}

void TranscriptWatcher::try_reacquire_dir_watches() {
  if (inotify_fd.fd < 0)
    return;
  for (auto &[dir, dw] : dir_watches) {
    if (dw.wd >= 0)
      continue;
    int wd = inotify_add_watch(inotify_fd.fd, dir.c_str(), watch_mask);
    if (wd >= 0) {
      dw.wd = wd;
      wd_to_dirs[wd].insert(dir);
      mark_dir_paths_dirty(dir);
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
    pending_dirty.erase(canonical_path);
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

  bool already_watching_this = false;
  if (auto cit = client_paths.find(client_cookie); cit != client_paths.end()) {
    already_watching_this = cit->second.contains(canonical);
    if (!already_watching_this && cit->second.size() >= max_watches_per_client)
      throw Problem(ErrorCode::Limit, "too many watched transcripts");
  }

  // Verify the parent directory exists and is safe before installing the
  // directory watch.
  (void)open_dir_pinned(home, real.parent_path());

  // Watch-before-snapshot: install (or re-acquire) the directory watch BEFORE
  // reading the initial chunk so any bytes appended or files replaced during
  // setup queue an inotify event and are never stranded.
  std::string dir = real.parent_path().string();
  bool path_is_new = !path_subs.contains(canonical);
  if (path_is_new) {
    acquire_dir_watch(dir);
  } else {
    try_reacquire_dir_watches();
  }

  TranscriptUpdate initial;
  Subscription sub;
  sub.client_path = path;
  sub.max_bytes = limit;
  sub.recent_only = offset == recent_offset;

  try {
    auto file = open_transcript_pinned(home, real);
    uint64_t file_size = uint64_t(file.info.st_size);
    initial = read_incremental(file.fd.fd, file_size, offset, limit, path,
                               /*force_reset=*/false, sub.recent_only ? limit : 0,
                               sub.skipping_fragment);
    sub.offset = initial.next_offset;
    sub.has_identity = true;
    sub.dev = file.info.st_dev;
    sub.ino = file.info.st_ino;
    sub.last_size = file_size;
    sub.saw_missing = false;
  } catch (const Problem &e) {
    if (e.code != ErrorCode::Missing) {
      if (path_is_new)
        release_dir_watch(dir);
      throw;
    }
    // File does not exist yet: directory is already watched for IN_CREATE /
    // IN_MOVED_TO.
    initial.path = path;
    initial.file_size = 0;
    initial.next_offset = 0;
    initial.truncated = !sub.recent_only && offset > 0;
    sub.offset = 0;
    sub.has_identity = false;
    sub.dev = 0;
    sub.ino = 0;
    sub.last_size = 0;
    sub.saw_missing = false;
  } catch (...) {
    if (path_is_new)
      release_dir_watch(dir);
    throw;
  }

  client_paths[client_cookie].insert(canonical);
  path_subs[canonical][client_cookie] = std::move(sub);

  // Reconcile once: if the initial snapshot was capped by max_bytes or the file
  // already grew past next_offset during setup, mark the path pending so the
  // tail is guaranteed to drain without waiting for another notification.
  bool needs_reconcile = initial.next_offset < initial.file_size;
  if (!needs_reconcile) {
    try {
      auto check = open_transcript_pinned(home, real);
      const auto &stored = path_subs[canonical][client_cookie];
      uint64_t now_size = uint64_t(check.info.st_size);
      if (!stored.has_identity || check.info.st_dev != stored.dev ||
          check.info.st_ino != stored.ino || now_size != stored.last_size ||
          now_size > stored.offset) {
        needs_reconcile = true;
      }
    } catch (const Problem &) {
    }
  }
  if (needs_reconcile)
    pending_dirty.insert(canonical);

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

void TranscriptWatcher::poll_inotify_events() {
  if (inotify_fd.fd < 0)
    return;

  bool overflow = false;
  bool need_reacquire = false;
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
      if (ev.mask & (IN_IGNORED | IN_DELETE_SELF | IN_MOVE_SELF)) {
        if (auto wit = wd_to_dirs.find(ev.wd); wit != wd_to_dirs.end()) {
          std::vector<std::string> dirs(wit->second.begin(), wit->second.end());
          for (const auto &dir : dirs) {
            if (auto dit = dir_watches.find(dir);
                dit != dir_watches.end() && dit->second.wd == ev.wd) {
              dit->second.wd = -1;
              need_reacquire = true;
            }
            mark_dir_paths_dirty(dir, /*mark_replaced=*/true);
          }
          if (ev.mask & IN_IGNORED) {
            wd_to_dirs.erase(wit);
          } else {
            if (inotify_fd.fd >= 0 && ev.wd >= 0)
              inotify_rm_watch(inotify_fd.fd, ev.wd);
            wd_to_dirs.erase(wit);
          }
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
      bool unlinked = (ev.mask & (IN_DELETE | IN_MOVED_FROM)) != 0;
      for (const auto &dir : wit->second) {
        std::string candidate = (fs::path(dir) / name).string();
        if (auto pit = path_subs.find(candidate); pit != path_subs.end()) {
          if (unlinked) {
            for (auto &[_, sub] : pit->second) {
              if (sub.has_identity)
                sub.saw_missing = true;
            }
          }
          pending_dirty.insert(std::move(candidate));
        }
      }
    }
  }

  if (overflow) {
    for (const auto &[canonical, _] : path_subs)
      pending_dirty.insert(canonical);
  }
  if (need_reacquire) {
    try_reacquire_dir_watches();
  } else {
    // Retry any previously invalidated directory watches whose directories may
    // have been recreated.
    for (const auto &[_, dw] : dir_watches) {
      if (dw.wd < 0) {
        try_reacquire_dir_watches();
        break;
      }
    }
  }
}

std::vector<std::pair<uint64_t, TranscriptUpdate>> TranscriptWatcher::drain() {
  return drain_budgeted(default_tick_budget_bytes);
}

std::vector<std::pair<uint64_t, TranscriptUpdate>>
TranscriptWatcher::drain_budgeted(uint64_t tick_budget_bytes) {
  poll_inotify_events();
  return drain_pending(tick_budget_bytes);
}

std::vector<std::pair<uint64_t, TranscriptUpdate>>
TranscriptWatcher::drain_pending(uint64_t tick_budget_bytes) {
  std::vector<std::pair<uint64_t, TranscriptUpdate>> out;
  if (pending_dirty.empty())
    return out;

  fs::path home;
  try {
    home = daemon_home();
  } catch (const Problem &) {
    return out;
  }

  // Build a fair round-robin order starting strictly after round_robin_cursor.
  std::vector<std::string> ordered;
  ordered.reserve(pending_dirty.size());
  auto split = round_robin_cursor.empty()
                   ? pending_dirty.begin()
                   : pending_dirty.upper_bound(round_robin_cursor);
  for (auto it = split; it != pending_dirty.end(); ++it)
    ordered.push_back(*it);
  for (auto it = pending_dirty.begin(); it != split; ++it)
    ordered.push_back(*it);

  // Capture each dirty path's file descriptor, identity, and frontier size once
  // so bounded multi-chunk draining converges cleanly to the captured frontier.
  struct Frontier {
    std::string canonical;
    OpenedTranscript file;
    uint64_t size{};
    bool active{true};
  };
  std::vector<Frontier> frontiers;
  frontiers.reserve(ordered.size());

  for (const auto &canonical : ordered) {
    auto pit = path_subs.find(canonical);
    if (pit == path_subs.end() || pit->second.empty()) {
      pending_dirty.erase(canonical);
      continue;
    }
    try {
      auto file = open_transcript_pinned(home, fs::path(canonical));
      uint64_t sz = uint64_t(file.info.st_size);
      frontiers.push_back(Frontier{canonical, std::move(file), sz, true});
    } catch (const Problem &e) {
      if (e.code == ErrorCode::Missing) {
        for (auto &[_, sub] : pit->second) {
          if (sub.has_identity)
            sub.saw_missing = true;
        }
      }
      // File vanished or transiently unreadable: clear from pending until the
      // next event without crashing.
      pending_dirty.erase(canonical);
    }
  }

  uint64_t budget_used = 0;
  bool budget_exhausted = false;
  constexpr size_t max_passes = 4096;

  for (size_t pass = 0; pass < max_passes && !budget_exhausted; ++pass) {
    bool any_active = false;
    bool made_progress = false;

    for (auto &f : frontiers) {
      if (!f.active)
        continue;
      auto pit = path_subs.find(f.canonical);
      if (pit == path_subs.end() || pit->second.empty()) {
        f.active = false;
        pending_dirty.erase(f.canonical);
        continue;
      }

      bool path_needs_more = false;
      for (auto &[cookie, sub] : pit->second) {
        bool replaced =
            sub.has_identity &&
            (sub.saw_missing || sub.dev != f.file.info.st_dev ||
             sub.ino != f.file.info.st_ino);
        bool shrank = f.size < sub.offset;
        bool force_reset = replaced || shrank ||
                           (!sub.has_identity && sub.recent_only && f.size > sub.max_bytes);
        bool needs_read = force_reset || (sub.offset < f.size);
        if (!needs_read) {
          // Record identity on first successful stat even if empty.
          sub.has_identity = true;
          sub.dev = f.file.info.st_dev;
          sub.ino = f.file.info.st_ino;
          sub.last_size = f.size;
          sub.saw_missing = false;
          continue;
        }

        if (tick_budget_bytes > 0 && budget_used >= tick_budget_bytes) {
          path_needs_more = true;
          budget_exhausted = true;
          break;
        }

        uint32_t step_limit = sub.max_bytes;
        if (tick_budget_bytes > 0) {
          uint64_t rem = tick_budget_bytes - budget_used;
          if (budget_used > 0 && rem < min_chunk_bytes && !force_reset) {
            path_needs_more = true;
            budget_exhausted = true;
            break;
          }
          if (rem < step_limit)
            step_limit = std::max<uint32_t>(min_chunk_bytes, uint32_t(rem));
        }

        try {
          auto upd = read_incremental(f.file.fd.fd, f.size, sub.offset,
                                      step_limit, sub.client_path, force_reset,
                                      sub.recent_only ? sub.max_bytes : 0,
                                      sub.skipping_fragment);
          uint64_t bytes_read = upd.truncated ? std::min<uint64_t>(step_limit, f.size)
                                              : upd.next_offset - sub.offset;
          sub.has_identity = true;
          sub.dev = f.file.info.st_dev;
          sub.ino = f.file.info.st_ino;
          sub.last_size = f.size;
          sub.saw_missing = false;
          sub.offset = upd.next_offset;
          budget_used += bytes_read;
          if (!upd.data.empty() || upd.truncated) {
            out.emplace_back(cookie, std::move(upd));
            made_progress = true;
          }
          // Continue draining on subsequent passes only if bytes remain up to
          // the captured frontier AND this read actually made progress (avoids
          // spinning if the file shrank concurrently before pread).
          if (sub.offset < f.size && bytes_read > 0)
            path_needs_more = true;
        } catch (const Problem &) {
        }
      }

      if (!path_needs_more) {
        f.active = false;
        pending_dirty.erase(f.canonical);
      } else {
        any_active = true;
      }

      if (budget_exhausted)
        break;
      round_robin_cursor = f.canonical;
    }

    if (!any_active || !made_progress)
      break;
  }

  return out;
}

} // namespace side2
