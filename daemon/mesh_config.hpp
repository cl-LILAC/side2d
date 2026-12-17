#pragma once

#include <cstddef>
#include <cstdint>
#include <map>
#include <memory>
#include <nlohmann/json.hpp>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace side2 {

// ---------------------------------------------------------------------------
// Phase 4.1: Signed Data-Only Mesh Configuration Sync
//
// Distributes schema-validated, declarative data-only configuration bundles
// across meshed hosts with Ed25519 signatures, monotonic revisions, parent
// digest conflict detection, atomic persistence, last-good rollback, and
// local overrides that always take precedence.
//
// Explicitly forbids executable code (Lua scripts/snippets, hooks, shell
// commands, executable paths), host secrets, trust stores, update policy,
// and destructive reap settings.
// ---------------------------------------------------------------------------

inline constexpr uint32_t kMeshConfigSchemaVersion = 1;
inline constexpr size_t kMaxConfigBundleBytes = 256 * 1024; // 256 KiB
inline constexpr size_t kMaxConfigJsonDepth = 12;
inline constexpr std::string_view kConfigBundleSignDomain = "config-bundle-v1";

// Allowed declarative namespaces (data-only).
inline constexpr std::string_view kConfigNsUiDefaults = "ui_defaults";
inline constexpr std::string_view kConfigNsKeybinds = "keybinds";
inline constexpr std::string_view kConfigNsHarnessMetadata = "harness_metadata";

struct ConfigValidationResult {
  bool ok{false};
  std::string reason;
};

struct StrictJsonParseResult {
  bool ok{false};
  bool duplicate_key{false};
  bool depth_exceeded{false};
  bool size_exceeded{false};
  std::string error;
  nlohmann::json value;
};

// Parse JSON with strict duplicate-key rejection, maximum byte size, and
// maximum container nesting depth enforcement.
StrictJsonParseResult
parse_json_strict(std::string_view input,
                  size_t max_bytes = kMaxConfigBundleBytes,
                  size_t max_depth = kMaxConfigJsonDepth);

// Returns true iff ns is one of the allowed data-only namespaces:
// "ui_defaults", "keybinds", "harness_metadata".
bool is_allowed_config_namespace(std::string_view ns);

// Returns the canonical ordered list of allowed namespaces.
const std::vector<std::string> &allowed_config_namespaces();

// Validate declarative bundle data for a namespace against schema rules,
// size/depth bounds, and the hard denylist (secrets, trust stores, update/reap
// policy, hooks, shell/exec/command keys, .lua files and Lua code snippets).
ConfigValidationResult validate_config_bundle_data(std::string_view ns,
                                                   const nlohmann::json &data);

// Signed declarative configuration bundle.
struct MeshConfigBundle {
  uint32_t schema_version{kMeshConfigSchemaVersion};
  std::string ns;
  uint64_t revision{0};
  std::string parent_sha256; // "" for revision 1; prior bundle sha256 for > 1
  uint64_t issued_at_ms{0};
  uint64_t expires_at_ms{0};
  std::string key_id;
  std::string publisher;
  nlohmann::json data = nlohmann::json::object();
  std::string sha256;      // 64 lowercase hex SHA-256 of canonical unsigned JSON
  std::string ed25519_sig; // 128 lowercase hex 64-byte Ed25519 signature
};

// Deterministic sorted compact JSON over the unsigned bundle fields.
std::string canonical_unsigned_bundle_json(const MeshConfigBundle &bundle);

// Serialize a signed MeshConfigBundle to canonical JSON string.
nlohmann::json bundle_to_json(const MeshConfigBundle &bundle);
std::string bundle_to_json_string(const MeshConfigBundle &bundle);

// Sign a MeshConfigBundle in place using an Ed25519 PEM private key.
// Validates namespace, data schema/denylist, revision, timestamps, and bounds,
// sets bundle.key_id, computes canonical unsigned JSON, populates bundle.sha256
// and bundle.ed25519_sig (domain "config-bundle-v1").
// Throws Problem(ErrorCode::Invalid / ErrorCode::Limit) on invalid inputs.
void sign_config_bundle(MeshConfigBundle &bundle, std::string_view priv_key_pem,
                        std::string_view key_id);

// Parse trusted Ed25519 public keys from text (supports JSON object/array or
// tagged PEM/line format). Every key is validated as a real Ed25519 SPKI key.
// Throws Problem(ErrorCode::Invalid) on malformed content or non-Ed25519 keys.
std::map<std::string, std::string>
parse_trusted_config_keys(std::string_view content);

