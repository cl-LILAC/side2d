#include "client/hosts.hpp"
#include <SDL3/SDL.h>
#include <algorithm>
#include <arpa/inet.h>
#include <cctype>
#include <chrono>
#include <csignal>
#include <fcntl.h>
#include <limits.h>
#include <poll.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <unistd.h>

namespace side2::ui {
namespace {
std::pair<Fd, pid_t> spawn_bridge(const HostSpec &spec, const std::string &target,
                                  int connect_timeout_s, Fd &errors) {
  std::vector<std::string> argv;
  if (!spec.cmd.empty()) {
    argv = spec.cmd;
  } else {
    if (target.empty())
      throw std::runtime_error("missing ssh target");
    argv = {
        "ssh",
        "-o",
        "BatchMode=yes",
        "-o",
        "ConnectTimeout=" + std::to_string(connect_timeout_s),
        "-o",
        "ServerAliveInterval=10",
        "-o",
        "ServerAliveCountMax=3",
        "--",
        target,
        "sh -lc 'if command -v side2d >/dev/null 2>&1; then exec side2d "
        "connect; else exec side2ctl connect; fi'"};
  }
  int pipe_fds[2];
  sys_check(pipe2(pipe_fds, O_NONBLOCK | O_CLOEXEC) == 0, "ssh stderr pipe");
  errors = Fd(pipe_fds[0]);
  Fd error_writer(pipe_fds[1]);
  int sv[2]{-1, -1};
  if (socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, sv) != 0)
    throw std::runtime_error("socketpair failed");
  std::vector<char *> cargv;
  for (auto &arg : argv)
    cargv.push_back(arg.data());
  cargv.push_back(nullptr);
  pid_t pid = fork();
  if (pid < 0) {
    close(sv[0]);
    close(sv[1]);
    throw std::runtime_error("fork bridge failed");
  }
  if (pid == 0) {
    close(sv[0]);
    dup2(sv[1], STDIN_FILENO);
    dup2(sv[1], STDOUT_FILENO);
    close(sv[1]);
    dup2(error_writer.fd, STDERR_FILENO);
    execvp(cargv[0], cargv.data());
    constexpr char message[] = "could not execute bridge";
    (void)!write(STDERR_FILENO, message, sizeof(message) - 1);
    _exit(127);
  }
  close(sv[1]);
  return {Fd(sv[0]), pid};
}
// Nonblocking on both ends so a verbose ssh process can never stall a handshake.
std::string read_errors(const Fd &fd) {
  char buf[4096];
  ssize_t n;
  do {
    n = read(fd.fd, buf, sizeof buf);
  } while (n < 0 && errno == EINTR);
  if (n <= 0)
    return {};
  std::string text(buf, size_t(n));
  text.erase(text.find_last_not_of(" \r\n\t") + 1);
  std::replace(text.begin(), text.end(), '\n', ' ');
  return text;
}
std::string lower(std::string s) {
  for (auto &c : s)
    c = char(std::tolower(static_cast<unsigned char>(c)));
  return s;
}

bool ends_with(const std::string &s, const std::string &suffix) {
  return s.size() >= suffix.size() &&
         s.compare(s.size() - suffix.size(), suffix.size(), suffix) == 0;
}
} // namespace

std::string classify_transport(const std::string &target) {
  std::string host = lower(target);
  if (auto at = host.rfind('@'); at != host.npos)
    host = host.substr(at + 1);
  if (!host.empty() && host.front() == '[') { // [v6] or [v6]:port
    auto close = host.find(']');
    host = host.substr(1, close == host.npos ? host.npos : close - 1);
  }
  if (host.empty())
    return "custom";
  in_addr v4{};
  if (inet_pton(AF_INET, host.c_str(), &v4) == 1) {
    uint32_t ip = ntohl(v4.s_addr);
    if ((ip & 0xFFC00000u) == 0x64400000u) // 100.64.0.0/10 (Tailscale CGNAT)
      return "tailscale";
    if ((ip >> 24) == 10 || (ip >> 16) == 0xC0A8 || // 10/8, 192.168/16
        (ip & 0xFFF00000u) == 0xAC100000u ||          // 172.16/12
        (ip >> 16) == 0xA9FE)                         // 169.254/16
      return "lan";
    return "custom";
  }
  in6_addr v6{};
  if (inet_pton(AF_INET6, host.c_str(), &v6) == 1) {
    const uint8_t ts[6] = {0xfd, 0x7a, 0x11, 0x5c, 0xa1, 0xe0}; // fd7a:115c:a1e0::/48
    if (std::equal(ts, ts + 6, v6.s6_addr))
      return "tailscale";
    if ((v6.s6_addr[0] & 0xfe) == 0xfc || // ULA fc00::/7
        (v6.s6_addr[0] == 0xfe && (v6.s6_addr[1] & 0xc0) == 0x80)) // fe80::/10
      return "lan";
    return "custom";
  }
  if (auto colon = host.find(':'); colon != host.npos)
    host = host.substr(0, colon);
  if (ends_with(host, ".ts.net") || ends_with(host, ".ts.net."))
    return "tailscale";
  if (ends_with(host, ".lan") || ends_with(host, ".local") ||
      ends_with(host, ".home.arpa") || ends_with(host, ".localdomain"))
    return "lan";
  if (host == "localhost")
    return "custom";
  if (host.find('.') == host.npos) // short name: MagicDNS on a tailnet
    return "tailscale";
  return "custom";
}

