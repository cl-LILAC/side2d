#pragma once

#include "daemon/audit.hpp"
#include "daemon/crypto.hpp"
#include "daemon/mesh_config.hpp"
#include "daemon/release.hpp"
#include <cstdint>
#include <functional>
#include <memory>
#include <stop_token>
#include <string>
#include <string_view>
#include <vector>

namespace side2 {

// Parse "host:port" or "[ipv6]:port" into (host, port_str).
// Throws Problem(ErrorCode::Invalid) if malformed.
bool parse_host_port(std::string_view addr, std::string &out_host,
                     std::string &out_port);

// Result of a pinned mTLS 1.3 mesh.join client exchange.
struct MeshJoinReply {
  std::string peer_id;
  std::string label;
  std::string fingerprint;
  std::string pubkey_pem;
  std::string assigned_peer_id;
};

// Result of a pinned mTLS 1.3 mesh.ping client exchange.
struct MeshPingReply {
  std::string peer_id;
  std::string label;
  std::string fingerprint;
};

// Result of pulling a verified signed release from a pinned peer over mTLS 1.3.
struct MeshReleasePullResult {
  bool has_release{false};
  ReleaseManifest manifest;
  std::string manifest_json;
  std::string binary_path;
  bool already_cached{false};
};

// Result of pushing a signed data-only config bundle to a pinned peer.
struct MeshConfigPushReply {
  bool ok{false};
  std::string status;
  std::string message;
};

// Result of pulling the latest signed config bundle for a namespace from a peer.
struct MeshConfigPullReply {
  bool has_bundle{false};
  std::string ns;
  std::string bundle_json;
};

// Optional Phase 4 stores wired into MeshServer for active pinned peers.
struct MeshServerStores {
  ReleaseCache *release_cache{nullptr};
  ReleaseTrustStore *release_trust{nullptr};
  MeshConfigStore *mesh_config{nullptr};
  std::string default_channel{"stable"};
};

// Connect to inviter's --mesh-listen over pinned mTLS 1.3 (verifying
// expected_fingerprint BEFORE transmitting invite_id or secret).
MeshJoinReply
mesh_client_join(const HostIdentity &identity, const std::string &addr,
                 const std::string &expected_fingerprint,
                 const std::string &invite_id, const std::string &secret,
                 const std::string &joiner_label,
                 const std::vector<std::string> &joiner_endpoints,
                 int timeout_ms = 5000, std::stop_token cancel = {});

// Connect to a pinned peer's --mesh-listen over mTLS 1.3 and execute mesh.ping.
MeshPingReply mesh_client_ping(const HostIdentity &identity,
                               const std::string &addr,
                               const std::string &expected_fingerprint,
                               int timeout_ms = 5000,
                               std::stop_token cancel = {});

// Connect to a pinned peer over mTLS 1.3, query release.latest, verify manifest
// BEFORE pulling any bytes, stream chunks via release.chunk into release_cache,
// and finalize (re-verifying SHA-256 + Ed25519 signature).
MeshReleasePullResult mesh_client_pull_release(
    const HostIdentity &identity, const std::string &addr,
    const std::string &expected_fingerprint, const std::string &channel,
    const HostReleaseCaps &host_caps, const TrustedReleaseKeys &trusted_keys,
    const ReleaseTrustStore &trust_store, ReleaseCache &release_cache,
    uint64_t wall_now_ms, bool allow_same_seq = false, int timeout_ms = 30000,
    std::stop_token cancel = {});

// Best-effort gossip notification of a newly published signed release manifest
// to an active pinned peer over mTLS 1.3.
bool mesh_client_announce_release(const HostIdentity &identity,
                                  const std::string &addr,
                                  const std::string &expected_fingerprint,
                                  const std::string &manifest_json,
                                  int timeout_ms = 2000,
                                  std::stop_token cancel = {});

// Push a signed data-only config bundle to a pinned peer over mTLS 1.3.
MeshConfigPushReply mesh_client_push_config(
    const HostIdentity &identity, const std::string &addr,
    const std::string &expected_fingerprint, const std::string &bundle_json,
    int timeout_ms = 5000);

// Pull the latest signed data-only config bundle for a namespace from a pinned
// peer over mTLS 1.3.
MeshConfigPullReply
mesh_client_pull_config(const HostIdentity &identity, const std::string &addr,
                        const std::string &expected_fingerprint,
                        const std::string &ns, int timeout_ms = 5000,
                        std::stop_token cancel = {});

// Epoll-driven mTLS 1.3 mesh listener (--mesh-listen <addr:port>).
class MeshServer {
  struct Impl;
  std::unique_ptr<Impl> impl;

public:
  MeshServer(int epoll_fd, std::string listen_addr,
             const HostIdentity &identity, KnownPeersStore &known_peers,
             AuditLog &audit_log, std::function<std::string()> local_label_fn,
             std::function<uint64_t()> now_ms_fn,
             std::function<uint64_t()> wall_now_ms_fn,
             MeshServerStores stores = {});
  ~MeshServer();

  MeshServer(const MeshServer &) = delete;
  MeshServer &operator=(const MeshServer &) = delete;

  const std::string &listen_address() const;
  bool owns_fd(int fd) const;
  void handle_fd(int fd, uint32_t events);
  void tick(uint64_t now_ms);
  int next_timeout_ms(uint64_t now_ms) const;
};

} // namespace side2
