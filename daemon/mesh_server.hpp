#pragma once

#include "daemon/audit.hpp"
#include "daemon/crypto.hpp"
#include <cstdint>
#include <functional>
#include <memory>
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

// Connect to inviter's --mesh-listen over pinned mTLS 1.3 (verifying
// expected_fingerprint BEFORE transmitting invite_id or secret).
MeshJoinReply mesh_client_join(const HostIdentity &identity,
                               const std::string &addr,
                               const std::string &expected_fingerprint,
                               const std::string &invite_id,
                               const std::string &secret,
                               const std::string &joiner_label,
                               const std::vector<std::string> &joiner_endpoints,
                               int timeout_ms = 5000);

// Connect to a pinned peer's --mesh-listen over mTLS 1.3 and execute mesh.ping.
MeshPingReply mesh_client_ping(const HostIdentity &identity,
                               const std::string &addr,
                               const std::string &expected_fingerprint,
                               int timeout_ms = 5000);

// Epoll-driven mTLS 1.3 mesh listener (--mesh-listen <addr:port>).
class MeshServer {
  struct Impl;
  std::unique_ptr<Impl> impl;

public:
  MeshServer(int epoll_fd, std::string listen_addr,
             const HostIdentity &identity, KnownPeersStore &known_peers,
             AuditLog &audit_log, std::function<std::string()> local_label_fn,
             std::function<uint64_t()> now_ms_fn,
             std::function<uint64_t()> wall_now_ms_fn);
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
