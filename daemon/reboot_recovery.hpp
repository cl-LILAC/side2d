#pragma once
#include "shared/protocol.hpp"
#include <cstddef>
#include <cstdint>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <vector>

namespace side2 {

enum class RebootRecoveryMode : uint8_t {
  Off,
  Lazy,
  Eager,
};

struct RebootRecoveryConfig {
  RebootRecoveryMode mode{RebootRecoveryMode::Eager};
  uint64_t stagger_ms{750};
  size_t max_auto{16};
};

struct PendingSessionRecovery {
  SessionId session_id;
  SpaceId space_id;
  TabId tab_id;
  std::string pane_name;
  std::string template_name;
  std::string harness;
  std::string external_session_id;
  std::string cwd;
  uint16_t cols{120};
  uint16_t rows{32};
  // A preserved socket is never a request to launch a new harness.
  std::string holder_error;
};

struct SessionRecoveryRecord {
  SessionId session_id;
  SpaceId space_id;
  TabId tab_id;
  std::string pane_name;
  std::string template_name;
  std::string harness;
  std::string external_session_id;
  std::string cwd;
  std::string error; // empty when recovered, non-empty when failed
};

struct RebootRecoveryStatus {
  RebootRecoveryMode mode{RebootRecoveryMode::Eager};
  std::vector<PendingSessionRecovery> pending;
  std::vector<SessionRecoveryRecord> recovered;
  std::vector<SessionRecoveryRecord> failed;
};

RebootRecoveryMode parse_reboot_recovery_mode(std::string_view raw,
                                              const char *source);
const char *reboot_recovery_mode_str(RebootRecoveryMode mode);
uint64_t parse_reboot_recovery_uint(std::string_view raw, const char *source);

bool is_valid_external_session_id(std::string_view external_session_id);

std::optional<std::vector<std::string>>
build_resume_argv(std::string_view harness,
                  std::string_view external_session_id);

std::optional<std::string> resolve_recovery_cwd(const std::string &cwd);

bool is_executable_command(const std::string &program);

std::vector<PendingSessionRecovery> collect_reboot_recovery_candidates(
    const WorkspaceState &workspace,
    const std::set<SessionId> &active_terminals,
    const std::string &holders_dir);

} // namespace side2
