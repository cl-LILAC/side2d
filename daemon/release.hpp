#pragma once

#include "daemon/crypto.hpp"
#include "shared/protocol.hpp"
#include <cstdint>
#include <map>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace side2 {

inline constexpr uint32_t kReleaseManifestSchemaVersion = 1;
inline constexpr uint32_t kReleaseTrustSchemaVersion = 1;
inline constexpr std::string_view kReleaseManifestDomain = "release-manifest-v1";
inline constexpr std::string_view kReleaseProduct = "side2d";
inline constexpr uint64_t kMaxReleaseBinaryBytes = 128ULL * 1024 * 1024;
inline constexpr size_t kMaxReleaseChunkBytes = 256ULL * 1024;
inline constexpr uint64_t kDefaultReleaseCacheMaxBytes = 256ULL * 1024 * 1024;
inline constexpr uint64_t kReleaseMaxClockSkewMs = 300'000ULL;
inline constexpr size_t kReleaseTrustHistoryLimit = 50;

// Runtime build/host metadata helpers.
std::string current_release_version();
std::string current_release_git_sha();
std::string current_target_os();
std::string current_target_arch();
std::string current_abi_floor();
uint32_t current_state_schema_version();
uint32_t current_holder_protocol_rev();

struct HostReleaseCaps {
  std::string target_os;
  std::string target_arch;
  uint32_t state_schema{1};
  uint32_t oldest_holder_rev{1};
  std::string abi_floor;

  static HostReleaseCaps local_default();
};

// Streaming SHA-256 + exact byte size of a regular file (zero full-file RAM
// spike). Rejects non-regular files, empty files, and files > max_bytes.
struct FileDigestInfo {
  uint64_t size{0};
  std::string sha256_hex;
};
FileDigestInfo hash_file_streaming(const std::string &path,
                                   uint64_t max_bytes = kMaxReleaseBinaryBytes);

// Strict JSON syntax + duplicate-key validator (rejects duplicate keys at any
// object nesting level and enforces bounded nesting depth).
bool validate_json_no_duplicate_keys(std::string_view raw,
                                     std::string *error_out = nullptr);

// ---------------------------------------------------------------------------
// Operator Release Keypair & Trusted Release Key Store
// ---------------------------------------------------------------------------

struct GeneratedReleaseKeypair {
  std::string key_id;
  std::string private_key_pem;
  std::string public_key_pem;
  std::string fingerprint_hex;
  std::string private_key_path;
  std::string public_key_path;
};

// Generates a fresh Ed25519 operator release keypair outside side2d's state
// directory. Writes the private key PEM atomically with mode 0600 and writes
// the public key entry (key_id + PEM) atomically to pub_key_path.
GeneratedReleaseKeypair generate_release_keypair(
    const std::string &priv_key_path, const std::string &pub_key_path,
    const std::string &key_id);

// Pinned operator public verification keys loaded from
// <config_dir>/trusted_release_keys.pub. Supports multi-key rotation and
// clean revocation of old key_ids.
class TrustedReleaseKeys {
public:
  TrustedReleaseKeys() = default;

  static TrustedReleaseKeys load_file(const std::string &path);
  static TrustedReleaseKeys parse(std::string_view text);
  static std::string format_public_key_entry(std::string_view key_id,
                                             std::string_view pubkey_pem);

  void add_key(const std::string &key_id, const std::string &pubkey_pem);
  bool remove_key(std::string_view key_id);
  std::optional<std::string> find_key(std::string_view key_id) const;
  bool contains(std::string_view key_id) const;
  size_t size() const { return keys_.size(); }
  bool empty() const { return keys_.empty(); }
  const std::map<std::string, std::string> &keys() const { return keys_; }

  std::string serialize() const;
  void save_file(const std::string &path) const;

private:
  std::map<std::string, std::string> keys_;
};

// ---------------------------------------------------------------------------
// Canonical Signed Release Manifest
// ---------------------------------------------------------------------------

