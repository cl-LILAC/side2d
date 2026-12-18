#include "daemon/mesh_server.hpp"
#include "daemon/accept_ready.hpp"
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
constexpr size_t kMaxMeshLineBytes = 512 * 1024;
constexpr size_t kMaxMeshChunkRawBytes = 192 * 1024;
constexpr uint64_t kMeshConnTimeoutMs = 15'000;

std::string base64_encode(std::span<const uint8_t> data) {
  static constexpr char kTbl[] =
      "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
  std::string out;
  out.reserve(((data.size() + 2) / 3) * 4);
  size_t i = 0;
  while (i + 3 <= data.size()) {
    uint32_t v = (uint32_t(data[i]) << 16) | (uint32_t(data[i + 1]) << 8) |
                 uint32_t(data[i + 2]);
    out.push_back(kTbl[(v >> 18) & 0x3F]);
    out.push_back(kTbl[(v >> 12) & 0x3F]);
    out.push_back(kTbl[(v >> 6) & 0x3F]);
    out.push_back(kTbl[v & 0x3F]);
    i += 3;
  }
  size_t rem = data.size() - i;
  if (rem == 1) {
    uint32_t v = uint32_t(data[i]) << 16;
    out.push_back(kTbl[(v >> 18) & 0x3F]);
    out.push_back(kTbl[(v >> 12) & 0x3F]);
    out.push_back('=');
    out.push_back('=');
  } else if (rem == 2) {
    uint32_t v = (uint32_t(data[i]) << 16) | (uint32_t(data[i + 1]) << 8);
    out.push_back(kTbl[(v >> 18) & 0x3F]);
    out.push_back(kTbl[(v >> 12) & 0x3F]);
    out.push_back(kTbl[(v >> 6) & 0x3F]);
    out.push_back('=');
  }
  return out;
}

std::optional<std::vector<uint8_t>> base64_decode(std::string_view input) {
  if (input.size() % 4 != 0)
    return std::nullopt;
  auto val = [](char c) -> int {
    if (c >= 'A' && c <= 'Z')
      return c - 'A';
    if (c >= 'a' && c <= 'z')
      return 26 + (c - 'a');
    if (c >= '0' && c <= '9')
      return 52 + (c - '0');
    if (c == '+')
      return 62;
    if (c == '/')
      return 63;
    return -1;
  };
  std::vector<uint8_t> out;
  out.reserve((input.size() / 4) * 3);
  for (size_t i = 0; i < input.size(); i += 4) {
    int a = val(input[i]);
    int b = val(input[i + 1]);
    if (a < 0 || b < 0)
      return std::nullopt;
    bool pad2 = (input[i + 2] == '=');
    bool pad3 = (input[i + 3] == '=');
    if (pad2 && !pad3)
      return std::nullopt;
    if ((pad2 || pad3) && (i + 4 != input.size()))
      return std::nullopt;
    int c = pad2 ? 0 : val(input[i + 2]);
    int d = pad3 ? 0 : val(input[i + 3]);
    if (c < 0 || d < 0)
      return std::nullopt;
    uint32_t v = (uint32_t(a) << 18) | (uint32_t(b) << 12) |
                 (uint32_t(c) << 6) | uint32_t(d);
    out.push_back(uint8_t((v >> 16) & 0xFF));
    if (!pad2)
      out.push_back(uint8_t((v >> 8) & 0xFF));
    if (!pad3)
      out.push_back(uint8_t(v & 0xFF));
  }
  return out;
}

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

void check_cancelled(std::stop_token cancel) {
  if (cancel.stop_requested())
    throw Problem(ErrorCode::Io, "mesh operation cancelled");
}

