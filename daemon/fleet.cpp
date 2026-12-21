#include "daemon/fleet.hpp"
#include "daemon/image_upload.hpp"
#include "daemon/log.hpp"
#include "shared/fleet_config.hpp"
#include <algorithm>
#include <arpa/inet.h>
#include <cctype>
#include <cerrno>
#include <chrono>
#include <csignal>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <fcntl.h>
#include <filesystem>
#include <fstream>
#include <ifaddrs.h>
#include <limits.h>
#include <map>
#include <optional>
#include <set>
#include <sys/epoll.h>
#include <sys/socket.h>
#include <sys/wait.h>
#include <thread>
#include <unistd.h>
#include <variant>

namespace side2 {
namespace {

constexpr size_t kMaxPeerTxQueue = 16 * 1024 * 1024;
constexpr size_t kMaxStderrBytes = 4096;
constexpr uint64_t kPingIntervalMs = 10000;
constexpr uint64_t kPingTimeoutMs = 20000;
constexpr uint32_t kInitialBackoffMs = 1000;
constexpr uint32_t kMaxBackoffMs = 30000;
constexpr uint64_t kKillGraceMs = 500;

uint64_t steady_now_ms() {
  return uint64_t(std::chrono::duration_cast<std::chrono::milliseconds>(
                      std::chrono::steady_clock::now().time_since_epoch())
                      .count());
}

std::string trim(std::string_view sv) {
  size_t a = 0;
  while (a < sv.size() &&
         std::isspace(static_cast<unsigned char>(sv[a])))
    ++a;
  size_t b = sv.size();
  while (b > a && std::isspace(static_cast<unsigned char>(sv[b - 1])))
    --b;
  return std::string(sv.substr(a, b - a));
}

std::string lower(std::string s) {
  for (auto &c : s)
    c = char(std::tolower(static_cast<unsigned char>(c)));
  return s;
}

bool ends_with(const std::string &s, std::string_view suffix) {
  return s.size() >= suffix.size() &&
         s.compare(s.size() - suffix.size(), suffix.size(), suffix) == 0;
}

std::string system_hostname() {
  char name[HOST_NAME_MAX + 1]{};
  if (gethostname(name, sizeof(name) - 1) != 0)
    return {};
  return trim(name);
}

bool is_ipv4_literal(const std::string &s) {
  in_addr v4{};
  return inet_pton(AF_INET, s.c_str(), &v4) == 1;
}

std::string short_host(std::string_view name) {
  std::string h = lower(trim(name));
  if (h.empty())
    return {};
  if (auto at = h.find('@'); at != h.npos)
    h = h.substr(at + 1);
  if (!h.empty() && h.front() == '[') {
    auto close = h.find(']');
    h = h.substr(1, close == h.npos ? h.npos : close - 1);
  }
  if (auto colon = h.find(':'); colon != h.npos)
    h = h.substr(0, colon);
  if (!is_ipv4_literal(h)) {
    if (auto dot = h.find('.'); dot != h.npos)
      h = h.substr(0, dot);
  }
  return h;
}

std::string ssh_user(const std::string &target) {
  auto t = trim(target);
  auto at = t.find('@');
  if (at == t.npos)
    return {};
  return t.substr(0, at);
}

void set_nonblock(int fd) {
  int flags = fcntl(fd, F_GETFL, 0);
  if (flags >= 0)
    fcntl(fd, F_SETFL, flags | O_NONBLOCK);
}

bool is_self_entry(const FleetConfigEntry &entry,
                   const std::vector<std::string> &self_names) {
  if (self_names.empty())
    return false;
  for (const std::string &raw : {entry.id, entry.hostname,
                                 entry.expected_hostname, entry.label,
                                 entry.ssh}) {
    auto s = short_host(raw);
    if (s.empty())
      continue;
    for (const auto &me : self_names)
      if (!me.empty() && me != "local" && s == me)
        return true;
  }
  return false;
}

void add_local_ipv4_addrs(std::vector<std::string> &self_names) {
  ifaddrs *ifas = nullptr;
  if (getifaddrs(&ifas) != 0 || !ifas)
    return;
  for (ifaddrs *ifa = ifas; ifa; ifa = ifa->ifa_next) {
    if (!ifa->ifa_addr || ifa->ifa_addr->sa_family != AF_INET)
      continue;
    const auto *sin = reinterpret_cast<const sockaddr_in *>(ifa->ifa_addr);
    char buf[INET_ADDRSTRLEN]{};
    if (!inet_ntop(AF_INET, &sin->sin_addr, buf, sizeof(buf)))
      continue;
    std::string ip(buf);
    if (ip.empty() || ip.rfind("127.", 0) == 0)
      continue;
    if (std::find(self_names.begin(), self_names.end(), ip) == self_names.end())
      self_names.push_back(std::move(ip));
  }
  freeifaddrs(ifas);
}

std::vector<FleetPeerSpec>
parse_fleet_lua(std::string_view src, const std::vector<std::string> &self_names) {
  std::vector<FleetPeerSpec> out;
  for (const auto &entry : parse_fleet_config_entries(src)) {
    if (entry.disabled)
      continue;
    if (entry.id.empty() || entry.id == "local")
      continue;
    if (is_self_entry(entry, self_names))
      continue;

    FleetPeerSpec spec;
    spec.id = entry.id;
    spec.label = entry.label.empty() ? spec.id : entry.label;
    spec.ssh = entry.ssh;
    spec.auto_connect = entry.auto_connect;

    std::string user = ssh_user(spec.ssh);
    auto add_fb = [&](std::string t, bool prepend_user) {
      t = trim(t);
      if (t.empty())
        return;
      if (prepend_user && t.find('@') == t.npos && !user.empty())
        t = user + "@" + t;
      if (t == spec.ssh)
        return;
      if (std::find(spec.ssh_fallbacks.begin(), spec.ssh_fallbacks.end(), t) ==
          spec.ssh_fallbacks.end())
        spec.ssh_fallbacks.push_back(std::move(t));
    };

    for (const auto &fb : entry.ssh_fallbacks)
      add_fb(fb, false);

    if (!entry.no_tailscale_fallback) {
      add_fb(entry.tailscale, true);
      add_fb(entry.tailscale_host, true);
      add_fb(entry.tailscale_ip, true);
      bool has_ts = false;
      for (const auto &fb : spec.ssh_fallbacks) {
        if (FleetMesh::classify_transport(fb) == "tailscale") {
          has_ts = true;
          break;
        }
      }
      if (!has_ts && !spec.ssh.empty() &&
          FleetMesh::classify_transport(spec.ssh) == "lan") {
        std::string primary_host = lower(trim(spec.ssh));
        if (auto at = primary_host.rfind('@'); at != primary_host.npos)
          primary_host = primary_host.substr(at + 1);
        for (const std::string &cand :
             {entry.hostname, entry.expected_hostname, spec.id}) {
          std::string n = lower(trim(cand));
          if (n.empty() || n == "local" || n == "localhost" || n == primary_host)
            continue;
          bool ok = std::isalpha(static_cast<unsigned char>(n.front()));
          for (size_t i = 1; ok && i < n.size(); ++i) {
            unsigned char ch = static_cast<unsigned char>(n[i]);
            ok = std::isalnum(ch) || ch == '-';
          }
          if (ok) {
            add_fb(n, true);
            break;
          }
        }
      }
    }
    // Security: never execute local bridge `cmd` from fleet.lua.
    spec.cmd.clear();
    out.push_back(std::move(spec));
  }
  return out;
}

std::string resolve_fleet_config_path() {
  if (const char *env = getenv("SIDE2_FLEET_FILE"); env && *env)
    return env;
  if (const char *xdg = getenv("XDG_CONFIG_HOME");
      xdg && *xdg && xdg[0] == '/')
    return std::string(xdg) + "/side2/fleet.lua";
  if (const char *home = getenv("HOME"); home && *home)
    return std::string(home) + "/.config/side2/fleet.lua";
  return {};
}

} // namespace

std::string FleetMesh::classify_transport(const std::string &target) {
  std::string host = lower(trim(target));
  if (auto at = host.rfind('@'); at != host.npos)
    host = host.substr(at + 1);
  if (!host.empty() && host.front() == '[') {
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
        (ip & 0xFFF00000u) == 0xAC100000u ||        // 172.16/12
        (ip >> 16) == 0xA9FE)                       // 169.254/16
      return "lan";
    return "custom";
  }
  in6_addr v6{};
  if (inet_pton(AF_INET6, host.c_str(), &v6) == 1) {
    const uint8_t ts[6] = {0xfd, 0x7a, 0x11, 0x5c, 0xa1, 0xe0};
    if (std::equal(ts, ts + 6, v6.s6_addr))
      return "tailscale";
    if ((v6.s6_addr[0] & 0xfe) == 0xfc ||
        (v6.s6_addr[0] == 0xfe && (v6.s6_addr[1] & 0xc0) == 0x80))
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
  if (host.find('.') == host.npos)
    return "tailscale";
  return "custom";
}

std::optional<PromptAnswer>
try_downgrade_prompt_v2_answer(const PromptV2Answer &a) {
  if (a.cancel)
    return PromptAnswer{a.prompt_id, a.prompt_epoch, a.request_id, -1};
  if (a.answers.size() == 1) {
    const auto &qa = a.answers[0];
    if (qa.question_index == 0 && qa.custom_text.empty()) {
      if (qa.selected_indices.size() == 1 && qa.selected_indices[0] >= 0) {
        return PromptAnswer{a.prompt_id, a.prompt_epoch, a.request_id,
                            qa.selected_indices[0]};
      }
      if (qa.selected_indices.empty() && qa.option_index >= 0) {
        return PromptAnswer{a.prompt_id, a.prompt_epoch, a.request_id,
                            qa.option_index};
      }
    }
  }
  return std::nullopt;
}

struct FleetMesh::Impl {
  enum class Phase {
    Idle,
    WaitHelloV5,
    WaitHelloV4,
    WaitHelloV1,
    WaitNegotiate,
    WaitWorkspace,
    WaitAgents,
    WaitPrompts,
    Connected,
  };

  enum class InflightKind {
    Handshake,
    Ping,
    ClientRpc,
    DropReply,
    InternalRpc,
  };

  struct Inflight {
    InflightKind kind{InflightKind::ClientRpc};
    uint64_t client_cookie{};
    RequestId orig_req_id;
    bool is_attach{};
    bool newly_attached{};
    SessionId attach_sid;
    FleetMesh::RpcReplyFn rpc_reply;
    uint64_t deadline_ms{};
    bool upgrade_prompt_reply{};
    std::optional<PromptV2Opened> cached_prompt;
  };

  struct BoundClient {
    uint64_t cookie{};
    std::string peer_id;
    LocalSendFn send_fn;
    LocalCloseFn close_fn;
    bool hello_done{};
    bool config_capable{};
    bool is_mcp_bridge{};
    bool wants_compact_frames{};
    bool wants_event_replay{};
    uint64_t negotiated_caps{WireCapNone};
    std::set<SessionId> attached_sessions;
    std::set<std::string> watched_transcripts;
  };