struct ReleaseManifest {
  uint32_t schema_version{kReleaseManifestSchemaVersion};
  std::string product{std::string(kReleaseProduct)};
  std::string channel; // "stable" | "canary"
  uint64_t release_seq{0};
  std::string version;
  std::string git_sha;
  std::string target_os;   // "linux"
  std::string target_arch; // "x86_64" | "aarch64"
  std::string abi_floor;
  uint64_t size{0};
  std::string sha256; // 64 lowercase hex
  uint32_t min_state_schema{1};
  uint32_t max_state_schema{1};
  uint32_t min_holder_rev{1};
  uint64_t issued_at_ms{0};
  uint64_t expires_at_ms{0};
  std::string key_id;
  std::string ed25519_sig; // 128 lowercase hex (64-byte Ed25519 signature)

  bool operator==(const ReleaseManifest &) const = default;
};

struct ReleaseSignParams {
  std::string channel{"stable"};
  uint64_t release_seq{0};
  std::string version;
  std::string git_sha;
  std::string target_os{"linux"};
  std::string target_arch;
  std::string abi_floor{"glibc-2.38"};
  uint32_t min_state_schema{1};
  uint32_t max_state_schema{1};
  uint32_t min_holder_rev{1};
  uint64_t issued_at_ms{0};
  uint64_t expires_at_ms{0};
};

struct SignedRelease {
  ReleaseManifest manifest;
  std::string canonical_json;
};

// Canonical compact sorted unsigned JSON (all manifest fields except
// ed25519_sig). This exact byte string is signed under kReleaseManifestDomain.
std::string canonical_unsigned_manifest_json(const ReleaseManifest &manifest);

// Canonical compact sorted signed JSON (all manifest fields including
// ed25519_sig).
std::string canonical_signed_manifest_json(const ReleaseManifest &manifest);

// Strictly parses a release manifest JSON string with duplicate-key rejection,
// unknown-field rejection, and structural field validation.
std::optional<ReleaseManifest>
parse_release_manifest(std::string_view manifest_json,
                       std::string *error_out = nullptr);

// Hashes binary_path on disk in streaming chunks, populates exact size &
// sha256, signs canonical manifest under domain "release-manifest-v1", and
// returns both the parsed struct and canonical signed JSON.
SignedRelease sign_release_binary(const std::string &binary_path,
                                  std::string_view priv_key_pem,
                                  const std::string &key_id,
                                  const ReleaseSignParams &params);

// ---------------------------------------------------------------------------
// Persistent Trust & Quarantine Store (<state_dir>/update_trust.json)
// ---------------------------------------------------------------------------

struct QuarantineRecord {
  std::string sha256;
  std::string reason;
  uint64_t quarantined_at_ms{0};
};

struct TrustHistoryEvent {
  uint64_t ts_ms{0};
  std::string action;
  std::string sha256;
  uint64_t release_seq{0};
  std::string version;
  std::string detail;
};

struct ManifestVerifyResult {
  bool ok{false};
  std::string error;
  std::optional<ReleaseManifest> manifest;
};

// Standalone stateless manifest verification (checks duplicate keys, schema,
// product, host caps, size, expiry/clock skew, and Ed25519 signature against
// trusted_keys). Does not check persisted seq monotonicity or quarantine.
ManifestVerifyResult verify_manifest_stateless(
    std::string_view manifest_json, const TrustedReleaseKeys &trusted_keys,
    const HostReleaseCaps &host_caps, uint64_t now_ms);

class ReleaseTrustStore {
public:
  explicit ReleaseTrustStore(std::string state_dir);
  ~ReleaseTrustStore();

  ReleaseTrustStore(const ReleaseTrustStore &) = delete;
  ReleaseTrustStore &operator=(const ReleaseTrustStore &) = delete;
  ReleaseTrustStore(ReleaseTrustStore &&) noexcept;
  ReleaseTrustStore &operator=(ReleaseTrustStore &&) noexcept;

  static ReleaseTrustStore open(const std::string &state_dir);

  void load();
  void save() const;
  std::string path() const;

  ManifestVerifyResult verify_manifest(std::string_view manifest_json,
                                       const TrustedReleaseKeys &trusted_keys,
                                       const HostReleaseCaps &host_caps,
                                       uint64_t now_ms,
                                       bool allow_same_seq = false) const;

