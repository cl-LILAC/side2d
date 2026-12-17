#pragma once

#include <cstdint>
#include <string>
#include <vector>

namespace side2 {

struct SelfCheckOptions {
  // Optional path to a read-only state checkpoint directory.
  // If empty, only runtime metadata is verified.
  std::string checkpoint_dir;

  // If true and checkpoint_dir is non-empty but does not exist, report failure.
  // If false (default), a missing checkpoint_dir is treated as a fresh state.
  bool require_checkpoint_dir{false};
};

struct SelfCheckFileStatus {
  std::string name;
  bool present{false};
  bool ok{true};
  uint64_t size_bytes{0};
  uint64_t records{0};
  std::string detail;
};

struct SelfCheckResult {
  bool ok{true};
  std::string version;
  std::string git_sha;
  std::string target_os;
  std::string target_arch;
  std::string abi_floor;
  uint32_t state_schema_version{1};
  uint32_t holder_protocol_rev{1};
  std::string checkpoint_dir;
  bool checkpoint_inspected{false};
  std::vector<SelfCheckFileStatus> files;
  std::vector<std::string> errors;
};

// Pure read-only inert self-check for staged candidate binaries.
//
// P0 INVARIANTS (MUST ALWAYS HOLD):
//   - NEVER instantiates Store
//   - NEVER acquires state.lock
//   - NEVER opens any file for writing or modifies/trims/quarantines any file
//   - NEVER binds any socket or connects to any holder/peer
//   - NEVER initializes Lua or runs hooks
SelfCheckResult run_self_check(const SelfCheckOptions &opts);

// Formats SelfCheckResult as a single-line JSON report for CLI / updater use.
std::string to_json(const SelfCheckResult &result);

} // namespace side2