void HostManager::Remote::cancel() {
  connector.request_stop();
  if (ws)
    ws->interrupt();
  std::lock_guard lock(pending_mu);
  if (pending_ws)
    pending_ws->interrupt();
}

void HostManager::retire(Retired item) {
  {
    std::lock_guard lock(retire_mu);
    retired.push_back(std::move(item));
  }
  retire_ready.notify_one();
}

void HostManager::reap(std::stop_token stop) {
  for (;;) {
    std::unique_lock lock(retire_mu);
    retire_ready.wait(lock, stop, [&] { return !retired.empty(); });
    if (retired.empty())
      return;
    auto item = std::move(retired.front());
    retired.pop_front();
    lock.unlock(); // Destruction and joins must never hold the queue lock.
  }
}

std::string system_hostname() {
  char name[HOST_NAME_MAX + 1]{};
  if (gethostname(name, sizeof(name)) != 0)
    return {};
  std::string result(name);
  result.erase(result.find_last_not_of(" \t\r\n\f\v") + 1);
  return result;
}

void HostManager::set_local_label(std::string label) {
  if (label.empty())
    label = system_hostname();
  local_label = label.empty() ? "Local" : std::move(label);
}

HostManager::HostManager(Workspace &local, std::function<void()> wake,
                         std::function<void(Workspace &)> on_switch)
    : local_ws(local), wake_ui(std::move(wake)),
      on_active_changed(std::move(on_switch)),
      reaper([this](std::stop_token stop) { reap(stop); }) {
  set_local_label({});
  if ((local_ws.server_capabilities & WireCapFleetMesh) != 0 &&
      !local_ws.local_socket_path.empty()) {
    fleet_watcher =
        std::jthread([this](std::stop_token stop) { watch_fleet(stop); });
  }
}

HostManager::~HostManager() {
  fleet_watcher.request_stop();
  if (fleet_watcher.joinable())
    fleet_watcher.join();
  for (auto &r : remotes) {
    r->cancel();
    retire(std::move(r));
  }
  // Drain and join while the wake callback and local workspace are still live.
  reaper.request_stop();
  reaper.join();
}

bool HostManager::use_fleet_mesh(const HostSpec &spec) const {
  return (local_ws.server_capabilities & WireCapFleetMesh) != 0 &&
         !local_ws.local_socket_path.empty() && spec.cmd.empty();
}

