#pragma once

#include <cstddef>
#include <cstdint>
#include <mutex>
#include <string>
#include <string_view>

namespace side2 {

struct AuditEntry {
  uint64_t ts_ms{0};        // 0 = fill with current UTC wall clock ms
  std::string principal;
  std::string token_id;
  std::string host;
  std::string op;
  std::string scope;
  std::string target;
  std::string decision;     // "allow" | "deny"
  std::string outcome;      // "ok" | "error" | "permission_denied" | ...
};

class AuditLog {
public:
  static constexpr size_t kDefaultMaxBytes = 4 * 1024 * 1024;
  static constexpr size_t kMaxFieldLength = 160;

  explicit AuditLog(std::string state_dir,
                    size_t max_bytes = kDefaultMaxBytes);

  AuditLog(const AuditLog &) = delete;
  AuditLog &operator=(const AuditLog &) = delete;

  // Redact secrets/tokens and cleanly truncate to max_len bytes (UTF-8 safe).
  static std::string sanitize_field(std::string_view raw,
                                    size_t max_len = kMaxFieldLength);

  // Append a single-line JSON record to <state_dir>/audit.jsonl (mode 0600),
  // rotating to audit.jsonl.1 when file size reaches max_bytes.
  // Returns true on success, false on I/O failure.
  bool record(const AuditEntry &entry);

  const std::string &path() const { return path_; }
  const std::string &rotated_path() const { return rotated_path_; }
  size_t max_bytes() const { return max_bytes_; }

private:
  std::string state_dir_;
  std::string path_;
  std::string rotated_path_;
  size_t max_bytes_{kDefaultMaxBytes};
  std::mutex mu_;
};

} // namespace side2
