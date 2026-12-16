#pragma once
#include "shared/protocol.hpp"
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>

namespace side2 {

struct Scope {
  static constexpr uint64_t None           = 0;
  static constexpr uint64_t WorkspaceRead  = 1ULL << 0;
  static constexpr uint64_t WorkspaceWrite = 1ULL << 1;
  static constexpr uint64_t TermMeta       = 1ULL << 2;
  static constexpr uint64_t TermRead       = 1ULL << 3;
  static constexpr uint64_t TermWrite      = 1ULL << 4;
  static constexpr uint64_t TermSignal     = 1ULL << 5;
  static constexpr uint64_t TermLifecycle  = 1ULL << 6;
  static constexpr uint64_t BufferRead     = 1ULL << 7;
  static constexpr uint64_t BufferPropose  = 1ULL << 8;
  static constexpr uint64_t BufferWrite    = 1ULL << 9;
  static constexpr uint64_t TranscriptRead = 1ULL << 10;
  static constexpr uint64_t PromptRead     = 1ULL << 11;
  static constexpr uint64_t PromptAnswer   = 1ULL << 12;
  static constexpr uint64_t FleetRead      = 1ULL << 13;
  static constexpr uint64_t FleetRoute     = 1ULL << 14;
  static constexpr uint64_t ConfigRead     = 1ULL << 15;
  static constexpr uint64_t ConfigWrite    = 1ULL << 16;
  static constexpr uint64_t Admin          = 1ULL << 17;
  static constexpr uint64_t All            = ~0ULL;
};

enum class OpKind : uint8_t {
  Read,
  IdempotentWrite,
  NonIdempotentWrite,
  Lifecycle,
  Admin
};

struct CallerContext {
  std::string principal;
  std::string auth_kind;
  uint64_t scopes{Scope::All};
  uint64_t conn_generation{};
  uint64_t req_id{};
  std::string op_id;
};

struct OpSpec {
  std::string_view name;
  OpKind kind{OpKind::Read};
  uint64_t required_scopes{Scope::All};
  bool allowed_from_client{false};
};

struct PermissionDenied : Problem {
  explicit PermissionDenied(const std::string &msg)
      : Problem(ErrorCode::Invalid, msg) {}
};

// Expand implied read/meta scopes (e.g. TermRead implies TermMeta).
uint64_t effective_scopes(uint64_t scopes);

// Parse comma/whitespace-separated scope tokens (e.g. "workspace:read,term:read").
// Unknown tokens grant nothing (fail-closed).
uint64_t parse_scopes(std::string_view spec);

// Read default scope mask from an environment variable (returns Scope::All when
// unset or empty).
uint64_t default_scopes_from_env(const char *env_var);

std::string format_scopes(uint64_t scopes);

bool has_scopes(const CallerContext &ctx, uint64_t required_scopes);

// Declarative classification tables (default-deny for unknown/server-only ops).
const OpSpec &classify_message(const Message &msg);
std::optional<OpSpec> classify_ws_v2_method(std::string_view method);

// Authorize a binary IPC Message or a side2.v2 JSON method against CallerContext.
// Throws PermissionDenied on insufficient scope, or Problem(Invalid) for
// server-only / unknown methods.
const OpSpec &authorize_message(const CallerContext &ctx, const Message &msg);
OpSpec authorize_ws_v2_method(const CallerContext &ctx, std::string_view method,
                              bool remote_host = false);

} // namespace side2
