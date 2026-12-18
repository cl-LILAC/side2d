#pragma once

#include "shared/protocol.hpp"
#include <array>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace side2 {

// ---------------------------------------------------------------------------
// Low-level cryptographic utilities (OpenSSL 3.x & 4.x compatible)
// Kept in side2::crypto to avoid symbol collisions with side2::sha256_hex in
// daemon/config_store.cpp or helpers in other daemon modules.
// ---------------------------------------------------------------------------
namespace crypto {

// SHA-256 digest helpers.
std::array<uint8_t, 32> sha256_bytes(std::span<const uint8_t> data);
std::string sha256_hex(std::span<const uint8_t> data);
std::string sha256_hex(std::string_view data);

// Lowercase hex encoding / decoding.
std::string hex_encode(std::span<const uint8_t> data);
std::optional<std::vector<uint8_t>> hex_decode(std::string_view hex);

// Constant-time byte string equality (CRYPTO_memcmp when lengths match).
bool constant_time_equal(std::string_view a, std::string_view b);

// Cryptographically secure random bytes / lowercase hex.
std::vector<uint8_t> random_bytes(size_t count);
std::string random_hex(size_t num_bytes);

} // namespace crypto

// Compute deterministic 64-char lowercase hex SHA-256 of the DER-encoded
// SubjectPublicKeyInfo (SPKI) for an Ed25519 PEM public key.
// Throws Problem(ErrorCode::Invalid) if PEM is invalid or not Ed25519.
std::string spki_fingerprint_from_pubkey_pem(std::string_view pubkey_pem);

// First 16 lowercase hex chars of a 64-char fingerprint (for display / CN).
std::string short_fingerprint(std::string_view fingerprint_hex);

// Derive a human-verifiable short confirmation code (e.g. "A1B2-C3D4") from
// inviter fingerprint, invite ID, and hashed invite secret.
std::string derive_short_code(std::string_view inviter_fingerprint,
                              std::string_view invite_id,
                              std::string_view secret_sha256);

// ---------------------------------------------------------------------------
// Host Ed25519 Identity & Domain-Separated Signatures
// ---------------------------------------------------------------------------

struct HostIdentity {
  std::string state_dir;
  std::string host_label;
  std::string private_key_pem;
  std::string public_key_pem;
  std::string cert_pem;
  std::string fingerprint_hex; // 64 lowercase hex chars (SHA-256 of SPKI DER)

  std::string short_id() const { return short_fingerprint(fingerprint_hex); }

  // Load <state_dir>/{host.key,host.pub,host.crt} or atomically generate a
  // fresh Ed25519 keypair + 10-year self-signed X.509 v3 certificate
  // (CN="side2-host-<fp16>"). host.key is created with mode 0600 and verified
  // to have no group/other permissions on load.
  static HostIdentity load_or_create(const std::string &state_dir,
                                     const std::string &host_label);

  // Domain-separated Ed25519 signature over:
  //   "side2:" || domain || '\0' || payload
  // Reusable for mesh auth challenges, config bundles, and Phase 4 release
  // manifests. Throws Problem(ErrorCode::Invalid) if domain is empty or
  // contains NUL.
  std::array<uint8_t, 64> ed25519_sign(std::string_view domain,
                                       std::span<const uint8_t> payload) const;
  std::array<uint8_t, 64> ed25519_sign(std::string_view domain,
                                       std::string_view payload) const;

  // Verify a domain-separated Ed25519 signature against an Ed25519 PEM public
  // key. Returns false on any verification, domain, or key-format failure
  // (never throws on untrusted input).
  static bool ed25519_verify(std::string_view pubkey_pem,
                             std::string_view domain,
                             std::span<const uint8_t> payload,
                             std::span<const uint8_t> sig);
  static bool ed25519_verify(std::string_view pubkey_pem,
                             std::string_view domain,
                             std::string_view payload,
                             std::span<const uint8_t> sig);
};

