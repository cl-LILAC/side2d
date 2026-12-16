#pragma once

#include "shared/protocol.hpp"
#include <cstdint>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace side2 {

enum class AutoCloseExited : uint8_t { Clean, All, Off };

enum class ReapPaneAction : uint8_t { None, DetachKeep, ClosePane };

struct ReapConfig {
  uint64_t dead_orphan_ttl_s{60};
  uint64_t dead_kept_ttl_s{48 * 3600};
  AutoCloseExited auto_close_exited{AutoCloseExited::Clean};
  uint64_t auto_close_grace_s{5};
};

struct ReapCandidate {
  SessionId session_id{};
  bool alive{};
  int32_t exit_status{};
};

struct ReapDecision {
  SessionId session_id{};
  ReapPaneAction action{ReapPaneAction::None};
};

uint64_t parse_ttl_seconds(std::string_view raw, const char *name);
AutoCloseExited parse_auto_close_mode(std::string_view raw, const char *name);
bool is_clean_exit_status(int32_t exit_status);

std::map<SessionId, uint64_t> load_dead_timestamps(const std::string &state_dir);
void save_dead_timestamps(const std::string &state_dir,
                          const std::map<SessionId, uint64_t> &dead_since_ms);

bool reconcile_dead_timestamps(
    std::map<SessionId, uint64_t> &dead_since_ms,
    const std::vector<ReapCandidate> &terminals, uint64_t now_ms);

std::optional<ReapPaneAction>
evaluate_reap_policy(const ReapConfig &cfg, bool referenced,
                     int32_t exit_status, uint64_t age_ms);

std::vector<ReapDecision>
plan_reap_sweep(const ReapConfig &cfg, const WorkspaceState &workspace,
                const std::vector<ReapCandidate> &terminals,
                std::map<SessionId, uint64_t> &dead_since_ms, uint64_t now_ms,
                bool &dead_dirty);

} // namespace side2