void HostManager::watch_fleet(std::stop_token stop) {
  const std::string sock_path = local_ws.local_socket_path;
  auto wake = wake_ui;
  auto sleep_cancel = [&](int total_ms) {
    for (int elapsed = 0; elapsed < total_ms && !stop.stop_requested();
         elapsed += 100) {
      std::this_thread::sleep_for(std::chrono::milliseconds(100));
    }
  };

  while (!stop.stop_requested()) {
    try {
      Fd sock = connect_local(sock_path);
      std::stop_callback stop_cb(
          stop, [fd = sock.fd] { shutdown(fd, SHUT_RDWR); });
      uint64_t seq = 0;
      auto send_req = [&](Message m) {
        uint64_t id = ++seq;
        send_packet(sock.fd, {{id}, std::move(m)});
        return id;
      };
      auto apply_peer = [&](const FleetPeerInfo &p) {
        {
          std::lock_guard lock(fleet_mu);
          fleet_peers[p.id] = p;
        }
        if (wake)
          wake();
      };
      auto apply_listing = [&](const FleetPeersListing &listing) {
        {
          std::lock_guard lock(fleet_mu);
          fleet_peers.clear();
          for (const auto &p : listing.peers)
            fleet_peers[p.id] = p;
        }
        if (wake)
          wake();
      };

      uint64_t hello_id =
          send_req(Hello{wire_v5_server_revision, "side2-fleet-watch"});
      for (;;) {
        auto pkt = receive_packet(sock.fd);
        if (pkt.request_id.value == hello_id) {
          if (std::holds_alternative<ErrorResponse>(pkt.message))
            return; // daemon does not support v5
          break;
        }
      }

      send_req(FleetPeersList{});
      while (!stop.stop_requested()) {
        pollfd pfd{sock.fd, POLLIN, 0};
        int rc = poll(&pfd, 1, 5000);
        if (stop.stop_requested())
          return;
        if (rc < 0) {
          if (errno == EINTR)
            continue;
          break;
        }
        if (rc == 0) {
          send_req(FleetPeersList{});
          continue;
        }
        if (pfd.revents & (POLLERR | POLLHUP | POLLNVAL))
          break;
        if (pfd.revents & POLLIN) {
          auto pkt = receive_packet(sock.fd);
          if (auto *u = std::get_if<FleetPeerUpdated>(&pkt.message)) {
            apply_peer(u->peer);
          } else if (auto *l = std::get_if<FleetPeersListing>(&pkt.message)) {
            apply_listing(*l);
          }
        }
      }
    } catch (...) {
      if (stop.stop_requested())
        return;
      sleep_cancel(1000);
    }
  }
}

HostManager::Remote *HostManager::find(const std::string &id) {
  for (auto &r : remotes)
    if (r->spec.id == id)
      return r.get();
  return nullptr;
}

int HostManager::next_backoff(int ms) {
  if (ms < 2000)
    return 2000;
  if (ms < 5000)
    return 5000;
  return 15000;
}