// ---------------------------------------------------------------------------
// Pinned Peers & Atomic Single-Use Invite Store
// ---------------------------------------------------------------------------

struct PeerPinRecord {
  std::string peer_id;
  std::string label;
  std::string pubkey_pem;
  std::string fingerprint;
  std::vector<std::string> endpoints;
  uint64_t allowed_scopes{0};
  uint64_t paired_at_ms{0};
  uint64_t revoked_at_ms{0}; // 0 = active, >0 = revoked timestamp

  bool is_revoked() const { return revoked_at_ms != 0; }
  bool is_active() const { return revoked_at_ms == 0; }
};

struct MeshInvite {
  std::string invite_id;
  std::string label;
  std::string secret_sha256; // SHA-256 hex of one-time secret (never plaintext)
  uint64_t scopes{0};
  uint64_t created_at_ms{0};
  uint64_t expires_at_ms{0};
  bool consumed{false};
  uint64_t consumed_at_ms{0};
  std::string consumed_by_fingerprint;
};

struct CreatedInvite {
  std::string invite_id;
  std::string one_time_secret_hex; // returned once to caller, never persisted
  std::string inviter_fingerprint;
  std::string short_code;
  uint64_t expires_at_ms{0};
};

// Persistent, thread-safe store backed atomically by
// <state_dir>/known_peers.json (mode 0600, temp + fsync + rename).
//
// Invite consumption policy: STRICT SINGLE-USE.
// Once consume_invite() succeeds, the invite is atomically marked consumed and
// the joiner's Ed25519 public key is pinned in the same durable write. Any
// subsequent consume attempt for the same invite_id is rejected with
// Problem(ErrorCode::Invalid, "invite already consumed").
class KnownPeersStore {
public:
  explicit KnownPeersStore(std::string state_dir,
                           std::string local_fingerprint = {});
  ~KnownPeersStore();

  KnownPeersStore(const KnownPeersStore &) = delete;
  KnownPeersStore &operator=(const KnownPeersStore &) = delete;
  KnownPeersStore(KnownPeersStore &&) noexcept;
  KnownPeersStore &operator=(KnownPeersStore &&) noexcept;

  static KnownPeersStore open(const std::string &state_dir,
                              const std::string &local_fingerprint = {});

  void load();
  void save() const;

  std::string path() const;

  CreatedInvite create_invite(const std::string &label, uint64_t scopes,
                              uint64_t ttl_ms, uint64_t now_ms);

  PeerPinRecord consume_invite(const std::string &invite_id,
                               std::string_view secret_hex,
                               const std::string &joiner_pubkey_pem,
                               const std::string &joiner_label,
                               const std::vector<std::string> &joiner_endpoints,
                               uint64_t now_ms);

  PeerPinRecord pin_peer(const std::string &label,
                         const std::string &pubkey_pem,
                         const std::vector<std::string> &endpoints,
                         uint64_t allowed_scopes, uint64_t now_ms,
                         const std::string &peer_id_override = {});

  // Revoke by peer_id, full 64-char fingerprint, or unambiguous short
  // fingerprint prefix. Returns true if a peer was matched and persisted.
  bool revoke_peer(std::string_view peer_id_or_fp, uint64_t now_ms);

  std::vector<PeerPinRecord> list_peers(bool include_revoked = true) const;
  std::vector<MeshInvite> list_invites(bool include_consumed = true) const;

  std::optional<PeerPinRecord>
  find_active_peer_by_fingerprint(std::string_view fp) const;
  std::optional<PeerPinRecord> find_peer(std::string_view peer_id_or_fp) const;

private:
  struct Impl;
  std::unique_ptr<Impl> impl_;
};

// ---------------------------------------------------------------------------
// Mutual TLS 1.3 Mesh Context & Non-Blocking Socket Wrapper
// ---------------------------------------------------------------------------