Fd connect_tcp_nonblock(const std::string &addr, uint64_t deadline,
                        std::stop_token cancel) {
  check_cancelled(cancel);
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

  std::unique_ptr<addrinfo, decltype(&freeaddrinfo)> resolved(res,
                                                              freeaddrinfo);
  Fd sock;
  std::string last_err = "connection failed";

  for (addrinfo *p = res; p; p = p->ai_next) {
    check_cancelled(cancel);
    if (monotonic_ms() >= deadline)
      throw Problem(ErrorCode::Io, "mesh connect timed out");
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
      check_cancelled(cancel);
      int rem = int(std::min<uint64_t>(deadline - now, 50));
      pollfd pfd{s.fd, POLLOUT, 0};
      int pr = poll(&pfd, 1, rem);
      if (!pr || (pr < 0 && errno == EINTR))
        continue;
      if (pr < 0) {
        last_err = std::strerror(errno);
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
  if (sock.fd < 0)
    throw Problem(ErrorCode::Io, "connect to mesh peer '" + addr + "': " + last_err);
  return sock;
}

bool wait_tls_poll(int fd, bool want_read, bool want_write, uint64_t deadline,
                   std::stop_token cancel) {
  while (true) {
    check_cancelled(cancel);
    uint64_t now = monotonic_ms();
    if (now >= deadline)
      return false;
    int rem = int(std::min<uint64_t>(deadline - now, 50));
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

class PinnedMeshClient {
  Fd sock;
  MeshTlsContext ctx;
  TlsChannel ch;
  std::string peer_pub;
  std::string rx_buf;
  std::stop_token cancel;

public:
  PinnedMeshClient(const HostIdentity &identity, const std::string &addr,
                   const std::string &expected_fingerprint, int timeout_ms,
                   std::stop_token token)
      : cancel(token) {
    if (expected_fingerprint.size() != 64) {
      throw Problem(ErrorCode::Invalid,
                    "expected 64-char hex fingerprint for mesh peer");
    }
    uint64_t deadline = monotonic_ms() + uint64_t(std::max(timeout_ms, 500));
    sock = connect_tcp_nonblock(addr, deadline, cancel);

    // Pin strictly to expected_fingerprint BEFORE sending any application data!
    ctx = MeshTlsContext::make_client(
        identity, [expected_fingerprint](std::string_view fp, std::string_view) {
          return crypto::constant_time_equal(fp, expected_fingerprint);
        });
    ch = ctx.connect(sock.fd);

    while (!ch.handshake_done()) {
      check_cancelled(cancel);
      TlsStepResult st = ch.handshake_step();
      if (st == TlsStepResult::Ok)
        break;
      if (st == TlsStepResult::WantRead || st == TlsStepResult::WantWrite) {
        if (!wait_tls_poll(sock.fd, st == TlsStepResult::WantRead,
                           st == TlsStepResult::WantWrite, deadline, cancel)) {
          throw Problem(ErrorCode::Io, "mTLS handshake timed out");
        }
        continue;
      }
      throw Problem(ErrorCode::Invalid,
                    "mTLS handshake failed (pin mismatch or rejected): " +
                        ch.last_error());
    }

    if (!crypto::constant_time_equal(ch.peer_fingerprint(),
                                     expected_fingerprint)) {
      throw Problem(ErrorCode::Invalid,
                    "mTLS peer fingerprint mismatch after handshake");
    }
    peer_pub = ch.peer_pubkey_pem();
  }

  ~PinnedMeshClient() { (void)ch.shutdown(); }

  const std::string &peer_pubkey_pem() const { return peer_pub; }

  Json rpc(const Json &request_obj, int timeout_ms) {
    uint64_t deadline = monotonic_ms() + uint64_t(std::max(timeout_ms, 500));
    std::string line = request_obj.dump();
    line.push_back('\n');
    size_t sent = 0;
    while (sent < line.size()) {
      check_cancelled(cancel);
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
                           wr.status == TlsStepResult::WantWrite, deadline,
                           cancel)) {
          throw Problem(ErrorCode::Io, "mTLS write timed out");
        }
        continue;
      }
      throw Problem(ErrorCode::Io, "mTLS write failed: " + wr.error);
    }

    uint8_t buf[8192];
    while (rx_buf.find('\n') == std::string::npos) {
      check_cancelled(cancel);
      auto rd = ch.read(buf);
      if (rd.status == TlsStepResult::Ok) {
        if (rx_buf.size() + rd.bytes > kMaxMeshLineBytes)
          throw Problem(ErrorCode::Limit, "mesh reply exceeded size limit");
        rx_buf.append(reinterpret_cast<const char *>(buf), rd.bytes);
        continue;
      }
      if (rd.status == TlsStepResult::WantRead ||
          rd.status == TlsStepResult::WantWrite) {
        if (!wait_tls_poll(sock.fd, rd.status == TlsStepResult::WantRead,
                           rd.status == TlsStepResult::WantWrite, deadline,
                           cancel)) {
          throw Problem(ErrorCode::Io, "mTLS read timed out");
        }
        continue;
      }
      if (rd.status == TlsStepResult::Closed)
        break;
      throw Problem(ErrorCode::Io, "mTLS read failed: " + rd.error);
    }

    auto nl = rx_buf.find('\n');
    std::string resp_line;
    if (nl != std::string::npos) {
      resp_line = rx_buf.substr(0, nl);
      rx_buf.erase(0, nl + 1);
    } else {
      resp_line = std::move(rx_buf);
      rx_buf.clear();
    }
    if (!resp_line.empty() && resp_line.back() == '\r')
      resp_line.pop_back();
    if (resp_line.empty())
      throw Problem(ErrorCode::Io, "empty reply from mesh peer");
    Json reply = Json::parse(resp_line, nullptr, false);
    if (!reply.is_object())
      throw Problem(ErrorCode::Invalid, "malformed JSON reply from mesh peer");
    return reply;
  }
};

Json mesh_client_rpc(const HostIdentity &identity, const std::string &addr,
                     const std::string &expected_fingerprint,
                     const Json &request_obj, int timeout_ms,
                     std::string &out_peer_pubkey_pem,
                     std::stop_token cancel = {}) {
  PinnedMeshClient cli(identity, addr, expected_fingerprint, timeout_ms,
                       cancel);
  out_peer_pubkey_pem = cli.peer_pubkey_pem();
  return cli.rpc(request_obj, timeout_ms);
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
                               int timeout_ms, std::stop_token cancel) {
  Json req{
      {"type", "mesh.join"},
      {"invite_id", invite_id},
      {"secret", secret},
      {"label", joiner_label},
      {"endpoints", joiner_endpoints},
  };
  std::string peer_pub;
  Json reply = mesh_client_rpc(identity, addr, expected_fingerprint, req,
                               timeout_ms, peer_pub, cancel);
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
                               int timeout_ms, std::stop_token cancel) {
  Json req{{"type", "mesh.ping"}};
  std::string peer_pub;
  Json reply = mesh_client_rpc(identity, addr, expected_fingerprint, req,
                               timeout_ms, peer_pub, cancel);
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

MeshReleasePullResult mesh_client_pull_release(
    const HostIdentity &identity, const std::string &addr,
    const std::string &expected_fingerprint, const std::string &channel,
    const HostReleaseCaps &host_caps, const TrustedReleaseKeys &trusted_keys,
    const ReleaseTrustStore &trust_store, ReleaseCache &release_cache,
    uint64_t wall_now_ms, bool allow_same_seq, int timeout_ms,
    std::stop_token cancel) {
  PinnedMeshClient cli(identity, addr, expected_fingerprint, timeout_ms,
                       cancel);
  Json latest_req{
      {"type", "release.latest"},
      {"channel", channel},
      {"target_os", host_caps.target_os},
      {"target_arch", host_caps.target_arch},
      {"keep_alive", true},
  };
  Json latest = cli.rpc(latest_req, timeout_ms);
  if (!latest.value("ok", false)) {
    throw Problem(ErrorCode::Invalid,
                  latest.value("error", std::string("release.latest rejected")));
  }
  MeshReleasePullResult out;
  if (!latest.value("has_release", false)) {
    out.has_release = false;
    return out;
  }

  std::string manifest_json;
  if (latest.contains("manifest_json") && latest["manifest_json"].is_string()) {
    manifest_json = latest["manifest_json"].get<std::string>();
  } else if (latest.contains("manifest") && latest["manifest"].is_object()) {
    manifest_json = latest["manifest"].dump();
  } else {
    throw Problem(ErrorCode::Invalid,
                  "release.latest missing manifest payload");
  }

  // Strictly verify signed manifest BEFORE pulling any binary bytes!
  ManifestVerifyResult vr = trust_store.verify_manifest(
      manifest_json, trusted_keys, host_caps, wall_now_ms, allow_same_seq);
  if (!vr.ok || !vr.manifest) {
    throw Problem(ErrorCode::Invalid,
                  vr.error.empty() ? "release manifest verification failed"
                                   : vr.error);
  }
  const ReleaseManifest &manifest = *vr.manifest;
  if (manifest.channel != channel) {
    throw Problem(ErrorCode::Invalid,
                  "peer returned release for wrong channel: " +
                      manifest.channel);
  }

  // Reuse already cached release if binary on disk still matches exact SHA-256.
  if (auto cached = release_cache.get(manifest.sha256)) {
    try {
      auto dig = hash_file_streaming(cached->binary_path);
      if (dig.size == manifest.size && dig.sha256_hex == manifest.sha256 &&
          canonical_signed_manifest_json(cached->manifest) ==
              canonical_signed_manifest_json(manifest)) {
        out.has_release = true;
        out.manifest = manifest;
        out.manifest_json = canonical_signed_manifest_json(manifest);
        out.binary_path = cached->binary_path;
        out.already_cached = true;
        return out;
      }
    } catch (...) {
    }
  }

  release_cache.begin_download(manifest.sha256, manifest.size);
  try {
    uint64_t offset = 0;
    while (offset < manifest.size) {
      size_t req_len = static_cast<size_t>(
          std::min<uint64_t>(manifest.size - offset, kMaxMeshChunkRawBytes));
      bool more_after = (offset + req_len < manifest.size);
      Json chunk_req{
          {"type", "release.chunk"},
          {"sha256", manifest.sha256},
          {"offset", offset},
          {"max_bytes", req_len},
          {"keep_alive", more_after},
      };
      Json chunk_rep = cli.rpc(chunk_req, timeout_ms);
      if (!chunk_rep.value("ok", false)) {
        throw Problem(
            ErrorCode::Io,
            chunk_rep.value("error", std::string("release.chunk failed")));
      }
      if (!chunk_rep.contains("data_b64") ||
          !chunk_rep["data_b64"].is_string()) {
        throw Problem(ErrorCode::Invalid,
                      "release.chunk missing data_b64 field");
      }
      auto decoded = base64_decode(chunk_rep["data_b64"].get<std::string>());
      if (!decoded) {
        throw Problem(ErrorCode::Invalid,
                      "release.chunk invalid base64 payload");
      }
      if (decoded->empty() || decoded->size() > kMaxMeshChunkRawBytes ||
          offset + decoded->size() > manifest.size) {
        throw Problem(ErrorCode::Invalid,
                      "release.chunk unexpected chunk length");
      }
      release_cache.write_chunk(manifest.sha256, offset, *decoded);
      offset += decoded->size();
    }

    check_cancelled(cancel);
    ReleaseManifest finalized = release_cache.finalize_download(
        manifest.sha256, manifest.size, manifest_json, trusted_keys, host_caps,
        wall_now_ms, &trust_store, allow_same_seq, /*defer_publication=*/true);
    auto cached = release_cache.get(finalized.sha256);
    if (!cached) {
      throw Problem(ErrorCode::Io,
                    "finalized release missing from ReleaseCache");
    }
    out.has_release = true;
    out.manifest = finalized;
    out.manifest_json = canonical_signed_manifest_json(finalized);
    out.binary_path = cached->binary_path;
    out.already_cached = false;
    return out;
  } catch (...) {
    release_cache.abort_download(manifest.sha256);
    throw;
  }
}

bool mesh_client_announce_release(const HostIdentity &identity,
                                  const std::string &addr,
                                  const std::string &expected_fingerprint,
                                  const std::string &manifest_json,
                                  int timeout_ms, std::stop_token cancel) {
  try {
    Json req{
        {"type", "release.announce"},
        {"manifest_json", manifest_json},
    };
    if (Json parsed = Json::parse(manifest_json, nullptr, false);
        parsed.is_object()) {
      req["manifest"] = std::move(parsed);
    }
    std::string peer_pub;
    Json reply = mesh_client_rpc(identity, addr, expected_fingerprint, req,
                                 timeout_ms, peer_pub, cancel);
    return reply.value("ok", false);
  } catch (...) {
    return false;
  }
}

MeshConfigPushReply mesh_client_push_config(
    const HostIdentity &identity, const std::string &addr,
    const std::string &expected_fingerprint, const std::string &bundle_json,
    int timeout_ms) {
  Json req{
      {"type", "config.sync"},
      {"bundle_json", bundle_json},
  };
  if (Json parsed = Json::parse(bundle_json, nullptr, false);
      parsed.is_object()) {
    req["bundle"] = std::move(parsed);
  }
  std::string peer_pub;
  Json reply = mesh_client_rpc(identity, addr, expected_fingerprint, req,
                               timeout_ms, peer_pub);
  MeshConfigPushReply out;
  out.ok = reply.value("ok", false);
  out.status = reply.value("status", out.ok ? "applied" : "error");
  out.message = reply.value("message", reply.value("error", std::string{}));
  return out;
}

MeshConfigPullReply
mesh_client_pull_config(const HostIdentity &identity, const std::string &addr,
                        const std::string &expected_fingerprint,
                        const std::string &ns, int timeout_ms,
                        std::stop_token cancel) {
  Json req{
      {"type", "config.latest"},
      {"namespace", ns},
  };
  std::string peer_pub;
  Json reply = mesh_client_rpc(identity, addr, expected_fingerprint, req,
                               timeout_ms, peer_pub, cancel);
  if (!reply.value("ok", false)) {
    throw Problem(ErrorCode::Invalid,
                  reply.value("error", std::string("config.latest rejected")));
  }
  MeshConfigPullReply out;
  out.ns = ns;
  out.has_bundle = reply.value("has_bundle", false);
  if (out.has_bundle) {
    if (reply.contains("bundle_json") && reply["bundle_json"].is_string())
      out.bundle_json = reply["bundle_json"].get<std::string>();
    else if (reply.contains("bundle") && reply["bundle"].is_object())
      out.bundle_json = reply["bundle"].dump();
    else
      throw Problem(ErrorCode::Invalid,
                    "config.latest missing bundle payload");
  }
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
    bool keep_alive{};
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
  MeshServerStores stores;

  Fd listener;
  MeshTlsContext tls_ctx;
  std::map<int, Conn> conns;

  Impl(int epoll_fd, std::string listen_addr, const HostIdentity &ident,
       KnownPeersStore &peers, AuditLog &audit,
       std::function<std::string()> label_fn,
       std::function<uint64_t()> now_fn,
       std::function<uint64_t()> wall_fn, MeshServerStores st)
      : ep(epoll_fd), identity(ident), known_peers(peers), audit_log(audit),
        local_label_fn(std::move(label_fn)), now_ms_fn(std::move(now_fn)),
        wall_now_ms_fn(std::move(wall_fn)), stores(std::move(st)) {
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
    if ((req.contains("keep_alive") && !req["keep_alive"].is_boolean()) ||
        (type == "mesh.join" &&
         (!req.contains("invite_id") || !req["invite_id"].is_string() ||
          !req.contains("secret") || !req["secret"].is_string() ||
          (req.contains("label") && !req["label"].is_string())))) {
      c.keep_alive = false;
      queue_reply(c, {{"ok", false}, {"error", "invalid mesh request fields"}});
      return;
    }
    c.keep_alive = req.value("keep_alive", false);
    std::string my_label = local_label_fn ? local_label_fn() : "local";
    std::string my_peer_id = "peer-" + identity.short_id();

    if (type == "mesh.join") {
      c.keep_alive = false;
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

    // All non-join mesh RPCs are STRICTLY for active pinned peers ONLY!
    auto active = known_peers.find_active_peer_by_fingerprint(peer_fp);
    if (!active) {
      c.keep_alive = false;
      record_audit(peer_fp, type, "peer:" + short_fingerprint(peer_fp), "deny",
                   "unpinned_or_revoked");
      queue_reply(c, {{"ok", false}, {"error", "peer not pinned or revoked"}});
      return;
    }

    if (type == "mesh.ping") {
      queue_reply(c, {{"ok", true},
                      {"peer_id", my_peer_id},
                      {"label", my_label},
                      {"fingerprint", identity.fingerprint_hex},
                      {"caller_peer_id", active->peer_id}});
      return;
    }

    if (type == "release.latest" || type == "release.announce") {
      if (type == "release.announce" &&
          (req.contains("manifest") || req.contains("manifest_json"))) {
        SIDE2_LOG_INFO("mesh", "received release.announce from pinned peer "
                                   << active->peer_id);
        record_audit(peer_fp, "release.announce", "peer:" + active->peer_id,
                     "allow", "ok");
      }
      std::string channel =
          req.value("channel", stores.default_channel.empty()
                                   ? std::string("stable")
                                   : stores.default_channel);
      std::string target_os = req.value("target_os", current_target_os());
      std::string target_arch =
          req.value("target_arch", current_target_arch());
      if (!stores.release_cache) {
        queue_reply(c, {{"ok", true},
                        {"has_release", false},
                        {"manifest", nullptr}});
        return;
      }
      auto latest = stores.release_cache->latest_for(
          channel, target_os, target_arch, stores.release_trust);
      if (!latest) {
        queue_reply(c, {{"ok", true},
                        {"has_release", false},
                        {"manifest", nullptr}});
        return;
      }
      std::string canon = canonical_signed_manifest_json(latest->manifest);
      Json mjson = Json::parse(canon, nullptr, false);
      queue_reply(c, {{"ok", true},
                      {"has_release", true},
                      {"manifest", std::move(mjson)},
                      {"manifest_json", std::move(canon)}});
      return;
    }

    if (type == "release.chunk") {
      if (!stores.release_cache) {
        queue_reply(c, {{"ok", false}, {"error", "release cache unavailable"}});
        return;
      }
      std::string sha = req.value("sha256", std::string{});
      uint64_t offset = req.value("offset", uint64_t{0});
      uint64_t max_req = req.value("max_bytes", uint64_t{kMaxMeshChunkRawBytes});
      size_t clamped = static_cast<size_t>(
          std::clamp<uint64_t>(max_req, 1ULL, kMaxMeshChunkRawBytes));
      try {
        if (stores.release_trust && stores.release_trust->is_quarantined(sha))
          throw Problem(ErrorCode::Missing, "release quarantined");
        auto chunk = stores.release_cache->read_chunk(sha, offset, clamped);
        std::string b64 = base64_encode(chunk.data);
        queue_reply(c, {{"ok", true},
                        {"sha256", sha},
                        {"offset", chunk.offset},
                        {"size", chunk.data.size()},
                        {"total_size", chunk.total_size},
                        {"eof", chunk.eof},
                        {"data_b64", std::move(b64)}});
      } catch (const std::exception &e) {
        queue_reply(c, {{"ok", false}, {"error", e.what()}});
      }
      return;
    }

    if (type == "config.latest") {
      if (!stores.mesh_config) {
        queue_reply(c, {{"ok", true},
                        {"has_bundle", false},
                        {"bundle", nullptr}});
        return;
      }
      std::string ns = req.value("namespace", std::string{});
      if (!is_allowed_config_namespace(ns)) {
        queue_reply(c, {{"ok", false},
                        {"error", "unknown config namespace: " + ns}});
        return;
      }
      auto active_b = stores.mesh_config->active_bundle(ns);
      if (!active_b) {
        queue_reply(c, {{"ok", true},
                        {"namespace", ns},
                        {"has_bundle", false},
                        {"bundle", nullptr}});
        return;
      }
      queue_reply(c, {{"ok", true},
                      {"namespace", ns},
                      {"has_bundle", true},
                      {"bundle", bundle_to_json(*active_b)},
                      {"bundle_json", bundle_to_json_string(*active_b)}});
      return;
    }

    if (type == "config.sync") {
      if (!stores.mesh_config) {
        queue_reply(c, {{"ok", false}, {"error", "mesh config unavailable"}});
        return;
      }
      std::string bundle_str;
      if (req.contains("bundle_json") && req["bundle_json"].is_string()) {
        bundle_str = req["bundle_json"].get<std::string>();
      } else if (req.contains("bundle") && req["bundle"].is_object()) {
        bundle_str = req["bundle"].dump();
      } else {
        record_audit(peer_fp, "config.sync", "peer:" + active->peer_id, "deny",
                     "missing_bundle");
        queue_reply(c, {{"ok", false}, {"error", "missing config bundle"}});
        return;
      }
      uint64_t wall = wall_now_ms_fn ? wall_now_ms_fn() : 0;
      auto res = stores.mesh_config->verify_and_apply(bundle_str, wall);
      std::string st_name(config_apply_status_name(res.status));
      record_audit(peer_fp, "config.sync", "peer:" + active->peer_id,
                   res.ok() ? "allow" : "deny", st_name);
      Json rep{
          {"ok", res.ok()},
          {"status", st_name},
          {"message", res.message},
      };
      if (res.applied) {
        rep["namespace"] = res.applied->ns;
        rep["revision"] = res.applied->revision;
        rep["sha256"] = res.applied->sha256;
      }
      if (res.conflict) {
        rep["conflict"] = {
            {"ns", res.conflict->ns},
            {"current_revision", res.conflict->current_revision},
            {"current_sha256", res.conflict->current_sha256},
            {"incoming_revision", res.conflict->incoming_revision},
            {"incoming_sha256", res.conflict->incoming_sha256},
            {"incoming_parent_sha256", res.conflict->incoming_parent_sha256},
            {"diff_keys", res.conflict->diff_keys},
        };
      }
      queue_reply(c, rep);
      return;
    }

    c.keep_alive = false;
    record_audit(peer_fp, "mesh." + type, "peer:" + short_fingerprint(peer_fp),
                 "deny", "unsupported");
    queue_reply(c, {{"ok", false}, {"error", "unsupported mesh request"}});
  }

  void drive(Conn &c) {
    try {
      drive_connection(c);
    } catch (const std::exception &) {
      // Contain a failed request without logging secrets or stopping PTYs.
      SIDE2_LOG_WARN("mesh", "closing failed mesh connection");
      c.drop = true;
    }
  }

  void drive_connection(Conn &c) {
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
        auto nl = c.rx.find('\n');
        if (nl != std::string::npos) {
          std::string line = c.rx.substr(0, nl);
          c.rx.erase(0, nl + 1);
          if (!line.empty() && line.back() == '\r')
            line.pop_back();
          handle_request_line(c, line);
          continue;
        }
        uint8_t buf[8192];
        auto rd = c.tls.read(buf);
        if (rd.status == TlsStepResult::Ok) {
          if (c.rx.size() + rd.bytes > kMaxMeshLineBytes) {
            c.drop = true;
            break;
          }
          c.rx.append(reinterpret_cast<const char *>(buf), rd.bytes);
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
          if (c.keep_alive) {
            c.tx.clear();
            c.tx_off = 0;
            c.keep_alive = false;
            uint64_t now = now_ms_fn ? now_ms_fn() : monotonic_ms();
            c.deadline_ms = now + kMeshConnTimeoutMs;
            c.state = State::Reading;
            continue;
          }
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
    for (unsigned accepted = 0; accepted < 32; ++accepted) {
      auto s = accept_ready(listener.fd);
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
      try {
        c.tls = tls_ctx.accept(fd);
      } catch (const std::exception &) {
        SIDE2_LOG_WARN("mesh", "TLS setup failed");
        continue;
      }
      c.deadline_ms = now + kMeshConnTimeoutMs;
      epoll_ctl_fd(fd, EPOLLIN | EPOLLRDHUP, EPOLL_CTL_ADD);
      auto [it, _] = conns.emplace(fd, std::move(c));
      drive(it->second);
      if (it->second.drop)
        cleanup_dropped();
    }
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
                       std::function<uint64_t()> wall_now_ms_fn,
                       MeshServerStores stores)
    : impl(std::make_unique<Impl>(epoll_fd, std::move(listen_addr), identity,
                                  known_peers, audit_log,
                                  std::move(local_label_fn),
                                  std::move(now_ms_fn),
                                  std::move(wall_now_ms_fn),
                                  std::move(stores))) {}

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