void HostManager::start_connect(Remote &r) {
  if (r.connector.joinable())
    return;
  r.status = r.error.empty() ? HostStatus::Connecting : HostStatus::Reconnecting;
  r.next_retry_ns = 0;
  {
    std::lock_guard lock(r.pending_mu);
    r.attempt_done = false;
    r.pending_ws.reset();
    r.pending_error.clear();
    r.pending_target.clear();
    r.pending_transport.clear();
    r.pending_rtt_ms = 0;
  }
  HostSpec spec = r.spec;
  bool fleet = use_fleet_mesh(spec);
  std::string sock_path = fleet ? local_ws.local_socket_path : std::string{};
  auto wake = wake_ui;

  if (fleet) {
    r.connector = std::jthread([&r, spec = std::move(spec),
                                sock_path = std::move(sock_path),
                                wake = std::move(wake)](std::stop_token stop) {
      std::unique_ptr<Workspace> created;
      std::string err, used, used_transport;
      uint32_t used_rtt = 0;
      std::string last_peer_err;
      try {
        bool ready_to_bind = false;
        {
          Fd probe = connect_local(sock_path);
          std::stop_callback stop_probe(
              stop, [fd = probe.fd] { shutdown(fd, SHUT_RDWR); });
          uint64_t seq = 0;
          auto call_probe = [&](Message m) -> Message {
            uint64_t id = ++seq;
            send_packet(probe.fd, {{id}, std::move(m)});
            for (;;) {
              auto pkt = receive_packet(probe.fd);
              if (pkt.request_id.value != id)
                continue;
              if (auto *e = std::get_if<ErrorResponse>(&pkt.message))
                throw Problem(e->code, e->message);
              return std::move(pkt.message);
            }
          };
          std::get<Welcome>(
              call_probe(Hello{wire_v5_server_revision, "side2-fleet-connect"}));

          bool upserted = false;
          bool reconnected = false;
          auto deadline =
              std::chrono::steady_clock::now() + std::chrono::seconds(12);
          while (!stop.stop_requested() &&
                 std::chrono::steady_clock::now() < deadline) {
            auto listing =
                std::get<FleetPeersListing>(call_probe(FleetPeersList{}));
            const FleetPeerInfo *found = nullptr;
            for (const auto &p : listing.peers) {
              if (p.id == spec.id) {
                found = &p;
                break;
              }
            }
            if (!found) {
              if (!upserted) {
                upserted = true;
                FleetPeerSpec fspec{spec.id, spec.label, spec.ssh,
                                    spec.ssh_fallbacks, {}, true};
                call_probe(FleetPeerUpsert{std::move(fspec)});
                continue;
              }
              err = "fleet peer not registered";
              break;
            }
            if (!found->error.empty())
              last_peer_err = found->error;
            if (found->state == FleetPeerState::Connected) {
              used = found->active_target;
              used_transport = found->transport;
              used_rtt = found->rtt_ms;
              ready_to_bind = true;
              break;
            }
            if (found->state == FleetPeerState::Reconnecting &&
                !found->error.empty()) {
              err = found->error;
              break;
            }
            if (found->state == FleetPeerState::Disconnected) {
              if (!found->error.empty()) {
                err = found->error;
                break;
              }
              if (!reconnected) {
                reconnected = true;
                call_probe(FleetPeerReconnect{spec.id});
                continue;
              }
              err = "peer disconnected";
              break;
            }

            pollfd pfd{probe.fd, POLLIN, 0};
            int rc = poll(&pfd, 1, 200);
            if (rc > 0 && (pfd.revents & POLLIN)) {
              // Drain push(es) so the next loop immediately sees the update.
              auto pkt = receive_packet(probe.fd);
              (void)pkt;
            } else if (rc > 0 && (pfd.revents & (POLLERR | POLLHUP))) {
              err = "local daemon connection closed";
              break;
            }
          }
        }
        if (ready_to_bind && !stop.stop_requested()) {
          auto ws =
              Workspace::connect_fleet_peer(sock_path, spec.id, wake, stop);
          std::stop_callback cancel(
              stop, [ptr = ws.get()] { ptr->interrupt(); });
          ws->prompts =
              std::get<PromptListing>(ws->request(PromptsRead{})).prompts;
          created = std::move(ws);
        }
        if (!created && err.empty())
          err = last_peer_err.empty() ? "timed out waiting for fleet peer"
                                      : last_peer_err;
      } catch (const std::exception &e) {
        if (!stop.stop_requested())
          err = e.what();
      }
      if (created)
        err.clear();
      {
        std::lock_guard lock(r.pending_mu);
        if (stop.stop_requested())
          return;
        r.pending_ws = std::move(created);
        r.pending_error = std::move(err);
        r.pending_target = std::move(used);
        r.pending_transport = std::move(used_transport);
        r.pending_rtt_ms = used_rtt;
        r.attempt_done = true;
      }
      if (wake)
        wake();
    });
    return;
  }

  // One attempt tries the primary and then every fallback before backing
  // off, so a laptop off the home LAN reaches the host over Tailscale within
  // seconds, and returns to the LAN path on the next reconnect once home.
  std::vector<std::string> targets;
  auto add_target = [&](const std::string &t) {
    if (!t.empty() && std::find(targets.begin(), targets.end(), t) == targets.end())
      targets.push_back(t);
  };
  if (spec.cmd.empty()) {
    add_target(spec.ssh);
    for (const auto &t : spec.ssh_fallbacks)
      add_target(t);
    if (targets.empty())
      targets.push_back({}); // spawn_bridge reports "missing ssh target"
  } else {
    targets.push_back({}); // direct bridge command
  }
  r.connector = std::jthread([&r, spec = std::move(spec), targets = std::move(targets),
                              wake = std::move(wake)](std::stop_token stop) {
    std::unique_ptr<Workspace> created;
    std::string err, used;
    Fd errors;
    for (size_t i = 0; i < targets.size() && !created; ++i) {
      if (stop.stop_requested())
        return;
      const auto &target = targets[i];
      // Shorter TCP timeout while other targets remain to be tried.
      int timeout = i + 1 < targets.size() ? 3 : 5;
      Fd attempt_errors;
      try {
        auto [fd, pid] = spawn_bridge(spec, target, timeout, attempt_errors);
        auto ws = std::make_unique<Workspace>(std::move(fd), wake, pid, stop);
        std::stop_callback cancel(stop, [ptr = ws.get()] { ptr->interrupt(); });
        ws->prompts = std::get<PromptListing>(ws->request(PromptsRead{})).prompts;
        created = std::move(ws);
        used = target;
        errors = std::move(attempt_errors);
      } catch (const std::exception &e) {
        auto text = read_errors(attempt_errors);
        if (text.empty())
          text = e.what();
        if (!err.empty())
          err += "; ";
        err += targets.size() > 1 ? target + ": " + text : text;
      }
    }
    if (created)
      err.clear();
    {
      std::lock_guard lock(r.pending_mu);
      if (stop.stop_requested())
        return;
      r.pending_ws = std::move(created);
      r.pending_error = std::move(err);
      r.pending_target = std::move(used);
      r.pending_stderr = std::move(errors);
      r.attempt_done = true;
    }
    if (wake)
      wake();
  });
}

