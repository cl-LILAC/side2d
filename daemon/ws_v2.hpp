#pragma once
#include "daemon/audit.hpp"
#include "daemon/auth.hpp"
#include "daemon/crypto.hpp"
#include "daemon/mesh_config.hpp"
#include "daemon/ops.hpp"
#include "daemon/reboot_recovery.hpp"
#include "daemon/release.hpp"
#include "daemon/terminal_timestamps.hpp"
#include "shared/io.hpp"
#include "shared/protocol.hpp"
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <stop_token>
#include <string>
#include <utility>
#include <vector>

namespace side2 {

class AgentApi;

struct WsV2TerminalInfo {
  TerminalSummary summary;
  int64_t created_at_ms{0};
  int64_t last_activity_ms{0};
  bool attention{};
  bool unread{};
  AgentStatusUpdate agent;
};

struct WsV2ResumeResult {
  bool resync_required{};
  uint64_t epoch{};
  uint64_t cursor{};
  std::vector<std::pair<uint64_t, Message>> events;
};

constexpr uint64_t kWsV2TranscriptCookie = (1ULL << 62);
constexpr uint64_t kWsV2FleetCookieBase = (1ULL << 61);

struct WsV2TlsOptions {
  std::string listen_addr;
  std::string cert_path;
  std::string key_path;
  bool allow_cleartext{};
};

struct WsV2Host {
  using PeerSendFn = std::function<void(std::shared_ptr<const Bytes>)>;
  using PeerCloseFn = std::function<void(std::string reason)>;

  std::function<std::string()> peer_id;
  std::function<DaemonId()> daemon_id;
  std::function<std::string()> boot_id;
  std::function<uint64_t()> epoch;
  std::function<uint64_t()> current_cursor;
  std::function<const WorkspaceState &()> workspace;
  std::function<std::vector<WsV2TerminalInfo>()> list_terminals;
  std::function<FleetPeersListing()> list_fleet_peers;
  std::function<SessionId(uint64_t, uint64_t)> prompt_session;
  std::function<bool(const std::string &)> is_local_host;
  std::function<void(const CallerContext &, Message,
                     std::function<void(Message)>)>
      dispatch_local;
  std::function<void(const std::string &host, const CallerContext &, Message,
                     std::function<void(Message)>)>
      dispatch_fleet;
  std::function<bool(uint64_t peer_cookie, const std::string &peer_id,
                     PeerSendFn send_fn, PeerCloseFn close_fn)>
      bind_peer_client;
  std::function<void(uint64_t peer_cookie)> unbind_peer_client;
  std::function<void(uint64_t peer_cookie, Packet &&pkt)> forward_peer_packet;
  std::function<TerminalFrame(SessionId, Generation)> snapshot_terminal;
  std::function<std::optional<TerminalSummary>(SessionId)> terminal_summary;
  std::function<std::optional<TerminalTimestamps>(SessionId)>
      terminal_timestamps;
  std::function<bool(SessionId)> ensure_session_recovered;
  std::function<RebootRecoveryStatus(std::optional<SessionId>, bool dry_run)>
      recover_sessions;
  std::function<WsV2ResumeResult(uint64_t req_epoch, uint64_t req_cursor)>
      resume_ring;
  std::function<std::stop_source(SessionId, const std::string &harness,
                                 std::function<void(Message)>)>
      find_transcript;
  std::function<TranscriptUpdate(uint64_t cookie, const std::string &path,
                                 uint64_t offset, uint32_t max_bytes)>
      watch_transcript;
  std::function<void(uint64_t cookie, const std::string &path)>
      unwatch_transcript;
  std::function<uint64_t()> now_ms;
  std::function<uint64_t()> wall_now_ms;
  AgentApi *agents{};
  AuthStore *auth_store{nullptr};
  AuditLog *audit_log{nullptr};
  const HostIdentity *host_identity{nullptr};
  KnownPeersStore *known_peers{nullptr};
  ReleaseTrustStore *release_trust{nullptr};
  ReleaseCache *release_cache{nullptr};
  MeshConfigStore *mesh_config{nullptr};
  std::vector<std::string> unavailable;
  std::string state_dir;
  std::string ipc_socket_path;
  std::string release_root;
  std::string auto_update_mode{"stage"};
  std::string update_channel{"stable"};
  std::string trusted_release_keys_path;
  std::string current_exe_sha256;
  std::function<std::string()> mesh_listen_addr;
  std::function<void(const std::string &token_id)> on_token_revoked;
  std::string tcp_listen_addr;
  bool tcp_tls{false};
  WsV2TlsOptions tls;
  uint64_t idle_ping_ms{120000};
};

class WsV2Server {
  struct Impl;
  std::unique_ptr<Impl> impl;

public:
  WsV2Server(int epoll_fd, std::string socket_path, WsV2Host host);
  ~WsV2Server();

  WsV2Server(const WsV2Server &) = delete;
  WsV2Server &operator=(const WsV2Server &) = delete;

  const std::string &socket_path() const;
  const std::string &tcp_listen_address() const;
  bool owns_fd(int fd) const;
  void handle_fd(int fd, uint32_t events);
  void tick(uint64_t now_ms);
  int next_timeout_ms(uint64_t now_ms) const;

  void revoke_token(std::string_view token_id);
  void on_event(uint64_t seq, const Message &msg);
  void on_fleet_update(const FleetPeerInfo &peer);
  void on_terminal_frame(SessionId sid);
  void on_terminal_activity(SessionId sid, TerminalTimestamps ts);
  void on_terminal_removed(SessionId sid);
  void on_transcript_update(const TranscriptUpdate &upd);
};

// Encode a TerminalFrame into the side2.v2 "S2F2" binary frame payload.
Bytes encode_s2f2_frame(const TerminalFrame &frame);

} // namespace side2