// Custom peer authentication callback invoked during the TLS 1.3 handshake
// after validating that the peer presented an Ed25519 certificate.
// Return true ONLY if the peer's SPKI fingerprint is authorized (e.g. active
// pinned peer in KnownPeersStore or expected inviter fingerprint during join).
using PeerVerifier =
    std::function<bool(std::string_view fingerprint_hex,
                       std::string_view pubkey_pem)>;

enum class TlsStepResult : uint8_t {
  Ok,
  WantRead,
  WantWrite,
  Closed,
  Error,
};

struct TlsIoResult {
  TlsStepResult status{TlsStepResult::Error};
  size_t bytes{0};
  std::string error;
};

// Both WebSocket services use the same explicit per-host TLS installation.
struct WebSocketIdentity {
  std::string certificate;
  std::string private_key;
};
std::optional<WebSocketIdentity> installed_websocket_identity(
    const std::string &config_dir);

class MeshTlsContext;

// Lightweight non-blocking TLS 1.3 channel wrapper for epoll integration.
// Does NOT own the underlying file descriptor; caller manages fd lifetime.
class TlsChannel {
public:
  TlsChannel();
  ~TlsChannel();

  TlsChannel(const TlsChannel &) = delete;
  TlsChannel &operator=(const TlsChannel &) = delete;
  TlsChannel(TlsChannel &&) noexcept;
  TlsChannel &operator=(TlsChannel &&) noexcept;

  // Drive non-blocking TLS 1.3 mutual-auth handshake.
  TlsStepResult handshake_step();

  // Non-blocking encrypted read / write (fails if handshake is not complete;
  // never falls back to cleartext).
  TlsIoResult read(std::span<uint8_t> buf);
  TlsIoResult write(std::span<const uint8_t> buf);

  // Non-blocking TLS close_notify shutdown.
  TlsStepResult shutdown();

  bool valid() const;
  bool handshake_done() const;
  bool want_read() const;
  bool want_write() const;
  bool has_pending_read() const;
  int fd() const;

  const std::string &peer_fingerprint() const;
  const std::string &peer_pubkey_pem() const;
  const std::string &last_error() const;
  std::string protocol_version() const;
  std::string cipher_name() const;

private:
  friend class MeshTlsContext;
  struct Impl;
  std::unique_ptr<Impl> impl_;
  explicit TlsChannel(std::unique_ptr<Impl> impl);
};

// TLS 1.3 mutual-authentication context pinned to Ed25519 identities.
// Enforces TLS1_3_VERSION minimum, disables 0-RTT early data (max_early_data=0)
// and session tickets (so revocations take immediate effect on new handshakes),
// and requires a valid Ed25519 peer certificate accepted by verifier_fn.
class MeshTlsContext {
public:
  MeshTlsContext();
  ~MeshTlsContext();

  MeshTlsContext(const MeshTlsContext &) = default;
  MeshTlsContext &operator=(const MeshTlsContext &) = default;
  MeshTlsContext(MeshTlsContext &&) noexcept = default;
  MeshTlsContext &operator=(MeshTlsContext &&) noexcept = default;

  static MeshTlsContext make_server(const HostIdentity &identity,
                                    PeerVerifier verifier);
  static MeshTlsContext make_tls_server(const HostIdentity &identity);
  // WSS alone can use a separate service certificate and key. Mesh peer
  // identities always require the existing mutually authenticated Ed25519 path.
  static MeshTlsContext make_tls_server_files(const std::string &cert_path,
                                               const std::string &key_path);
  static MeshTlsContext make_client(const HostIdentity &identity,
                                    PeerVerifier verifier);

  TlsChannel accept(int fd) const;
  TlsChannel connect(int fd) const;

  bool valid() const;
  bool is_server() const;

private:
  friend class TlsChannel;
  struct Impl;
  std::shared_ptr<Impl> impl_;
  explicit MeshTlsContext(std::shared_ptr<Impl> impl);
};

} // namespace side2