void HostManager::add(HostSpec spec) {
  if (spec.id.empty() || spec.id == "local")
    return;
  if (spec.label.empty())
    spec.label = spec.id;
  auto mirror_upsert = [&](const HostSpec &s) {
    if (!use_fleet_mesh(s))
      return;
    try {
      FleetPeerSpec fspec{s.id, s.label, s.ssh, s.ssh_fallbacks, {},
                          s.auto_connect};
      local_ws.request(FleetPeerUpsert{std::move(fspec)});
    } catch (...) {
    }
  };
  if (auto *existing = find(spec.id)) {
    if (existing->spec.ssh != spec.ssh || existing->spec.cmd != spec.cmd) {
      remove(spec.id);
      add(std::move(spec));
      return;
    }
    existing->spec = std::move(spec);
    mirror_upsert(existing->spec);
    if (existing->spec.auto_connect && existing->status == HostStatus::Disconnected)
      start_connect(*existing);
    return;
  }
  auto r = std::make_unique<Remote>();
  r->spec = std::move(spec);
  auto *ptr = r.get();
  remotes.push_back(std::move(r));
  mirror_upsert(ptr->spec);
  if (ptr->spec.auto_connect)
    start_connect(*ptr);
}

void HostManager::remove(const std::string &id) {
  if (id == "local")
    return;
  auto it = std::find_if(remotes.begin(), remotes.end(),
                         [&](const auto &r) { return r->spec.id == id; });
  if (it == remotes.end())
    return;
  auto removed = std::move(*it);
  remotes.erase(it);
  if (use_fleet_mesh(removed->spec)) {
    try {
      local_ws.request(FleetPeerRemove{id});
    } catch (...) {
    }
  }
  removed->cancel();
  if (current_id == id) {
    current_id = "local";
    if (on_active_changed)
      on_active_changed(local_ws);
  }
  retire(std::move(removed));
}

bool HostManager::select(const std::string &id) {
  if (id == "local") {
    if (current_id != "local") {
      current_id = "local";
      if (on_active_changed)
        on_active_changed(local_ws);
    }
    return true;
  }
  auto *r = find(id);
  if (!r)
    return false;
  if (r->status != HostStatus::Connected || !r->ws) {
    reconnect(id);
    return false;
  }
  if (current_id != id) {
    current_id = id;
    if (on_active_changed)
      on_active_changed(*r->ws);
  }
  return true;
}

void HostManager::reconnect(const std::string &id) {
  auto *r = find(id);
  if (!r)
    return;
  if (r->status == HostStatus::Connected && r->ws) {
    if (r->ws->healthy())
      return;
    // A manual retry can beat tick() to a dead connection. Switch the UI off
    // the old workspace before the connector can replace it.
    notify_disconnect(id, r->ws->error_text());
  }
  if (use_fleet_mesh(r->spec)) {
    try {
      local_ws.request(FleetPeerReconnect{id});
    } catch (...) {
    }
  }
  r->backoff_ms = 1000;
  r->next_retry_ns = 0;
  if (!r->connector.joinable())
    start_connect(*r);
}

void HostManager::notify_disconnect(const std::string &id,
                                    const std::string &reason) {
  auto *r = find(id);
  if (!r || r->status != HostStatus::Connected)
    return;
  uint64_t now = SDL_GetTicksNS();
  r->error = reason;
  r->ws->interrupt();
  auto old = std::move(r->ws);
  r->stderr_fd = Fd{};
  r->rtt_ms = 0;
  r->status = HostStatus::Reconnecting;
  r->backoff_ms = 1000;
  r->next_retry_ns = now + uint64_t(r->backoff_ms) * 1000000ull;
  r->backoff_ms = next_backoff(r->backoff_ms);
  if (current_id == r->spec.id) {
    current_id = "local";
    local_ws.notice = "Host " + r->spec.label + " disconnected — reconnecting";
    if (on_active_changed)
      on_active_changed(local_ws);
  }
  retire(std::move(old));
}

