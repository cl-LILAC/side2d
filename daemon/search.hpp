#pragma once
#include "daemon/store.hpp"
#include <chrono>
#include <stop_token>
namespace side2 {
class Search {
  std::string root;
  std::vector<std::string> excluded_dirs;
  std::vector<std::string> files;
  std::chrono::steady_clock::time_point indexed;
  bool is_excluded(const std::string &path) const;
  void index(const std::string &);
  std::stop_token cancel;
  WorkspaceSearchResult collect(const WorkspaceSearch &, const Store *,
                                const std::vector<TerminalSummary> &);

public:
  void exclude_dir(std::string dir);
  WorkspaceSearchResult run_files(const WorkspaceSearch &, std::stop_token);
  WorkspaceSearchResult run(const WorkspaceSearch &, const Store &,
                            const std::vector<TerminalSummary> &);
};
} // namespace side2

namespace side2 {
pid_t reap_child(int *status);
std::optional<std::string> capture_command(const char *const argv[],
                                           unsigned line_limit, std::stop_token cancel = {});
}
