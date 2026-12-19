#pragma once
#include "shared/protocol.hpp"
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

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
  static constexpr uint64_t AdminTokens    = 1ULL << 18;
  static constexpr uint64_t AdminMesh      = 1ULL << 19;
  static constexpr uint64_t AdminUpdate    = 1ULL << 20;
  // Independent grants. In particular, launching is not permission to send.
  static constexpr uint64_t AgentObserve   = 1ULL << 21;
  static constexpr uint64_t AgentLaunch    = 1ULL << 22;
  static constexpr uint64_t AgentOwned     = 1ULL << 23;
  static constexpr uint64_t AgentGranted   = 1ULL << 24;
  static constexpr uint64_t AgentActions   = AgentLaunch | AgentOwned | AgentGranted;
  static constexpr uint64_t AgentScopes    = AgentObserve | AgentActions;
  static constexpr uint64_t V1LegacyAllowlist =
      WorkspaceRead | WorkspaceWrite | TermMeta | TermRead | TermWrite |
      TermSignal | TermLifecycle | TranscriptRead | PromptRead | PromptAnswer |
      FleetRead | FleetRoute;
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
  std::string token_id;
  uint64_t expires_at_ms{}; // absolute wall clock, 0 for a non-expiring credential
  bool resource_scoped() const {
    return !allowed_space_ids.empty() || !allowed_session_ids.empty();
  }
  bool v1_only{false};
  std::vector<std::string> allowed_hosts;
  std::vector<uint64_t> allowed_space_ids;
  std::vector<uint64_t> allowed_session_ids;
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

// Resource constraint checks (empty allowed_* list means unconstrained).
bool allows_host(const CallerContext &ctx, std::string_view host);
bool allows_space(const CallerContext &ctx, uint64_t space_id);
bool allows_session(const CallerContext &ctx, uint64_t session_id,
                    std::optional<uint64_t> owning_space_id = std::nullopt);

// Enforces AND across all non-empty resource dimensions. Fails closed if
// allowed_space_ids is non-empty and an operation targets a session whose
// owning_space_id is unknown or not in allowed_space_ids.
// Throws PermissionDenied on violation.
void enforce_resource(const CallerContext &ctx, std::string_view host,
                      std::optional<uint64_t> space_id,
                      std::optional<uint64_t> session_id);

// Declarative classification tables (default-deny for unknown/server-only ops).
const OpSpec &classify_message(const Message &msg);
std::optional<OpSpec> classify_ws_v2_method(std::string_view method);

// Only these operations may cross the dedicated, single-hop agent route.
bool is_agent_method(std::string_view method);

// Authorize a binary IPC Message or a side2.v2 JSON method against CallerContext.
// Throws PermissionDenied on insufficient scope, or Problem(Invalid) for
// server-only / unknown methods.
const OpSpec &authorize_message(const CallerContext &ctx, const Message &msg);
OpSpec authorize_ws_v2_method(const CallerContext &ctx, std::string_view method,
                              bool remote_host = false);

} // namespace side2