int HostManager::tick() {
  uint64_t now = SDL_GetTicksNS();
  int next_ms = -1;
  auto fold = [&](int ms) {
    next_ms = next_ms < 0 ? ms : std::min(next_ms, ms);
  };

  for (auto &up : remotes) {
    auto &r = *up;
    // 1. Collect finished background connect attempts
    bool done = false;
    {
      std::lock_guard lock(r.pending_mu);
      done = r.attempt_done;
    }
    if (done) {
      retire(std::move(r.connector));
      std::unique_ptr<Workspace> ws;
      std::string err, target, transport;
      uint32_t rtt_ms = 0;
      Fd errors;
      {
        std::lock_guard lock(r.pending_mu);
        ws = std::move(r.pending_ws);
        err = std::move(r.pending_error);
        target = std::move(r.pending_target);
        transport = std::move(r.pending_transport);
        rtt_ms = r.pending_rtt_ms;
        errors = std::move(r.pending_stderr);
        r.attempt_done = false;
      }
      if (ws) {
        r.ws = std::move(ws);
        r.stderr_fd = std::move(errors);
        r.active_target = target;
        r.transport = !transport.empty()
                          ? transport
                          : (r.spec.cmd.empty() ? classify_transport(target)
                                                : "custom");
        r.rtt_ms = rtt_ms;
        r.status = HostStatus::Connected;
        r.error.clear();
        r.backoff_ms = 1000;
        r.next_retry_ns = 0;
      } else {
        r.error = err.empty() ? "connection failed" : err;
        r.rtt_ms = 0;
        r.status = HostStatus::Reconnecting;
        r.next_retry_ns = now + uint64_t(r.backoff_ms) * 1000000ull;
        r.backoff_ms = next_backoff(r.backoff_ms);
      }
    }

    // 1b. Refresh RTT / transport / active target from daemon FleetMesh mirror
    if (use_fleet_mesh(r.spec)) {
      std::optional<FleetPeerInfo> snap;
      {
        std::lock_guard lock(fleet_mu);
        if (auto it = fleet_peers.find(r.spec.id); it != fleet_peers.end())
          snap = it->second;
      }
      if (snap) {
        if (r.status == HostStatus::Connected) {
          r.rtt_ms = snap->rtt_ms;
          if (!snap->active_target.empty())
            r.active_target = snap->active_target;
          if (!snap->transport.empty())
            r.transport = snap->transport;
        } else if (r.status == HostStatus::Reconnecting &&
                   !r.connector.joinable() &&
                   snap->state == FleetPeerState::Connected) {
          r.next_retry_ns = now;
        }
      }
    }

    // 2. Drain connected remote workspaces without ever crashing local UI
    if (r.status == HostStatus::Connected && r.ws) {
      try {
        read_errors(r.stderr_fd);
        r.ws->drain();
      } catch (const std::exception &e) {
        notify_disconnect(r.spec.id, e.what());
      }
    }

    // 3. Trigger due exponential-backoff retries
    if (r.status == HostStatus::Reconnecting && !r.connector.joinable() &&
        r.next_retry_ns > 0) {
      if (now >= r.next_retry_ns) {
        start_connect(r);
      } else {
        int ms = int((r.next_retry_ns - now + 999999) / 1000000);
        fold(std::max(1, ms));
      }
    }
  }
  return next_ms;
}

Workspace &HostManager::active() {
  if (current_id != "local") {
    if (auto *r = find(current_id); r && r->ws)
      return *r->ws;
  }
  return local_ws;
}

Workspace *HostManager::workspace_for(const std::string &id) {
  if (id == "local")
    return &local_ws;
  if (auto *r = find(id); r && r->status == HostStatus::Connected && r->ws)
    return r->ws.get();
  return nullptr;
}

std::string HostManager::active_label() const {
  if (current_id == "local")
    return local_label;
  for (const auto &r : remotes)
    if (r->spec.id == current_id)
      return r->spec.label;
  return local_label;
}

std::vector<HostInfo> HostManager::list() const {
  std::vector<HostInfo> out;
  out.push_back({"local", local_label, "", "", HostStatus::Connected,
                 current_id == "local", local_ws.space_state.spaces.size(), {},
                 "", "local", 0});
  for (const auto &r : remotes) {
    bool live = r->status == HostStatus::Connected && r->ws;
    out.push_back({r->spec.id, r->spec.label, r->spec.ssh, r->error, r->status,
                   current_id == r->spec.id,
                   r->ws ? r->ws->space_state.spaces.size() : 0,
                   r->spec.ssh_fallbacks, live ? r->active_target : "",
                   live ? r->transport : "", live ? r->rtt_ms : 0});
  }
  return out;
}

} // namespace side2::ui
