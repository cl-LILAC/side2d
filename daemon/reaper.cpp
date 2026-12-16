#include "daemon/reaper.hpp"
#include "shared/io.hpp"
#include <cerrno>
#include <csignal>
#include <fcntl.h>
#include <filesystem>
#include <fstream>
#include <set>
#include <sstream>
#include <stdexcept>
#include <unistd.h>

namespace side2 {
namespace {
namespace fs = std::filesystem;

std::string dead_since_path(const std::string &state_dir) {
  return state_dir + "/dead_terminals";
}

uint64_t secs_to_ms(uint64_t s) {
  return s > (UINT64_MAX / 1000) ? UINT64_MAX : s * 1000;
}
} // namespace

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

std::map<SessionId, uint64_t>
load_dead_timestamps(const std::string &state_dir) {
  std::map<SessionId, uint64_t> dead_since_ms;
  std::ifstream in(dead_since_path(state_dir));
  if (!in)
    return dead_since_ms;
  uint64_t sid{}, ts{};
  while (in >> sid >> ts)
    if (sid && ts)
      dead_since_ms[SessionId{sid}] = ts;
  return dead_since_ms;
}

void save_dead_timestamps(
    const std::string &state_dir,
    const std::map<SessionId, uint64_t> &dead_since_ms) {
  auto target = dead_since_path(state_dir);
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

bool reconcile_dead_timestamps(std::map<SessionId, uint64_t> &dead_since_ms,
                               const std::vector<ReapCandidate> &terminals,
                               uint64_t now_ms) {
  bool dirty = false;
  std::map<SessionId, bool> alive_by_sid;
  for (const auto &t : terminals) {
    alive_by_sid[t.session_id] = t.alive;
    if (!t.alive)
      dirty |= dead_since_ms.emplace(t.session_id, now_ms).second;
  }
  for (auto it = dead_since_ms.begin(); it != dead_since_ms.end();) {
    auto tit = alive_by_sid.find(it->first);
    if (tit == alive_by_sid.end() || tit->second) {
      it = dead_since_ms.erase(it);
      dirty = true;
    } else {
      ++it;
    }
  }
  return dirty;
}

std::optional<ReapPaneAction>
evaluate_reap_policy(const ReapConfig &cfg, bool referenced,
                     int32_t exit_status, uint64_t age_ms) {
  if (!referenced) {
    if (cfg.dead_orphan_ttl_s > 0 && age_ms >= secs_to_ms(cfg.dead_orphan_ttl_s))
      return ReapPaneAction::None;
    return std::nullopt;
  }
  bool auto_close =
      cfg.auto_close_exited == AutoCloseExited::All ||
      (cfg.auto_close_exited == AutoCloseExited::Clean &&
       is_clean_exit_status(exit_status));
  if (auto_close) {
    if (age_ms >= secs_to_ms(cfg.auto_close_grace_s))
      return ReapPaneAction::ClosePane;
    return std::nullopt;
  }
  if (cfg.dead_kept_ttl_s > 0 && age_ms >= secs_to_ms(cfg.dead_kept_ttl_s))
    return ReapPaneAction::DetachKeep;
  return std::nullopt;
}

std::vector<ReapDecision>
plan_reap_sweep(const ReapConfig &cfg, const WorkspaceState &workspace,
                const std::vector<ReapCandidate> &terminals,
                std::map<SessionId, uint64_t> &dead_since_ms, uint64_t now_ms,
                bool &dead_dirty) {
  std::vector<ReapDecision> to_reap;
  if (terminals.empty())
    return to_reap;
  if (cfg.dead_orphan_ttl_s == 0 && cfg.dead_kept_ttl_s == 0 &&
      cfg.auto_close_exited == AutoCloseExited::Off)
    return to_reap;

  std::set<SessionId> referenced;
  for (const auto &tab : workspace.tabs)
    for (const auto &node : tab.nodes)
      if (!node.is_split && node.kind == PaneKind::Terminal &&
          node.session_id.value)
        referenced.insert(node.session_id);

  for (const auto &t : terminals) {
    if (t.alive)
      continue;
    auto [dit, inserted] = dead_since_ms.emplace(t.session_id, now_ms);
    if (inserted)
      dead_dirty = true;
    if (dit->second > now_ms + 60000) {
      dit->second = now_ms;
      dead_dirty = true;
    }
    uint64_t age_ms = now_ms > dit->second ? now_ms - dit->second : 0;
    if (auto action = evaluate_reap_policy(
            cfg, referenced.contains(t.session_id), t.exit_status, age_ms)) {
      to_reap.push_back({t.session_id, *action});
    }
  }
  return to_reap;
}

} // namespace side2