enum class ConfigApplyStatus : uint8_t {
  Applied,
  SyncDisabled,
  InvalidFormat,
  SchemaRejected,
  Expired,
  UntrustedKey,
  InvalidSignature,
  StaleRevision,
  Conflict,
  IoError,
};

std::string_view config_apply_status_name(ConfigApplyStatus status);

struct ConfigConflict {
  std::string ns;
  uint64_t current_revision{0};
  std::string current_sha256;
  uint64_t incoming_revision{0};
  std::string incoming_sha256;
  std::string incoming_parent_sha256;
  std::string incoming_publisher;
  std::string incoming_key_id;
  std::vector<std::string> diff_keys;
};

struct ConfigApplyResult {
  ConfigApplyStatus status{ConfigApplyStatus::InvalidFormat};
  std::string message;
  std::optional<MeshConfigBundle> applied;
  std::optional<ConfigConflict> conflict;

  bool ok() const { return status == ConfigApplyStatus::Applied; }
};

struct EffectiveConfig {
  std::string ns;
  nlohmann::json data = nlohmann::json::object();
  // Per-key origin: "local_override" or "mesh:<publisher>:rev<N>".
  std::map<std::string, std::string> origins;
};

// Persistent, thread-safe store for signed data-only mesh configuration.
//
// Disk layout:
//   Trusted keys:    <config_dir>/trusted_config_keys.pub
//                    (fallback: <config_dir>/trusted_release_keys.pub)
//   Local overrides: <config_dir>/local_overrides.json
//   Active bundles:  <state_dir>/mesh_config/<ns>.json            (mode 0600)
//   Last-good copy:  <state_dir>/mesh_config/<ns>.last_good.json  (mode 0600)
//   Pending conflict:<state_dir>/mesh_config/<ns>.conflict.json   (mode 0600)
class MeshConfigStore {
public:
  MeshConfigStore(std::string state_dir, std::string config_dir);
  ~MeshConfigStore();

  MeshConfigStore(const MeshConfigStore &) = delete;
  MeshConfigStore &operator=(const MeshConfigStore &) = delete;
  MeshConfigStore(MeshConfigStore &&) noexcept;
  MeshConfigStore &operator=(MeshConfigStore &&) noexcept;

  static MeshConfigStore open(const std::string &state_dir,
                              const std::string &config_dir);

  // Load persisted bundles, last-good backups, pending conflicts, trusted keys,
  // and local overrides from disk.
  void load();

  // Reload trusted keys from <config_dir>/trusted_config_keys.pub (or fallback
  // <config_dir>/trusted_release_keys.pub).
  void reload_trusted_keys();

  // Reload local overrides from <config_dir>/local_overrides.json.
  void reload_local_overrides();

  // Programmatically register an additional pinned Ed25519 public key.
  void add_trusted_key(std::string key_id, std::string pubkey_pem);

  // Returns false when SIDE2_MESH_CONFIG_SYNC is set to "0"/"false"/"off"/"no".
  static bool sync_enabled();

  // Strictly parse, validate, verify signature & monotonic revision & parent
  // digest, and atomically apply an incoming signed bundle JSON string.
  //
  // When force_resolve is false and parent_sha256 diverges from the active
  // bundle's sha256, records a ConfigConflict with diff_keys and returns
  // ConfigApplyStatus::Conflict without modifying the active bundle.
  ConfigApplyResult verify_and_apply(std::string_view bundle_json_str,
                                     uint64_t now_ms,
                                     bool force_resolve = false);

  // Compute merged configuration for ns with local overrides always winning.
  EffectiveConfig effective_config(std::string_view ns) const;

  // Atomically restore last_good bundle for ns. Returns false if none exists.
  bool rollback(std::string_view ns, std::string *error = nullptr);

  // Inspect active bundle, last-good bundle, and pending conflict for ns.
  std::optional<MeshConfigBundle> active_bundle(std::string_view ns) const;
  std::optional<MeshConfigBundle> last_good_bundle(std::string_view ns) const;
  std::optional<ConfigConflict> pending_conflict(std::string_view ns) const;

  // Full status JSON suitable for `side2ctl mesh config-status`.
  nlohmann::json status_json() const;

  std::string state_dir() const;
  std::string config_dir() const;

private:
  struct Impl;
  std::unique_ptr<Impl> impl_;
};

} // namespace side2
