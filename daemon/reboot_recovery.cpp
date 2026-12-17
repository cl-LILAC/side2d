#include "daemon/reboot_recovery.hpp"
#include "daemon/log.hpp"
#include <cctype>
#include <cstdlib>
#include <filesystem>
#include <map>
#include <stdexcept>
#include <sys/stat.h>
#include <unistd.h>

namespace side2 {
namespace {

namespace fs = std::filesystem;

std::string env_or(const char *name, const char *fallback) {
  if (const char *v = std::getenv(name); v && *v)
    return std::string(v);
  return std::string(fallback);
}

bool is_exec_file(const fs::path &p) {
  struct stat st {};
  if (::stat(p.c_str(), &st) != 0)
    return false;
  if (!S_ISREG(st.st_mode))
    return false;
  return ::access(p.c_str(), X_OK) == 0;
}

} // namespace

RebootRecoveryMode parse_reboot_recovery_mode(std::string_view raw,
                                              const char *source) {
  std::string lower;
  lower.reserve(raw.size());
  for (char ch : raw)
    lower.push_back(
        static_cast<char>(std::tolower(static_cast<unsigned char>(ch))));
  if (lower == "off")
    return RebootRecoveryMode::Off;
  if (lower == "lazy")
    return RebootRecoveryMode::Lazy;
  if (lower == "eager")
    return RebootRecoveryMode::Eager;
  throw std::runtime_error(std::string("expected off|lazy|eager for ") +
                           source);
}

const char *reboot_recovery_mode_str(RebootRecoveryMode mode) {
  switch (mode) {
  case RebootRecoveryMode::Off:
    return "off";
  case RebootRecoveryMode::Lazy:
    return "lazy";
  case RebootRecoveryMode::Eager:
    return "eager";
  }
  return "eager";
}

uint64_t parse_reboot_recovery_uint(std::string_view raw, const char *source) {
  if (raw.empty())
    throw std::runtime_error(std::string("empty value for ") + source);
  for (char ch : raw) {
    if (ch < '0' || ch > '9')
      throw std::runtime_error(
          std::string("expected non-negative integer for ") + source);
  }
  try {
    return std::stoull(std::string(raw));
  } catch (const std::exception &) {
    throw std::runtime_error(std::string("invalid integer for ") + source);
  }
}

bool is_valid_external_session_id(std::string_view external_session_id) {
  if (external_session_id.empty() || external_session_id.size() > 256)
    return false;
  if (external_session_id.front() == '-')
    return false;
  for (unsigned char c : external_session_id) {
    bool ok = (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
              (c >= '0' && c <= '9') || c == '.' || c == '_' || c == ':' ||
              c == '@' || c == '/' || c == '-';
    if (!ok)
      return false;
  }
  return true;
}

std::optional<std::vector<std::string>>
build_resume_argv(std::string_view harness,
                  std::string_view external_session_id) {
  if (!is_valid_external_session_id(external_session_id))
    return std::nullopt;
  if (harness == "claude") {
    return std::vector<std::string>{
        env_or("SIDE2_RESUME_BIN_CLAUDE", "claude"),
        "--resume",
        std::string(external_session_id),
    };
  }
  if (harness == "codex") {
    return std::vector<std::string>{
        env_or("SIDE2_RESUME_BIN_CODEX", "codex"),
        "resume",
        std::string(external_session_id),
    };
  }
  if (harness == "agy") {
    return std::vector<std::string>{
        env_or("SIDE2_RESUME_BIN_AGY", "agy"),
        "--resume",
        std::string(external_session_id),
    };
  }
  return std::nullopt;
}

std::optional<std::string> resolve_recovery_cwd(const std::string &cwd) {
  std::error_code ec;
  if (!cwd.empty() && fs::is_directory(cwd, ec) && !ec)
    return cwd;
  if (const char *home = std::getenv("HOME"); home && *home) {
    ec.clear();
    if (fs::is_directory(home, ec) && !ec)
      return std::string(home);
  }
  return std::nullopt;
}

bool is_executable_command(const std::string &program) {
  if (program.empty())
    return false;
  if (program.find('/') != std::string::npos)
    return is_exec_file(program);
  const char *path_env = std::getenv("PATH");
  std::string_view paths =
      (path_env && *path_env) ? std::string_view(path_env)
                              : std::string_view("/usr/bin:/bin");
  size_t pos = 0;
  while (pos <= paths.size()) {
    size_t colon = paths.find(':', pos);
    std::string_view seg = colon == std::string_view::npos
                               ? paths.substr(pos)
                               : paths.substr(pos, colon - pos);
    fs::path dir = seg.empty() ? fs::path(".") : fs::path(seg);
    if (is_exec_file(dir / program))
      return true;
    if (colon == std::string_view::npos)
      break;
    pos = colon + 1;
  }
  return false;
}

std::vector<PendingSessionRecovery> collect_reboot_recovery_candidates(
    const WorkspaceState &workspace,
    const std::set<SessionId> &active_terminals,
    const std::string &holders_dir) {
  std::map<SpaceId, std::string> space_cwds;
  for (const auto &sp : workspace.spaces)
    space_cwds[sp.space_id] = sp.cwd;

  std::map<TabId, const TabState *> tab_by_id;
  for (const auto &t : workspace.tabs)
    tab_by_id[t.tab_id] = &t;

  std::vector<const TabState *> ordered_tabs;
  ordered_tabs.reserve(workspace.tabs.size());
  std::set<TabId> visited_tabs;

  auto append_space_tabs = [&](const SpaceState &sp) {
    if (sp.active_tab_id.value) {
      if (auto it = tab_by_id.find(sp.active_tab_id);
          it != tab_by_id.end() && visited_tabs.insert(sp.active_tab_id).second)
        ordered_tabs.push_back(it->second);
    }
    for (TabId tid : sp.tab_order) {
      if (auto it = tab_by_id.find(tid);
          it != tab_by_id.end() && visited_tabs.insert(tid).second)
        ordered_tabs.push_back(it->second);
    }
  };

  if (workspace.active_space_id.value) {
    for (const auto &sp : workspace.spaces) {
      if (sp.space_id == workspace.active_space_id) {
        append_space_tabs(sp);
        break;
      }
    }
  }
  for (const auto &sp : workspace.spaces) {
    if (sp.space_id != workspace.active_space_id)
      append_space_tabs(sp);
  }
  for (const auto &t : workspace.tabs) {
    if (visited_tabs.insert(t.tab_id).second)
      ordered_tabs.push_back(&t);
  }

  std::vector<PendingSessionRecovery> out;
  std::set<SessionId> seen_sessions;

  for (const TabState *tab : ordered_tabs) {
    const std::string &fallback_cwd = space_cwds[tab->space_id];
    for (const auto &node : tab->nodes) {
      if (node.is_split || node.kind != PaneKind::Terminal ||
          node.session_id.value == 0)
        continue;
      if (node.keep.harness.empty() || node.keep.external_session_id.empty())
        continue;
      if (active_terminals.contains(node.session_id))
        continue;
      if (!holders_dir.empty()) {
        std::string sock_path = holders_dir + "/term-" +
                                std::to_string(node.session_id.value) + ".sock";
        struct stat st {};
        if (::lstat(sock_path.c_str(), &st) == 0) {
          SIDE2_LOG_WARN("recovery",
                         "skipping reboot recovery for session "
                             << node.session_id.value
                             << ": preserved holder socket exists at "
                             << sock_path);
          continue;
        }
      }
      if (!build_resume_argv(node.keep.harness,
                             node.keep.external_session_id)) {
        SIDE2_LOG_WARN("recovery",
                       "skipping reboot recovery for session "
                           << node.session_id.value
                           << ": unsupported harness or invalid "
                              "external_session_id (harness='"
                           << node.keep.harness << "')");
        continue;
      }
      if (!seen_sessions.insert(node.session_id).second)
        continue;

      PendingSessionRecovery rec;
      rec.session_id = node.session_id;
      rec.space_id = tab->space_id;
      rec.tab_id = tab->tab_id;
      rec.pane_name = node.pane_name;
      rec.template_name = node.keep.template_name;
      rec.harness = node.keep.harness;
      rec.external_session_id = node.keep.external_session_id;
      rec.cwd = !node.keep.cwd.empty() ? node.keep.cwd : fallback_cwd;
      out.push_back(std::move(rec));
    }
  }

  return out;
}

} // namespace side2
