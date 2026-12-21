#pragma once

#include "shared/io.hpp"
#include "shared/protocol.hpp"
#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cstdint>
#include <fcntl.h>
#include <filesystem>
#include <fstream>
#include <map>
#include <set>
#include <sstream>
#include <string>
#include <unistd.h>

namespace side2 {

struct TerminalTimestamps {
  int64_t created_at_ms{0};
  int64_t last_activity_ms{0};
  bool operator==(const TerminalTimestamps &) const = default;
};

inline int64_t wall_clock_epoch_ms() {
  return std::chrono::duration_cast<std::chrono::milliseconds>(
             std::chrono::system_clock::now().time_since_epoch())
      .count();
}

inline void touch_terminal_timestamps(TerminalTimestamps &ts, int64_t now_ms) {
  if (now_ms <= 0)
    return;
  if (ts.created_at_ms <= 0)
    ts.created_at_ms = now_ms;
  if (now_ms > ts.last_activity_ms)
    ts.last_activity_ms = now_ms;
}

inline std::string terminal_timestamps_path(const std::string &state_dir) {
  return state_dir + "/terminal_timestamps";
}

inline std::map<SessionId, TerminalTimestamps>
load_terminal_timestamps(const std::string &state_dir) {
  std::map<SessionId, TerminalTimestamps> out;
  std::ifstream in(terminal_timestamps_path(state_dir));
  if (!in)
    return out;
  std::string line;
  while (std::getline(in, line)) {
    std::istringstream ls(line);
    uint64_t sid{};
    int64_t created{};
    int64_t last_act{};
    if (!(ls >> sid >> created >> last_act))
      continue;
    if (!sid || created <= 0)
      continue;
    if (last_act < created)
      last_act = created;
    out[SessionId{sid}] = TerminalTimestamps{created, last_act};
  }
  return out;
}

inline void save_terminal_timestamps(
    const std::string &state_dir,
    const std::map<SessionId, TerminalTimestamps> &timestamps) {
  namespace fs = std::filesystem;
  auto target = terminal_timestamps_path(state_dir);
  if (timestamps.empty()) {
    std::error_code ec;
    fs::remove(target, ec);
    return;
  }
  auto tmp = target + ".tmp";
  Fd fd(open(tmp.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600));
  if (fd.fd < 0)
    return;
  std::ostringstream out;
  for (const auto &[sid, ts] : timestamps) {
    if (!sid.value || ts.created_at_ms <= 0)
      continue;
    int64_t last_act =
        ts.last_activity_ms >= ts.created_at_ms ? ts.last_activity_ms
                                                : ts.created_at_ms;
    out << sid.value << ' ' << ts.created_at_ms << ' ' << last_act << '\n';
  }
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

inline bool reconcile_terminal_timestamps(
    std::map<SessionId, TerminalTimestamps> &timestamps,
    const std::set<SessionId> &keep_ids) {
  bool dirty = false;
  for (auto it = timestamps.begin(); it != timestamps.end();) {
    if (!keep_ids.contains(it->first)) {
      it = timestamps.erase(it);
      dirty = true;
    } else {
      ++it;
    }
  }
  return dirty;
}

} // namespace side2