  void record_accepted(const ReleaseManifest &manifest, uint64_t now_ms,
                       const std::string &detail = {});
  void quarantine_sha256(const std::string &sha256, const std::string &reason,
                         uint64_t now_ms, uint64_t release_seq = 0,
                         const std::string &version = {});
  bool is_quarantined(std::string_view sha256) const;
  std::optional<QuarantineRecord>
  quarantine_info(std::string_view sha256) const;
  uint64_t highest_accepted_seq(std::string_view channel) const;
  std::vector<TrustHistoryEvent> history() const;
  std::string status_json() const;

private:
  struct Impl;
  std::unique_ptr<Impl> impl_;
};

// ---------------------------------------------------------------------------
// Bounded Disk-Capped Chunked Release Cache
// (<state_dir>/updates/cache/<sha256>/{manifest.json, side2d.bin})
// ---------------------------------------------------------------------------

struct ReleaseChunk {
  uint64_t offset{0};
  uint64_t total_size{0};
  bool eof{false};
  std::vector<uint8_t> data;
};

struct CachedRelease {
  ReleaseManifest manifest;
  std::string binary_path;
  std::string manifest_path;
  uint64_t total_bytes{0};
  uint64_t mtime_ms{0};
};

class ReleaseCache {
public:
  explicit ReleaseCache(std::string state_dir,
                        uint64_t max_bytes = kDefaultReleaseCacheMaxBytes);
  ~ReleaseCache();

  ReleaseCache(const ReleaseCache &) = delete;
  ReleaseCache &operator=(const ReleaseCache &) = delete;
  ReleaseCache(ReleaseCache &&) noexcept;
  ReleaseCache &operator=(ReleaseCache &&) noexcept;

  std::string cache_dir() const;
  uint64_t max_bytes() const;
  uint64_t total_cached_bytes() const;

  // Marks a sha256 as active/pinned so disk-cap eviction skips it.
  void set_active_sha256(std::string sha256);
  std::string active_sha256() const;

  // Verifies manifest + binary SHA-256/size and stages immutably into cache
  // (binary mode 0755). Evicts oldest non-active entries if needed.
  ReleaseManifest
  publish_local(const std::string &binary_path, std::string_view manifest_json,
                const TrustedReleaseKeys &trusted_keys,
                const HostReleaseCaps &host_caps, uint64_t now_ms,
                const ReleaseTrustStore *trust_store = nullptr,
                bool allow_same_seq = true, bool defer_publication = false);

  // A deferred release is available to the local verifier, but remains
  // hidden from discovery and chunk serving, even across a restart.
  void make_available(const ReleaseManifest &accepted);

  // Reads a chunk from a cached release binary (clamped to 256 KiB max).
  ReleaseChunk read_chunk(std::string_view sha256, uint64_t offset,
                          size_t max_bytes = kMaxReleaseChunkBytes) const;

  // Chunked download staging into <state_dir>/updates/downloads/<sha256>.part.
  void begin_download(std::string_view sha256, uint64_t expected_size);
  void write_chunk(std::string_view sha256, uint64_t offset,
                   std::span<const uint8_t> data);
  void abort_download(std::string_view sha256);

  // Verifies complete coverage, exact size, SHA-256 digest, and signed
  // manifest before atomically promoting into cache (mode 0755).
  ReleaseManifest finalize_download(
      std::string_view sha256, uint64_t expected_size,
      std::string_view manifest_json, const TrustedReleaseKeys &trusted_keys,
      const HostReleaseCaps &host_caps, uint64_t now_ms,
      const ReleaseTrustStore *trust_store = nullptr,
      bool allow_same_seq = false, bool defer_publication = false);

  std::optional<CachedRelease> get(std::string_view sha256) const;
  std::vector<CachedRelease> list() const;
  std::optional<CachedRelease>
  latest_for(std::string_view channel, std::string_view target_os,
             std::string_view target_arch,
             const ReleaseTrustStore *trust_store = nullptr) const;

private:
  struct Impl;
  std::unique_ptr<Impl> impl_;
};

} // namespace side2
