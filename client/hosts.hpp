#pragma once
#include "client/workspace.hpp"
#include <map>
#include <memory>
#include <string>
#include <variant>
#include <vector>

namespace side2::ui {

std::string system_hostname();

// "tailscale" for 100.64.0.0/10, fd7a:115c:a1e0::/48, *.ts.net and short
// (MagicDNS-style) host names; "lan" for RFC 1918 / link-local addresses and
// *.lan / *.local / *.home.arpa names; "custom" for anything else. A leading
// user@ is ignored.
std::string classify_transport(const std::string &target);

struct HostSpec {
  std::string id;
  std::string label;
  std::string ssh;
  // Tried in order after `ssh` fails within one connect attempt (e.g. the
  // host's Tailscale name when the LAN address is unreachable off-site).
  std::vector<std::string> ssh_fallbacks;
  std::vector<std::string> cmd; // optional direct bridge command (e.g. testing)
  bool auto_connect = true;
};

enum class HostStatus { Connected, Connecting, Reconnecting, Disconnected };

struct HostInfo {
  std::string id;
  std::string label;
  std::string ssh;
  std::string error;
  HostStatus status{HostStatus::Disconnected};
  bool active{};
  size_t spaces{};
  std::vector<std::string> ssh_fallbacks;
  std::string active_target; // the ssh target of the live connection
  std::string transport;     // classify_transport(active_target), or "local"
  uint32_t rtt_ms{};
};

class HostManager {
  struct Remote {
    HostSpec spec;
    Fd stderr_fd;
    HostStatus status{HostStatus::Disconnected};
    std::string error;
    std::unique_ptr<Workspace> ws;
    int backoff_ms{1000};
    uint64_t next_retry_ns{};
    std::mutex pending_mu;
    bool attempt_done{};
    std::unique_ptr<Workspace> pending_ws;
    std::string pending_error;
    std::string pending_target;
    std::string pending_transport;
    uint32_t pending_rtt_ms{};
    Fd pending_stderr;
    std::string active_target, transport;
    uint32_t rtt_ms{};
    // Destroy first: the connector publishes into the fields above.
    std::jthread connector;
    void cancel();
  };

  Workspace &local_ws;
  std::function<void()> wake_ui;
  std::function<void(Workspace &)> on_active_changed;
  std::string current_id{"local"};
  std::string local_label;
  std::vector<std::unique_ptr<Remote>> remotes;

  // Dropping a workspace may join a reader and wait for the bridge process.
  // The reaper owns everything it destroys and is joined before its queue.
  using Retired = std::variant<std::unique_ptr<Remote>, std::unique_ptr<Workspace>,
                               std::jthread>;
  std::mutex retire_mu;
  std::condition_variable_any retire_ready;
  std::deque<Retired> retired;
  std::jthread reaper;
  void retire(Retired item);
  void reap(std::stop_token stop);

  std::mutex fleet_mu;
  std::map<std::string, FleetPeerInfo> fleet_peers;
  std::jthread fleet_watcher;
  void watch_fleet(std::stop_token stop);
  bool use_fleet_mesh(const HostSpec &spec) const;

  Remote *find(const std::string &id);
  void start_connect(Remote &r);
  static int next_backoff(int current_ms);

public:
  HostManager(Workspace &local, std::function<void()> wake,
              std::function<void(Workspace &)> on_switch);
  ~HostManager();

  void add(HostSpec spec);
  void remove(const std::string &id);
  bool select(const std::string &id);
  void reconnect(const std::string &id);
  void notify_disconnect(const std::string &id, const std::string &reason);
  int tick(); // drains connected remotes & manages nonblocking reconnects

  Workspace &active();
  Workspace *workspace_for(const std::string &id);
  const std::string &active_id() const { return current_id; }
  void set_local_label(std::string label);
  std::string active_label() const;
  std::vector<HostInfo> list() const;
};

} // namespace side2::ui
