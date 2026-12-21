#pragma once
#include "shared/io.hpp"
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <sys/types.h>
#include <vector>

namespace side2 {

class FleetMesh {
  struct Impl;
  std::unique_ptr<Impl> impl;

public:
  using LocalSendFn = std::function<void(std::shared_ptr<const Bytes>)>;
  using LocalCloseFn = std::function<void(std::string reason)>;
  using RpcReplyFn = std::function<void(Message)>;

  explicit FleetMesh(int epoll_fd, std::string local_host_label = {},
                     DaemonId local_daemon_id = {});
  ~FleetMesh();

  FleetMesh(const FleetMesh &) = delete;
  FleetMesh &operator=(const FleetMesh &) = delete;

  static std::string classify_transport(const std::string &target);

  std::string local_label() const;
  bool is_local_host(const std::string &host) const;
  std::string call_peer(const std::string &host, Message msg, RpcReplyFn reply,
                        uint64_t timeout_ms = 15000);

  bool owns_fd(int fd) const;
  void handle_fd(int fd, uint32_t events);
  void reaped(pid_t pid);

  void load_default_config();
  void upsert_peer(const FleetPeerSpec &spec);
  void remove_peer(const std::string &id);
  void reconnect_peer(const std::string &id);
  FleetPeersListing list_peers() const;

  int next_timeout_ms(uint64_t now_ms) const;
  void tick(uint64_t now_ms);
  std::vector<FleetPeerInfo> take_dirty_peers();

  bool bind_client(uint64_t client_cookie, const std::string &peer_id,
                   LocalSendFn send_fn, LocalCloseFn close_fn);
  void unbind_client(uint64_t client_cookie);
  void forward_from_client(uint64_t client_cookie, Packet &&pkt);
};

} // namespace side2