  struct Peer {
    FleetPeerSpec spec;
    FleetPeerInfo info;
    std::vector<PromptV2Opened> prompts_v2;
    bool dirty{};
    bool want_connect{};

    Phase phase{Phase::Idle};
    Fd sock;
    Fd stderr_fd;
    uint32_t sock_events{};
    pid_t pid{-1};

    Bytes rx_buf;
    std::deque<std::shared_ptr<const Bytes>> tx_queue;
    size_t tx_offset{};
    size_t tx_queued{};
    std::string stderr_buf;

    std::vector<std::string> targets;
    size_t target_index{};
    std::string current_target;
    std::string cycle_error;

    uint32_t backoff_ms{kInitialBackoffMs};
    uint64_t next_retry_ms{};
    uint64_t handshake_deadline_ms{};

    bool ping_supported{};
    bool ping_waiting{};
    uint64_t ping_nonce{};
    uint64_t ping_sent_ms{};
    uint64_t ping_deadline_ms{};
    uint64_t next_ping_ms{};

    uint64_t next_req_id{1};
    std::map<uint64_t, Inflight> inflight;

    Welcome cached_welcome;
    ServerCapabilities server_caps;

    std::set<uint64_t> bound_cookies;
    std::map<SessionId, size_t> attach_refcount;
    std::map<std::string, size_t> transcript_watch_refcount;
  };

  struct FdRef {
    std::string peer_id;
    bool is_stderr{};
  };

  int ep{-1};
  std::string local_host_label;
  DaemonId local_daemon_id{};
  std::map<std::string, Peer> peers;
  std::vector<std::string> peer_order;
  std::map<int, FdRef> fd_map;
  std::map<pid_t, std::string> pid_map;
  std::map<pid_t, uint64_t> dying_pids;
  std::map<uint64_t, BoundClient> bound_clients;

  Impl(int epoll_fd, std::string label, DaemonId daemon_id = {})
      : ep(epoll_fd), local_host_label(std::move(label)),
        local_daemon_id(daemon_id) {}

  ~Impl() { shutdown_all(); }

  void epoll_add(int fd, uint32_t events) {
    if (ep < 0 || fd < 0)
      return;
    epoll_event ev{};
    ev.events = events;
    ev.data.fd = fd;
    epoll_ctl(ep, EPOLL_CTL_ADD, fd, &ev);
  }

  void epoll_mod(int fd, uint32_t events) {
    if (ep < 0 || fd < 0)
      return;
    epoll_event ev{};
    ev.events = events;
    ev.data.fd = fd;
    epoll_ctl(ep, EPOLL_CTL_MOD, fd, &ev);
  }

  void epoll_del(int fd) {
    if (ep < 0 || fd < 0)
      return;
    epoll_ctl(ep, EPOLL_CTL_DEL, fd, nullptr);
  }

  void arm_peer(Peer &p) {
    if (p.sock.fd < 0)
      return;
    uint32_t want = EPOLLIN | EPOLLRDHUP | (!p.tx_queue.empty() ? EPOLLOUT : 0u);
    if (want != p.sock_events) {
      p.sock_events = want;
      epoll_mod(p.sock.fd, want);
    }
  }

