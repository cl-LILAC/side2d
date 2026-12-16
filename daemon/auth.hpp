#pragma once

#include "daemon/ops.hpp"
#include <cstdint>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace side2 {

// Constant-time byte comparison for fixed-length digests / secrets.
bool ct_equal(std::string_view a, std::string_view b);

struct TokenRecord {
  std::string token_id;
  std::string label;
  uint64_t scopes{Scope::None};
  bool v1_only{false};
  std::vector<std::string> allowed_hosts;
  std::vector<uint64_t> allowed_space_ids;
  std::vector<uint64_t> allowed_session_ids;
  uint64_t created_at_ms{0};
  uint64_t expires_at_ms{0};   // 0 = never expires
  uint64_t revoked_at_ms{0};   // 0 = not revoked
  uint64_t last_used_at_ms{0};
};

struct TokenIssueRequest {
  std::string label;
  uint64_t scopes{Scope::None};
  bool v1_only{false};
  std::vector<std::string> allowed_hosts;
  std::vector<uint64_t> allowed_space_ids;
  std::vector<uint64_t> allowed_session_ids;
  uint64_t expires_at_ms{0};   // absolute epoch ms; 0 = none (or use ttl_ms)
  uint64_t ttl_ms{0};          // optional relative TTL when expires_at_ms == 0
};

struct TokenIssueResult {
  TokenRecord record;
  std::string secret;          // one-time plaintext reveal; never persisted
};

class AuthStore {
public:
  static constexpr uint64_t kDefaultLastUsedFlushIntervalMs = 60'000;

  explicit AuthStore(
      std::string state_dir,
      uint64_t last_used_flush_interval_ms = kDefaultLastUsedFlushIntervalMs);
  ~AuthStore();

  AuthStore(const AuthStore &) = delete;
  AuthStore &operator=(const AuthStore &) = delete;

  // Issue a new scoped capability token and persist its SHA-256 hash atomically.
  TokenIssueResult issue_token(const TokenIssueRequest &req, uint64_t now_ms);

  // Verify a presented bearer secret in constant time.
  // Rejects unknown, expired, revoked, or v1_only tokens when for_v2_or_mesh=true.
  std::optional<CallerContext> verify_token(std::string_view secret,
                                            uint64_t now_ms,
                                            bool for_v2_or_mesh = true);

  // Revoke a token by token_id and persist atomically.
  // Returns true iff the token existed and was newly revoked.
  bool revoke_token(std::string_view token_id, uint64_t now_ms);

  // Return redacted metadata for all tokens (never secrets or hashes).
  std::vector<TokenRecord> list_tokens() const;
  std::optional<TokenRecord> get_token(std::string_view token_id) const;

  // Fast active check for live connections (revocation / expiry revalidation).
  bool is_token_active(std::string_view token_id, uint64_t now_ms) const;

  // One-time migration of legacy phone_token file into tokens.json.
  // Never re-imports once durable legacy_phone_imported marker is true.
  bool import_legacy_phone_token(const std::string &phone_token_path,
                                 uint64_t now_ms);

  bool legacy_phone_imported() const;
  const std::string &tokens_path() const { return path_; }

  // Persist any throttled last_used_at_ms updates.
  void flush_if_dirty();

private:
  struct StoredToken {
    TokenRecord meta;
    std::string sha256_hash;
  };

  void load_locked();
  void save_locked();
  std::string generate_unique_token_id_locked() const;

  std::string state_dir_;
  std::string path_;
  uint64_t last_used_flush_interval_ms_{kDefaultLastUsedFlushIntervalMs};

  mutable std::mutex mu_;
  bool legacy_phone_imported_{false};
  bool dirty_{false};
  uint64_t last_flush_ms_{0};
  std::vector<StoredToken> tokens_;
};

} // namespace side2
