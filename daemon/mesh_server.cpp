#include "daemon/mesh_server.hpp"
#include "daemon/log.hpp"
#include "shared/io.hpp"
#include <algorithm>
#include <arpa/inet.h>
#include <cerrno>
#include <chrono>
#include <cstring>
#include <fcntl.h>
#include <map>
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <nlohmann/json.hpp>
#include <poll.h>
#include <sys/epoll.h>
#include <sys/socket.h>
#include <unistd.h>

namespace side2 {
namespace {

using Json = nlohmann::json;

constexpr size_t kMaxMeshClients = 64;
constexpr size_t kMaxMeshLineBytes = 64 * 1024;
constexpr uint64_t kMeshConnTimeoutMs = 10'000;

uint64_t monotonic_ms() {
  return uint64_t(std::chrono::duration_cast<std::chrono::milliseconds>(
                      std::chrono::steady_clock::now().time_since_epoch())
                      .count());
}

std::string format_sockaddr(const sockaddr_storage &ss, socklen_t len) {
  char host[NI_MAXHOST]{};
  char serv[NI_MAXSERV]{};
  if (getnameinfo(reinterpret_cast<const sockaddr *>(&ss), len, host,
                  sizeof(host), serv, sizeof(serv),
                  NI_NUMERICHOST | NI_NUMERICSERV) != 0)
    return {};
  if (ss.ss_family == AF_INET6)
    return std::string("[") + host + "]:" + serv;
  return std::string(host) + ":" + serv;
}

Fd bind_tcp_listener(const std::string &listen_addr,
                     std::string &out_bound_addr) {
  std::string host, port;
  if (!parse_host_port(listen_addr, host, port))
    throw Problem(ErrorCode::Invalid,
                  "invalid listen address (expected host:port): " +
                      listen_addr);

  addrinfo hints{};
  hints.ai_family = AF_UNSPEC;
  hints.ai_socktype = SOCK_STREAM;
  hints.ai_flags = AI_PASSIVE;
  addrinfo *res = nullptr;
  int rc = getaddrinfo(host.empty() ? nullptr : host.c_str(), port.c_str(),
                       &hints, &res);
  if (rc != 0 || !res) {
    throw Problem(ErrorCode::Invalid,
                  "resolve listen address '" + listen_addr +
                      "': " + gai_strerror(rc));
  }

  Fd listener;
  int last_errno = 0;
  for (addrinfo *p = res; p; p = p->ai_next) {
    Fd s(socket(p->ai_family, p->ai_socktype | SOCK_NONBLOCK | SOCK_CLOEXEC,
                p->ai_protocol));
    if (s.fd < 0) {
      last_errno = errno;
      continue;
    }
    int one = 1;
    setsockopt(s.fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
    if (p->ai_family == AF_INET6) {
      int v6only = 0;
      setsockopt(s.fd, IPPROTO_IPV6, IPV6_V6ONLY, &v6only, sizeof(v6only));
    }
    if (bind(s.fd, p->ai_addr, p->ai_addrlen) == 0 && listen(s.fd, 32) == 0) {
      sockaddr_storage ss{};
      socklen_t slen = sizeof(ss);
      if (getsockname(s.fd, reinterpret_cast<sockaddr *>(&ss), &slen) == 0)
        out_bound_addr = format_sockaddr(ss, slen);
      else
        out_bound_addr = listen_addr;
      listener = std::move(s);
      break;
    }
    last_errno = errno;
  }
  freeaddrinfo(res);
  if (listener.fd < 0) {
    throw Problem(ErrorCode::Io, "failed to bind '" + listen_addr +
                                     "': " + std::strerror(last_errno));
  }
  return listener;
}

Fd connect_tcp_nonblock(const std::string &addr, int timeout_ms) {
  std::string host, port;
  if (!parse_host_port(addr, host, port))
    throw Problem(ErrorCode::Invalid,
                  "invalid mesh address (expected host:port): " + addr);
  if (host.empty())
    throw Problem(ErrorCode::Invalid, "mesh address missing host: " + addr);

  addrinfo hints{};
  hints.ai_family = AF_UNSPEC;
  hints.ai_socktype = SOCK_STREAM;
  addrinfo *res = nullptr;
  int rc = getaddrinfo(host.c_str(), port.c_str(), &hints, &res);
  if (rc != 0 || !res) {
    throw Problem(ErrorCode::Io,
                  "resolve mesh peer '" + addr + "': " + gai_strerror(rc));
  }

  Fd sock;
  std::string last_err = "connection failed";
  uint64_t deadline = monotonic_ms() + uint64_t(std::max(timeout_ms, 500));

  for (addrinfo *p = res; p; p = p->ai_next) {
    Fd s(socket(p->ai_family, p->ai_socktype | SOCK_NONBLOCK | SOCK_CLOEXEC,
                p->ai_protocol));
    if (s.fd < 0) {
      last_err = std::strerror(errno);
      continue;
    }
    int one = 1;
    setsockopt(s.fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
    int cr = connect(s.fd, p->ai_addr, p->ai_addrlen);
    if (cr == 0) {
      sock = std::move(s);
      break;
    }
    if (errno != EINPROGRESS) {
      last_err = std::strerror(errno);
      continue;
    }
    while (true) {
      uint64_t now = monotonic_ms();
      if (now >= deadline) {
        last_err = "connect timed out";
        break;
      }
      int rem = int(std::min<uint64_t>(deadline - now, 1000));
      pollfd pfd{s.fd, POLLOUT, 0};
      int pr = poll(&pfd, 1, rem);
      if (pr < 0 && errno == EINTR)
        continue;
      if (pr <= 0) {
        last_err = "connect timed out";
        break;
      }
      int so_err = 0;
      socklen_t sl = sizeof(so_err);
      if (getsockopt(s.fd, SOL_SOCKET, SO_ERROR, &so_err, &sl) != 0 ||
          so_err != 0) {
        last_err = std::strerror(so_err ? so_err : errno);
        break;
      }
      sock = std::move(s);
      break;
    }
    if (sock.fd >= 0)
      break;
  }
  freeaddrinfo(res);
  if (sock.fd < 0)
    throw Problem(ErrorCode::Io, "connect to mesh peer '" + addr + "': " + last_err);
  return sock;
}

bool wait_tls_poll(int fd, bool want_read, bool want_write, uint64_t deadline) {
  while (true) {
    uint64_t now = monotonic_ms();
    if (now >= deadline)
      return false;
    int rem = int(std::min<uint64_t>(deadline - now, 500));
    short ev = 0;
    if (want_read)
      ev |= POLLIN;
    if (want_write)
      ev |= POLLOUT;
    if (ev == 0)
      ev = POLLIN;
    pollfd pfd{fd, ev, 0};
    int rc = poll(&pfd, 1, rem);
    if (rc < 0 && errno == EINTR)
      continue;
    if (rc < 0)
      return false;
    if (rc > 0)
      return true;
  }
}

Json mesh_client_rpc(const HostIdentity &identity, const std::string &addr,
                     const std::string &expected_fingerprint,
                     const Json &request_obj, int timeout_ms,
                     std::string &out_peer_pubkey_pem) {
  if (expected_fingerprint.size() != 64) {
    throw Problem(ErrorCode::Invalid,
                  "expected 64-char hex fingerprint for mesh peer");
  }
  uint64_t deadline = monotonic_ms() + uint64_t(std::max(timeout_ms, 500));
  Fd sock = connect_tcp_nonblock(addr, timeout_ms);

  // Pin strictly to expected_fingerprint BEFORE sending any application data!
  auto ctx = MeshTlsContext::make_client(
      identity, [expected_fingerprint](std::string_view fp, std::string_view) {
        return crypto::constant_time_equal(fp, expected_fingerprint);
      });
  TlsChannel ch = ctx.connect(sock.fd);

  // Drive TLS 1.3 mutual-auth handshake to completion.
  while (!ch.handshake_done()) {
    TlsStepResult st = ch.handshake_step();
    if (st == TlsStepResult::Ok)
      break;
    if (st == TlsStepResult::WantRead || st == TlsStepResult::WantWrite) {
      if (!wait_tls_poll(sock.fd, st == TlsStepResult::WantRead,
                         st == TlsStepResult::WantWrite, deadline)) {
        throw Problem(ErrorCode::Io, "mTLS handshake timed out");
      }
      continue;
    }
    throw Problem(ErrorCode::Invalid,
                  "mTLS handshake failed (pin mismatch or rejected): " +
                      ch.last_error());
  }

  // Double-check verified peer fingerprint & public key before sending secret!
  if (!crypto::constant_time_equal(ch.peer_fingerprint(),
                                   expected_fingerprint)) {
    throw Problem(ErrorCode::Invalid,
                  "mTLS peer fingerprint mismatch after handshake");
  }
  out_peer_pubkey_pem = ch.peer_pubkey_pem();

  std::string line = request_obj.dump();
  line.push_back('\n');
  size_t sent = 0;
  while (sent < line.size()) {
    auto wr = ch.write(std::span<const uint8_t>(
        reinterpret_cast<const uint8_t *>(line.data() + sent),
        line.size() - sent));
    if (wr.status == TlsStepResult::Ok) {
      sent += wr.bytes;
      continue;
    }
    if (wr.status == TlsStepResult::WantRead ||
        wr.status == TlsStepResult::WantWrite) {
      if (!wait_tls_poll(sock.fd, wr.status == TlsStepResult::WantRead,
                         wr.status == TlsStepResult::WantWrite, deadline)) {
        throw Problem(ErrorCode::Io, "mTLS write timed out");
      }
      continue;
    }
    throw Problem(ErrorCode::Io, "mTLS write failed: " + wr.error);
  }

  std::string rx;
  uint8_t buf[4096];
  while (rx.find('\n') == std::string::npos) {
    auto rd = ch.read(buf);
    if (rd.status == TlsStepResult::Ok) {
      if (rx.size() + rd.bytes > kMaxMeshLineBytes)
        throw Problem(ErrorCode::Limit, "mesh reply exceeded size limit");
      rx.append(reinterpret_cast<const char *>(buf), rd.bytes);
      continue;
    }
    if (rd.status == TlsStepResult::WantRead ||
        rd.status == TlsStepResult::WantWrite) {
      if (!wait_tls_poll(sock.fd, rd.status == TlsStepResult::WantRead,
                         rd.status == TlsStepResult::WantWrite, deadline)) {
        throw Problem(ErrorCode::Io, "mTLS read timed out");
      }
      continue;
    }
    if (rd.status == TlsStepResult::Closed)
      break;
    throw Problem(ErrorCode::Io, "mTLS read failed: " + rd.error);
  }

  (void)ch.shutdown();

  auto nl = rx.find('\n');
  if (nl != std::string::npos)
    rx.resize(nl);
  if (rx.empty())
    throw Problem(ErrorCode::Io, "empty reply from mesh peer");
  Json reply = Json::parse(rx, nullptr, false);
  if (!reply.is_object())
    throw Problem(ErrorCode::Invalid, "malformed JSON reply from mesh peer");
  return reply;
}

} // namespace

bool parse_host_port(std::string_view addr, std::string &out_host,
                     std::string &out_port) {
  if (addr.empty())
    return false;
  if (addr.front() == '[') {
    auto close = addr.find(']');
    if (close == std::string_view::npos || close + 2 > addr.size() ||
        addr[close + 1] != ':')
      return false;
    out_host = std::string(addr.substr(1, close - 1));
    out_port = std::string(addr.substr(close + 2));
  } else {
    auto colon = addr.rfind(':');
    if (colon == std::string_view::npos || colon + 1 >= addr.size())
      return false;
    out_host = std::string(addr.substr(0, colon));
    out_port = std::string(addr.substr(colon + 1));
  }
  if (out_port.empty())
    return false;
  for (char c : out_port) {
    if (c < '0' || c > '9')
      return false;
  }
  try {
    unsigned long p = std::stoul(out_port);
    if (p > 65535)
      return false;
  } catch (...) {
    return false;
  }
  return true;
}

MeshJoinReply mesh_client_join(const HostIdentity &identity,
                               const std::string &addr,
                               const std::string &expected_fingerprint,
                               const std::string &invite_id,
                               const std::string &secret,
                               const std::string &joiner_label,
                               const std::vector<std::string> &joiner_endpoints,
                               int timeout_ms) {
  Json req{
      {"type", "mesh.join"},
      {"invite_id", invite_id},
      {"secret", secret},
      {"label", joiner_label},
      {"endpoints", joiner_endpoints},
  };
  std::string peer_pub;
  Json reply = mesh_client_rpc(identity, addr, expected_fingerprint, req,
                               timeout_ms, peer_pub);
  if (!reply.value("ok", false)) {
    throw Problem(ErrorCode::Invalid,
                  reply.value("error", std::string("mesh join rejected")));
  }
  std::string reply_pub = reply.value("pubkey_pem", std::string{});
  std::string effective_pub = reply_pub.empty() ? peer_pub : reply_pub;
  std::string computed_fp = spki_fingerprint_from_pubkey_pem(effective_pub);
  if (!crypto::constant_time_equal(computed_fp, expected_fingerprint)) {
    throw Problem(ErrorCode::Invalid,
                  "mesh join reply pubkey does not match pinned fingerprint");
  }
  MeshJoinReply out;
  out.peer_id = reply.value("peer_id", "peer-" + short_fingerprint(computed_fp));
  out.label = reply.value("label", out.peer_id);
  out.fingerprint = computed_fp;
  out.pubkey_pem = effective_pub;
  out.assigned_peer_id = reply.value("assigned_peer_id", std::string{});
  return out;
}

MeshPingReply mesh_client_ping(const HostIdentity &identity,
                               const std::string &addr,
                               const std::string &expected_fingerprint,
                               int timeout_ms) {
  Json req{{"type", "mesh.ping"}};
  std::string peer_pub;
  Json reply = mesh_client_rpc(identity, addr, expected_fingerprint, req,
                               timeout_ms, peer_pub);
  if (!reply.value("ok", false)) {
    throw Problem(ErrorCode::Invalid,
                  reply.value("error", std::string("mesh ping rejected")));
  }
  MeshPingReply out;
  out.peer_id = reply.value("peer_id",
                            "peer-" + short_fingerprint(expected_fingerprint));
  out.label = reply.value("label", out.peer_id);
  out.fingerprint = reply.value("fingerprint", expected_fingerprint);
  return out;
}

struct MeshServer::Impl {
  enum class State : uint8_t {
    Handshaking,
    Reading,
    Writing,
    Closing,
  };

  struct Conn {
    Fd sock;
    TlsChannel tls;
    State state{State::Handshaking};
    uint64_t deadline_ms{};
    std::string rx;
    std::string tx;
    size_t tx_off{};
    bool drop{};
  };

  int ep{-1};
  std::string bound_addr;
  const HostIdentity &identity;
  KnownPeersStore &known_peers;
  AuditLog &audit_log;
  std::function<std::string()> local_label_fn;
  std::function<uint64_t()> now_ms_fn;
  std::function<uint64_t()> wall_now_ms_fn;

  Fd listener;
  MeshTlsContext tls_ctx;
  std::map<int, Conn> conns;

  Impl(int epoll_fd, std::string listen_addr, const HostIdentity &ident,
       KnownPeersStore &peers, AuditLog &audit,
       std::function<std::string()> label_fn,
       std::function<uint64_t()> now_fn,
       std::function<uint64_t()> wall_fn)
      : ep(epoll_fd), identity(ident), known_peers(peers), audit_log(audit),
        local_label_fn(std::move(label_fn)), now_ms_fn(std::move(now_fn)),
        wall_now_ms_fn(std::move(wall_fn)) {
    listener = bind_tcp_listener(listen_addr, bound_addr);
    // Accept any valid Ed25519 certificate during TLS 1.3 handshake (which
    // cryptographically proves possession of the private key). Authorization
    // is strictly enforced per-request:
    //   - mesh.join requires a valid single-use invite_id + secret.
    //   - mesh.ping requires an active pinned peer in KnownPeersStore.
    tls_ctx = MeshTlsContext::make_server(
        identity, [](std::string_view fp, std::string_view pub_pem) {
          return fp.size() == 64 && !pub_pem.empty();
        });
    epoll_ctl_fd(listener.fd, EPOLLIN, EPOLL_CTL_ADD);
    SIDE2_LOG_INFO("mesh", "mTLS 1.3 mesh listener active on " << bound_addr
                                                               << " (fp="
                                                               << identity.short_id()
                                                               << ")");
  }

  ~Impl() {
    for (auto &[fd, c] : conns) {
      if (ep >= 0 && fd >= 0)
        epoll_ctl(ep, EPOLL_CTL_DEL, fd, nullptr);
    }
    conns.clear();
    if (ep >= 0 && listener.fd >= 0)
      epoll_ctl(ep, EPOLL_CTL_DEL, listener.fd, nullptr);
  }

  void epoll_ctl_fd(int fd, uint32_t events, int op = EPOLL_CTL_MOD) {
    if (ep < 0 || fd < 0)
      return;
    epoll_event e{};
    e.events = events;
    e.data.fd = fd;
    epoll_ctl(ep, op, fd, &e);
  }

  void arm(Conn &c) {
    if (c.drop)
      return;
    uint32_t ev = EPOLLRDHUP;
    if (c.state == State::Handshaking) {
      if (c.tls.want_write())
        ev |= EPOLLOUT;
      else
        ev |= EPOLLIN;
    } else if (c.state == State::Reading) {
      if (c.tls.want_write())
        ev |= EPOLLOUT;
      else
        ev |= EPOLLIN;
    } else if (c.state == State::Writing) {
      if (c.tls.want_read())
        ev |= EPOLLIN;
      else
        ev |= EPOLLOUT;
    } else {
      c.drop = true;
      return;
    }
    epoll_ctl_fd(c.sock.fd, ev, EPOLL_CTL_MOD);
  }

  void record_audit(const std::string &peer_fp, std::string_view op,
                    std::string_view target, std::string_view decision,
                    std::string_view outcome) {
    AuditEntry e;
    e.ts_ms = wall_now_ms_fn ? wall_now_ms_fn() : 0;
    e.principal = peer_fp.empty() ? "mesh:unknown"
                                  : ("peer:" + short_fingerprint(peer_fp));
    e.host = local_label_fn ? local_label_fn() : "local";
    e.op = std::string(op);
    e.scope = "admin:mesh";
    e.target = std::string(target);
    e.decision = std::string(decision);
    e.outcome = std::string(outcome);
    (void)audit_log.record(e);
  }

  void queue_reply(Conn &c, const Json &resp) {
    c.tx = resp.dump();
    c.tx.push_back('\n');
    c.tx_off = 0;
    c.state = State::Writing;
  }

  void handle_request_line(Conn &c, const std::string &line) {
    const std::string &peer_fp = c.tls.peer_fingerprint();
    const std::string &peer_pub = c.tls.peer_pubkey_pem();
    Json req = Json::parse(line, nullptr, false);
    if (!req.is_object() || !req.contains("type") || !req["type"].is_string()) {
      record_audit(peer_fp, "mesh.rpc", "malformed", "deny", "invalid");
      queue_reply(c, {{"ok", false}, {"error", "malformed mesh request"}});
      return;
    }

    std::string type = req["type"].get<std::string>();
    std::string my_label = local_label_fn ? local_label_fn() : "local";
    std::string my_peer_id = "peer-" + identity.short_id();

    if (type == "mesh.join") {
      std::string invite_id = req.value("invite_id", std::string{});
      std::string secret = req.value("secret", std::string{});
      std::string joiner_label = req.value("label", std::string{});
      std::vector<std::string> endpoints;
      if (req.contains("endpoints") && req["endpoints"].is_array()) {
        for (const auto &el : req["endpoints"]) {
          if (el.is_string())
            endpoints.push_back(el.get<std::string>());
        }
      }
      try {
        uint64_t wall = wall_now_ms_fn ? wall_now_ms_fn() : 0;
        auto pinned = known_peers.consume_invite(
            invite_id, secret, peer_pub, joiner_label, endpoints, wall);
        record_audit(peer_fp, "mesh.join", "peer:" + pinned.peer_id, "allow",
                     "ok");
        queue_reply(c, {{"ok", true},
                        {"peer_id", my_peer_id},
                        {"label", my_label},
                        {"fingerprint", identity.fingerprint_hex},
                        {"pubkey_pem", identity.public_key_pem},
                        {"assigned_peer_id", pinned.peer_id}});
      } catch (const std::exception &e) {
        record_audit(peer_fp, "mesh.join", "invite:" + invite_id, "deny",
                     "rejected");
        queue_reply(c, {{"ok", false}, {"error", e.what()}});
      }
      return;
    }

    if (type == "mesh.ping") {
      auto active = known_peers.find_active_peer_by_fingerprint(peer_fp);
      if (!active) {
        record_audit(peer_fp, "mesh.ping",
                     "peer:" + short_fingerprint(peer_fp), "deny",
                     "unpinned_or_revoked");
        queue_reply(c,
                    {{"ok", false}, {"error", "peer not pinned or revoked"}});
        return;
      }
      queue_reply(c, {{"ok", true},
                      {"peer_id", my_peer_id},
                      {"label", my_label},
                      {"fingerprint", identity.fingerprint_hex},
                      {"caller_peer_id", active->peer_id}});
      return;
    }

    record_audit(peer_fp, "mesh." + type, "peer:" + short_fingerprint(peer_fp),
                 "deny", "unsupported");
    queue_reply(c, {{"ok", false}, {"error", "unsupported mesh request"}});
  }

  void drive(Conn &c) {
    while (!c.drop) {
      if (c.state == State::Handshaking) {
        auto st = c.tls.handshake_step();
        if (st == TlsStepResult::Ok) {
          c.state = State::Reading;
          continue;
        }
        if (st == TlsStepResult::WantRead || st == TlsStepResult::WantWrite)
          break;
        SIDE2_LOG_WARN("mesh", "mTLS handshake rejected: " << c.tls.last_error());
        c.drop = true;
        break;
      }

      if (c.state == State::Reading) {
        uint8_t buf[4096];
        auto rd = c.tls.read(buf);
        if (rd.status == TlsStepResult::Ok) {
          if (c.rx.size() + rd.bytes > kMaxMeshLineBytes) {
            c.drop = true;
            break;
          }
          c.rx.append(reinterpret_cast<const char *>(buf), rd.bytes);
          auto nl = c.rx.find('\n');
          if (nl != std::string::npos) {
            std::string line = c.rx.substr(0, nl);
            if (!line.empty() && line.back() == '\r')
              line.pop_back();
            handle_request_line(c, line);
            continue;
          }
          continue;
        }
        if (rd.status == TlsStepResult::WantRead ||
            rd.status == TlsStepResult::WantWrite)
          break;
        c.drop = true;
        break;
      }

      if (c.state == State::Writing) {
        if (c.tx_off >= c.tx.size()) {
          (void)c.tls.shutdown();
          c.state = State::Closing;
          c.drop = true;
          break;
        }
        auto wr = c.tls.write(std::span<const uint8_t>(
            reinterpret_cast<const uint8_t *>(c.tx.data() + c.tx_off),
            c.tx.size() - c.tx_off));
        if (wr.status == TlsStepResult::Ok) {
          c.tx_off += wr.bytes;
          continue;
        }
        if (wr.status == TlsStepResult::WantRead ||
            wr.status == TlsStepResult::WantWrite)
          break;
        c.drop = true;
        break;
      }

      c.drop = true;
      break;
    }
    if (!c.drop)
      arm(c);
  }

  void accept_clients() {
    uint64_t now = now_ms_fn ? now_ms_fn() : monotonic_ms();
    for (;;) {
      Fd s(accept4(listener.fd, nullptr, nullptr,
                   SOCK_NONBLOCK | SOCK_CLOEXEC));
      if (s.fd < 0) {
        if (errno == EINTR)
          continue;
        return;
      }
      if (conns.size() >= kMaxMeshClients)
        continue;
      int one = 1;
      setsockopt(s.fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
      int fd = s.fd;
      Conn c;
      c.sock = std::move(s);
      c.tls = tls_ctx.accept(fd);
      c.deadline_ms = now + kMeshConnTimeoutMs;
      epoll_ctl_fd(fd, EPOLLIN | EPOLLRDHUP, EPOLL_CTL_ADD);
      auto [it, _] = conns.emplace(fd, std::move(c));
      drive(it->second);
    }
    cleanup_dropped();
  }

  void cleanup_dropped() {
    for (auto it = conns.begin(); it != conns.end();) {
      if (it->second.drop) {
        if (ep >= 0 && it->first >= 0)
          epoll_ctl(ep, EPOLL_CTL_DEL, it->first, nullptr);
        it = conns.erase(it);
      } else {
        ++it;
      }
    }
  }

  void handle_fd(int fd, uint32_t events) {
    if (listener.fd >= 0 && fd == listener.fd) {
      accept_clients();
      return;
    }
    auto it = conns.find(fd);
    if (it == conns.end())
      return;
    if (events & (EPOLLHUP | EPOLLERR)) {
      it->second.drop = true;
    } else {
      drive(it->second);
    }
    cleanup_dropped();
  }

  void tick(uint64_t now_ms) {
    for (auto &[fd, c] : conns) {
      if (now_ms >= c.deadline_ms)
        c.drop = true;
    }
    cleanup_dropped();
  }

  int next_timeout_ms(uint64_t now_ms) const {
    int best = -1;
    for (const auto &[fd, c] : conns) {
      int rem = now_ms >= c.deadline_ms
                    ? 1
                    : int(std::min<uint64_t>(c.deadline_ms - now_ms, 5000));
      best = best < 0 ? rem : std::min(best, rem);
    }
    return best;
  }
};

MeshServer::MeshServer(int epoll_fd, std::string listen_addr,
                       const HostIdentity &identity,
                       KnownPeersStore &known_peers, AuditLog &audit_log,
                       std::function<std::string()> local_label_fn,
                       std::function<uint64_t()> now_ms_fn,
                       std::function<uint64_t()> wall_now_ms_fn)
    : impl(std::make_unique<Impl>(epoll_fd, std::move(listen_addr), identity,
                                  known_peers, audit_log,
                                  std::move(local_label_fn),
                                  std::move(now_ms_fn),
                                  std::move(wall_now_ms_fn))) {}

MeshServer::~MeshServer() = default;

const std::string &MeshServer::listen_address() const {
  return impl->bound_addr;
}

bool MeshServer::owns_fd(int fd) const {
  return (impl->listener.fd >= 0 && fd == impl->listener.fd) ||
         impl->conns.contains(fd);
}

void MeshServer::handle_fd(int fd, uint32_t events) {
  impl->handle_fd(fd, events);
}

void MeshServer::tick(uint64_t now_ms) { impl->tick(now_ms); }

int MeshServer::next_timeout_ms(uint64_t now_ms) const {
  return impl->next_timeout_ms(now_ms);
}

} // namespace side2
