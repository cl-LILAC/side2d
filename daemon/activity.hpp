#pragma once
#include "shared/io.hpp"
#include <vector>

namespace side2 {
// One-way, opt-in observer. Never accepts protocol requests or attaches to
// terminals. Both outputs share the same explicit allowlist.
class Activity {
  Fd listener;
  std::string path, url, ca, token_file;
  uint64_t next_push{};
  pid_t child{-1};
  bool failed{};
  void report(bool success);

public:
  void open(const std::string &daemon_path);
  ~Activity();
  int fd() const { return listener.fd; }
  int timeout(uint64_t now) const;
  void serve(const std::string &json);
  void publish(const std::string &json, uint64_t now);
  void reaped(pid_t pid, int status);
};
std::string activity_json(uint64_t now, const std::string &local,
                          const WorkspaceState &workspace,
                          const std::vector<TerminalSummary> &terminals,
                          const std::vector<AgentStatusUpdate> &reports,
                          const PromptListing &prompts,
                          const FleetPeersListing &fleet);
} // namespace side2
