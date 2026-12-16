#pragma once
#include "daemon/store.hpp"
#include <chrono>
namespace side2 {
class Search {
  std::string root;
  std::vector<std::string> excluded_dirs;
  std::vector<std::string> files;
  std::chrono::steady_clock::time_point indexed;
  bool is_excluded(const std::string &path) const;
  void index(const std::string &);

public:
  void exclude_dir(std::string dir);
  WorkspaceSearchResult run(const WorkspaceSearch &, const Store &,
                            const std::vector<TerminalSummary> &);
};
} // namespace side2

namespace side2 {
std::optional<std::string> capture_command(const char *const argv[],
                                           unsigned line_limit);
}