  void drain_stderr(Peer &p) {
    if (p.stderr_fd.fd < 0)
      return;
    char buf[1024];
    for (;;) {
      ssize_t n = read(p.stderr_fd.fd, buf, sizeof(buf));
      if (n > 0) {
        if (p.stderr_buf.size() < kMaxStderrBytes) {
          size_t take = std::min(size_t(n), kMaxStderrBytes - p.stderr_buf.size());
          p.stderr_buf.append(buf, take);
        }
        continue;
      }
      if (n < 0 && errno == EINTR)
        continue;
      if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK))
        break;
      // EOF or error on stderr pipe: close stderr fd only (do not drop socket).
      int sfd = p.stderr_fd.fd;
      epoll_del(sfd);
      fd_map.erase(sfd);
      p.stderr_fd = Fd{};
      break;
    }
  }

  std::string formatted_stderr(const Peer &p) const {
    std::string text = trim(p.stderr_buf);
    for (char &c : text)
      if (c == '\n' || c == '\r')
        c = ' ';
    return text;
  }

  void fail_internal_rpcs(Peer &p, const std::string &reason) {
    std::vector<FleetMesh::RpcReplyFn> pending_replies;
    for (auto &[_, entry] : p.inflight) {
      if (entry.kind == InflightKind::InternalRpc && entry.rpc_reply)
        pending_replies.push_back(std::move(entry.rpc_reply));
    }
    p.inflight.clear();
    for (auto &fn : pending_replies)
      fn(ErrorResponse{ErrorCode::Io, reason});
  }

  void detach_process(Peer &p, uint64_t now) {
    if (p.sock.fd >= 0) {
      int sfd = p.sock.fd;
      epoll_del(sfd);
      fd_map.erase(sfd);
      p.sock = Fd{};
      p.sock_events = 0;
    }
    if (p.stderr_fd.fd >= 0) {
      int efd = p.stderr_fd.fd;
      epoll_del(efd);
      fd_map.erase(efd);
      p.stderr_fd = Fd{};
    }
    p.rx_buf.clear();
    p.tx_queue.clear();
    p.tx_offset = 0;
    p.tx_queued = 0;
    fail_internal_rpcs(p, "peer disconnected");
    p.attach_refcount.clear();
    p.ping_waiting = false;
    p.ping_supported = false;
    p.handshake_deadline_ms = 0;

    if (p.pid > 0) {
      pid_t pid = p.pid;
      p.pid = -1;
      pid_map.erase(pid);
      // Try nonblocking reap first in case child already exited.
      pid_t r = waitpid(pid, nullptr, WNOHANG);
      if (r == 0) {
        kill(pid, SIGTERM);
        dying_pids[pid] = now + kKillGraceMs;
      }
    }
  }

  void close_bound_clients(Peer &p, const std::string &reason) {
    if (p.bound_cookies.empty())
      return;
    std::vector<uint64_t> cookies(p.bound_cookies.begin(), p.bound_cookies.end());
    p.bound_cookies.clear();
    p.attach_refcount.clear();
    for (uint64_t cookie : cookies) {
      auto it = bound_clients.find(cookie);
      if (it == bound_clients.end())
        continue;
      auto close_fn = std::move(it->second.close_fn);
      bound_clients.erase(it);
      if (close_fn)
        close_fn(reason);
    }
  }

  void shutdown_all() {
    std::vector<pid_t> pids;
    for (auto &[id, p] : peers) {
      close_bound_clients(p, "fleet shutdown");
      fail_internal_rpcs(p, "fleet shutdown");
      if (p.sock.fd >= 0) {
        epoll_del(p.sock.fd);
        fd_map.erase(p.sock.fd);
        p.sock = Fd{};
      }
      if (p.stderr_fd.fd >= 0) {
        epoll_del(p.stderr_fd.fd);
        fd_map.erase(p.stderr_fd.fd);
        p.stderr_fd = Fd{};
      }
      if (p.pid > 0) {
        pids.push_back(p.pid);
        p.pid = -1;
      }
    }
    for (auto &[pid, _] : dying_pids)
      pids.push_back(pid);
    dying_pids.clear();
    pid_map.clear();

    if (pids.empty())
      return;
    for (pid_t pid : pids)
      kill(pid, SIGTERM);

    auto deadline =
        std::chrono::steady_clock::now() + std::chrono::milliseconds(100);
    std::vector<pid_t> remaining;
    for (pid_t pid : pids) {
      pid_t r = waitpid(pid, nullptr, WNOHANG);
      if (r == 0)
        remaining.push_back(pid);
    }
    while (!remaining.empty() && std::chrono::steady_clock::now() < deadline) {
      std::this_thread::sleep_for(std::chrono::milliseconds(5));
      std::vector<pid_t> still;
      for (pid_t pid : remaining) {
        pid_t r = waitpid(pid, nullptr, WNOHANG);
        if (r == 0)
          still.push_back(pid);
      }
      remaining = std::move(still);
    }
    for (pid_t pid : remaining) {
      kill(pid, SIGKILL);
      while (waitpid(pid, nullptr, 0) < 0 && errno == EINTR) {
      }
    }
  }

  bool queue_upstream(Peer &p, const Packet &pkt) {
    if (p.sock.fd < 0)
      return false;
    auto bytes = std::make_shared<const Bytes>(encode(pkt));
    if (p.tx_queued + bytes->size() > kMaxPeerTxQueue) {
      fail_peer(p, steady_now_ms(), "upstream peer send queue overflow");
      return false;
    }
    p.tx_queued += bytes->size();
    p.tx_queue.push_back(std::move(bytes));
    // Eagerly attempt a non-blocking flush, then arm EPOLLOUT if anything remains.
    flush_peer_tx(p);
    if (p.sock.fd >= 0)
      arm_peer(p);
    return p.sock.fd >= 0;
  }

  RequestId send_internal(Peer &p, Message msg, InflightKind kind) {
    RequestId rid{++p.next_req_id};
    p.inflight[rid.value] = Inflight{kind, 0, {}, false, false, {}};
    if (!queue_upstream(p, Packet{rid, std::move(msg)})) {
      p.inflight.erase(rid.value);
      return {};
    }
    return rid;
  }

  void flush_peer_tx(Peer &p) {
    int cur_fd = p.sock.fd;
    if (cur_fd < 0)
      return;
    size_t budget = 256 * 1024;
    while (budget && p.sock.fd == cur_fd && !p.tx_queue.empty()) {
      const auto &buf = *p.tx_queue.front();
      size_t to_send = std::min(budget, buf.size() - p.tx_offset);
      ssize_t n =
          send(cur_fd, buf.data() + p.tx_offset, to_send, MSG_NOSIGNAL);
      if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR))
        break;
      if (n <= 0) {
        std::string msg =
            n < 0 ? std::string("send failed: ") + strerror(errno)
                  : "upstream closed";
        fail_peer(p, steady_now_ms(), std::move(msg));
        return;
      }
      budget -= size_t(n);
      p.tx_offset += size_t(n);
      p.tx_queued -= size_t(n);
      if (p.tx_offset == buf.size()) {
        p.tx_offset = 0;
        p.tx_queue.pop_front();
      }
    }
  }

  void build_targets(Peer &p) {
    p.targets.clear();
    auto add = [&](const std::string &t) {
      if (!t.empty() &&
          std::find(p.targets.begin(), p.targets.end(), t) == p.targets.end())
        p.targets.push_back(t);
    };
    if (!p.spec.cmd.empty()) {
      p.targets.push_back({});
    } else {
      add(p.spec.ssh);
      for (const auto &fb : p.spec.ssh_fallbacks)
        add(fb);
    }
  }

  void begin_connect_cycle(Peer &p, uint64_t now) {
    detach_process(p, now);
    build_targets(p);
    p.target_index = 0;
    p.cycle_error.clear();
    p.next_retry_ms = 0;
    if (p.targets.empty()) {
      p.info.state = FleetPeerState::Disconnected;
      p.info.error = "missing ssh target";
      p.info.active_target.clear();
      p.info.transport.clear();
      p.info.rtt_ms = 0;
      p.phase = Phase::Idle;
      p.dirty = true;
      return;
    }
    p.info.state = p.info.error.empty() ? FleetPeerState::Connecting
                                        : FleetPeerState::Reconnecting;
    p.dirty = true;
    start_target_attempt(p, now);
  }

  void start_target_attempt(Peer &p, uint64_t now) {
    detach_process(p, now);
    if (p.target_index >= p.targets.size()) {
      schedule_reconnect(p, now,
                         p.cycle_error.empty() ? "connection failed"
                                               : p.cycle_error);
      return;
    }

    p.current_target = p.targets[p.target_index];
    p.stderr_buf.clear();
    int ssh_timeout = (p.target_index + 1 < p.targets.size()) ? 3 : 5;

    std::vector<std::string> argv;
    if (!p.spec.cmd.empty()) {
      argv = p.spec.cmd;
    } else {
      argv = {
          "ssh",
          "-o",
          "BatchMode=yes",
          "-o",
          "ConnectTimeout=" + std::to_string(ssh_timeout),
          "-o",
          "ServerAliveInterval=10",
          "-o",
          "ServerAliveCountMax=3",
          "--",
          p.current_target,
          "sh -lc 'if command -v side2d >/dev/null 2>&1; then exec side2d "
          "connect; else exec side2ctl connect; fi'"};
    }

    int err_pipe[2]{-1, -1};
    if (pipe2(err_pipe, O_NONBLOCK | O_CLOEXEC) != 0) {
      advance_target_failure(p, now,
                             std::string("stderr pipe failed: ") +
                                 strerror(errno));
      return;
    }
    Fd err_read(err_pipe[0]);
    Fd err_write(err_pipe[1]);

    int sv[2]{-1, -1};
    if (socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, sv) != 0) {
      advance_target_failure(p, now,
                             std::string("socketpair failed: ") +
                                 strerror(errno));
      return;
    }

    std::vector<char *> cargv;
    cargv.reserve(argv.size() + 1);
    for (auto &arg : argv)
      cargv.push_back(arg.data());
    cargv.push_back(nullptr);

    pid_t pid = fork();
    if (pid < 0) {
      int e = errno;
      close(sv[0]);
      close(sv[1]);
      advance_target_failure(p, now,
                             std::string("fork bridge failed: ") + strerror(e));
      return;
    }
    if (pid == 0) {
      // Child process: restore default signal mask so ssh/bridge receives signals normally.
      sigset_t empty;
      sigemptyset(&empty);
      sigprocmask(SIG_SETMASK, &empty, nullptr);
      signal(SIGPIPE, SIG_DFL);

      close(sv[0]);
      close(err_read.fd);
      dup2(sv[1], STDIN_FILENO);
      dup2(sv[1], STDOUT_FILENO);
      close(sv[1]);
      dup2(err_write.fd, STDERR_FILENO);
      close(err_write.fd);
      execvp(cargv[0], cargv.data());
      constexpr char msg[] = "could not execute bridge";
      (void)!write(STDERR_FILENO, msg, sizeof(msg) - 1);
      _exit(127);
    }

    close(sv[1]);
    err_write = Fd{};
    set_nonblock(sv[0]);

    p.sock = Fd(sv[0]);
    p.stderr_fd = std::move(err_read);
    p.pid = pid;
    p.sock_events = EPOLLIN | EPOLLRDHUP;
    epoll_add(p.sock.fd, p.sock_events);
    epoll_add(p.stderr_fd.fd, EPOLLIN | EPOLLHUP);
    fd_map[p.sock.fd] = FdRef{p.spec.id, false};
    fd_map[p.stderr_fd.fd] = FdRef{p.spec.id, true};
    pid_map[pid] = p.spec.id;

    // Reset mirrored runtime tables for the fresh handshake.
    p.info.statuses.clear();
    p.info.agent_statuses.clear();
    p.info.prompts.clear();
    p.prompts_v2.clear();
    p.cached_welcome = Welcome{};
    p.server_caps = ServerCapabilities{};

    p.phase = Phase::WaitHelloV5;
    p.handshake_deadline_ms =
        now + (p.spec.cmd.empty() ? uint64_t(ssh_timeout + 5) * 1000ULL
                                  : 6000ULL);
    send_internal(p, Hello{wire_v5_server_revision, "side2-fleet"},
                  InflightKind::Handshake);
  }

  void advance_target_failure(Peer &p, uint64_t now, const std::string &reason) {
    drain_stderr(p);
    std::string detail = formatted_stderr(p);
    if (detail.empty())
      detail = reason;
    if (!detail.empty()) {
      if (!p.cycle_error.empty())
        p.cycle_error += "; ";
      if (p.targets.size() > 1 && !p.current_target.empty())
        p.cycle_error += p.current_target + ": " + detail;
      else
        p.cycle_error += detail;
    }
    ++p.target_index;
    start_target_attempt(p, now);
  }

  void schedule_reconnect(Peer &p, uint64_t now, std::string reason) {
    detach_process(p, now);
    p.phase = Phase::Idle;
    p.info.error = std::move(reason);
    p.info.active_target.clear();
    p.info.transport.clear();
    p.info.rtt_ms = 0;
    if (p.want_connect) {
      p.info.state = FleetPeerState::Reconnecting;
      p.next_retry_ms = now + p.backoff_ms;
      p.backoff_ms = std::min(kMaxBackoffMs, p.backoff_ms * 2);
      if (!p.info.error.empty()) {
        SIDE2_LOG_WARN("fleet", "peer " << p.spec.id
                                        << " disconnected, reconnecting: "
                                        << p.info.error);
      }
    } else {
      p.info.state = FleetPeerState::Disconnected;
      p.next_retry_ms = 0;
    }
    p.dirty = true;
  }

  void fail_peer(Peer &p, uint64_t now, std::string reason) {
    if (p.phase == Phase::Connected) {
      drain_stderr(p);
      std::string detail = formatted_stderr(p);
      if (!detail.empty() && reason == "upstream closed")
        reason = detail;
      close_bound_clients(p, reason);
      p.backoff_ms = kInitialBackoffMs;
      schedule_reconnect(p, now, std::move(reason));
      return;
    }
    if (p.phase != Phase::Idle) {
      advance_target_failure(p, now, reason);
    }
  }

  void complete_handshake(Peer &p, uint64_t now) {
    // Seed terminal status rows from Welcome without clobbering pushes that
    // already arrived during handshake.
    for (const auto &t : p.cached_welcome.terminals) {
      auto it = std::find_if(p.info.statuses.begin(), p.info.statuses.end(),
                             [&](const TerminalStatusUpdate &s) {
                               return s.session_id == t.session_id;
                             });
      if (it == p.info.statuses.end()) {
        p.info.statuses.push_back(TerminalStatusUpdate{
            t.session_id, false, false, t.alive, t.exit_status});
      }
    }

    p.phase = Phase::Connected;
    p.handshake_deadline_ms = 0;
    p.info.state = FleetPeerState::Connected;
    p.info.error.clear();
    p.info.active_target = p.current_target;
    p.info.transport =
        p.spec.cmd.empty() ? classify_transport(p.current_target) : "custom";
    p.info.last_seen_ms = now;
    p.backoff_ms = kInitialBackoffMs;
    p.next_retry_ms = 0;
    p.ping_supported = (p.info.capabilities & WireCapHeartbeat) != 0 ||
                       p.info.protocol_version >= wire_v5_server_revision;
    p.ping_waiting = false;
    p.next_ping_ms = p.ping_supported ? now : 0;
    p.dirty = true;
    SIDE2_LOG_INFO("fleet", "peer " << p.spec.id << " connected via "
                                    << p.info.transport << " ("
                                    << p.info.active_target << ")");

    // Kick off an immediate heartbeat ping so rtt_ms is measured right away.
    if (p.ping_supported)
      send_ping(p, now);
  }

  void send_ping(Peer &p, uint64_t now) {
    if (p.phase != Phase::Connected || !p.ping_supported || p.ping_waiting)
      return;
    ++p.ping_nonce;
    p.ping_sent_ms = now;
    p.ping_deadline_ms = now + kPingTimeoutMs;
    p.ping_waiting = true;
    p.next_ping_ms = now + kPingIntervalMs;
    send_internal(p, Ping{p.ping_nonce, now}, InflightKind::Ping);
  }

  void handle_handshake_reply(Peer &p, Message &&msg, uint64_t now) {
    switch (p.phase) {
    case Phase::WaitHelloV5:
    case Phase::WaitHelloV4:
    case Phase::WaitHelloV1: {
      if (auto *w = std::get_if<Welcome>(&msg)) {
        if (local_daemon_id.value != 0 && w->daemon_id == local_daemon_id) {
          SIDE2_LOG_WARN("fleet", "peer " << p.spec.id
                                          << " resolved to local daemon_id="
                                          << local_daemon_id.value
                                          << " (self-loop); disabling peer");
          detach_process(p, now);
          p.phase = Phase::Idle;
          p.want_connect = false;
          p.spec.auto_connect = false;
          p.info.daemon_id = DaemonId{};
          p.info.state = FleetPeerState::Disconnected;
          p.info.error = "self-loop: peer resolved to local daemon";
          p.info.active_target.clear();
          p.info.transport.clear();
          p.info.rtt_ms = 0;
          p.next_retry_ms = 0;
          p.dirty = true;
          return;
        }
        p.cached_welcome = std::move(*w);
        p.info.daemon_id = p.cached_welcome.daemon_id;
        p.info.protocol_version = p.cached_welcome.version;
        p.info.terminals = p.cached_welcome.terminals;
        if (p.cached_welcome.version >= wire_v5_server_revision) {
          p.phase = Phase::WaitNegotiate;
          uint64_t want_caps = WireCapCompactFrames | WireCapEventReplay |
                               WireCapTranscriptPush | WireCapHeartbeat |
                               WireCapLifecycleEvents | WireCapTabUpdateIfRevision |
                               WireCapTerminalSendSignal | WireCapWorkspaceEdits |
                               WireCapImageUpload | WireCapAgentV1 |
                               WireCapPromptV2;
          send_internal(p, ClientNegotiate{want_caps, 0, 0, 0},
                        InflightKind::Handshake);
        } else {
          p.info.capabilities = WireCapNone;
          p.phase = Phase::WaitWorkspace;
          send_internal(p, WorkspaceGet{}, InflightKind::Handshake);
        }
        return;
      }
      if (auto *e = std::get_if<ErrorResponse>(&msg)) {
        if (e->code == ErrorCode::Version && p.phase == Phase::WaitHelloV5) {
          p.phase = Phase::WaitHelloV4;
          send_internal(p, Hello{config_server_revision, "side2-fleet"},
                        InflightKind::Handshake);
          return;
        }
        if (e->code == ErrorCode::Version && p.phase == Phase::WaitHelloV4) {
          p.phase = Phase::WaitHelloV1;
          send_internal(p, Hello{protocol_version, "side2-fleet"},
                        InflightKind::Handshake);
          return;
        }
        fail_peer(p, now, e->message);
        return;
      }
      fail_peer(p, now, "unexpected handshake response");
      return;
    }
    case Phase::WaitNegotiate: {
      if (auto *sc = std::get_if<ServerCapabilities>(&msg)) {
        p.server_caps = *sc;
        p.info.capabilities = sc->capabilities;
      } else {
        p.info.capabilities = WireCapNone;
      }
      p.phase = Phase::WaitWorkspace;
      send_internal(p, WorkspaceGet{}, InflightKind::Handshake);
      return;
    }
    case Phase::WaitWorkspace: {
      if (auto *ws = std::get_if<WorkspaceState>(&msg)) {
        p.info.workspace = std::move(*ws);
        p.phase = Phase::WaitAgents;
        send_internal(p, AgentStatusList{}, InflightKind::Handshake);
        return;
      }
      if (auto *e = std::get_if<ErrorResponse>(&msg)) {
        fail_peer(p, now, e->message);
        return;
      }
      fail_peer(p, now, "expected WorkspaceState during handshake");
      return;
    }
    case Phase::WaitAgents: {
      if (auto *al = std::get_if<AgentStatusListing>(&msg)) {
        p.info.agent_statuses = std::move(al->items);
      }
      // Older daemons may return ErrorResponse for AgentStatusList; continue.
      p.phase = Phase::WaitPrompts;
      if ((p.info.capabilities & WireCapPromptV2) != 0)
        send_internal(p, PromptsV2Read{}, InflightKind::Handshake);
      else
        send_internal(p, PromptsRead{}, InflightKind::Handshake);
      return;
    }
    case Phase::WaitPrompts: {
      if (auto *pl2 = std::get_if<PromptV2Listing>(&msg)) {
        p.prompts_v2 = std::move(pl2->prompts);
        p.info.prompts.clear();
        p.info.prompts.reserve(p.prompts_v2.size());
        for (const auto &pr : p.prompts_v2)
          p.info.prompts.push_back(downgrade_prompt_v1(pr));
      } else if (auto *pl = std::get_if<PromptListing>(&msg)) {
        p.info.prompts = std::move(pl->prompts);
        p.prompts_v2.clear();
        p.prompts_v2.reserve(p.info.prompts.size());
        for (const auto &pr : p.info.prompts)
          p.prompts_v2.push_back(upgrade_prompt_v1(pr));
      }
      complete_handshake(p, now);
      return;
    }
    default:
      break;
    }
  }

  void upsert_terminal_summary(Peer &p, const TerminalSummary &ts) {
    for (auto &cur : p.info.terminals) {
      if (cur.session_id == ts.session_id) {
        cur = ts;
        return;
      }
    }
    p.info.terminals.push_back(ts);
  }

  const PromptV2Opened *find_cached_prompt_v2(const Peer &p, uint64_t pid,
                                              uint64_t epoch) const {
    for (const auto &cur : p.prompts_v2) {
      if (cur.prompt_id == pid && cur.prompt_epoch == epoch)
        return &cur;
    }
    return nullptr;
  }

  void upsert_prompt_mirror(Peer &p, const PromptV2Opened &po2) {
    bool found_v2 = false;
    for (auto &cur : p.prompts_v2) {
      if (cur.prompt_id == po2.prompt_id &&
          cur.prompt_epoch == po2.prompt_epoch) {
        cur = po2;
        found_v2 = true;
        break;
      }
    }
    if (!found_v2)
      p.prompts_v2.push_back(po2);
    PromptOpened v1 = downgrade_prompt_v1(po2);
    bool found_v1 = false;
    for (auto &cur : p.info.prompts) {
      if (cur.prompt_id == v1.prompt_id &&
          cur.prompt_epoch == v1.prompt_epoch) {
        cur = v1;
        found_v1 = true;
        break;
      }
    }
    if (!found_v1)
      p.info.prompts.push_back(std::move(v1));
    p.dirty = true;
  }

  void erase_prompt_mirror(Peer &p, uint64_t pid, uint64_t epoch) {
    auto before_v1 = p.info.prompts.size();
    auto before_v2 = p.prompts_v2.size();
    std::erase_if(p.info.prompts, [&](const PromptOpened &cur) {
      return cur.prompt_id == pid && cur.prompt_epoch == epoch;
    });
    std::erase_if(p.prompts_v2, [&](const PromptV2Opened &cur) {
      return cur.prompt_id == pid && cur.prompt_epoch == epoch;
    });
    if (p.info.prompts.size() != before_v1 || p.prompts_v2.size() != before_v2)
      p.dirty = true;
  }

  void mirror_push(Peer &p, const Message &msg) {
    if (const auto *ws = std::get_if<WorkspaceStateUpdated>(&msg)) {
      p.info.workspace = ws->state;
      p.dirty = true;
    } else if (const auto *st = std::get_if<TerminalStatusUpdate>(&msg)) {
      bool found = false;
      for (auto &cur : p.info.statuses) {
        if (cur.session_id == st->session_id) {
          cur = *st;
          found = true;
          break;
        }
      }
      if (!found)
        p.info.statuses.push_back(*st);
      bool term_found = false;
      for (auto &t : p.info.terminals) {
        if (t.session_id == st->session_id) {
          t.alive = st->alive;
          t.exit_status = st->exit_status;
          term_found = true;
          break;
        }
      }
      if (!term_found) {
        TerminalSummary ts{};
        ts.session_id = st->session_id;
        ts.alive = st->alive;
        ts.exit_status = st->exit_status;
        p.info.terminals.push_back(ts);
      }
      p.dirty = true;
    } else if (const auto *ag = std::get_if<AgentStatusUpdate>(&msg)) {
      bool found = false;
      for (auto &cur : p.info.agent_statuses) {
        if (cur.session_id == ag->session_id) {
          cur = *ag;
          found = true;
          break;
        }
      }
      if (!found)
        p.info.agent_statuses.push_back(*ag);
      p.dirty = true;
    } else if (const auto *po2 = std::get_if<PromptV2Opened>(&msg)) {
      upsert_prompt_mirror(p, *po2);
    } else if (const auto *po = std::get_if<PromptOpened>(&msg)) {
      upsert_prompt_mirror(p, upgrade_prompt_v1(*po));
    } else if (const auto *pr2 = std::get_if<PromptV2Result>(&msg)) {
      erase_prompt_mirror(p, pr2->prompt_id, pr2->prompt_epoch);
    } else if (const auto *pr = std::get_if<PromptResult>(&msg)) {
      erase_prompt_mirror(p, pr->prompt_id, pr->prompt_epoch);
    } else if (const auto *ex = std::get_if<TerminalExited>(&msg)) {
      int32_t exit_status =
          ex->term_signal ? 128 + ex->term_signal : ex->exit_code;
      for (auto &t : p.info.terminals) {
        if (t.session_id == ex->session_id) {
          t.alive = false;
          t.exit_status = exit_status;
          break;
        }
      }
      for (auto &cur : p.info.statuses) {
        if (cur.session_id == ex->session_id) {
          cur.alive = false;
          cur.exit_status = exit_status;
          break;
        }
      }
      p.dirty = true;
    } else if (const auto *tc = std::get_if<TerminalCreated>(&msg)) {
      TerminalSummary ts{};
      ts.session_id = tc->session_id;
      ts.cols = tc->frame.cols;
      ts.rows = tc->frame.rows;
      ts.alive = true;
      ts.exit_status = -1;
      ts.generation = tc->frame.generation;
      upsert_terminal_summary(p, ts);
      p.dirty = true;
    } else if (const auto *lu = std::get_if<LayoutUpdated>(&msg)) {
      p.cached_welcome.layout = lu->layout;
    } else if (const auto *lc = std::get_if<TerminalLifecycleEvent>(&msg)) {
      if (lc->kind == TerminalLifecycleKind::Removed) {
        p.attach_refcount.erase(lc->session_id);
        for (auto cookie : p.bound_cookies)
          if (auto bound = bound_clients.find(cookie); bound != bound_clients.end())
            bound->second.attached_sessions.erase(lc->session_id);
        std::erase_if(p.info.terminals, [&](const TerminalSummary &t) {
          return t.session_id == lc->session_id;
        });
        std::erase_if(p.info.statuses, [&](const TerminalStatusUpdate &s) {
          return s.session_id == lc->session_id;
        });
        std::erase_if(p.info.agent_statuses, [&](const AgentStatusUpdate &a) {
          return a.session_id == lc->session_id;
        });
        p.dirty = true;
      } else if (lc->kind == TerminalLifecycleKind::Exited) {
        for (auto &t : p.info.terminals) {
          if (t.session_id == lc->session_id) {
            t.alive = false;
            t.exit_status = lc->exit_status;
            break;
          }
        }
        for (auto &cur : p.info.statuses) {
          if (cur.session_id == lc->session_id) {
            cur.alive = false;
            cur.exit_status = lc->exit_status;
            break;
          }
        }
        p.dirty = true;
      } else if (lc->kind == TerminalLifecycleKind::Created) {
        bool exists = false;
        for (const auto &t : p.info.terminals) {
          if (t.session_id == lc->session_id) {
            exists = true;
            break;
          }
        }
        if (!exists) {
          TerminalSummary ts{};
          ts.session_id = lc->session_id;
          ts.alive = true;
          ts.exit_status = -1;
          p.info.terminals.push_back(ts);
          p.dirty = true;
        }
      }
    }
  }

  static bool should_deliver_push(const BoundClient &bc, const Message &msg) {
    if (!bc.hello_done)
      return false;
    if (std::holds_alternative<McpNotification>(msg))
      return bc.is_mcp_bridge;
    if (bc.is_mcp_bridge)
      return false;
    if (std::holds_alternative<TerminalLifecycleEvent>(msg))
      return (bc.negotiated_caps & WireCapLifecycleEvents) != 0;
    if (const auto *tu = std::get_if<TranscriptUpdate>(&msg))
      return (bc.negotiated_caps & WireCapTranscriptPush) != 0 &&
             bc.watched_transcripts.contains(tu->path);
    if (std::holds_alternative<ConfigChanged>(msg))
      return bc.config_capable;
    if (std::holds_alternative<FleetPeerUpdated>(msg))
      return (bc.negotiated_caps & WireCapFleetMesh) != 0;
    if (const auto *ts = std::get_if<TerminalSignal>(&msg))
      return bc.attached_sessions.contains(ts->session_id);
    if (const auto *te = std::get_if<TerminalExited>(&msg))
      return bc.attached_sessions.contains(te->session_id);
    return true;
  }

  void deliver_to_client(uint64_t cookie, std::shared_ptr<const Bytes> bytes) {
    auto it = bound_clients.find(cookie);
    if (it == bound_clients.end() || !it->second.send_fn)
      return;
    auto fn = it->second.send_fn;
    fn(std::move(bytes));
  }

  void handle_upstream_push(Peer &p, Packet &&pkt) {
    if (auto *em = std::get_if<EventSeqMarker>(&pkt.message)) {
      p.server_caps.current_event_seq = em->seq;
      if (p.phase != Phase::Connected || p.bound_cookies.empty())
        return;
      std::shared_ptr<const Bytes> encoded;
      std::vector<uint64_t> cookies(p.bound_cookies.begin(),
                                    p.bound_cookies.end());
      for (uint64_t cookie : cookies) {
        auto it = bound_clients.find(cookie);
        if (it == bound_clients.end() || !it->second.hello_done ||
            !it->second.wants_event_replay)
          continue;
        if (!encoded)
          encoded = std::make_shared<const Bytes>(encode(pkt));
        deliver_to_client(cookie, encoded);
      }
      return;
    }

    std::optional<PromptV2Opened> cached_for_result;
    if (const auto *pr = std::get_if<PromptResult>(&pkt.message)) {
      if (const auto *cp =
              find_cached_prompt_v2(p, pr->prompt_id, pr->prompt_epoch))
        cached_for_result = *cp;
    }

    mirror_push(p, pkt.message);

    if (p.phase != Phase::Connected || p.bound_cookies.empty())
      return;

    // Prompt v1/v2 pushes: convert per downstream client WireCapPromptV2.
    if (std::holds_alternative<PromptV2Opened>(pkt.message) ||
        std::holds_alternative<PromptOpened>(pkt.message) ||
        std::holds_alternative<PromptV2Result>(pkt.message) ||
        std::holds_alternative<PromptResult>(pkt.message)) {
      std::shared_ptr<const Bytes> v2_bytes;
      std::shared_ptr<const Bytes> v1_bytes;
      std::vector<uint64_t> cookies(p.bound_cookies.begin(),
                                    p.bound_cookies.end());
      for (uint64_t cookie : cookies) {
        auto it = bound_clients.find(cookie);
        if (it == bound_clients.end() ||
            !should_deliver_push(it->second, pkt.message))
          continue;
        bool wants_v2 = (it->second.negotiated_caps & WireCapPromptV2) != 0;
        if (wants_v2) {
          if (!v2_bytes) {
            if (std::holds_alternative<PromptV2Opened>(pkt.message) ||
                std::holds_alternative<PromptV2Result>(pkt.message)) {
              v2_bytes = std::make_shared<const Bytes>(encode(pkt));
            } else if (const auto *po =
                           std::get_if<PromptOpened>(&pkt.message)) {
              v2_bytes = std::make_shared<const Bytes>(
                  encode(Packet{{}, upgrade_prompt_v1(*po)}));
            } else if (const auto *pr =
                           std::get_if<PromptResult>(&pkt.message)) {
              v2_bytes = std::make_shared<const Bytes>(
                  encode(Packet{{},
                                upgrade_result_v1(
                                    *pr, cached_for_result
                                             ? &*cached_for_result
                                             : nullptr)}));
            }
          }
          deliver_to_client(cookie, v2_bytes);
        } else {
          if (!v1_bytes) {
            if (std::holds_alternative<PromptOpened>(pkt.message) ||
                std::holds_alternative<PromptResult>(pkt.message)) {
              v1_bytes = std::make_shared<const Bytes>(encode(pkt));
            } else if (const auto *po2 =
                           std::get_if<PromptV2Opened>(&pkt.message)) {
              v1_bytes = std::make_shared<const Bytes>(
                  encode(Packet{{}, downgrade_prompt_v1(*po2)}));
            } else if (const auto *pr2 =
                           std::get_if<PromptV2Result>(&pkt.message)) {
              v1_bytes = std::make_shared<const Bytes>(
                  encode(Packet{{}, downgrade_result_v1(*pr2)}));
            }
          }
          deliver_to_client(cookie, v1_bytes);
        }
      }
      return;
    }

    // Terminal frames: route only to bound clients attached to that session,
    // converting CompactTerminalFrame <-> TerminalFrame per client capability.
    if (auto *tf = std::get_if<TerminalFrame>(&pkt.message)) {
      SessionId sid = tf->session_id;
      std::shared_ptr<const Bytes> raw_bytes;
      std::shared_ptr<const Bytes> compact_bytes;
      std::vector<uint64_t> cookies(p.bound_cookies.begin(),
                                    p.bound_cookies.end());
      for (uint64_t cookie : cookies) {
        auto it = bound_clients.find(cookie);
        if (it == bound_clients.end() || !it->second.hello_done ||
            !it->second.attached_sessions.contains(sid))
          continue;
        if (it->second.wants_compact_frames) {
          if (!compact_bytes)
            compact_bytes = std::make_shared<const Bytes>(
                encode(Packet{{}, pack_frame(*tf)}));
          deliver_to_client(cookie, compact_bytes);
        } else {
          if (!raw_bytes)
            raw_bytes = std::make_shared<const Bytes>(encode(pkt));
          deliver_to_client(cookie, raw_bytes);
        }
      }
      return;
    }

    if (auto *cf = std::get_if<CompactTerminalFrame>(&pkt.message)) {
      SessionId sid = cf->session_id;
      std::shared_ptr<const Bytes> compact_bytes;
      std::shared_ptr<const Bytes> raw_bytes;
      std::vector<uint64_t> cookies(p.bound_cookies.begin(),
                                    p.bound_cookies.end());
      for (uint64_t cookie : cookies) {
        auto it = bound_clients.find(cookie);
        if (it == bound_clients.end() || !it->second.hello_done ||
            !it->second.attached_sessions.contains(sid))
          continue;
        if (it->second.wants_compact_frames) {
          if (!compact_bytes)
            compact_bytes = std::make_shared<const Bytes>(encode(pkt));
          deliver_to_client(cookie, compact_bytes);
        } else {
          if (!raw_bytes)
            raw_bytes = std::make_shared<const Bytes>(
                encode(Packet{{}, unpack_frame(*cf)}));
          deliver_to_client(cookie, raw_bytes);
        }
      }
      return;
    }

    // Non-frame push: filter per downstream bound client handshake,
    // negotiated capabilities, and subscription/attachment state.
    std::shared_ptr<const Bytes> encoded;
    std::vector<uint64_t> cookies(p.bound_cookies.begin(),
                                  p.bound_cookies.end());
    for (uint64_t cookie : cookies) {
      auto it = bound_clients.find(cookie);
      if (it == bound_clients.end() ||
          !should_deliver_push(it->second, pkt.message))
        continue;
      if (!encoded)
        encoded = std::make_shared<const Bytes>(encode(pkt));
      deliver_to_client(cookie, encoded);
    }
  }

  void handle_upstream_packet(Peer &p, Packet &&pkt, uint64_t now) {
    p.info.last_seen_ms = now;

    if (pkt.request_id.value == 0) {
      handle_upstream_push(p, std::move(pkt));
      return;
    }

    auto it = p.inflight.find(pkt.request_id.value);
    if (it == p.inflight.end())
      return;
    Inflight entry = std::move(it->second);
    p.inflight.erase(it);

    switch (entry.kind) {
    case InflightKind::Handshake:
      handle_handshake_reply(p, std::move(pkt.message), now);
      return;
    case InflightKind::Ping:
      p.ping_waiting = false;
      if (auto *pong = std::get_if<Pong>(&pkt.message)) {
        uint64_t diff = now >= pong->sent_ms ? (now - pong->sent_ms) : 0;
        uint32_t rtt = uint32_t(std::max<uint64_t>(1, diff));
        if (p.info.rtt_ms != rtt) {
          p.info.rtt_ms = rtt;
          p.dirty = true;
        }
        p.server_caps.current_event_seq =
            std::max(p.server_caps.current_event_seq, pong->event_seq);
        p.next_ping_ms = now + kPingIntervalMs;
      } else if (std::holds_alternative<ErrorResponse>(pkt.message)) {
        p.ping_supported = false;
      }
      return;
    case InflightKind::DropReply:
      return;
    case InflightKind::InternalRpc:
      if (entry.rpc_reply)
        entry.rpc_reply(std::move(pkt.message));
      return;
    case InflightKind::ClientRpc: {
      // Keep peer summary mirrors fresh from RPC replies too.
      if (const auto *tc = std::get_if<TerminalCreated>(&pkt.message)) {
        TerminalSummary ts{};
        ts.session_id = tc->session_id;
        ts.cols = tc->frame.cols;
        ts.rows = tc->frame.rows;
        ts.alive = true;
        ts.exit_status = -1;
        ts.generation = tc->frame.generation;
        upsert_terminal_summary(p, ts);
        p.dirty = true;
        if (auto bc_it = bound_clients.find(entry.client_cookie);
            bc_it != bound_clients.end()) {
          if (bc_it->second.attached_sessions.insert(tc->session_id).second)
            p.attach_refcount[tc->session_id]++;
        }
      } else if (const auto *tl = std::get_if<TerminalListing>(&pkt.message)) {
        p.info.terminals = tl->terminals;
        p.dirty = true;
      } else if (const auto *ws = std::get_if<WorkspaceState>(&pkt.message)) {
        p.info.workspace = *ws;
        p.dirty = true;
      } else if (const auto *pl2 =
                     std::get_if<PromptV2Listing>(&pkt.message)) {
        p.prompts_v2 = pl2->prompts;
        p.info.prompts.clear();
        p.info.prompts.reserve(p.prompts_v2.size());
        for (const auto &pr : p.prompts_v2)
          p.info.prompts.push_back(downgrade_prompt_v1(pr));
        p.dirty = true;
      } else if (const auto *pl = std::get_if<PromptListing>(&pkt.message)) {
        p.info.prompts = pl->prompts;
        p.prompts_v2.clear();
        p.prompts_v2.reserve(p.info.prompts.size());
        for (const auto &pr : p.info.prompts)
          p.prompts_v2.push_back(upgrade_prompt_v1(pr));
        p.dirty = true;
      } else if (const auto *al =
                     std::get_if<AgentStatusListing>(&pkt.message)) {
        p.info.agent_statuses = al->items;
        p.dirty = true;
      }

      auto bc_it = bound_clients.find(entry.client_cookie);
      if (bc_it == bound_clients.end())
        return;

      if (entry.is_attach && entry.newly_attached &&
          std::holds_alternative<ErrorResponse>(pkt.message)) {
        if (bc_it->second.attached_sessions.erase(entry.attach_sid) > 0) {
          if (auto rc = p.attach_refcount.find(entry.attach_sid);
              rc != p.attach_refcount.end()) {
            if (rc->second <= 1)
              p.attach_refcount.erase(rc);
            else
              --rc->second;
          }
        }
      }

      if (entry.upgrade_prompt_reply) {
        if (auto *pl = std::get_if<PromptListing>(&pkt.message)) {
          PromptV2Listing out;
          out.prompts.reserve(pl->prompts.size());
          for (const auto &pr : pl->prompts)
            out.prompts.push_back(upgrade_prompt_v1(pr));
          pkt.message = std::move(out);
        } else if (auto *pr = std::get_if<PromptResult>(&pkt.message)) {
          const PromptV2Opened *cp =
              entry.cached_prompt
                  ? &*entry.cached_prompt
                  : find_cached_prompt_v2(p, pr->prompt_id, pr->prompt_epoch);
          pkt.message = upgrade_result_v1(*pr, cp);
        }
      }

      if (auto *cf = std::get_if<CompactTerminalFrame>(&pkt.message)) {
        if (!bc_it->second.wants_compact_frames)
          pkt.message = unpack_frame(*cf);
      } else if (auto *tf = std::get_if<TerminalFrame>(&pkt.message)) {
        if (bc_it->second.wants_compact_frames)
          pkt.message = pack_frame(*tf);
      }

      pkt.request_id = entry.orig_req_id;
      auto encoded = std::make_shared<const Bytes>(encode(pkt));
      deliver_to_client(entry.client_cookie, std::move(encoded));
      return;
    }
    }
  }

  void read_peer_sock(Peer &p) {
    int cur_fd = p.sock.fd;
    if (cur_fd < 0)
      return;
    uint64_t now = steady_now_ms();
    uint8_t block[32768];
    for (;;) {
      if (p.sock.fd != cur_fd)
        return;
      ssize_t n = recv(cur_fd, block, sizeof(block), 0);
      if (n < 0 && errno == EINTR)
        continue;
      if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK))
        break;
      if (n <= 0) {
        std::string reason =
            n < 0 ? std::string("recv failed: ") + strerror(errno)
                  : "upstream closed";
        fail_peer(p, now, std::move(reason));
        return;
      }
      p.rx_buf.insert(p.rx_buf.end(), block, block + n);
      size_t offset = 0;
      try {
        while (p.sock.fd == cur_fd && offset + 4 <= p.rx_buf.size()) {
          auto data = std::span(p.rx_buf).subspan(offset);
          size_t sz = payload_size(data);
          if (data.size() < sz + 4)
            break;
          auto pkt = decode(data.subspan(4, sz));
          offset += 4 + sz;
          handle_upstream_packet(p, std::move(pkt), now);
        }
      } catch (const Problem &e) {
        if (p.sock.fd == cur_fd)
          fail_peer(p, now, e.what());
        return;
      } catch (const std::exception &e) {
        if (p.sock.fd == cur_fd)
          fail_peer(p, now, e.what());
        return;
      }
      if (p.sock.fd != cur_fd)
        return;
      if (offset > 0)
        p.rx_buf.erase(p.rx_buf.begin(), p.rx_buf.begin() + ptrdiff_t(offset));
    }
  }

  void handle_fd(int fd, uint32_t events) {
    auto it = fd_map.find(fd);
    if (it == fd_map.end())
      return;
    std::string peer_id = it->second.peer_id;
    bool is_stderr = it->second.is_stderr;
    auto pit = peers.find(peer_id);
    if (pit == peers.end()) {
      epoll_del(fd);
      fd_map.erase(fd);
      return;
    }
    Peer &p = pit->second;
    if (is_stderr) {
      drain_stderr(p);
      if (p.stderr_fd.fd == fd && (events & (EPOLLHUP | EPOLLERR))) {
        epoll_del(fd);
        fd_map.erase(fd);
        p.stderr_fd = Fd{};
      }
      return;
    }

    if (p.sock.fd == fd && (events & (EPOLLIN | EPOLLRDHUP)))
      read_peer_sock(p);
    if (p.sock.fd == fd && (events & EPOLLOUT))
      flush_peer_tx(p);
    if (p.sock.fd == fd && (events & (EPOLLHUP | EPOLLERR))) {
      fail_peer(p, steady_now_ms(), "upstream connection closed");
      return;
    }
    if (p.sock.fd == fd)
      arm_peer(p);
  }

  void reaped(pid_t pid) {
    dying_pids.erase(pid);
    auto it = pid_map.find(pid);
    if (it == pid_map.end())
      return;
    std::string peer_id = std::move(it->second);
    pid_map.erase(it);
    if (auto pit = peers.find(peer_id); pit != peers.end()) {
      if (pit->second.pid == pid)
        pit->second.pid = -1;
    }
  }

  void load_default_config() {
    if (const char *no_cfg = getenv("SIDE2_NO_USER_CONFIG");
        no_cfg && *no_cfg)
      return;
    std::string path = resolve_fleet_config_path();
    if (path.empty())
      return;
    std::error_code ec;
    if (!std::filesystem::is_regular_file(path, ec))
      return;
    std::ifstream in(path, std::ios::binary);
    if (!in)
      return;
    std::string raw((std::istreambuf_iterator<char>(in)), {});
    if (raw.empty() || raw.size() > 256 * 1024)
      return;

    std::vector<std::string> self_names;
    auto add_self = [&](const std::string &s) {
      auto sh = short_host(s);
      if (!sh.empty() && sh != "local" &&
          std::find(self_names.begin(), self_names.end(), sh) ==
              self_names.end())
        self_names.push_back(std::move(sh));
    };
    add_self(system_hostname());
    if (!local_host_label.empty())
      add_self(local_host_label);
    add_local_ipv4_addrs(self_names);

    for (const auto &spec : parse_fleet_lua(raw, self_names))
      upsert_peer(spec);
  }

  void upsert_peer(const FleetPeerSpec &in_spec) {
    FleetPeerSpec spec = in_spec;
    spec.id = trim(spec.id);
    if (spec.id.empty() || spec.id == "local")
      return;
    if (spec.label.empty())
      spec.label = spec.id;

    uint64_t now = steady_now_ms();
    auto it = peers.find(spec.id);
    if (it != peers.end()) {
      Peer &p = it->second;
      bool target_changed = (p.spec.ssh != spec.ssh ||
                             p.spec.ssh_fallbacks != spec.ssh_fallbacks ||
                             p.spec.cmd != spec.cmd);
      p.spec = std::move(spec);
      p.info.label = p.spec.label;
      p.info.ssh = p.spec.ssh;
      p.info.ssh_fallbacks = p.spec.ssh_fallbacks;
      if (p.spec.auto_connect)
        p.want_connect = true;
      p.dirty = true;

      if (target_changed) {
        close_bound_clients(p, "peer configuration changed");
        detach_process(p, now);
        p.phase = Phase::Idle;
        p.backoff_ms = kInitialBackoffMs;
        p.info.error.clear();
        p.info.active_target.clear();
        p.info.transport.clear();
        p.info.rtt_ms = 0;
        if (p.spec.auto_connect) {
          begin_connect_cycle(p, now);
        } else {
          p.want_connect = false;
          p.info.state = FleetPeerState::Disconnected;
          p.next_retry_ms = 0;
        }
      } else if (p.spec.auto_connect &&
                 p.info.state == FleetPeerState::Disconnected &&
                 p.phase == Phase::Idle) {
        p.backoff_ms = kInitialBackoffMs;
        begin_connect_cycle(p, now);
      }
      return;
    }

    peer_order.push_back(spec.id);
    auto &[id_key, p] = *peers.emplace(spec.id, Peer{}).first;
    p.spec = std::move(spec);
    p.info.id = p.spec.id;
    p.info.label = p.spec.label;
    p.info.ssh = p.spec.ssh;
    p.info.ssh_fallbacks = p.spec.ssh_fallbacks;
    p.info.state = FleetPeerState::Disconnected;
    p.want_connect = p.spec.auto_connect;
    p.dirty = true;
    if (p.spec.auto_connect)
      begin_connect_cycle(p, now);
  }

  void remove_peer(const std::string &id) {
    auto it = peers.find(id);
    if (it == peers.end())
      return;
    uint64_t now = steady_now_ms();
    close_bound_clients(it->second, "peer removed");
    detach_process(it->second, now);
    peers.erase(it);
    std::erase(peer_order, id);
  }

  void reconnect_peer(const std::string &id) {
    auto it = peers.find(id);
    if (it == peers.end())
      throw Problem(ErrorCode::Missing, "unknown fleet peer: " + id);
    Peer &p = it->second;
    uint64_t now = steady_now_ms();
    if (p.phase == Phase::Connected)
      close_bound_clients(p, "peer reconnecting");
    p.want_connect = true;
    p.backoff_ms = kInitialBackoffMs;
    p.info.error.clear();
    begin_connect_cycle(p, now);
  }

  FleetPeersListing list_peers() const {
    FleetPeersListing out;
    out.peers.reserve(peer_order.size());
    for (const auto &id : peer_order) {
      if (auto it = peers.find(id); it != peers.end())
        out.peers.push_back(it->second.info);
    }
    return out;
  }

  int next_timeout_ms(uint64_t now_ms) const {
    uint64_t soonest = UINT64_MAX;
    auto fold = [&](uint64_t ts) {
      if (ts > 0 && ts < soonest)
        soonest = ts;
    };
    for (const auto &[_, p] : peers) {
      if (p.phase != Phase::Idle && p.phase != Phase::Connected) {
        fold(p.handshake_deadline_ms);
      } else if (p.phase == Phase::Connected) {
        if (p.ping_waiting)
          fold(p.ping_deadline_ms);
        else if (p.ping_supported)
          fold(p.next_ping_ms);
        for (const auto &[__, inf] : p.inflight) {
          if (inf.kind == InflightKind::InternalRpc && inf.deadline_ms > 0)
            fold(inf.deadline_ms);
        }
      } else if (p.info.state == FleetPeerState::Reconnecting) {
        fold(p.next_retry_ms);
      }
    }
    for (const auto &[_, deadline] : dying_pids)
      fold(deadline);

    if (soonest == UINT64_MAX)
      return -1;
    if (soonest <= now_ms)
      return 0;
    return int(std::min<uint64_t>(soonest - now_ms, 60000));
  }

  void tick(uint64_t now_ms) {
    // Escalate any dying child processes past their SIGTERM grace period.
    for (auto it = dying_pids.begin(); it != dying_pids.end();) {
      pid_t r = waitpid(it->first, nullptr, WNOHANG);
      if (r == it->first || (r < 0 && errno == ECHILD)) {
        it = dying_pids.erase(it);
      } else if (now_ms >= it->second) {
        kill(it->first, SIGKILL);
        it->second = now_ms + 500;
        ++it;
      } else {
        ++it;
      }
    }

    for (auto &[id, p] : peers) {
      if (p.phase != Phase::Idle && p.phase != Phase::Connected) {
        if (p.handshake_deadline_ms > 0 && now_ms >= p.handshake_deadline_ms) {
          fail_peer(p, now_ms, "handshake timed out");
        }
      } else if (p.phase == Phase::Connected) {
        std::vector<FleetMesh::RpcReplyFn> timed_out;
        for (auto it = p.inflight.begin(); it != p.inflight.end();) {
          if (it->second.kind == InflightKind::InternalRpc &&
              it->second.deadline_ms > 0 && now_ms >= it->second.deadline_ms) {
            if (it->second.rpc_reply)
              timed_out.push_back(std::move(it->second.rpc_reply));
            it = p.inflight.erase(it);
          } else {
            ++it;
          }
        }
        for (auto &fn : timed_out)
          fn(ErrorResponse{ErrorCode::Io, "fleet peer RPC timed out"});
        if (p.ping_waiting) {
          if (p.ping_deadline_ms > 0 && now_ms >= p.ping_deadline_ms) {
            if (p.info.last_seen_ms < p.ping_sent_ms) {
              fail_peer(p, now_ms, "heartbeat timeout");
            } else {
              // Traffic was received after ping was sent; link is alive.
              p.ping_waiting = false;
              p.next_ping_ms = now_ms + kPingIntervalMs;
            }
          }
        } else if (p.ping_supported && p.next_ping_ms > 0 &&
                   now_ms >= p.next_ping_ms) {
          send_ping(p, now_ms);
        }
      } else if (p.info.state == FleetPeerState::Reconnecting &&
                 p.next_retry_ms > 0 && now_ms >= p.next_retry_ms) {
        begin_connect_cycle(p, now_ms);
      }
    }
  }

  std::vector<FleetPeerInfo> take_dirty_peers() {
    std::vector<FleetPeerInfo> out;
    for (const auto &id : peer_order) {
      auto it = peers.find(id);
      if (it != peers.end() && it->second.dirty) {
        it->second.dirty = false;
        out.push_back(it->second.info);
      }
    }
    return out;
  }

  bool bind_client(uint64_t client_cookie, const std::string &peer_id,
                   LocalSendFn send_fn, LocalCloseFn close_fn) {
    Peer *p = find_peer(peer_id);
    if (!p)
      throw Problem(ErrorCode::Missing, "unknown fleet peer: " + peer_id);
    if (p->phase != Phase::Connected ||
        p->info.state != FleetPeerState::Connected)
      throw Problem(ErrorCode::Io, "peer not connected");

    if (bound_clients.contains(client_cookie))
      unbind_client(client_cookie);

    BoundClient bc;
    bc.cookie = client_cookie;
    bc.peer_id = p->info.id;
    bc.send_fn = std::move(send_fn);
    bc.close_fn = std::move(close_fn);
    bound_clients.emplace(client_cookie, std::move(bc));
    p->bound_cookies.insert(client_cookie);
    return true;
  }

  void unbind_client(uint64_t client_cookie) {
    auto bit = bound_clients.find(client_cookie);
    if (bit == bound_clients.end())
      return;
    std::string peer_id = bit->second.peer_id;
    std::set<SessionId> attached = std::move(bit->second.attached_sessions);
    std::set<std::string> watched = std::move(bit->second.watched_transcripts);
    bound_clients.erase(bit);

    auto pit = peers.find(peer_id);
    if (pit == peers.end())
      return;
    Peer &p = pit->second;
    p.bound_cookies.erase(client_cookie);

    // Drop any in-flight RPCs belonging to the departing bound client.
    for (auto it = p.inflight.begin(); it != p.inflight.end();) {
      if (it->second.kind == InflightKind::ClientRpc &&
          it->second.client_cookie == client_cookie)
        it = p.inflight.erase(it);
      else
        ++it;
    }

    // Decrement TerminalAttach refcounts; only detach upstream on last client.
    for (SessionId sid : attached) {
      auto rc = p.attach_refcount.find(sid);
      if (rc == p.attach_refcount.end())
        continue;
      if (rc->second <= 1) {
        p.attach_refcount.erase(rc);
        if (p.phase == Phase::Connected)
          send_internal(p, TerminalDetach{sid}, InflightKind::DropReply);
      } else {
        --rc->second;
      }
    }

    // Decrement TranscriptWatch refcounts; only unwatch upstream on last client.
    for (const auto &tpath : watched) {
      auto rc = p.transcript_watch_refcount.find(tpath);
      if (rc == p.transcript_watch_refcount.end())
        continue;
      if (rc->second <= 1) {
        p.transcript_watch_refcount.erase(rc);
        if (p.phase == Phase::Connected)
          send_internal(p, TranscriptUnwatch{tpath}, InflightKind::DropReply);
      } else {
        --rc->second;
      }
    }
  }

  std::string local_label() const {
    if (!local_host_label.empty())
      return local_host_label;
    auto h = system_hostname();
    return h.empty() ? "local" : h;
  }

  bool is_local_host(const std::string &host) const {
    auto needle = lower(trim(host));
    if (needle.empty() || needle == "local" || needle == "localhost")
      return true;
    auto sh = short_host(needle);
    auto check = [&](const std::string &cand) {
      if (cand.empty())
        return false;
      auto cl = lower(trim(cand));
      return cl == needle || (!sh.empty() && short_host(cl) == sh);
    };
    return check(local_host_label) || check(system_hostname());
  }

  Peer *find_peer(const std::string &host) {
    auto trimmed = trim(host);
    if (auto it = peers.find(trimmed); it != peers.end())
      return &it->second;
    auto needle = lower(trimmed);
    for (auto &[id, p] : peers) {
      if (lower(id) == needle || lower(p.info.label) == needle)
        return &p;
    }
    return nullptr;
  }

  std::string call_peer(const std::string &host, Message msg,
                        FleetMesh::RpcReplyFn reply, uint64_t timeout_ms) {
    Peer *p = find_peer(host);
    if (!p)
      throw Problem(ErrorCode::Missing, "unknown fleet host: " + host);
    if (p->phase != Phase::Connected ||
        p->info.state != FleetPeerState::Connected)
      throw Problem(ErrorCode::Io, "fleet host not connected: " + p->info.id);
    if (std::holds_alternative<AgentRpc>(msg) &&
        (p->info.id != host || !(p->info.capabilities & WireCapAgentV1)))
      throw Problem(ErrorCode::Version, "exact peer lacks agent.v1");
    if ((std::holds_alternative<TabAddShellIfRevision>(msg) ||
         std::holds_alternative<SpaceUpdateIfRevision>(msg) ||
         std::holds_alternative<TabCloseIfRevision>(msg)) &&
        !(p->info.capabilities & WireCapWorkspaceEdits))
      throw Problem(ErrorCode::Version, "peer lacks revision-checked workspace edits");
    if (std::holds_alternative<ImageUpload>(msg) &&
        !(p->info.capabilities & WireCapImageUpload))
      throw Problem(ErrorCode::Version, image_peer_unsupported);
    if (std::holds_alternative<TerminalSendSignal>(msg) &&
        !(p->info.capabilities & WireCapTerminalSendSignal))
      throw Problem(ErrorCode::Version, "peer lacks terminal signal support");
    if (std::holds_alternative<TabUpdateIfRevision>(msg) &&
        !(p->info.capabilities & WireCapTabUpdateIfRevision))
      throw Problem(ErrorCode::Version, "peer lacks revision-checked tab edits");
    if (std::holds_alternative<PromptsV2Read>(msg) &&
        !(p->info.capabilities & WireCapPromptV2)) {
      msg = PromptsRead{};
      auto orig_reply = std::move(reply);
      reply = [orig_reply = std::move(orig_reply)](Message m) mutable {
        if (auto *pl = std::get_if<PromptListing>(&m)) {
          PromptV2Listing out;
          out.prompts.reserve(pl->prompts.size());
          for (const auto &pr : pl->prompts)
            out.prompts.push_back(upgrade_prompt_v1(pr));
          orig_reply(std::move(out));
          return;
        }
        orig_reply(std::move(m));
      };
    } else if (auto *pa2 = std::get_if<PromptV2Answer>(&msg);
               pa2 && !(p->info.capabilities & WireCapPromptV2)) {
      auto v1 = try_downgrade_prompt_v2_answer(*pa2);
      if (!v1)
        throw Problem(ErrorCode::Version, "peer lacks prompt v2 support");
      std::optional<PromptV2Opened> cached;
      if (const auto *cp =
              find_cached_prompt_v2(*p, pa2->prompt_id, pa2->prompt_epoch))
        cached = *cp;
      msg = std::move(*v1);
      auto orig_reply = std::move(reply);
      reply = [orig_reply = std::move(orig_reply),
               cached = std::move(cached)](Message m) mutable {
        if (auto *pr = std::get_if<PromptResult>(&m)) {
          orig_reply(upgrade_result_v1(*pr, cached ? &*cached : nullptr));
          return;
        }
        orig_reply(std::move(m));
      };
    }
    RequestId up_id{++p->next_req_id};
    uint64_t deadline = timeout_ms ? steady_now_ms() + timeout_ms : 0;
    Inflight inf;
    inf.kind = InflightKind::InternalRpc;
    inf.rpc_reply = std::move(reply);
    inf.deadline_ms = deadline;
    p->inflight[up_id.value] = std::move(inf);
    if (!queue_upstream(*p, Packet{up_id, std::move(msg)})) {
      p->inflight.erase(up_id.value);
      throw Problem(ErrorCode::Io,
                    "failed to send request to fleet host: " + p->info.id);
    }
    return p->info.id;
  }

  void forward_from_client(uint64_t client_cookie, Packet &&pkt) {
    auto bit = bound_clients.find(client_cookie);
    if (bit == bound_clients.end())
      return;
    BoundClient &bc = bit->second;
    auto pit = peers.find(bc.peer_id);
    if (pit == peers.end() || pit->second.phase != Phase::Connected) {
      if (pkt.request_id.value != 0) {
        auto err = std::make_shared<const Bytes>(encode(
            Packet{pkt.request_id,
                   ErrorResponse{ErrorCode::Io, "peer not connected"}}));
        deliver_to_client(client_cookie, std::move(err));
      }
      return;
    }
    Peer &p = pit->second;

    if ((std::holds_alternative<TabAddShellIfRevision>(pkt.message) ||
         std::holds_alternative<SpaceUpdateIfRevision>(pkt.message) ||
         std::holds_alternative<TabCloseIfRevision>(pkt.message)) &&
        !(p.info.capabilities & WireCapWorkspaceEdits)) {
      if (pkt.request_id.value)
        deliver_to_client(client_cookie, std::make_shared<const Bytes>(encode(
            Packet{pkt.request_id, ErrorResponse{ErrorCode::Version,
                "peer lacks revision-checked workspace edits"}})));
      return;
    }
    if (std::holds_alternative<ImageUpload>(pkt.message) &&
        !(p.info.capabilities & WireCapImageUpload)) {
      if (pkt.request_id.value)
        deliver_to_client(client_cookie, std::make_shared<const Bytes>(encode(
            Packet{pkt.request_id, ErrorResponse{ErrorCode::Version,
                image_peer_unsupported}})));
      return;
    }
    if (std::holds_alternative<TerminalSendSignal>(pkt.message) &&
        !(p.info.capabilities & WireCapTerminalSendSignal)) {
      if (pkt.request_id.value)
        deliver_to_client(client_cookie, std::make_shared<const Bytes>(encode(
            Packet{pkt.request_id, ErrorResponse{ErrorCode::Version,
                "peer lacks terminal signal support"}})));
      return;
    }
    if (std::holds_alternative<TabUpdateIfRevision>(pkt.message) &&
        !(p.info.capabilities & WireCapTabUpdateIfRevision)) {
      if (pkt.request_id.value)
        deliver_to_client(client_cookie, std::make_shared<const Bytes>(encode(
            Packet{pkt.request_id, ErrorResponse{ErrorCode::Version,
                "peer lacks revision-checked tab edits"}})));
      return;
    }
    if (std::holds_alternative<PromptsV2Read>(pkt.message) &&
        !(p.info.capabilities & WireCapPromptV2)) {
      RequestId up_id{++p.next_req_id};
      Inflight inf;
      inf.kind = pkt.request_id.value != 0 ? InflightKind::ClientRpc
                                           : InflightKind::DropReply;
      inf.client_cookie = client_cookie;
      inf.orig_req_id = pkt.request_id;
      inf.upgrade_prompt_reply = true;
      p.inflight[up_id.value] = std::move(inf);
      queue_upstream(p, Packet{up_id, PromptsRead{}});
      return;
    }
    if (auto *pa2 = std::get_if<PromptV2Answer>(&pkt.message);
        pa2 && !(p.info.capabilities & WireCapPromptV2)) {
      auto v1 = try_downgrade_prompt_v2_answer(*pa2);
      if (!v1) {
        if (pkt.request_id.value)
          deliver_to_client(client_cookie, std::make_shared<const Bytes>(encode(
              Packet{pkt.request_id, ErrorResponse{ErrorCode::Version,
                  "peer lacks prompt v2 support"}})));
        return;
      }
      RequestId up_id{++p.next_req_id};
      Inflight inf;
      inf.kind = pkt.request_id.value != 0 ? InflightKind::ClientRpc
                                           : InflightKind::DropReply;
      inf.client_cookie = client_cookie;
      inf.orig_req_id = pkt.request_id;
      inf.upgrade_prompt_reply = true;
      if (const auto *cp =
              find_cached_prompt_v2(p, pa2->prompt_id, pa2->prompt_epoch))
        inf.cached_prompt = *cp;
      p.inflight[up_id.value] = std::move(inf);
      queue_upstream(p, Packet{up_id, std::move(*v1)});
      return;
    }

    // 1. Intercept Hello locally: synthesize Welcome from peer's cached Welcome.
    if (auto *h = std::get_if<Hello>(&pkt.message)) {
      bc.hello_done = true;
      bc.config_capable = h->version >= config_server_revision;
      bc.is_mcp_bridge = h->client_name == "side2-mcp" ||
                         h->client_name.starts_with("side2-mcp:");
      Welcome w = p.cached_welcome;
      w.daemon_id = p.info.daemon_id;
      w.version = p.info.protocol_version;
      w.terminals = p.info.terminals;
      auto reply = std::make_shared<const Bytes>(
          encode(Packet{pkt.request_id, std::move(w)}));
      deliver_to_client(client_cookie, std::move(reply));
      return;
    }

    // 2. Intercept ClientNegotiate locally: record preferences & reply with peer capabilities.
    if (auto *neg = std::get_if<ClientNegotiate>(&pkt.message)) {
      bc.negotiated_caps = neg->capabilities & p.info.capabilities;
      bc.wants_compact_frames =
          (bc.negotiated_caps & WireCapCompactFrames) != 0;
      bc.wants_event_replay = (bc.negotiated_caps & WireCapEventReplay) != 0;
      ServerCapabilities caps = p.server_caps;
      caps.capabilities = bc.negotiated_caps;
      // FleetMesh does not hold a verified per-client event replay buffer for
      // bound downstream clients. Never claim replay_gap=false when a client
      // requests resume from a prior event sequence — force an explicit clean
      // snapshot resync instead of risking silent event loss.
      caps.replay_gap = (neg->resume_event_seq > 0);
      auto reply = std::make_shared<const Bytes>(
          encode(Packet{pkt.request_id, std::move(caps)}));
      deliver_to_client(client_cookie, std::move(reply));
      return;
    }

    // 3. Intercept Ping locally: reply immediately without duplicating upstream pings.
    if (auto *ping = std::get_if<Ping>(&pkt.message)) {
      Pong pong{ping->nonce, ping->sent_ms, steady_now_ms(),
                p.server_caps.current_event_seq};
      auto reply = std::make_shared<const Bytes>(
          encode(Packet{pkt.request_id, std::move(pong)}));
      deliver_to_client(client_cookie, std::move(reply));
      return;
    }

    // 4. TerminalAttach: track per-client attachment & forward upstream for snapshot.
    if (auto *att = std::get_if<TerminalAttach>(&pkt.message)) {
      SessionId sid = att->session_id;
      bool newly_attached = bc.attached_sessions.insert(sid).second;
      if (newly_attached)
        p.attach_refcount[sid]++;
      RequestId up_id{++p.next_req_id};
      p.inflight[up_id.value] = Inflight{
          pkt.request_id.value != 0 ? InflightKind::ClientRpc
                                    : InflightKind::DropReply,
          client_cookie, pkt.request_id, true, newly_attached, sid};
      queue_upstream(p, Packet{up_id, std::move(pkt.message)});
      return;
    }

    // 5. TerminalDetach: only forward upstream when the LAST bound client detaches.
    if (auto *det = std::get_if<TerminalDetach>(&pkt.message)) {
      SessionId sid = det->session_id;
      // A cancelled snapshot must not tear down a newer attach on a late
      // error. The downstream has explicitly released this session.
      for (auto it = p.inflight.begin(); it != p.inflight.end();) {
        auto &pending = it->second;
        if (pending.is_attach && pending.client_cookie == client_cookie &&
            pending.attach_sid == sid) {
          pending.newly_attached = false;
          if (!pkt.request_id.value) { // one-way release, no waiter remains
            it = p.inflight.erase(it);
            continue;
          }
        }
        ++it;
      }
      bool forward_detach = false;
      if (bc.attached_sessions.erase(sid) > 0) {
        if (auto rc = p.attach_refcount.find(sid);
            rc != p.attach_refcount.end()) {
          if (rc->second <= 1) {
            p.attach_refcount.erase(rc);
            forward_detach = true;
          } else {
            --rc->second;
          }
        }
      }
      if (forward_detach) {
        RequestId up_id{++p.next_req_id};
        p.inflight[up_id.value] = Inflight{
            pkt.request_id.value != 0 ? InflightKind::ClientRpc
                                      : InflightKind::DropReply,
            client_cookie, pkt.request_id, false, false, {}};
        queue_upstream(p, Packet{up_id, std::move(pkt.message)});
      } else if (pkt.request_id.value != 0) {
        auto reply = std::make_shared<const Bytes>(
            encode(Packet{pkt.request_id, Ack{}}));
        deliver_to_client(client_cookie, std::move(reply));
      }
      return;
    }

    // 5b. TranscriptWatch / TranscriptUnwatch: track per-client transcript subscriptions.
    if (auto *tw = std::get_if<TranscriptWatch>(&pkt.message)) {
      if (bc.watched_transcripts.insert(tw->path).second)
        p.transcript_watch_refcount[tw->path]++;
    } else if (auto *tu = std::get_if<TranscriptUnwatch>(&pkt.message)) {
      bool forward_unwatch = false;
      if (bc.watched_transcripts.erase(tu->path) > 0) {
        if (auto rc = p.transcript_watch_refcount.find(tu->path);
            rc != p.transcript_watch_refcount.end()) {
          if (rc->second <= 1) {
            p.transcript_watch_refcount.erase(rc);
            forward_unwatch = true;
          } else {
            --rc->second;
          }
        }
      }
      if (!forward_unwatch) {
        if (pkt.request_id.value != 0) {
          auto reply = std::make_shared<const Bytes>(
              encode(Packet{pkt.request_id, Ack{}}));
          deliver_to_client(client_cookie, std::move(reply));
        }
        return;
      }
    }

    // 6. All other RPCs and fire-and-forget packets.
    RequestId up_id{++p.next_req_id};
    if (pkt.request_id.value != 0) {
      p.inflight[up_id.value] = Inflight{InflightKind::ClientRpc, client_cookie,
                                         pkt.request_id, false, false, {}};
    } else {
      // Allocate a non-zero upstream RequestId so both v1-v4 and v5 daemons
      // accept the message, and silently absorb its Ack.
      p.inflight[up_id.value] =
          Inflight{InflightKind::DropReply, 0, {}, false, false, {}};
    }
    queue_upstream(p, Packet{up_id, std::move(pkt.message)});
  }
};

FleetMesh::FleetMesh(int epoll_fd, std::string local_host_label,
                     DaemonId local_daemon_id)
    : impl(std::make_unique<Impl>(epoll_fd, std::move(local_host_label),
                                  local_daemon_id)) {}

FleetMesh::~FleetMesh() = default;

std::string FleetMesh::local_label() const { return impl->local_label(); }

bool FleetMesh::is_local_host(const std::string &host) const {
  return impl->is_local_host(host);
}

std::string FleetMesh::call_peer(const std::string &host, Message msg,
                                 RpcReplyFn reply, uint64_t timeout_ms) {
  return impl->call_peer(host, std::move(msg), std::move(reply), timeout_ms);
}

bool FleetMesh::owns_fd(int fd) const { return impl->fd_map.contains(fd); }

void FleetMesh::handle_fd(int fd, uint32_t events) {
  impl->handle_fd(fd, events);
}

void FleetMesh::reaped(pid_t pid) { impl->reaped(pid); }

void FleetMesh::load_default_config() { impl->load_default_config(); }

void FleetMesh::upsert_peer(const FleetPeerSpec &spec) {
  impl->upsert_peer(spec);
}

void FleetMesh::remove_peer(const std::string &id) { impl->remove_peer(id); }

void FleetMesh::reconnect_peer(const std::string &id) {
  impl->reconnect_peer(id);
}

FleetPeersListing FleetMesh::list_peers() const { return impl->list_peers(); }

int FleetMesh::next_timeout_ms(uint64_t now_ms) const {
  return impl->next_timeout_ms(now_ms);
}

void FleetMesh::tick(uint64_t now_ms) { impl->tick(now_ms); }

std::vector<FleetPeerInfo> FleetMesh::take_dirty_peers() {
  return impl->take_dirty_peers();
}

bool FleetMesh::bind_client(uint64_t client_cookie, const std::string &peer_id,
                            LocalSendFn send_fn, LocalCloseFn close_fn) {
  return impl->bind_client(client_cookie, peer_id, std::move(send_fn),
                           std::move(close_fn));
}

void FleetMesh::unbind_client(uint64_t client_cookie) {
  impl->unbind_client(client_cookie);
}

void FleetMesh::forward_from_client(uint64_t client_cookie, Packet &&pkt) {
  impl->forward_from_client(client_cookie, std::move(pkt));
}

} // namespace side2
