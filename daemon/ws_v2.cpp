#include "daemon/ws_v2.hpp"
#include "daemon/accept_ready.hpp"
#include "daemon/agent_api.hpp"
#include "daemon/agent_status.hpp"
#include "daemon/child_wait.hpp"
#include "daemon/image_upload.hpp"
#include "daemon/log.hpp"
#include "daemon/mesh_server.hpp"
#include "daemon/transcript_parser.hpp"
#include "daemon/transcript_watch.hpp"
#include "shared/workspace_util.hpp"
#include <algorithm>
#include <array>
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
#include <future>
#include <ghostty/vt.h>
#include <map>
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <nlohmann/json.hpp>
#include <openssl/evp.h>
#include <poll.h>
#include <set>
#include <sys/epoll.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>

namespace side2 {
namespace {

using Json = nlohmann::json;

constexpr size_t kMaxHttpHeaderBytes = 8 * 1024;
constexpr size_t kMaxWsFrameBytes = 4 * 1024 * 1024;
constexpr size_t kMaxClientSendQueue = 8 * 1024 * 1024;
constexpr size_t kMaxWsClients = 64;
constexpr size_t kReservedLocalSlots = 4;
constexpr uint64_t kHandshakeMs = 5000;
constexpr uint16_t kDefaultFrameIntervalMs = 16;

// --- Minimal RFC 6455 SHA-1 + Base64 for Sec-WebSocket-Accept & image.fetch ---
std::string sha1_bytes(std::string_view data) {
  uint32_t h[5] = {0x67452301, 0xEFCDAB89, 0x98BADCFE, 0x10325476, 0xC3D2E1F0};
  std::string msg(data);
  uint64_t bits = uint64_t(data.size()) * 8;
  msg.push_back(char(0x80));
  while (msg.size() % 64 != 56)
    msg.push_back('\0');
  for (int i = 7; i >= 0; --i)
    msg.push_back(char((bits >> (i * 8)) & 0xff));
  auto rol = [](uint32_t v, int n) { return (v << n) | (v >> (32 - n)); };
  for (size_t off = 0; off < msg.size(); off += 64) {
    uint32_t w[80];
    for (int i = 0; i < 16; ++i)
      w[i] = uint32_t(uint8_t(msg[off + i * 4])) << 24 |
             uint32_t(uint8_t(msg[off + i * 4 + 1])) << 16 |
             uint32_t(uint8_t(msg[off + i * 4 + 2])) << 8 |
             uint32_t(uint8_t(msg[off + i * 4 + 3]));
    for (int i = 16; i < 80; ++i)
      w[i] = rol(w[i - 3] ^ w[i - 8] ^ w[i - 14] ^ w[i - 16], 1);
    uint32_t a = h[0], b = h[1], c = h[2], d = h[3], e = h[4];
    for (int i = 0; i < 80; ++i) {
      uint32_t f, k;
      if (i < 20) {
        f = (b & c) | (~b & d);
        k = 0x5A827999;
      } else if (i < 40) {
        f = b ^ c ^ d;
        k = 0x6ED9EBA1;
      } else if (i < 60) {
        f = (b & c) | (b & d) | (c & d);
        k = 0x8F1BBCDC;
      } else {
        f = b ^ c ^ d;
        k = 0xCA62C1D6;
      }
      uint32_t t = rol(a, 5) + f + e + k + w[i];
      e = d;
      d = c;
      c = rol(b, 30);
      b = a;
      a = t;
    }
    h[0] += a;
    h[1] += b;
    h[2] += c;
    h[3] += d;
    h[4] += e;
  }
  std::string out;
  out.reserve(20);
  for (uint32_t v : h)
    for (int i = 3; i >= 0; --i)
      out.push_back(char((v >> (i * 8)) & 0xff));
  return out;
}

std::string base64_encode(std::string_view data) {
  static constexpr char kTbl[] =
      "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
  std::string out;
  out.reserve(((data.size() + 2) / 3) * 4);
  size_t i = 0;
  for (; i + 2 < data.size(); i += 3) {
    uint32_t v = uint32_t(uint8_t(data[i])) << 16 |
                 uint32_t(uint8_t(data[i + 1])) << 8 | uint8_t(data[i + 2]);
    out.push_back(kTbl[(v >> 18) & 63]);
    out.push_back(kTbl[(v >> 12) & 63]);
    out.push_back(kTbl[(v >> 6) & 63]);
    out.push_back(kTbl[v & 63]);
  }
  if (i < data.size()) {
    uint32_t v = uint32_t(uint8_t(data[i])) << 16;
    if (i + 1 < data.size())
      v |= uint32_t(uint8_t(data[i + 1])) << 8;
    out.push_back(kTbl[(v >> 18) & 63]);
    out.push_back(kTbl[(v >> 12) & 63]);
    out.push_back(i + 1 < data.size() ? kTbl[(v >> 6) & 63] : '=');
    out.push_back('=');
  }
  return out;
}

std::string upload_bytes(std::string_view encoded) {
  if (encoded.size() > 4 * ((max_upload_bytes + 2) / 3))
    throw Problem(ErrorCode::Limit, "PNG exceeds 2 MiB");
  if (encoded.empty() || encoded.size() % 4)
    throw Problem(ErrorCode::Invalid, "invalid base64 image");
  std::string bytes(encoded.size() / 4 * 3, '\0');
  int count = EVP_DecodeBlock(reinterpret_cast<unsigned char *>(bytes.data()),
                              reinterpret_cast<const unsigned char *>(encoded.data()),
                              int(encoded.size()));
  if (count <= 0 || size_t(count) != bytes.size())
    throw Problem(ErrorCode::Invalid, "invalid base64 image");
  bytes.resize(bytes.size() - (encoded.ends_with("==") ? 2 : encoded.ends_with('=') ? 1 : 0));
  if (bytes.size() > max_upload_bytes)
    throw Problem(ErrorCode::Limit, "PNG exceeds 2 MiB");
  if (base64_encode(bytes) != encoded)
    throw Problem(ErrorCode::Invalid, "invalid base64 image");
  return bytes;
}

std::string websocket_accept(std::string_view key) {
  return base64_encode(
      sha1_bytes(std::string(key) + "258EAFA5-E914-47DA-95CA-C5AB0DC85B11"));
}

std::string trim_sv(std::string_view sv) {
  size_t a = 0;
  while (a < sv.size() && std::isspace(static_cast<unsigned char>(sv[a])))
    ++a;
  size_t b = sv.size();
  while (b > a && std::isspace(static_cast<unsigned char>(sv[b - 1])))
    --b;
  return std::string(sv.substr(a, b - a));
}

std::string lower_ascii(std::string s) {
  for (char &c : s)
    c = char(std::tolower(static_cast<unsigned char>(c)));
  return s;
}

std::string url_encode(std::string_view s) {
  static constexpr char kHex[] = "0123456789ABCDEF";
  std::string out;
  out.reserve(s.size() * 2);
  for (unsigned char c : s) {
    if ((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
        (c >= '0' && c <= '9') || c == '-' || c == '_' || c == '.' ||
        c == '~') {
      out.push_back(char(c));
    } else {
      out.push_back('%');
      out.push_back(kHex[c >> 4]);
      out.push_back(kHex[c & 0x0f]);
    }
  }
  return out;
}

bool query_has_token_param(std::string_view target) {
  auto q = target.find('?');
  if (q == std::string_view::npos)
    return false;
  std::string_view qs = target.substr(q + 1);
  size_t pos = 0;
  while (pos < qs.size()) {
    size_t amp = qs.find('&', pos);
    std::string_view pair =
        amp == std::string_view::npos ? qs.substr(pos) : qs.substr(pos, amp - pos);
    pos = amp == std::string_view::npos ? qs.size() : amp + 1;
    size_t eq = pair.find('=');
    std::string key =
        lower_ascii(std::string(eq == std::string_view::npos ? pair : pair.substr(0, eq)));
    if (key == "token" || key == "access_token" || key == "bearer")
      return true;
  }
  return false;
}

std::string format_tcp_sockaddr(const sockaddr_storage &ss, socklen_t len) {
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

Fd bind_ws_tcp_listener(const std::string &listen_addr,
                        std::string &out_bound, bool allow_network) {
  std::string host, port;
  if (!parse_host_port(listen_addr, host, port))
    throw Problem(ErrorCode::Invalid,
                  "invalid --ws-v2-listen address (expected host:port): " +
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
                  "resolve --ws-v2-listen '" + listen_addr +
                      "': " + gai_strerror(rc));
  }
  Fd sock;
  bool blocked = false;
  int last_errno = 0;
  for (addrinfo *p = res; p; p = p->ai_next) {
    if (!allow_network && !is_loopback_address(p->ai_addr)) {
      blocked = true;
      continue;
    }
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
        out_bound = format_tcp_sockaddr(ss, slen);
      else
        out_bound = listen_addr;
      sock = std::move(s);
      break;
    }
    last_errno = errno;
  }
  freeaddrinfo(res);
  if (sock.fd < 0 && blocked)
    throw Problem(ErrorCode::Invalid,
                  "network WebSockets require WSS or explicit --allow-cleartext-ws");
  if (sock.fd < 0)
    throw Problem(ErrorCode::Io, "bind --ws-v2-listen '" + listen_addr +
                                     "': " + std::strerror(last_errno));
  return sock;
}

std::optional<uint64_t> find_session_space_id(const WorkspaceState &ws,
                                              SessionId sid) {
  if (!sid.value)
    return std::nullopt;
  for (const auto &tab : ws.tabs) {
    for (const auto &node : tab.nodes) {
      if (!node.is_split && node.kind == PaneKind::Terminal &&
          node.session_id == sid) {
        return tab.space_id.value;
      }
    }
  }
  return std::nullopt;
}

std::optional<uint64_t> find_tab_space_id(const WorkspaceState &ws, TabId tid) {
  for (const auto &tab : ws.tabs) {
    if (tab.tab_id == tid)
      return tab.space_id.value;
  }
  return std::nullopt;
}

WorkspaceState filter_workspace_for_caller(const WorkspaceState &ws,
                                           const CallerContext &caller) {
  if (caller.allowed_space_ids.empty() && caller.allowed_session_ids.empty())
    return ws;
  WorkspaceState out;
  out.workspace_rev = ws.workspace_rev;
  std::set<uint64_t> kept_spaces;
  for (const auto &sp : ws.spaces) {
    if (allows_space(caller, sp.space_id.value)) {
      kept_spaces.insert(sp.space_id.value);
      out.spaces.push_back(sp);
    }
  }
  std::set<uint64_t> kept_tabs;
  for (const auto &tab : ws.tabs) {
    if (!kept_spaces.contains(tab.space_id.value))
      continue;
    if (!caller.allowed_session_ids.empty()) {
      bool has_term = false;
      bool has_allowed_term = false;
      for (const auto &node : tab.nodes) {
        if (!node.is_split && node.kind == PaneKind::Terminal &&
            node.session_id.value) {
          has_term = true;
          if (allows_session(caller, node.session_id.value, tab.space_id.value))
            has_allowed_term = true;
        }
      }
      if (has_term && !has_allowed_term)
        continue;
    }
    kept_tabs.insert(tab.tab_id.value);
    out.tabs.push_back(tab);
  }
  for (auto &sp : out.spaces) {
    std::erase_if(sp.tab_order,
                  [&](TabId tid) { return !kept_tabs.contains(tid.value); });
    if (!kept_tabs.contains(sp.active_tab_id.value)) {
      sp.active_tab_id = sp.tab_order.empty() ? TabId{0} : sp.tab_order.front();
    }
  }
  if (kept_spaces.contains(ws.active_space_id.value))
    out.active_space_id = ws.active_space_id;
  else if (!out.spaces.empty())
    out.active_space_id = out.spaces.front().space_id;
  else
    out.active_space_id = SpaceId{0};
  return out;
}

bool is_sensitive_ws_read(std::string_view method) {
  return method == "terminal.attach" || method == "terminal.scrollback" ||
         method == "transcript.subscribe" || method == "image.fetch" ||
         method == "token.list" || method == "mesh.list" ||
         method == "mesh.identity";
}

bool header_has_token_ci(std::string_view header_val, std::string_view token) {
  size_t pos = 0;
  std::string want = lower_ascii(std::string(token));
  while (pos < header_val.size()) {
    size_t comma = header_val.find(',', pos);
    std::string_view part = comma == header_val.npos
                                ? header_val.substr(pos)
                                : header_val.substr(pos, comma - pos);
    pos = comma == header_val.npos ? header_val.size() : comma + 1;
    if (lower_ascii(trim_sv(part)) == want)
      return true;
  }
  return false;
}

bool header_has_exact_token(std::string_view header_val,
                            std::string_view token) {
  size_t pos = 0;
  while (pos < header_val.size()) {
    size_t comma = header_val.find(',', pos);
    std::string_view part = comma == header_val.npos
                                ? header_val.substr(pos)
                                : header_val.substr(pos, comma - pos);
    pos = comma == header_val.npos ? header_val.size() : comma + 1;
    if (trim_sv(part) == token)
      return true;
  }
  return false;
}

void append_utf8_cp(std::string &out, uint32_t cp) {
  if (cp > 0x10ffff || (cp >= 0xd800 && cp <= 0xdfff))
    cp = 0xfffd;
  if (cp < 0x80) {
    out.push_back(char(cp));
  } else if (cp < 0x800) {
    out.push_back(char(0xc0 | (cp >> 6)));
    out.push_back(char(0x80 | (cp & 0x3f)));
  } else if (cp < 0x10000) {
    out.push_back(char(0xe0 | (cp >> 12)));
    out.push_back(char(0x80 | ((cp >> 6) & 0x3f)));
    out.push_back(char(0x80 | (cp & 0x3f)));
  } else {
    out.push_back(char(0xf0 | (cp >> 18)));
    out.push_back(char(0x80 | ((cp >> 12) & 0x3f)));
    out.push_back(char(0x80 | ((cp >> 6) & 0x3f)));
    out.push_back(char(0x80 | (cp & 0x3f)));
  }
}

void put_u16_le(Bytes &out, uint16_t v) {
  out.push_back(uint8_t(v & 0xff));
  out.push_back(uint8_t((v >> 8) & 0xff));
}

void put_u64_le(Bytes &out, uint64_t v) {
  for (int i = 0; i < 8; ++i)
    out.push_back(uint8_t((v >> (i * 8)) & 0xff));
}

Bytes build_ws_frame(uint8_t opcode, std::span<const uint8_t> payload) {
  Bytes out;
  size_t len = payload.size();
  out.reserve(10 + len);
  out.push_back(uint8_t(0x80 | (opcode & 0x0f)));
  if (len < 126) {
    out.push_back(uint8_t(len));
  } else if (len <= 0xffff) {
    out.push_back(126);
    out.push_back(uint8_t((len >> 8) & 0xff));
    out.push_back(uint8_t(len & 0xff));
  } else {
    out.push_back(127);
    for (int i = 7; i >= 0; --i)
      out.push_back(uint8_t((uint64_t(len) >> (i * 8)) & 0xff));
  }
  out.insert(out.end(), payload.begin(), payload.end());
  return out;
}

Bytes build_ws_text(std::string_view text) {
  return build_ws_frame(
      0x1, std::span<const uint8_t>(
               reinterpret_cast<const uint8_t *>(text.data()), text.size()));
}

Bytes build_ws_close(uint16_t code, std::string_view reason = {}) {
  Bytes payload;
  payload.push_back(uint8_t((code >> 8) & 0xff));
  payload.push_back(uint8_t(code & 0xff));
  size_t max_r = std::min<size_t>(reason.size(), 123);
  payload.insert(payload.end(), reason.begin(), reason.begin() + max_r);
  return build_ws_frame(0x8, payload);
}

std::string u64_str(uint64_t v) { return std::to_string(v); }

std::string agent_state_str(AgentState st) {
  switch (st) {
  case AgentState::Idle:
    return "idle";
  case AgentState::Working:
    return "working";
  case AgentState::Blocked:
    return "blocked";
  case AgentState::Exited:
    return "exited";
  case AgentState::Unknown:
  default:
    return "unknown";
  }
}

std::string pane_kind_str(PaneKind k) {
  switch (k) {
  case PaneKind::Editor:
    return "editor";
  case PaneKind::Custom:
    return "custom";
  case PaneKind::Terminal:
  default:
    return "terminal";
  }
}

PaneKind parse_pane_kind(std::string_view s) {
  if (s == "editor")
    return PaneKind::Editor;
  if (s == "custom")
    return PaneKind::Custom;
  return PaneKind::Terminal;
}

std::string fleet_state_str(FleetPeerState s) {
  switch (s) {
  case FleetPeerState::Connecting:
    return "connecting";
  case FleetPeerState::Connected:
    return "connected";
  case FleetPeerState::Reconnecting:
    return "reconnecting";
  case FleetPeerState::Disconnected:
  default:
    return "disconnected";
  }
}

const Json *lookup_param(const Json &req, const char *key) {
  if (auto it = req.find(key); it != req.end())
    return &(*it);
  if (auto pit = req.find("payload"); pit != req.end() && pit->is_object()) {
    if (auto it = pit->find(key); it != pit->end())
      return &(*it);
  }
  if (auto pit = req.find("params"); pit != req.end() && pit->is_object()) {
    if (auto it = pit->find(key); it != pit->end())
      return &(*it);
  }
  return nullptr;
}

std::optional<uint64_t> parse_u64_val(const Json &v) {
  if (v.is_number_unsigned())
    return v.get<uint64_t>();
  if (v.is_number_integer()) {
    int64_t n = v.get<int64_t>();
    if (n < 0)
      return std::nullopt;
    return uint64_t(n);
  }
  if (v.is_string()) {
    const auto &s = v.get_ref<const std::string &>();
    if (s.empty())
      return std::nullopt;
    uint64_t acc = 0;
    for (char c : s) {
      if (c < '0' || c > '9')
        return std::nullopt;
      uint64_t d = uint64_t(c - '0');
      if (acc > (UINT64_MAX - d) / 10)
        return std::nullopt;
      acc = acc * 10 + d;
    }
    return acc;
  }
  return std::nullopt;
}

uint64_t req_u64(const Json &req, const char *key,
                 std::optional<uint64_t> def = std::nullopt) {
  const Json *v = lookup_param(req, key);
  if (!v || v->is_null()) {
    if (def)
      return *def;
    throw Problem(ErrorCode::Invalid,
                  std::string("missing required uint64 field: ") + key);
  }
  auto parsed = parse_u64_val(*v);
  if (!parsed)
    throw Problem(ErrorCode::Invalid,
                  std::string("invalid uint64 field: ") + key);
  return *parsed;
}

std::string req_str(const Json &req, const char *key,
                    std::optional<std::string> def = std::nullopt) {
  const Json *v = lookup_param(req, key);
  if (!v || v->is_null()) {
    if (def)
      return *def;
    throw Problem(ErrorCode::Invalid,
                  std::string("missing required string field: ") + key);
  }
  if (!v->is_string())
    throw Problem(ErrorCode::Invalid,
                  std::string("expected string field: ") + key);
  return v->get<std::string>();
}

bool req_bool(const Json &req, const char *key, bool def = false) {
  const Json *v = lookup_param(req, key);
  if (!v || v->is_null())
    return def;
  if (!v->is_boolean())
    throw Problem(ErrorCode::Invalid,
                  std::string("expected boolean field: ") + key);
  return v->get<bool>();
}

int64_t req_i64(const Json &req, const char *key,
                std::optional<int64_t> def = std::nullopt) {
  const Json *v = lookup_param(req, key);
  if (!v || v->is_null()) {
    if (def)
      return *def;
    throw Problem(ErrorCode::Invalid,
                  std::string("missing required integer field: ") + key);
  }
  if (!v->is_number_integer())
    throw Problem(ErrorCode::Invalid,
                  std::string("expected integer field: ") + key);
  return v->get<int64_t>();
}

Json json_token_record(const TokenRecord &rec, uint64_t now_ms) {
  Json space_ids = Json::array();
  for (uint64_t id : rec.allowed_space_ids)
    space_ids.push_back(u64_str(id));
  Json session_ids = Json::array();
  for (uint64_t id : rec.allowed_session_ids)
    session_ids.push_back(u64_str(id));
  bool active = rec.revoked_at_ms == 0 &&
                (rec.expires_at_ms == 0 || now_ms < rec.expires_at_ms);
  return {
      {"token_id", rec.token_id},
      {"label", rec.label},
      {"scopes", format_scopes(rec.scopes)},
      {"v1_only", rec.v1_only},
      {"allowed_hosts", rec.allowed_hosts},
      {"allowed_space_ids", std::move(space_ids)},
      {"allowed_session_ids", std::move(session_ids)},
      {"created_at_ms", rec.created_at_ms},
      {"expires_at_ms", rec.expires_at_ms},
      {"revoked_at_ms", rec.revoked_at_ms},
      {"last_used_at_ms", rec.last_used_at_ms},
      {"active", active},
  };
}

Json json_peer_pin(const PeerPinRecord &p) {
  return {
      {"peer_id", p.peer_id},
      {"label", p.label},
      {"fingerprint", p.fingerprint},
      {"short_id", short_fingerprint(p.fingerprint)},
      {"endpoints", p.endpoints},
      {"scopes", format_scopes(p.allowed_scopes)},
      {"paired_at_ms", p.paired_at_ms},
      {"revoked_at_ms", p.revoked_at_ms},
      {"active", p.is_active()},
  };
}

Json json_mesh_invite(const MeshInvite &inv, uint64_t now_ms) {
  bool expired = inv.expires_at_ms > 0 && now_ms >= inv.expires_at_ms;
  return {
      {"invite_id", inv.invite_id},
      {"label", inv.label},
      {"scopes", format_scopes(inv.scopes)},
      {"created_at_ms", inv.created_at_ms},
      {"expires_at_ms", inv.expires_at_ms},
      {"consumed", inv.consumed},
      {"consumed_at_ms", inv.consumed_at_ms},
      {"consumed_by_fingerprint", inv.consumed_by_fingerprint},
      {"active", !inv.consumed && !expired},
  };
}

uint64_t parse_scopes_param(const Json &req, const char *key,
                            std::optional<uint64_t> def = std::nullopt) {
  const Json *v = lookup_param(req, key);
  if (!v || v->is_null()) {
    if (def)
      return *def;
    throw Problem(ErrorCode::Invalid,
                  std::string("missing required scopes field: ") + key);
  }
  if (v->is_string()) {
    std::string raw = v->get<std::string>();
    uint64_t mask = parse_scopes(raw);
    if (mask == Scope::None && !trim_sv(raw).empty() &&
        lower_ascii(trim_sv(raw)) != "none") {
      throw Problem(ErrorCode::Invalid, "no valid scopes in: " + raw);
    }
    return mask;
  }
  if (v->is_array()) {
    uint64_t mask = Scope::None;
    for (const auto &el : *v) {
      if (!el.is_string())
        throw Problem(ErrorCode::Invalid, "scopes array elements must be strings");
      mask |= parse_scopes(el.get<std::string>());
    }
    return mask;
  }
  throw Problem(ErrorCode::Invalid, "scopes must be a string or string array");
}

int parse_signal_value(const Json &req, const char *key,
                       std::optional<int> def = std::nullopt) {
  const Json *v = lookup_param(req, key);
  if (!v || v->is_null()) {
    if (def)
      return *def;
    throw Problem(ErrorCode::Invalid, "missing signal");
  }
  if (v->is_number_integer()) {
    int64_t n = v->get<int64_t>();
    if (n < 0 || n >= NSIG)
      throw Problem(ErrorCode::Invalid, "invalid signal number");
    return int(n);
  }
  if (v->is_string()) {
    std::string s = lower_ascii(trim_sv(v->get<std::string>()));
    if (s.starts_with("sig"))
      s.erase(0, 3);
    if (s == "hup")
      return SIGHUP;
    if (s == "int")
      return SIGINT;
    if (s == "quit")
      return SIGQUIT;
    if (s == "kill")
      return SIGKILL;
    if (s == "term")
      return SIGTERM;
    if (s == "stop")
      return SIGSTOP;
    if (s == "cont")
      return SIGCONT;
    if (s == "usr1")
      return SIGUSR1;
    if (s == "usr2")
      return SIGUSR2;
    if (s == "winch")
      return SIGWINCH;
    throw Problem(ErrorCode::Invalid, "unknown signal name: " + s);
  }
  throw Problem(ErrorCode::Invalid, "invalid signal field");
}

size_t utf8_complete_prefix(std::string_view s) {
  size_t n = s.size();
  for (size_t back = 1; back <= 3 && back <= n; ++back) {
    uint8_t c = uint8_t(s[n - back]);
    if ((c & 0xC0) == 0x80)
      continue;
    size_t need = (c & 0xE0) == 0xC0   ? 2
                  : (c & 0xF0) == 0xE0 ? 3
                  : (c & 0xF8) == 0xF0 ? 4
                                       : 1;
    return back < need ? n - back : n;
  }
  return n;
}

struct KeySpec {
  uint32_t key{};
  std::string utf8;
  bool ok{};
};

KeySpec key_spec(const std::string &name, bool shift) {
  static const std::map<std::string, uint32_t> named = {
      {"enter", GHOSTTY_KEY_ENTER},         {"return", GHOSTTY_KEY_ENTER},
      {"escape", GHOSTTY_KEY_ESCAPE},       {"esc", GHOSTTY_KEY_ESCAPE},
      {"tab", GHOSTTY_KEY_TAB},             {"backspace", GHOSTTY_KEY_BACKSPACE},
      {"delete", GHOSTTY_KEY_DELETE},       {"del", GHOSTTY_KEY_DELETE},
      {"insert", GHOSTTY_KEY_INSERT},       {"up", GHOSTTY_KEY_ARROW_UP},
      {"arrowup", GHOSTTY_KEY_ARROW_UP},    {"down", GHOSTTY_KEY_ARROW_DOWN},
      {"arrowdown", GHOSTTY_KEY_ARROW_DOWN}, {"left", GHOSTTY_KEY_ARROW_LEFT},
      {"arrowleft", GHOSTTY_KEY_ARROW_LEFT}, {"right", GHOSTTY_KEY_ARROW_RIGHT},
      {"arrowright", GHOSTTY_KEY_ARROW_RIGHT}, {"home", GHOSTTY_KEY_HOME},
      {"end", GHOSTTY_KEY_END},             {"pageup", GHOSTTY_KEY_PAGE_UP},
      {"page_up", GHOSTTY_KEY_PAGE_UP},     {"pagedown", GHOSTTY_KEY_PAGE_DOWN},
      {"page_down", GHOSTTY_KEY_PAGE_DOWN},
  };
  KeySpec k;
  auto l = lower_ascii(name);
  if (auto it = named.find(l); it != named.end()) {
    k.key = it->second;
    k.ok = true;
    return k;
  }
  if (l == "space") {
    k.key = GHOSTTY_KEY_SPACE;
    k.utf8 = " ";
    k.ok = true;
    return k;
  }
  if (l.size() >= 2 && l.size() <= 3 && l[0] == 'f' &&
      std::all_of(l.begin() + 1, l.end(),
                  [](char c) { return std::isdigit(static_cast<unsigned char>(c)); })) {
    int n = std::stoi(l.substr(1));
    if (n >= 1 && n <= 12) {
      k.key = GHOSTTY_KEY_F1 + uint32_t(n - 1);
      k.ok = true;
    }
    return k;
  }
  if (name.size() == 1) {
    char c = name[0];
    if (std::isalpha(static_cast<unsigned char>(c))) {
      char lc = char(std::tolower(static_cast<unsigned char>(c)));
      k.key = GHOSTTY_KEY_A + uint32_t(lc - 'a');
      k.utf8 = std::string(1, (shift || std::isupper(static_cast<unsigned char>(c)))
                                  ? char(std::toupper(static_cast<unsigned char>(lc)))
                                  : lc);
    } else if (c == '0') {
      k.key = GHOSTTY_KEY_DIGIT_0;
      k.utf8 = "0";
    } else if (c >= '1' && c <= '9') {
      k.key = GHOSTTY_KEY_DIGIT_1 + uint32_t(c - '1');
      k.utf8 = std::string(1, c);
    } else if (static_cast<unsigned char>(c) >= 0x20 &&
               static_cast<unsigned char>(c) < 0x7f) {
      k.key = 0;
      k.utf8 = std::string(1, c);
    } else {
      return k;
    }
    k.ok = true;
    return k;
  }
  if (!name.empty() && name.size() <= 4 && valid_utf8(name) &&
      utf8_complete_prefix(name) == name.size() &&
      static_cast<unsigned char>(name[0]) >= 0xC0) {
    k.key = 0;
    k.utf8 = name;
    k.ok = true;
  }
  return k;
}

uint16_t parse_key_mods(const Json *v) {
  if (!v || v->is_null())
    return 0;
  if (v->is_number_unsigned() || v->is_number_integer()) {
    auto n = parse_u64_val(*v);
    if (!n)
      throw Problem(ErrorCode::Invalid, "invalid uint16 field: mods");
    return uint16_t(*n);
  }
  uint16_t out = 0;
  auto one = [&](std::string s) {
    s = lower_ascii(trim_sv(s));
    if (s == "shift")
      out |= GHOSTTY_MODS_SHIFT;
    else if (s == "ctrl" || s == "control")
      out |= GHOSTTY_MODS_CTRL;
    else if (s == "alt" || s == "meta" || s == "option")
      out |= GHOSTTY_MODS_ALT;
    else if (s == "super" || s == "cmd")
      out |= GHOSTTY_MODS_SUPER;
    else if (!s.empty())
      throw Problem(ErrorCode::Invalid, "unknown modifier: " + s);
  };
  if (v->is_array()) {
    for (const auto &x : *v) {
      if (!x.is_string())
        throw Problem(ErrorCode::Invalid, "mods array elements must be strings");
      one(x.get<std::string>());
    }
    return out;
  }
  if (v->is_string()) {
    if (auto num = parse_u64_val(*v))
      return uint16_t(*num);
    const auto &s = v->get_ref<const std::string &>();
    size_t start = 0;
    while (start <= s.size()) {
      size_t sep = s.find_first_of("+,", start);
      one(s.substr(start, sep == s.npos ? s.npos : sep - start));
      if (sep == s.npos)
        break;
      start = sep + 1;
    }
    return out;
  }
  throw Problem(ErrorCode::Invalid, "invalid mods field");
}

Json json_labels(const std::vector<Label> &labels) {
  Json arr = Json::array();
  for (const auto &l : labels)
    arr.push_back({{"key", l.key}, {"value", l.value}});
  return arr;
}

std::vector<Label> parse_labels(const Json &req) {
  std::vector<Label> out;
  const Json *v = lookup_param(req, "labels");
  if (!v || !v->is_array())
    return out;
  for (const auto &el : *v) {
    if (!el.is_object())
      continue;
    Label l;
    if (el.contains("key") && el["key"].is_string())
      l.key = el["key"].get<std::string>();
    if (el.contains("value") && el["value"].is_string())
      l.value = el["value"].get<std::string>();
    out.push_back(std::move(l));
  }
  return out;
}

Json json_keep(const KeepSpec &k) {
  return {
      {"enabled", k.enabled},
      {"template_name", k.template_name},
      {"cwd", k.cwd},
      {"argv", k.argv},
      {"harness", k.harness},
      {"external_session_id", k.external_session_id},
  };
}

Json json_split_node(const SplitNode &n) {
  return {
      {"is_split", n.is_split},
      {"vertical", n.vertical},
      {"ratio_milli", n.ratio_milli},
      {"first", n.first},
      {"second", n.second},
      {"kind", pane_kind_str(n.kind)},
      {"session_id", u64_str(n.session_id.value)},
      {"buffer_id", u64_str(n.buffer_id.value)},
      {"pane_name", n.pane_name},
      {"keep", json_keep(n.keep)},
  };
}

Json json_space(const SpaceState &s) {
  Json order = Json::array();
  for (const auto &tid : s.tab_order)
    order.push_back(u64_str(tid.value));
  return {
      {"space_id", u64_str(s.space_id.value)},
      {"name", s.name},
      {"cwd", s.cwd},
      {"active_tab_id", u64_str(s.active_tab_id.value)},
      {"tab_order", std::move(order)},
      {"labels", json_labels(s.labels)},
      {"meta_json", s.meta_json},
  };
}

Json json_tab(const TabState &t) {
  TabState flat = t;
  flatten_tab_nodes(flat);
  Json nodes = Json::array();
  Json shells = Json::array();
  uint32_t active_idx =
      flat.nodes.empty()
          ? 0
          : std::min<uint32_t>(flat.active_leaf, uint32_t(flat.nodes.size() - 1));
  std::optional<uint64_t> active_sid;
  for (uint32_t i = 0; i < flat.nodes.size(); ++i) {
    const auto &n = flat.nodes[i];
    nodes.push_back(json_split_node(n));
    if (i == active_idx && n.kind == PaneKind::Terminal && n.session_id.value)
      active_sid = n.session_id.value;
    shells.push_back({
        {"session_id", u64_str(n.session_id.value)},
        {"pane_name", n.pane_name},
        {"kind", pane_kind_str(n.kind)},
        {"buffer_id", u64_str(n.buffer_id.value)},
        {"keep", json_keep(n.keep)},
    });
  }
  return {
      {"tab_id", u64_str(flat.tab_id.value)},
      {"space_id", u64_str(flat.space_id.value)},
      {"title", flat.title},
      {"pinned", flat.pinned},
      {"active_leaf", active_idx},
      {"active_shell_index", active_idx},
      {"active_session_id",
       active_sid ? Json(u64_str(*active_sid)) : Json(nullptr)},
      {"nodes", std::move(nodes)},
      {"shells", shells},
      {"panes", std::move(shells)},
      {"labels", json_labels(flat.labels)},
      {"meta_json", flat.meta_json},
  };
}

Json json_workspace(const WorkspaceState &ws) {
  Json spaces = Json::array();
  for (const auto &s : ws.spaces)
    spaces.push_back(json_space(s));
  Json tabs = Json::array();
  for (const auto &t : ws.tabs)
    tabs.push_back(json_tab(t));
  return {
      {"workspace_rev", u64_str(ws.workspace_rev)},
      {"active_space_id", u64_str(ws.active_space_id.value)},
      {"spaces", std::move(spaces)},
      {"tabs", std::move(tabs)},
  };
}

Json json_agent(const AgentStatusUpdate &a) {
  return {{"session_id", u64_str(a.session_id.value)},
          {"agent_state", agent_state_str(a.state)}, {"source", activity_source(a)},
          {"question_pending", question_pending(a)},
          {"detail", a.detail}, {"harness", a.harness},
          {"external_session_id", a.external_session_id}, {"seq", u64_str(a.seq)}};
}

Json json_buffer_reply(const Message &m) {
  if (auto *b = std::get_if<BufferSnapshot>(&m)) {
    bool truncated = b->text.size() > 1024 * 1024;
    return {{"id", u64_str(b->buffer_id.value)}, {"path", b->path},
            {"revision", u64_str(b->buffer_rev.value)}, {"dirty", b->dirty},
            {"cursor", b->cursor_byte_offset}, {"truncated", truncated},
            {"text", truncated ? "" : b->text}};
  }
  Json items = Json::array();
  if (auto *p = std::get_if<ProposalListing>(&m)) {
    for (const auto &proposal : p->proposals) {
      Json hunks = Json::array();
      for (const auto &h : proposal.hunks)
        hunks.push_back({{"start", h.start_byte}, {"end", h.end_byte},
                         {"index", h.index}, {"replacement", h.replacement_utf8}});
      items.push_back({{"proposal_id", u64_str(proposal.proposal_id)},
                       {"label", proposal.label}, {"hunks", std::move(hunks)}});
    }
  } else if (auto *h = std::get_if<BufferHighlights>(&m)) {
    for (const auto &s : h->spans)
      items.push_back(Json::array({s.start_byte, s.end_byte, unsigned(s.kind)}));
    return {{"revision", u64_str(h->buffer_rev.value)}, {"items", std::move(items)}};
  } else if (auto *d = std::get_if<BufferDiagnostics>(&m)) {
    for (const auto &v : d->items)
      items.push_back({{"line", v.line}, {"column", v.col}, {"end_line", v.end_line},
                       {"end_column", v.end_col}, {"severity", v.severity}, {"message", v.message}});
  } else if (auto *a = std::get_if<AnnotationsUpdated>(&m)) {
    for (const auto &v : a->items)
      items.push_back({{"line", v.line}, {"text", v.text}});
  } else {
    throw Problem(ErrorCode::Io, "unexpected buffer reply");
  }
  return {{"items", std::move(items)}};
}

Json json_terminal_info(const WsV2TerminalInfo &ti) {
  Json j = {
      {"session_id", u64_str(ti.summary.session_id.value)},
      {"cols", ti.summary.cols},
      {"rows", ti.summary.rows},
      {"alive", ti.summary.alive},
      {"exit_status", ti.summary.exit_status},
      {"generation", u64_str(ti.summary.generation.value)},
      {"attention", ti.attention},
      {"unread", ti.unread},
      {"agent_state", agent_state_str(ti.agent.state)},
      {"question_pending", question_pending(ti.agent)},
      {"detail", ti.agent.detail},
      {"harness", ti.agent.harness},
      {"external_session_id", ti.agent.external_session_id},
  };
  if (ti.created_at_ms > 0)
    j["created_at_ms"] = ti.created_at_ms;
  if (ti.last_activity_ms > 0)
    j["last_activity_ms"] = ti.last_activity_ms;
  return j;
}

Json json_terminal_summary(const TerminalSummary &s) {
  return {
      {"session_id", u64_str(s.session_id.value)},
      {"cols", s.cols},
      {"rows", s.rows},
      {"alive", s.alive},
      {"exit_status", s.exit_status},
      {"generation", u64_str(s.generation.value)},
  };
}

Json json_prompt_v2(const PromptV2Opened &p) {
  const PromptQuestionSpec *q0 = p.questions.empty() ? nullptr : &p.questions[0];
  Json v1_options = Json::array();
  if (q0) {
    for (const auto &o : q0->options)
      v1_options.push_back(o.label);
  }
  Json qs = Json::array();
  for (const auto &q : p.questions) {
    Json opts = Json::array();
    for (const auto &o : q.options) {
      opts.push_back({
          {"label", o.label},
          {"description", o.description},
          {"recommended", o.recommended},
      });
    }
    qs.push_back({
        {"id", q.id},
        {"header", q.header},
        {"question", q.question},
        {"options", std::move(opts)},
        {"multi_select", q.multi_select},
        {"allow_custom", q.allow_custom},
        {"custom_placeholder", q.custom_placeholder},
    });
  }
  return {
      {"daemon_id", u64_str(p.daemon_id.value)},
      {"session_id", u64_str(p.session_id.value)},
      {"prompt_id", u64_str(p.prompt_id)},
      {"prompt_epoch", u64_str(p.prompt_epoch)},
      {"question", q0 ? q0->question : p.title},
      {"options", std::move(v1_options)},
      {"schema_version", 2},
      {"title", p.title},
      {"multi_select", q0 ? q0->multi_select : false},
      {"allow_custom", q0 ? q0->allow_custom : true},
      {"custom_placeholder", q0 ? q0->custom_placeholder : std::string{}},
      {"questions", std::move(qs)},
  };
}

Json json_prompt(const PromptOpened &p) {
  return json_prompt_v2(upgrade_prompt_v1(p));
}

Json json_prompt_result_v2(const PromptV2Result &r) {
  Json ans_arr = Json::array();
  for (const auto &a : r.answers) {
    ans_arr.push_back({
        {"id", a.id},
        {"question_index", a.question_index},
        {"option_index", a.option_index},
        {"selected_indices", a.selected_indices},
        {"selected_labels", a.selected_labels},
        {"custom_text", a.custom_text},
        {"answer", a.answer},
    });
  }
  Json sel_indices = Json::array();
  std::string custom_text;
  if (!r.answers.empty()) {
    sel_indices = r.answers[0].selected_indices;
    custom_text = r.answers[0].custom_text;
  }
  return {
      {"prompt_id", u64_str(r.prompt_id)},
      {"prompt_epoch", u64_str(r.prompt_epoch)},
      {"status", r.status},
      {"option_index", r.option_index},
      {"selected_indices", std::move(sel_indices)},
      {"custom_text", std::move(custom_text)},
      {"answers", std::move(ans_arr)},
  };
}

Json json_prompt_result(const PromptResult &r) {
  return json_prompt_result_v2(upgrade_result_v1(r));
}

Json json_fleet_peer(const FleetPeerInfo &p) {
  return {
      {"id", p.id},
      {"label", p.label.empty() ? p.id : p.label},
      {"local", false},
      {"state", fleet_state_str(p.state)},
      {"daemon_id", u64_str(p.daemon_id.value)},
      {"transport", p.transport},
      {"active_target", p.active_target},
      {"rtt_ms", p.rtt_ms},
      {"error", p.error},
  };
}

std::string row_plain_text(const Row &row) {
  std::string out;
  for (const auto &c : row.cells) {
    if (c.wide == 2)
      continue;
    if (c.grapheme.empty()) {
      out.push_back(' ');
    } else {
      for (uint32_t cp : c.grapheme)
        append_utf8_cp(out, cp);
    }
  }
  while (!out.empty() && out.back() == ' ')
    out.pop_back();
  return out;
}

Json json_terminal_frame(const TerminalFrame &f) {
  Json rows = Json::array();
  for (const auto &r : f.changed) {
    rows.push_back({{"y", r.y}, {"text", row_plain_text(r)}});
  }
  return {
      {"session_id", u64_str(f.session_id.value)},
      {"generation", u64_str(f.generation.value)},
      {"is_snapshot", f.is_full_snapshot},
      {"cols", f.cols},
      {"rows", f.rows},
      {"alt_screen", f.active_screen != 0},
      {"cursor",
       {{"x", f.cursor.x},
        {"y", f.cursor.y},
        {"visible", f.cursor.visible},
        {"style", f.cursor.style}}},
      {"dirty_rows", std::move(rows)},
  };
}

std::string map_error_code(ErrorCode code, const std::string &msg) {
  if (code == ErrorCode::Limit && msg == image_storage_full)
    return "image_storage_full";
  if (code == ErrorCode::Version && msg == image_peer_unsupported)
    return "image_unsupported";
  if (msg.find("permission_denied") != std::string::npos)
    return "permission_denied";
  switch (code) {
  case ErrorCode::Missing:
    return "not_found";
  case ErrorCode::Io:
    if (msg.find("outcome unknown") != std::string::npos)
      return "outcome_unknown";
    return "io";
  case ErrorCode::RevisionConflict:
    return "revision_conflict";
  case ErrorCode::Invalid:
  case ErrorCode::Version:
  case ErrorCode::Limit:
  default:
    return "invalid";
  }
}

struct EncodedEvent {
  std::string name;
  uint64_t required_scope{Scope::None};
  Json payload;
};

std::optional<EncodedEvent> translate_message_to_event(const Message &msg) {
  if (const auto *ws = std::get_if<WorkspaceStateUpdated>(&msg)) {
    return EncodedEvent{"workspace.updated", Scope::WorkspaceRead,
                        json_workspace(ws->state)};
  }
  if (const auto *lc = std::get_if<TerminalLifecycleEvent>(&msg)) {
    std::string name;
    switch (lc->kind) {
    case TerminalLifecycleKind::Created:
      name = "terminal.created";
      break;
    case TerminalLifecycleKind::Exited:
      name = "terminal.exited";
      break;
    case TerminalLifecycleKind::Detached:
      name = "terminal.detached";
      break;
    case TerminalLifecycleKind::Removed:
      name = "terminal.removed";
      break;
    default:
      return std::nullopt;
    }
    return EncodedEvent{
        std::move(name), Scope::TermMeta,
        Json{{"session_id", u64_str(lc->session_id.value)},
             {"exit_status", lc->exit_status},
             {"workspace_rev", u64_str(lc->workspace_rev)},
             {"cause", lc->cause}}};
  }
  if (const auto *st = std::get_if<TerminalStatusUpdate>(&msg)) {
    return EncodedEvent{
        "terminal.status", Scope::TermMeta,
        Json{{"session_id", u64_str(st->session_id.value)},
             {"attention", st->attention},
             {"unread", st->unread},
             {"alive", st->alive},
             {"exit_status", st->exit_status}}};
  }
  if (const auto *po2 = std::get_if<PromptV2Opened>(&msg)) {
    return EncodedEvent{"prompt.created", Scope::PromptRead,
                        json_prompt_v2(*po2)};
  }
  if (const auto *po = std::get_if<PromptOpened>(&msg)) {
    return EncodedEvent{"prompt.created", Scope::PromptRead, json_prompt(*po)};
  }
  if (const auto *pr2 = std::get_if<PromptV2Result>(&msg)) {
    return EncodedEvent{"prompt.resolved", Scope::PromptRead,
                        json_prompt_result_v2(*pr2)};
  }
  if (const auto *pr = std::get_if<PromptResult>(&msg)) {
    return EncodedEvent{"prompt.resolved", Scope::PromptRead,
                        json_prompt_result(*pr)};
  }
  return std::nullopt;
}

std::string read_small_text_file(const std::string &path, size_t max_bytes) {
  Fd fd(::open(path.c_str(), O_RDONLY | O_CLOEXEC | O_NONBLOCK));
  if (fd.fd < 0)
    throw Problem(ErrorCode::Missing,
                  "cannot open file '" + path + "': " + std::strerror(errno));
  struct stat st {};
  if (::fstat(fd.fd, &st) != 0 || !S_ISREG(st.st_mode))
    throw Problem(ErrorCode::Invalid, "not a regular file: " + path);
  if (st.st_size < 0 || static_cast<size_t>(st.st_size) > max_bytes)
    throw Problem(ErrorCode::Limit, "file exceeds size limit: " + path);
  std::string out;
  out.reserve(static_cast<size_t>(st.st_size));
  char buf[8192];
  for (;;) {
    ssize_t n = ::read(fd.fd, buf, sizeof(buf));
    if (n < 0 && errno == EINTR)
      continue;
    if (n < 0)
      throw Problem(ErrorCode::Io,
                    "read failed for '" + path + "': " + std::strerror(errno));
    if (n == 0)
      break;
    if (out.size() + static_cast<size_t>(n) > max_bytes)
      throw Problem(ErrorCode::Limit, "file grew past size limit: " + path);
    out.append(buf, static_cast<size_t>(n));
  }
  return out;
}

Json json_config_conflict(const ConfigConflict &c) {
  return {
      {"ns", c.ns},
      {"current_revision", c.current_revision},
      {"current_sha256", c.current_sha256},
      {"incoming_revision", c.incoming_revision},
      {"incoming_sha256", c.incoming_sha256},
      {"incoming_parent_sha256", c.incoming_parent_sha256},
      {"incoming_publisher", c.incoming_publisher},
      {"incoming_key_id", c.incoming_key_id},
      {"diff_keys", c.diff_keys},
  };
}

Json json_cached_release(const CachedRelease &cr) {
  Json mj = Json::parse(canonical_signed_manifest_json(cr.manifest), nullptr,
                        false);
  return {
      {"manifest", std::move(mj)},
      {"binary_path", cr.binary_path},
      {"manifest_path", cr.manifest_path},
      {"total_bytes", cr.total_bytes},
      {"mtime_ms", cr.mtime_ms},
  };
}

bool run_staged_self_check(const std::string &staged_bin,
                           const std::string &state_dir, Json &out_report,
                           std::string &out_error, std::stop_token cancel) {
  if (cancel.stop_requested())
    throw Problem(ErrorCode::Io, "mesh operation cancelled");
  std::vector<std::string> argv_s{staged_bin, "--self-check"};
  if (!state_dir.empty()) {
    argv_s.push_back("--checkpoint");
    argv_s.push_back(state_dir);
  }
  std::vector<char *> cargv;
  for (auto &s : argv_s)
    cargv.push_back(s.data());
  cargv.push_back(nullptr);

  int pipefd[2]{-1, -1};
  if (::pipe2(pipefd, O_CLOEXEC | O_NONBLOCK) != 0) {
    out_error = std::string("pipe2 failed: ") + std::strerror(errno);
    return false;
  }

  WorkerChild child;
  pid_t pid = child.start();
  if (pid < 0) {
    out_error = std::string("fork failed: ") + std::strerror(errno);
    ::close(pipefd[0]);
    ::close(pipefd[1]);
    return false;
  }

  if (pid == 0) {
    ::setpgid(0, 0);
    sigset_t empty;
    sigemptyset(&empty);
    ::sigprocmask(SIG_SETMASK, &empty, nullptr);
    ::signal(SIGPIPE, SIG_DFL);
    int devnull = ::open("/dev/null", O_RDONLY);
    if (devnull >= 0) {
      ::dup2(devnull, STDIN_FILENO);
      ::close(devnull);
    }
    ::dup2(pipefd[1], STDOUT_FILENO);
    ::dup2(pipefd[1], STDERR_FILENO);
    ::close(pipefd[0]);
    ::close(pipefd[1]);

    ::execv(staged_bin.c_str(), cargv.data());
    ::_exit(127);
  }

  ::close(pipefd[1]);
  Fd read_fd(pipefd[0]);

  std::string output;
  auto drain = [&]() {
    constexpr size_t kCap = 32768;
    char buf[4096];
    for (int i = 0; i < 16; ++i) {
      ssize_t n = ::read(read_fd.fd, buf, sizeof(buf));
      if (n > 0) {
        if (output.size() < kCap) {
          size_t take = std::min(static_cast<size_t>(n), kCap - output.size());
          output.append(buf, take);
        }
        continue;
      }
      if (n < 0 && errno == EINTR)
        continue;
      break;
    }
  };

  auto now_mono = []() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(
               std::chrono::steady_clock::now().time_since_epoch())
        .count();
  };
  int64_t deadline = now_mono() + 10'000;
  int status = 0;
  bool exited = false;
  for (;;) {
    int w = child.poll_exit(status);
    if (w == 1) {
      exited = true;
      break;
    }
    if (w < 0 && errno != EINTR) {
      out_error = std::string("waitpid failed: ") + std::strerror(errno);
      break;
    }
    drain();
    int64_t now = now_mono();
    if (now >= deadline || cancel.stop_requested()) {
      child.kill_group(); // SIGCHLD owns any remaining reap.
      drain();
      out_error = cancel.stop_requested() ? "staged --self-check cancelled"
                                          : "staged --self-check timed out";
      return false;
    }
    pollfd pfd{read_fd.fd, POLLIN, 0};
    ::poll(&pfd, 1, static_cast<int>(std::min<int64_t>(25, deadline - now)));
  }
  drain();

  if (!exited)
    return false;
  if (!WIFEXITED(status) || WEXITSTATUS(status) != 0) {
    int code = WIFEXITED(status) ? WEXITSTATUS(status) : -1;
    out_error = "staged --self-check exited " + std::to_string(code);
    if (!output.empty())
      out_error += ": " + trim_sv(output);
    return false;
  }

  Json parsed = Json::parse(output, nullptr, false);
  if (!parsed.is_object() || !parsed.value("ok", false)) {
    out_error = "staged --self-check reported ok=false";
    if (!output.empty())
      out_error += ": " + trim_sv(output);
    return false;
  }
  out_report = std::move(parsed);
  return true;
}

bool spawn_detached_updater_apply(const std::string &staged_bin,
                                  const std::string &sha256,
                                  const std::string &release_id,
                                  const std::string &release_root,
                                  const std::string &state_dir,
                                  const std::string &socket_path,
                                  std::string &out_error) {
  std::error_code ec;
  std::string self_exe;
  auto current_bin = std::filesystem::path(release_root) / "current" / "side2d";
  if (std::filesystem::exists(current_bin, ec) && !ec) {
    self_exe = std::filesystem::canonical(current_bin, ec).string();
  }
  if (self_exe.empty()) {
    self_exe = std::filesystem::read_symlink("/proc/self/exe", ec).string();
  }
  if (self_exe.empty()) {
    out_error = "cannot resolve side2d executable path for updater";
    return false;
  }

  std::vector<std::string> args{
      self_exe,         "updater",        "apply",
      "--candidate",    staged_bin,       "--sha256",
      sha256,           "--release-id",   release_id,
      "--release-root", release_root,     "--state-dir",
      state_dir,        "--socket",       socket_path,
  };
  if (const char *rcmd = std::getenv("SIDE2_UPDATER_RESTART_CMD");
      rcmd && *rcmd) {
    args.push_back("--restart-cmd");
    args.emplace_back(rcmd);
  }
  if (const char *v = std::getenv("SIDE2_UPDATER_CRASH_DETECT_MS"); v && *v) {
    args.push_back("--crash-detect-ms");
    args.emplace_back(v);
  }
  if (const char *v = std::getenv("SIDE2_UPDATER_READY_TIMEOUT_MS"); v && *v) {
    args.push_back("--ready-timeout-ms");
    args.emplace_back(v);
  }
  if (const char *v = std::getenv("SIDE2_UPDATER_STABILITY_MS"); v && *v) {
    args.push_back("--stability-ms");
    args.emplace_back(v);
  }

  std::filesystem::create_directories(release_root, ec);
  std::string log_path =
      (std::filesystem::path(release_root) / "updater.log").string();

  pid_t mid = ::fork();
  if (mid < 0) {
    out_error = std::string("fork failed: ") + std::strerror(errno);
    return false;
  }
  if (mid == 0) {
    ::setsid();
    sigset_t empty;
    sigemptyset(&empty);
    ::sigprocmask(SIG_SETMASK, &empty, nullptr);
    ::signal(SIGPIPE, SIG_DFL);
    pid_t grand = ::fork();
    if (grand < 0)
      ::_exit(1);
    if (grand > 0)
      ::_exit(0);

    int devnull = ::open("/dev/null", O_RDONLY);
    if (devnull >= 0) {
      ::dup2(devnull, STDIN_FILENO);
      ::close(devnull);
    }
    int logfd = ::open(log_path.c_str(), O_WRONLY | O_CREAT | O_APPEND, 0600);
    if (logfd < 0)
      logfd = ::open("/dev/null", O_WRONLY);
    if (logfd >= 0) {
      ::dup2(logfd, STDOUT_FILENO);
      ::dup2(logfd, STDERR_FILENO);
      if (logfd > STDERR_FILENO)
        ::close(logfd);
    }

    std::vector<char *> cargv;
    cargv.reserve(args.size() + 1);
    for (auto &a : args)
      cargv.push_back(a.data());
    cargv.push_back(nullptr);
    ::execv(self_exe.c_str(), cargv.data());
    ::_exit(127);
  }

  int status = 0;
  while (::waitpid(mid, &status, 0) < 0 && errno == EINTR) {
  }
  if (!WIFEXITED(status) || WEXITSTATUS(status) != 0) {
    out_error = "failed to spawn detached updater helper";
    return false;
  }
  return true;
}

} // namespace

Bytes encode_s2f2_frame(const TerminalFrame &frame) {
  Bytes out;
  out.reserve(32 + frame.changed.size() * 64);

  // 32-byte little-endian header
  out.push_back('S');
  out.push_back('2');
  out.push_back('F');
  out.push_back('2');
  uint8_t flags = 0;
  if (frame.is_full_snapshot)
    flags |= 1u << 0;
  if (frame.active_screen != 0)
    flags |= 1u << 1;
  if (frame.cursor.visible)
    flags |= 1u << 2;
  out.push_back(flags);
  out.push_back(frame.cursor.style);
  put_u16_le(out, frame.cols);
  put_u16_le(out, frame.rows);
  put_u16_le(out, frame.cursor.x);
  put_u16_le(out, frame.cursor.y);
  uint16_t dirty_count = uint16_t(
      std::min<size_t>(frame.changed.size(), 65535u));
  put_u16_le(out, dirty_count);
  put_u64_le(out, frame.session_id.value);
  put_u64_le(out, frame.generation.value);

  struct Run {
    CellStyle style;
    uint16_t repeat_or_len{};
    std::string text; // empty => repeat_or_len spaces of this style
  };

  for (uint16_t ri = 0; ri < dirty_count; ++ri) {
    const auto &row = frame.changed[ri];
    std::vector<Run> runs;
    runs.reserve(8);
    for (const auto &cell : row.cells) {
      CellStyle st{cell.fg, cell.bg, cell.attrs, cell.underline, cell.wide};
      bool is_space = cell.grapheme.empty() ||
                      (cell.grapheme.size() == 1 && cell.grapheme[0] == 0x20);
      if (is_space) {
        if (!runs.empty() && runs.back().text.empty() &&
            runs.back().style == st && runs.back().repeat_or_len < 65535u) {
          ++runs.back().repeat_or_len;
        } else {
          runs.push_back(Run{st, 1, {}});
        }
      } else {
        std::string utf8;
        for (uint32_t cp : cell.grapheme)
          append_utf8_cp(utf8, cp);
        if (!runs.empty() && !runs.back().text.empty() &&
            runs.back().style == st && runs.back().repeat_or_len < 65535u &&
            runs.back().text.size() + utf8.size() <= 65535u) {
          runs.back().text.append(utf8);
          ++runs.back().repeat_or_len;
        } else {
          if (utf8.size() > 65535u)
            utf8.resize(65535u);
          runs.push_back(Run{st, 1, std::move(utf8)});
        }
      }
      if (runs.size() >= 65535u)
        break;
    }

    put_u16_le(out, uint16_t(row.y));
    put_u16_le(out, uint16_t(runs.size()));
    for (const auto &r : runs) {
      const auto &fg = r.style.fg;
      const auto &bg = r.style.bg;
      out.push_back(uint8_t(fg.tag));
      out.push_back(fg.tag == ColorTag::Palette ? fg.index : fg.r);
      out.push_back(fg.g);
      out.push_back(fg.b);
      out.push_back(uint8_t(bg.tag));
      out.push_back(bg.tag == ColorTag::Palette ? bg.index : bg.r);
      out.push_back(bg.g);
      out.push_back(bg.b);
      out.push_back(r.style.attrs);
      out.push_back(r.style.underline);
      out.push_back(r.style.wide);
      out.push_back(0); // reserved
      put_u16_le(out, r.repeat_or_len);
      put_u16_le(out, uint16_t(r.text.size()));
      if (!r.text.empty())
        out.insert(out.end(), r.text.begin(), r.text.end());
    }
  }
  return out;
}

// Opt-in only. Keep the v2 header and the real session ID unchanged.
static Bytes stream_frame(const TerminalFrame &frame, uint64_t stream_id) {
  Bytes bytes = encode_s2f2_frame(frame);
  if (stream_id) {
    bytes[4] |= 8;
    put_u64_le(bytes, stream_id);
  }
  return bytes;
}

struct WsV2Server::Impl {
  struct AttachedTerm {
    bool binary_frames{false};
    Generation last_sent{};
    uint64_t stream_id{};
  };

  struct RemoteAttachedTerm {
    bool binary_frames{false};
    uint64_t stream_id{};
    uint64_t snapshot_request{};
  };

  struct PendingAttach {
    SessionId sid;
    uint64_t deadline_ms;
    Json req_id;
    std::string scope;
  };

  struct TranscriptRequest {
    Json req_id;
    uint64_t sid{}, from_epoch{}, from_cursor{};
    size_t limit{};
    std::string harness, peer, path;
    uint64_t deadline_ms{};
  };

  struct LocalLookup {
    TranscriptRequest request;
    std::stop_source cancel;
  };

  struct PeerBinding {
    uint64_t peer_cookie{};
    std::string peer_id;
    uint64_t next_req_id{1};
    bool has_lifecycle_events{false};
    std::map<SessionId, RemoteAttachedTerm> attached;
    std::map<uint64_t, PendingAttach> pending_attach_reqs;
    std::map<uint64_t, std::vector<TranscriptRequest>> transcript_replies;
  };

  struct Client {
    Fd sock;
    uint64_t cookie{};
    CallerContext caller;
    bool is_network{};
    bool use_tls{};
    bool tls_ready{};
    TlsChannel tls;
    uint64_t handshake_deadline{};
    uint64_t ping_at{}, pong_by{}, drain_by{};
    bool upgraded{};
    bool closing{};
    bool drop{};

    Bytes rx;
    bool frag_active{};
    uint8_t frag_opcode{};
    std::string frag_buf;

    std::deque<std::shared_ptr<const Bytes>> tx;
    size_t tx_offset{};
    size_t tx_queued{};

    std::map<SessionId, AttachedTerm> attached;
    std::set<SessionId> pending_frames;
    uint64_t last_frame_ms{};
    std::map<std::string, PeerBinding> peer_bindings;
    std::map<uint64_t, LocalLookup> local_lookups;
    uint64_t next_lookup{};
  };

  int ep{-1};
  std::string sock_path;
  WsV2Host host;
  Fd sock_lock;
  Fd listener;
  bool bound{};
  Fd tcp_listener, tls_listener;
  std::string bound_tcp_addr, bound_tls_addr;
  MeshTlsContext tls_ctx;
  uint64_t next_cookie{1};
  uint64_t next_peer_cookie{kWsV2FleetCookieBase + 1};
  std::map<int, Client> clients;
  bool in_client_dispatch{false};

  // Exactly one outbound mesh operation. Worker code owns its inputs and
  // may only use the immutable identity and synchronized release stores.
  // Only the daemon loop may commit results or touch clients.
  struct MeshCall;
  using MeshFinish = std::function<Json(MeshCall &)>;
  using MeshWork = std::function<MeshFinish(std::stop_token)>;
  struct MeshCall {
    int fd;
    uint64_t cookie;
    Json id;
    CallerContext caller;
    std::string host, method, scope, target;
    std::stop_source cancel;
    std::future<MeshFinish> result;

    // A completion may start a second phase after the daemon has rechecked
    // the caller and current trust policy. There is never a pending queue.
    void start(MeshWork work) {
      result =
          std::async(std::launch::async, std::move(work), cancel.get_token());
    }
  };
  std::optional<MeshCall> mesh_call;

  struct TranscriptSubInfo {
    uint64_t sub_id{};
    uint64_t client_cookie{};
    uint64_t session_id{};
    std::string harness;
    std::string canonical_path;
    std::string peer;
    std::string remote_path;
  };
  TranscriptStreamManager transcript_mgr;
  uint64_t next_transcript_sub_id{1};
  std::map<uint64_t, TranscriptSubInfo> transcript_subs;
  std::map<std::string, size_t> transcript_path_refs;

  static constexpr uint64_t kActivityNotifyIntervalMs = 2000;
  struct ActivityThrottle {
    uint64_t last_emit_mono_ms{};
    int64_t last_emit_wall_ms{};
    bool pending{};
    TerminalTimestamps pending_ts{};
  };
  std::map<SessionId, ActivityThrottle> activity_throttle;

  void attach_terminal_timestamps(Json &payload, SessionId sid) const {
    if (!sid.value || !host.terminal_timestamps)
      return;
    if (auto ts = host.terminal_timestamps(sid)) {
      if (ts->created_at_ms > 0)
        payload["created_at_ms"] = ts->created_at_ms;
      if (ts->last_activity_ms > 0)
        payload["last_activity_ms"] = ts->last_activity_ms;
    }
  }

  void record_activity_emitted(SessionId sid, const Json &payload) {
    if (!sid.value)
      return;
    auto it = payload.find("last_activity_ms");
    if (it == payload.end() || !it->is_number_integer())
      return;
    int64_t wall = it->get<int64_t>();
    if (wall <= 0)
      return;
    auto &st = activity_throttle[sid];
    st.last_emit_mono_ms = host.now_ms ? host.now_ms() : 0;
    if (wall > st.last_emit_wall_ms)
      st.last_emit_wall_ms = wall;
    if (st.pending && st.pending_ts.last_activity_ms <= st.last_emit_wall_ms)
      st.pending = false;
  }

  void emit_activity_status(SessionId sid, const TerminalTimestamps &ts,
                            uint64_t now_mono) {
    auto &st = activity_throttle[sid];
    st.last_emit_mono_ms = now_mono;
    if (ts.last_activity_ms > st.last_emit_wall_ms)
      st.last_emit_wall_ms = ts.last_activity_ms;
    st.pending = false;
    if (clients.empty() || ts.last_activity_ms <= 0)
      return;
    std::string local_host = local_host_id();
    uint64_t cur = host.current_cursor ? host.current_cursor() : 0;
    const WorkspaceState *cur_ws = host.workspace ? &host.workspace() : nullptr;
    std::optional<uint64_t> owning_sp =
        cur_ws ? find_session_space_id(*cur_ws, sid) : std::nullopt;
    Json payload{{"session_id", u64_str(sid.value)}};
    if (ts.created_at_ms > 0)
      payload["created_at_ms"] = ts.created_at_ms;
    payload["last_activity_ms"] = ts.last_activity_ms;
    std::shared_ptr<const Bytes> frame;
    for (auto &[fd, c] : clients) {
      if (!c.upgraded || c.drop || c.closing)
        continue;
      if (!has_scopes(c.caller, Scope::TermMeta))
        continue;
      if (!allows_host(c.caller, local_host))
        continue;
      if (!allows_session(c.caller, sid.value, owning_sp))
        continue;
      if (!frame) {
        Json env = make_event_envelope("terminal.status", cur, local_host,
                                       payload);
        frame = std::make_shared<const Bytes>(build_ws_text(env.dump()));
      }
      queue_raw(c, frame);
    }
    cleanup_dropped();
  }

  uint64_t get_wall_now_ms() const {
    if (host.wall_now_ms)
      return host.wall_now_ms();
    return uint64_t(std::chrono::duration_cast<std::chrono::milliseconds>(
                        std::chrono::system_clock::now().time_since_epoch())
                        .count());
  }

  std::string local_host_id() const {
    return host.peer_id ? host.peer_id() : std::string("local");
  }

  std::string resolve_peer_id(const std::string &target) const {
    if (!host.list_fleet_peers)
      return target;
    std::string trimmed = trim_sv(target);
    auto listing = host.list_fleet_peers();
    for (const auto &p : listing.peers) {
      if (p.id == trimmed)
        return p.id;
    }
    std::string needle = lower_ascii(trimmed);
    for (const auto &p : listing.peers) {
      if (lower_ascii(p.id) == needle || lower_ascii(p.label) == needle)
        return p.id;
    }
    return target;
  }

  void audit(const CallerContext &ctx, std::string_view target_host,
             std::string_view op, std::string_view scope,
             std::string_view target, std::string_view decision,
             std::string_view outcome) const {
    if (!host.audit_log)
      return;
    AuditEntry e;
    e.ts_ms = get_wall_now_ms();
    e.principal = ctx.principal.empty() ? "anonymous" : ctx.principal;
    e.token_id = ctx.token_id;
    e.host = target_host.empty() ? local_host_id() : std::string(target_host);
    e.op = std::string(op);
    e.scope = std::string(scope);
    e.target = std::string(target);
    e.decision = std::string(decision);
    e.outcome = std::string(outcome);
    (void)host.audit_log->record(e);
  }

  Impl(int epoll_fd, std::string path, WsV2Host h)
      : ep(epoll_fd), sock_path(std::move(path)), host(std::move(h)) {
    if (!sock_path.empty()) {
      auto addr = address(sock_path);
      private_directory(std::filesystem::path(sock_path).parent_path().string());
      sock_lock = lock_file(sock_path + ".lock");
      struct stat st{};
      if (lstat(sock_path.c_str(), &st) == 0) {
        if (!S_ISSOCK(st.st_mode) || st.st_uid != geteuid())
          throw Problem(ErrorCode::Invalid,
                        "existing ws-unix path is not an owned socket");
        sys_check(unlink(sock_path.c_str()) == 0, "remove stale ws-unix socket");
      }
      listener =
          Fd(socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0));
      sys_check(listener.fd >= 0, "ws-unix socket");
      sys_check(bind(listener.fd, reinterpret_cast<sockaddr *>(&addr),
                     sizeof(addr)) == 0,
                "ws-unix bind");
      bound = true;
      sys_check(chmod(sock_path.c_str(), 0600) == 0 &&
                    listen(listener.fd, 32) == 0,
                "ws-unix listen");
      epoll_ctl_fd(listener.fd, EPOLLIN, EPOLL_CTL_ADD);
      SIDE2_LOG_INFO("ws_v2", "listening on local UDS " << sock_path);
    }
    if (!host.tls.listen_addr.empty() || !host.tls.cert_path.empty() ||
        !host.tls.key_path.empty()) {
      tls_ctx = MeshTlsContext::make_tls_server_files(host.tls.cert_path,
                                                       host.tls.key_path);
    } else if (host.tcp_tls) {
      if (!host.host_identity)
        throw Problem(ErrorCode::Invalid, "--ws-v2-tls requires a host identity");
      tls_ctx = MeshTlsContext::make_tls_server(*host.host_identity);
    }
    if (!host.tls.listen_addr.empty()) {
      tls_listener = bind_ws_tcp_listener(host.tls.listen_addr, bound_tls_addr, true);
      epoll_ctl_fd(tls_listener.fd, EPOLLIN, EPOLL_CTL_ADD);
      SIDE2_LOG_INFO("ws_v2", "listening on WSS " << bound_tls_addr << " (TLS 1.3)");
    }
    if (!host.tcp_listen_addr.empty()) {
      tcp_listener = bind_ws_tcp_listener(host.tcp_listen_addr, bound_tcp_addr,
                                          host.tcp_tls || host.tls.allow_cleartext);
      epoll_ctl_fd(tcp_listener.fd, EPOLLIN, EPOLL_CTL_ADD);
      SIDE2_LOG_INFO("ws_v2", "listening on network TCP "
                                  << bound_tcp_addr
                                  << (host.tcp_tls ? " (TLS 1.3)" : " (cleartext WS)"));
      if (!host.tcp_tls)
        SIDE2_LOG_WARN("ws_v2", "cleartext WS needs an encrypted route or a local tunnel");
    }
  }

  ~Impl() {
    if (mesh_call) {
      mesh_call->cancel.request_stop();
      mesh_call.reset(); // Join before tearing down the host.
    }
    for (auto &[fd, c] : clients) {
      cleanup_client_peers(c);
      if (ep >= 0 && fd >= 0)
        epoll_ctl(ep, EPOLL_CTL_DEL, fd, nullptr);
    }
    clients.clear();
    if (ep >= 0 && listener.fd >= 0)
      epoll_ctl(ep, EPOLL_CTL_DEL, listener.fd, nullptr);
    if (ep >= 0 && tcp_listener.fd >= 0)
      epoll_ctl(ep, EPOLL_CTL_DEL, tcp_listener.fd, nullptr);
    if (ep >= 0 && tls_listener.fd >= 0)
      epoll_ctl(ep, EPOLL_CTL_DEL, tls_listener.fd, nullptr);
    if (bound)
      unlink(sock_path.c_str());
  }

  void epoll_ctl_fd(int fd, uint32_t events, int op = EPOLL_CTL_MOD) {
    if (ep < 0 || fd < 0)
      return;
    epoll_event e{};
    e.events = events;
    e.data.fd = fd;
    epoll_ctl(ep, op, fd, &e);
  }

  void arm(Client &c) {
    if (c.use_tls && !c.tls_ready) {
      uint32_t ev = EPOLLRDHUP | (c.tls.want_write() ? EPOLLOUT : EPOLLIN);
      epoll_ctl_fd(c.sock.fd, ev, EPOLL_CTL_MOD);
      return;
    }
    uint32_t ev = (c.closing ? 0u : (EPOLLIN | EPOLLRDHUP)) |
                  (!c.tx.empty() ? EPOLLOUT : 0u);
    if (c.use_tls) {
      if (c.tls.want_read())
        ev |= EPOLLIN;
      if (c.tls.want_write())
        ev |= EPOLLOUT;
    }
    epoll_ctl_fd(c.sock.fd, ev, EPOLL_CTL_MOD);
  }

  bool queue_raw(Client &c, std::shared_ptr<const Bytes> blob,
                 bool is_control = false) {
    if (c.drop)
      return false;
    if (c.closing && !is_control)
      return false;
    // Pongs and closing frames share the same byte budget as data.
    const size_t room = kMaxClientSendQueue -
                        std::min(c.tx_queued, kMaxClientSendQueue);
    if (blob->size() > room) {
      // Queue overflow: try to emit a clean WS Close (1011) if room, then close.
      if (c.upgraded) {
        auto cl = std::make_shared<const Bytes>(
            build_ws_close(1011, "send queue overflow"));
        if (cl->size() <= room) {
          c.tx_queued += cl->size();
          c.tx.push_back(std::move(cl));
        }
      }
      c.closing = true;
      if (c.tx.empty())
        c.drop = true;
      arm(c);
      return false;
    }
    bool first = c.tx.empty();
    if (first)
      c.drain_by = host.now_ms() + 30000;
    c.tx_queued += blob->size();
    c.tx.push_back(std::move(blob));
    if (first)
      arm(c);
    return true;
  }

  void send_json(Client &c, const Json &j) {
    std::string dumped = j.dump();
    queue_raw(c, std::make_shared<const Bytes>(build_ws_text(dumped)));
  }

  void send_close_and_drop(Client &c, uint16_t code,
                           std::string_view reason = {}) {
    if (c.closing || c.drop)
      return;
    if (c.upgraded) {
      queue_raw(c, std::make_shared<const Bytes>(build_ws_close(code, reason)),
                /*is_control=*/true);
    }
    c.closing = true;
    arm(c);
  }

  void send_http_error(Client &c, int status, const char *status_text,
                       const char *body, const char *extra_headers = "") {
    std::string resp = "HTTP/1.1 " + std::to_string(status) + " " +
                       status_text +
                       "\r\nContent-Type: text/plain\r\nConnection: close\r\n" +
                       extra_headers + "Content-Length: " +
                       std::to_string(std::strlen(body)) + "\r\n\r\n" + body;
    auto b = std::make_shared<const Bytes>(resp.begin(), resp.end());
    queue_raw(c, std::move(b), /*is_control=*/true);
    c.closing = true;
    arm(c);
  }

  Json build_hosts_json(const CallerContext &caller) const {
    Json arr = Json::array();
    std::string local_id = local_host_id();
    if (allows_host(caller, local_id)) {
      arr.push_back({
          {"id", local_id},
          {"label", local_id},
          {"local", true},
          {"state", "connected"},
          {"daemon_id", u64_str(host.daemon_id().value)},
          {"transport", "local"},
          {"active_target", sock_path},
          {"rtt_ms", 0},
          {"error", ""},
      });
    }
    if (host.list_fleet_peers) {
      auto listing = host.list_fleet_peers();
      for (const auto &p : listing.peers) {
        if (allows_host(caller, p.id)) {
          auto peer = json_fleet_peer(p);
          if (caller.auth_kind == "uds_peercred") {
            peer["ssh"] = p.ssh;
            peer["protocol_version"] = p.protocol_version;
            peer["capabilities"] = u64_str(p.capabilities);
          }
          arr.push_back(std::move(peer));
        }
      }
    }
    return arr;
  }

  bool may_see_prompt(const CallerContext &caller, SessionId sid) const {
    if (!caller.resource_scoped())
      return true;
    return sid.value && allows_session(caller, sid.value,
        host.workspace ? find_session_space_id(host.workspace(), sid) : std::nullopt);
  }

  bool may_see_result(const CallerContext &caller, uint64_t id, uint64_t epoch) const {
    return !caller.resource_scoped() ||
           (host.prompt_session && may_see_prompt(caller, host.prompt_session(id, epoch)));
  }

  Json build_welcome(const CallerContext &caller) const {
    std::string local_id = local_host_id();
    bool local_ok = allows_host(caller, local_id);
    Json ws = Json::object();
    if (local_ok && has_scopes(caller, Scope::WorkspaceRead) && host.workspace) {
      ws = json_workspace(filter_workspace_for_caller(host.workspace(), caller));
    }
    Json terms = Json::array();
    if (local_ok && has_scopes(caller, Scope::TermMeta) && host.list_terminals) {
      const WorkspaceState *cur_ws = host.workspace ? &host.workspace() : nullptr;
      for (const auto &ti : host.list_terminals()) {
        std::optional<uint64_t> owning_sp =
            cur_ws ? find_session_space_id(*cur_ws, ti.summary.session_id)
                   : std::nullopt;
        if (!allows_session(caller, ti.summary.session_id.value, owning_sp))
          continue;
        terms.push_back(json_terminal_info(ti));
      }
    }
    Json hosts = Json::array();
    if (has_scopes(caller, Scope::FleetRead))
      hosts = build_hosts_json(caller);

    Json welcome = {
        {"type", "welcome"},
        {"protocol", "side2.v2"},
        {"desktop", caller.auth_kind == "uds_peercred"},
        {"peer_id", local_id},
        {"daemon_id", u64_str(host.daemon_id().value)},
        {"boot_id", host.boot_id ? host.boot_id() : ""},
        {"epoch", u64_str(host.epoch ? host.epoch() : 0)},
        {"cursor", u64_str(host.current_cursor ? host.current_cursor() : 0)},
        {"capabilities",
         Json::array({"binary_frames", "stream_id", "lifecycle_events", "transcript_stream",
                      "scrollback", "rename", "image_upload"})},
        {"workspace", std::move(ws)},
        {"terminals", std::move(terms)},
        {"hosts", std::move(hosts)},
    };
    if (host.agents && (caller.scopes & Scope::AgentScopes)) {
      welcome["capabilities"].push_back("agent.v1");
      // The observer needs routing IDs, not peer SSH targets, errors or tokens.
      if (has_scopes(caller, Scope::AgentObserve)) {
        auto &ids = welcome["agent_hosts"] = Json::array();
        if (local_ok)
          ids.push_back({{"host", local_id}, {"connected", true}, {"supported", true}});
        if (host.list_fleet_peers && has_scopes(caller, Scope::FleetRoute))
          for (const auto &p : host.list_fleet_peers().peers)
            if (allows_host(caller, p.id) && p.id != local_id &&
                (!caller.resource_scoped() || caller.allowed_hosts.size() == 1))
              ids.push_back({{"host", p.id},
                             {"connected", p.state == FleetPeerState::Connected},
                             {"supported", bool(p.capabilities & WireCapAgentV1)}});
      }
    }
    if (caller.auth_kind == "uds_peercred") {
      if (!host.unavailable.empty())
        welcome["unavailable"] = host.unavailable;
      Json listeners = Json::array();
      if (!bound_tcp_addr.empty())
        listeners.push_back({{"address", bound_tcp_addr}, {"tls", host.tcp_tls}});
      if (!bound_tls_addr.empty())
        listeners.push_back({{"address", bound_tls_addr}, {"tls", true}});
      welcome["listeners"] = std::move(listeners);
    }
    return welcome;
  }

  Json make_event_envelope(std::string_view event_name, uint64_t seq,
                           const std::string &event_host, Json payload) const {
    return {
        {"type", "event"},
        {"event", std::string(event_name)},
        {"cursor", u64_str(seq)},
        {"epoch", u64_str(host.epoch ? host.epoch() : 0)},
        {"host", event_host},
        {"payload", std::move(payload)},
    };
  }

  Json make_ok_response(const Json &req_id, Json payload) const {
    return {
        {"type", "response"},
        {"id", req_id},
        {"ok", true},
        {"payload", std::move(payload)},
    };
  }

  Json make_err_response(const Json &req_id, std::string_view code,
                         std::string_view msg) const {
    return {
        {"type", "response"},
        {"id", req_id},
        {"ok", false},
        {"error", {{"code", std::string(code)}, {"message", std::string(msg)}}},
    };
  }

  void handle_upgrade(Client &c) {
    std::string_view view(reinterpret_cast<const char *>(c.rx.data()),
                          c.rx.size());
    size_t hdr_end = view.find("\r\n\r\n");
    if (hdr_end == view.npos) {
      if (c.rx.size() > kMaxHttpHeaderBytes) {
        send_http_error(c, 431, "Request Header Fields Too Large",
                        "HTTP header exceeds 8 KiB limit");
      }
      return;
    }
    if (hdr_end + 4 > kMaxHttpHeaderBytes) {
      send_http_error(c, 431, "Request Header Fields Too Large",
                      "HTTP header exceeds 8 KiB limit");
      return;
    }

    std::string_view hdr = view.substr(0, hdr_end);

    size_t first_crlf = hdr.find("\r\n");
    std::string_view req_line =
        first_crlf == hdr.npos ? hdr : hdr.substr(0, first_crlf);
    // Validate GET <path> HTTP/1.1
    size_t sp1 = req_line.find(' ');
    size_t sp2 = sp1 == req_line.npos ? req_line.npos : req_line.find(' ', sp1 + 1);
    if (sp1 == req_line.npos || sp2 == req_line.npos ||
        req_line.substr(0, sp1) != "GET" ||
        req_line.substr(sp2 + 1) != "HTTP/1.1") {
      send_http_error(c, 400, "Bad Request", "expected GET <path> HTTP/1.1");
      return;
    }
    std::string_view req_target = req_line.substr(sp1 + 1, sp2 - sp1 - 1);

    std::map<std::string, std::string> headers;
    size_t pos = first_crlf == hdr.npos ? hdr.size() : first_crlf + 2;
    while (pos < hdr.size()) {
      size_t nl = hdr.find("\r\n", pos);
      std::string_view line =
          nl == hdr.npos ? hdr.substr(pos) : hdr.substr(pos, nl - pos);
      pos = nl == hdr.npos ? hdr.size() : nl + 2;
      if (line.empty())
        continue;
      size_t colon = line.find(':');
      if (colon == line.npos) {
        send_http_error(c, 400, "Bad Request", "malformed HTTP header");
        return;
      }
      std::string name = lower_ascii(trim_sv(line.substr(0, colon)));
      std::string val = trim_sv(line.substr(colon + 1));
      auto [it, inserted] = headers.emplace(std::move(name), val);
      if (!inserted) {
        it->second.append(", ");
        it->second.append(val);
      }
    }

    auto get_hdr = [&](const char *k) -> std::string_view {
      auto it = headers.find(k);
      return it == headers.end() ? std::string_view{} : std::string_view(it->second);
    };

    // Auth check FIRST on network TCP (mandatory) and on UDS when Authorization
    // header is explicitly presented (fail-closed attenuation).
    if (query_has_token_param(req_target)) {
      audit(c.caller, local_host_id(), "ws_v2.auth", "auth",
            c.is_network ? "tcp" : "uds", "deny", "query_token_forbidden");
      send_http_error(c, 401, "Unauthorized",
                      "query-string tokens are not permitted on side2.v2",
                      "WWW-Authenticate: Bearer realm=\"side2\"\r\n");
      return;
    }

    bool has_auth_hdr = headers.contains("authorization");
    if (c.is_network || has_auth_hdr) {
      std::string_view auth_val = get_hdr("authorization");
      std::string bearer;
      if (auth_val.size() > 7 &&
          lower_ascii(std::string(auth_val.substr(0, 7))) == "bearer ") {
        bearer = trim_sv(auth_val.substr(7));
      }
      std::optional<CallerContext> verified;
      if (!bearer.empty() && host.auth_store) {
        verified = host.auth_store->verify_token(bearer, get_wall_now_ms(),
                                                 /*for_v2_or_mesh=*/true);
      }
      if (!verified || verified->v1_only) {
        c.caller.scopes = Scope::None;
        audit(c.caller, local_host_id(), "ws_v2.auth", "auth",
              c.is_network ? "tcp" : "uds", "deny", "unauthorized");
        send_http_error(c, 401, "Unauthorized",
                        "missing, invalid, expired, or revoked bearer token",
                        "WWW-Authenticate: Bearer realm=\"side2\"\r\n");
        return;
      }
      c.caller = std::move(*verified);
      c.caller.conn_generation = c.cookie;
    }

    if (!header_has_token_ci(get_hdr("upgrade"), "websocket") ||
        !header_has_token_ci(get_hdr("connection"), "upgrade")) {
      send_http_error(c, 400, "Bad Request",
                      "missing Upgrade: websocket / Connection: Upgrade");
      return;
    }
    auto ws_ver = get_hdr("sec-websocket-version");
    if (!ws_ver.empty() && trim_sv(ws_ver) != "13") {
      send_http_error(c, 400, "Bad Request",
                      "unsupported Sec-WebSocket-Version");
      return;
    }
    auto ws_key = get_hdr("sec-websocket-key");
    if (ws_key.empty()) {
      send_http_error(c, 400, "Bad Request", "missing Sec-WebSocket-Key");
      return;
    }
    auto ws_proto = get_hdr("sec-websocket-protocol");
    if (ws_proto.empty() || !header_has_exact_token(ws_proto, "side2.v2")) {
      send_http_error(c, 400, "Bad Request",
                      "missing or unsupported Sec-WebSocket-Protocol (require side2.v2)");
      return;
    }

    std::string accept = websocket_accept(ws_key);
    std::string resp =
        "HTTP/1.1 101 Switching Protocols\r\n"
        "Upgrade: websocket\r\n"
        "Connection: Upgrade\r\n"
        "Sec-WebSocket-Accept: " +
        accept +
        "\r\n"
        "Sec-WebSocket-Protocol: side2.v2\r\n\r\n";
    // hdr and its fields borrow c.rx. Consume the header only after parsing,
    // preserving any frame bytes that arrived in the same read.
    c.rx.erase(c.rx.begin(), c.rx.begin() + ptrdiff_t(hdr_end + 4));
    c.upgraded = true;
    if (c.is_network)
      c.ping_at = host.now_ms() + host.idle_ping_ms;
    queue_raw(c, std::make_shared<const Bytes>(resp.begin(), resp.end()));
    send_json(c, build_welcome(c.caller));
  }

  void send_terminal_frame_to_client(Client &c, SessionId sid,
                                     const TerminalFrame &frame) {
    auto it = c.attached.find(sid);
    if (it == c.attached.end())
      return;
    if (c.caller.resource_scoped() && !allows_session(c.caller, sid.value,
            host.workspace ? find_session_space_id(host.workspace(), sid) : std::nullopt)) {
      c.attached.erase(it);
      return;
    }
    if (it->second.binary_frames) {
      Bytes payload = stream_frame(frame, it->second.stream_id);
      auto ws_blob = std::make_shared<const Bytes>(build_ws_frame(0x2, payload));
      queue_raw(c, std::move(ws_blob));
    } else {
      std::string local_host = host.peer_id ? host.peer_id() : "local";
      uint64_t cur = host.current_cursor ? host.current_cursor() : 0;
      send_json(c, make_event_envelope("terminal.frame", cur, local_host,
                                       json_terminal_frame(frame)));
    }
  }

  void flush_client_frames(Client &c, bool force = false) {
    if (!c.upgraded || c.drop || c.closing || c.pending_frames.empty())
      return;
    if (c.tx_queued >= kMaxClientSendQueue / 2)
      return;
    uint64_t now = host.now_ms ? host.now_ms() : 0;
    if (!force && c.tx_queued > 0 && c.last_frame_ms > 0 &&
        now >= c.last_frame_ms &&
        now - c.last_frame_ms < kDefaultFrameIntervalMs)
      return;
    auto todo = std::exchange(c.pending_frames, {});
    for (auto it_sid = todo.begin(); it_sid != todo.end(); ++it_sid) {
      if (c.tx_queued >= kMaxClientSendQueue / 2) {
        c.pending_frames.insert(it_sid, todo.end());
        break;
      }
      SessionId sid = *it_sid;
      auto ait = c.attached.find(sid);
      if (ait == c.attached.end())
        continue;
      if (!has_scopes(c.caller, Scope::TermRead))
        continue;
      if (!allows_host(c.caller, local_host_id()))
        continue;
      std::optional<uint64_t> owning_sp =
          host.workspace ? find_session_space_id(host.workspace(), sid)
                         : std::nullopt;
      if (!allows_session(c.caller, sid.value, owning_sp))
        continue;
      auto summary = host.terminal_summary ? host.terminal_summary(sid)
                                           : std::nullopt;
      if (!summary) {
        c.attached.erase(ait);
        continue;
      }
      if (summary->generation == ait->second.last_sent)
        continue;
      try {
        auto frame = host.snapshot_terminal(sid, ait->second.last_sent);
        ait->second.last_sent = frame.generation;
        send_terminal_frame_to_client(c, sid, frame);
      } catch (const std::exception &) {
      }
    }
    c.last_frame_ms = now;
  }

  void reply_by_cookie(int fd, uint64_t cookie, const Json &resp) {
    auto it = clients.find(fd);
    if (it == clients.end() || it->second.cookie != cookie ||
        it->second.drop || it->second.closing)
      return;
    send_json(it->second, resp);
  }

  void cleanup_client_peers(Client &c) {
    if (c.peer_bindings.empty())
      return;
    std::vector<uint64_t> cookies;
    cookies.reserve(c.peer_bindings.size());
    for (const auto &[_, pb] : c.peer_bindings)
      cookies.push_back(pb.peer_cookie);
    c.peer_bindings.clear();
    if (host.unbind_peer_client) {
      for (uint64_t pc : cookies)
        host.unbind_peer_client(pc);
    }
  }

  auto ensure_peer_binding(Client &c, const std::string &eff_host) {
    if (!host.bind_peer_client || !host.forward_peer_packet)
      throw Problem(ErrorCode::Io, "fleet peer streaming unavailable");
    int cfd = c.sock.fd;
    uint64_t cookie = c.cookie;
    auto pit = c.peer_bindings.find(eff_host);
    if (pit == c.peer_bindings.end()) {
      uint64_t pcookie = next_peer_cookie++;
      auto send_fn = [this, cfd, cookie, eff_host,
                      pcookie](std::shared_ptr<const Bytes> blob) {
        handle_peer_packet(cfd, cookie, eff_host, pcookie, blob);
      };
      auto close_fn = [this, cfd, cookie, eff_host,
                       pcookie](std::string) {
        handle_peer_closed(cfd, cookie, eff_host, pcookie);
      };
      host.bind_peer_client(pcookie, eff_host, std::move(send_fn),
                            std::move(close_fn));
      PeerBinding pb;
      pb.peer_cookie = pcookie;
      pb.peer_id = eff_host;
      auto [inserted_it, _] =
          c.peer_bindings.emplace(eff_host, std::move(pb));
      uint64_t hello_rid = inserted_it->second.next_req_id++;
      uint64_t neg_rid = inserted_it->second.next_req_id++;
      host.forward_peer_packet(
          pcookie, Packet{RequestId{hello_rid},
                          Hello{lifecycle_server_revision, "side2-ws-v2"}});
      host.forward_peer_packet(
          pcookie,
          Packet{RequestId{neg_rid},
                 ClientNegotiate{WireCapLifecycleEvents |
                                     WireCapTranscriptPush | WireCapPromptV2,
                                 16, 0, 0}});
      pit = c.peer_bindings.find(eff_host);
      if (pit == c.peer_bindings.end())
        throw Problem(ErrorCode::Io, "peer disconnected during bind");
    }

    return pit;
  }

  // Only the correlated owner snapshot can commit an attachment. Consume
  // before replying or forwarding a detach (either may close the binding).
  void finish_attach(Client &c, PeerBinding &pb, uint64_t rid,
                     const TerminalFrame *frame, std::string code = "io",
                     std::string_view reason = "peer disconnected during attach",
                     bool release = true) {
    auto entry = pb.pending_attach_reqs.extract(rid);
    if (entry.empty())
      return;
    auto &pending = entry.mapped();
    auto sid = pending.sid;
    auto active = pb.attached.find(sid);
    bool current = active != pb.attached.end() &&
                   active->second.snapshot_request == rid;
    CallerContext ctx = c.caller;
    if (pending.req_id.is_number_unsigned())
      ctx.req_id = pending.req_id.get<uint64_t>();
    else if (pending.req_id.is_string())
      ctx.op_id = pending.req_id.get<std::string>();
    bool success = current && frame && frame->session_id == sid;
    audit(ctx, pb.peer_id, "terminal.attach", pending.scope,
          "session:" + u64_str(sid.value),
          !success && code == "permission_denied" ? "deny" : "allow",
          success ? "ok" : code);
    if (success) {
      active->second.snapshot_request = 0;
      send_json(c, make_ok_response(pending.req_id,
                                    {{"session_id", u64_str(sid.value)},
                                     {"host", pb.peer_id}, {"attached", true},
                                     {"cols", frame->cols}, {"rows", frame->rows},
                                     {"generation", u64_str(frame->generation.value)},
                                     {"binary_frames", active->second.binary_frames}}));
    } else {
      if (!c.drop && !c.closing)
        send_json(c, make_err_response(pending.req_id, code, reason));
      if (current) {
        pb.attached.erase(active);
        if (release && host.forward_peer_packet)
          host.forward_peer_packet(pb.peer_cookie, Packet{RequestId{0}, TerminalDetach{sid}});
      }
    }
  }

  void handle_peer_closed(int cfd, uint64_t client_cookie,
                          const std::string &peer_id, uint64_t peer_cookie) {
    auto cit = clients.find(cfd);
    if (cit == clients.end() || cit->second.cookie != client_cookie)
      return;
    auto pit = cit->second.peer_bindings.find(peer_id);
    if (pit != cit->second.peer_bindings.end() &&
        pit->second.peer_cookie == peer_cookie) {
      // A peer can disappear while the hub WebSocket remains connected.
      // Retire only this binding's watches and finish both stages of any
      // outstanding transcript.subscribe, even if no reply can arrive.
      auto &binding = pit->second;
      while (!binding.pending_attach_reqs.empty())
        finish_attach(cit->second, binding, binding.pending_attach_reqs.begin()->first,
                      nullptr, "io", "peer disconnected during attach", false);
      auto pending = std::move(binding.transcript_replies);
      cit->second.peer_bindings.erase(pit);
      std::vector<uint64_t> retired;
      for (const auto &[id, sub] : transcript_subs) {
        if (sub.client_cookie == client_cookie && sub.peer == peer_id)
          retired.push_back(id);
      }
      for (auto id : retired)
        remove_transcript_sub(id);
      for (auto &[id, waiting] : pending)
        for (const auto &r : waiting)
          reply_by_cookie(cfd, client_cookie, make_err_response(
              r.req_id, "io", "peer disconnected during transcript subscription"));
    }
  }

  void handle_peer_packet(int cfd, uint64_t client_cookie,
                          const std::string &peer_id, uint64_t peer_cookie,
                          const std::shared_ptr<const Bytes> &blob) {
    auto cit = clients.find(cfd);
    if (cit == clients.end() || cit->second.cookie != client_cookie)
      return;
    Client &c = cit->second;
    if (!c.upgraded || c.drop || c.closing)
      return;
    auto pit = c.peer_bindings.find(peer_id);
    if (pit == c.peer_bindings.end() || pit->second.peer_cookie != peer_cookie)
      return;
    PeerBinding &pb = pit->second;

    if (!blob || blob->size() < 4)
      return;
    Packet pkt;
    try {
      auto span = std::span<const uint8_t>(blob->data(), blob->size());
      uint32_t sz = payload_size(span);
      if (span.size() < 4 + sz)
        return;
      pkt = decode(span.subspan(4, sz));
    } catch (const std::exception &) {
      return;
    }

    if (auto pending = pb.transcript_replies.extract(pkt.request_id.value);
        !pending.empty()) {
      auto requests = std::move(pending.mapped());
      for (auto &r : requests) {
        auto current = c.peer_bindings.find(peer_id);
        if (current == c.peer_bindings.end() || current->second.peer_cookie != peer_cookie)
          send_json(c, make_err_response(r.req_id, "io", "peer disconnected during subscribe"));
        else
          handle_transcript_reply(c, current->second, r, pkt.message);
      }
      return;
    }
    if (const auto *update = std::get_if<TranscriptUpdate>(&pkt.message)) {
      if (pkt.request_id.value == 0 && allows_host(c.caller, peer_id) &&
          has_scopes(c.caller, Scope::TranscriptRead))
        on_transcript_update(*update, peer_id, client_cookie);
      return;
    }

    if (const auto *sc = std::get_if<ServerCapabilities>(&pkt.message)) {
      pb.has_lifecycle_events =
          (sc->capabilities & WireCapLifecycleEvents) != 0;
      return;
    }

    // A push for the same session cannot stand in for the snapshot. While
    // waiting, withhold live frames and reject mismatched owner replies.
    auto rid = pkt.request_id.value;
    auto pending = pb.pending_attach_reqs.find(rid);
    if (rid && pending == pb.pending_attach_reqs.end())
      return;
    std::optional<TerminalFrame> unpacked;
    const TerminalFrame *tf = std::get_if<TerminalFrame>(&pkt.message);
    if (const auto *cf = std::get_if<CompactTerminalFrame>(&pkt.message)) {
      unpacked = unpack_frame(*cf);
      tf = &*unpacked;
    }
    if (rid) {
      if (const auto *err = std::get_if<ErrorResponse>(&pkt.message)) {
        finish_attach(c, pb, rid, nullptr, map_error_code(err->code, err->message),
                      err->message);
        return;
      }
      if (!tf || tf->session_id != pending->second.sid) {
        finish_attach(c, pb, rid, nullptr, "io", "invalid terminal snapshot from owner");
        return;
      }
    }
    if (!allows_host(c.caller, peer_id))
      return;
    if (tf) {
      if (!has_scopes(c.caller, Scope::TermRead) ||
          !allows_session(c.caller, tf->session_id.value, std::nullopt))
        return;
      auto ait = pb.attached.find(tf->session_id);
      if (ait == pb.attached.end() || ait->second.snapshot_request != rid)
        return;
      if (rid)
        finish_attach(c, pb, rid, tf);
      if (ait->second.binary_frames) {
        Bytes payload = stream_frame(*tf, ait->second.stream_id);
        auto ws_blob =
            std::make_shared<const Bytes>(build_ws_frame(0x2, payload));
        queue_raw(c, std::move(ws_blob));
      } else {
        uint64_t cur = host.current_cursor ? host.current_cursor() : 0;
        send_json(c, make_event_envelope("terminal.frame", cur, peer_id,
                                         json_terminal_frame(*tf)));
      }
      cleanup_dropped();
      return;
    }

    // Session removal also invalidates pending snapshots for readers
    // without a metadata subscription.
    if (auto *lc = std::get_if<TerminalLifecycleEvent>(&pkt.message);
        lc && lc->kind == TerminalLifecycleKind::Removed) {
      auto removed = pb.attached.extract(lc->session_id);
      if (!removed.empty() && removed.mapped().snapshot_request)
        finish_attach(c, pb, removed.mapped().snapshot_request, nullptr,
                      "not_found", "terminal removed during attach");
    }

    uint64_t cur = host.current_cursor ? host.current_cursor() : 0;
    if (const auto *ex = std::get_if<TerminalExited>(&pkt.message)) {
      if (pb.has_lifecycle_events)
        return;
      if (!has_scopes(c.caller, Scope::TermMeta))
        return;
      if (!allows_session(c.caller, ex->session_id.value, std::nullopt))
        return;
      int32_t exit_status =
          ex->term_signal ? (128 + ex->term_signal) : ex->exit_code;
      Json payload{
          {"session_id", u64_str(ex->session_id.value)},
          {"exit_status", exit_status},
          {"exit_code", ex->exit_code},
          {"term_signal", ex->term_signal},
          {"cause", "exited"},
      };
      send_json(c, make_event_envelope("terminal.exited", cur, peer_id,
                                       std::move(payload)));
      cleanup_dropped();
      return;
    }

    if (auto *agent = std::get_if<AgentStatusUpdate>(&pkt.message)) {
      if (!c.caller.resource_scoped() && has_scopes(c.caller, Scope::TermMeta))
        send_json(c, make_event_envelope("terminal.status", cur, peer_id,
                                         json_agent(*agent)));
      return;
    }
    auto translated = translate_message_to_event(pkt.message);
    if (!translated)
      return;
    if (!has_scopes(c.caller, translated->required_scope))
      return;

    bool constrained = !c.caller.allowed_space_ids.empty() ||
                       !c.caller.allowed_session_ids.empty();
    if (const auto *ws_ev = std::get_if<WorkspaceStateUpdated>(&pkt.message)) {
      if (constrained) {
        translated->payload =
            json_workspace(filter_workspace_for_caller(ws_ev->state, c.caller));
      }
      translated->payload["host"] = peer_id;
    } else if (const auto *lc =
                   std::get_if<TerminalLifecycleEvent>(&pkt.message)) {
      if (constrained &&
          !allows_session(c.caller, lc->session_id.value, std::nullopt))
        return;
    } else if (const auto *st =
                   std::get_if<TerminalStatusUpdate>(&pkt.message)) {
      if (constrained &&
          !allows_session(c.caller, st->session_id.value, std::nullopt))
        return;
    } else if (const auto *po2 = std::get_if<PromptV2Opened>(&pkt.message)) {
      if (constrained && po2->session_id.value &&
          !allows_session(c.caller, po2->session_id.value, std::nullopt))
        return;
    } else if (const auto *po = std::get_if<PromptOpened>(&pkt.message)) {
      if (constrained && po->session_id.value &&
          !allows_session(c.caller, po->session_id.value, std::nullopt))
        return;
    }

    send_json(c, make_event_envelope(translated->name, cur, peer_id,
                                     std::move(translated->payload)));
    cleanup_dropped();
  }

  void audit_mesh(const MeshCall &call, std::string_view decision,
                  std::string_view outcome, std::string_view target = {}) {
    audit(call.caller, call.host, call.method, call.scope,
          target.empty() ? call.target : target, decision, outcome);
  }

  TrustedReleaseKeys current_release_keys() const {
    if (host.trusted_release_keys_path.empty())
      throw Problem(ErrorCode::Invalid,
                    "trusted release keys path not configured");
    auto keys = TrustedReleaseKeys::load_file(host.trusted_release_keys_path);
    if (keys.empty())
      throw Problem(ErrorCode::Invalid, "no trusted release keys loaded");
    host.release_trust->load();
    return keys;
  }

  uint64_t recheck_release(const std::string &manifest,
                           bool allow_same_seq) const {
    auto keys = current_release_keys();
    auto now = get_wall_now_ms();
    auto verified = host.release_trust->verify_manifest(
        manifest, keys, HostReleaseCaps::local_default(), now, allow_same_seq);
    if (!verified.ok)
      throw Problem(ErrorCode::Invalid,
                    "release verification failed: " + verified.error);
    return now;
  }

  MeshWork check_candidate(MeshReleasePullResult pulled, std::string addr,
                           std::string fp, std::string mode,
                           std::string channel, bool want_apply) {
    return [this, pulled = std::move(pulled), addr, fp, mode, channel,
            want_apply,
            state = host.state_dir](std::stop_token cancel) mutable {
      Json report = Json::object();
      std::string err;
      bool ok =
          run_staged_self_check(pulled.binary_path, state, report, err, cancel);
      return [this, pulled = std::move(pulled), addr, fp, mode, channel,
              want_apply, ok, err,
              report = std::move(report)](const MeshCall &call) {
        auto wall = recheck_release(pulled.manifest_json, false);
        const auto &m = pulled.manifest;
        if (!ok) {
          // A helper's diagnostic may itself be too long or invalid UTF-8.
          // It must never prevent durable quarantine.
          const auto reason = err.size() <= 960 && valid_utf8(err)
                                  ? err : std::string("invalid diagnostic");
          host.release_trust->quarantine_sha256(m.sha256,
                                                "self_check_failed: " + reason,
                                                wall, m.release_seq, m.version);
          throw Problem(ErrorCode::Invalid,
                        "staged candidate failed --self-check: " + reason);
        }
        std::string status = want_apply ? "applying" : "staged";
        host.release_trust->record_accepted(m, wall, status);
        host.release_cache->make_available(m);
        if (want_apply) {
          auto id = "seq" + std::to_string(m.release_seq) + "-" +
                    m.sha256.substr(0, 12);
          std::string error;
          if (!spawn_detached_updater_apply(pulled.binary_path, m.sha256, id,
                                            host.release_root, host.state_dir,
                                            host.ipc_socket_path, error))
            throw Problem(ErrorCode::Io,
                          "failed to spawn updater apply: " + error);
        }
        audit_mesh(call, "allow", status, "release:" + m.sha256.substr(0, 12));
        return Json{{"status", status},
                    {"auto_update_mode", mode},
                    {"channel", channel},
                    {"peer_addr", addr},
                    {"peer_fingerprint", fp},
                    {"manifest", Json::parse(pulled.manifest_json)},
                    {"staged_binary", pulled.binary_path},
                    {"already_cached", pulled.already_cached},
                    {"self_check", report},
                    {"updater_spawned", want_apply}};
      };
    };
  }

  void poll_mesh(uint64_t now_ms) {
    if (!mesh_call)
      return;
    auto &call = *mesh_call;
    auto it = clients.find(call.fd);
    bool active =
        it != clients.end() && it->second.cookie == call.cookie &&
        !it->second.closing && !it->second.drop &&
        !timed_out(it->second, now_ms) &&
        (call.caller.token_id.empty() ||
         (host.auth_store && host.auth_store->is_token_active(
                                 call.caller.token_id, get_wall_now_ms())));
    if (!active)
      call.cancel.request_stop();
    if (call.result.wait_for(std::chrono::milliseconds(0)) !=
        std::future_status::ready)
      return;

    // Discard even a successful result if its owner went away or the
    // operator revoked a peer while the exchange was in flight.
    if (call.cancel.stop_requested()) {
      audit_mesh(call, "deny", "cancelled");
      if (active)
        send_json(it->second,
                  make_err_response(call.id, "io", "mesh operation cancelled"));
    } else {
      try {
        auto finish = call.result.get();
        auto payload = finish(call);
        if (call.result.valid())
          return;
        send_json(it->second, make_ok_response(call.id, std::move(payload)));
      } catch (const Problem &e) {
        audit_mesh(call, "deny", "verification_failed");
        send_json(it->second,
                  make_err_response(call.id, map_error_code(e.code, e.what()),
                                    e.what()));
      } catch (const std::exception &e) {
        audit_mesh(call, "deny", "io");
        send_json(it->second, make_err_response(call.id, "io", e.what()));
      }
    }
    mesh_call.reset();
  }

  void handle_request(Client &c, const std::string &text) {
    if (timed_out(c, host.now_ms())) {
      c.drop = true;
      return;
    }
    size_t top_fields = 0;
    auto depth_limit = [&](int depth, Json::parse_event_t event, Json &) {
      if (depth == 1 && event == Json::parse_event_t::key)
        ++top_fields;
      if (depth > 64)
        throw Problem(ErrorCode::Invalid, "request nesting too deep");
      return true;
    };
    Json req;
    try {
      req = Json::parse(text, depth_limit, false);
    } catch (const Problem &) {
      send_json(c, make_err_response(nullptr, "invalid", "request nesting too deep"));
      return;
    }
    if (!req.is_object()) {
      send_json(c, make_err_response(nullptr, "invalid",
                                     "expected JSON object request"));
      return;
    }
    if (req.contains("id") && !req["id"].is_string() &&
        !req["id"].is_number_unsigned() && !req["id"].is_null()) {
      send_json(c, make_err_response(nullptr, "invalid", "invalid request id"));
      return;
    }
    Json req_id = req.contains("id") ? req["id"] : Json(nullptr);
    if (!req.contains("type") || !req["type"].is_string()) {
      send_json(c, make_err_response(req_id, "invalid",
                                     "missing string 'type' field"));
      return;
    }
    std::string method = req["type"].get<std::string>();
    std::string target_host;
    if (req.contains("host") && req["host"].is_string())
      target_host = req["host"].get<std::string>();
    bool remote_host =
        !target_host.empty() && host.is_local_host &&
        !host.is_local_host(target_host);

    bool agent_method = is_agent_method(method);
    if (agent_method) {
      if (top_fields != req.size() || text.size() > 16384 ||
          (req.contains("host") && target_host.empty())) {
        send_json(c, make_err_response(req_id, "invalid", "invalid agent envelope"));
        return;
      }
      // Exact, case-sensitive peer IDs. Do not use short-name, label, or
      // localhost alias resolution for a confirmed agent operation.
      remote_host = !target_host.empty() && target_host != local_host_id();
    }
    CallerContext call_ctx = c.caller;
    if (req_id.is_number_unsigned())
      call_ctx.req_id = req_id.get<uint64_t>();
    else if (req_id.is_string())
      call_ctx.op_id = req_id.get<std::string>();

    std::string eff_host =
        remote_host ? (agent_method ? target_host : resolve_peer_id(target_host))
                    : local_host_id();
    OpSpec op_spec{};
    try {
      op_spec = authorize_ws_v2_method(call_ctx, method, remote_host);
      if (method.starts_with("token.") || method.starts_with("mesh.")) {
        if (remote_host || call_ctx.resource_scoped() ||
            !allows_host(call_ctx, local_host_id()))
          throw PermissionDenied("permission_denied: administration requires local host grant");
      }
    } catch (const PermissionDenied &e) {
      audit(call_ctx, eff_host, method, "scope", method, "deny",
            "permission_denied");
      send_json(c, make_err_response(req_id, "permission_denied", e.what()));
      return;
    } catch (const Problem &e) {
      send_json(c, make_err_response(req_id, map_error_code(e.code, e.what()),
                                     e.what()));
      return;
    }

    int cfd = c.sock.fd;
    uint64_t cookie = c.cookie;
    std::string scope_text = format_scopes(op_spec.required_scopes);
    bool should_audit =
        (op_spec.kind != OpKind::Read) || is_sensitive_ws_read(method);
    std::string audit_target = method;

    if (agent_method) {
      if (!host.agents) {
        send_json(c, make_err_response(req_id, "unavailable", "agent API unavailable"));
        return;
      }
      host.agents->call(call_ctx, req,
          [this, cfd, cookie, req_id, call_ctx, eff_host, method, scope_text,
           should_audit](AgentResult result) {
            if (should_audit || result.error == "permission_denied") {
              std::string outcome = result.error.empty()
                  ? result.payload.value("status", "ok") : result.error;
              audit(call_ctx, eff_host, method, scope_text, method,
                    result.error == "permission_denied" ? "deny" : "allow", outcome);
            }
            if (result.error.empty())
              reply_by_cookie(cfd, cookie, make_ok_response(req_id, std::move(result.payload)));
            else
              reply_by_cookie(cfd, cookie, make_err_response(req_id, result.error,
                                                           "agent request failed"));
          });
      return;
    }

    auto run_mesh = [&](std::string target, MeshWork work) {
      if (mesh_call)
        throw Problem(ErrorCode::Limit, "mesh operation busy");
      MeshCall call{cfd,      cookie, req_id,     call_ctx,
                    eff_host, method, scope_text, std::move(target),
                    {},       {}};
      call.start(std::move(work));
      mesh_call.emplace(std::move(call));
    };

    auto dispatch_msg = [&](Message msg,
                            std::function<Json(const Message &)> to_json,
                            std::function<void()> after_ok = {}) {
      auto cb = [this, cfd, cookie, req_id, call_ctx, eff_host, method,
                 scope_text, should_audit, audit_target,
                 to_json = std::move(to_json),
                 after_ok = std::move(after_ok)](Message reply) mutable {
        if (const auto *err = std::get_if<ErrorResponse>(&reply)) {
          std::string ec = map_error_code(err->code, err->message);
          if (ec == "permission_denied") {
            audit(call_ctx, eff_host, method, scope_text, audit_target, "deny",
                  "permission_denied");
          } else if (should_audit) {
            audit(call_ctx, eff_host, method, scope_text, audit_target, "allow",
                  ec);
          }
          reply_by_cookie(cfd, cookie,
                          make_err_response(req_id, ec, err->message));
          return;
        }
        try {
          Json payload = to_json(reply);
          if (should_audit)
            audit(call_ctx, eff_host, method, scope_text, audit_target, "allow",
                  "ok");
          reply_by_cookie(cfd, cookie, make_ok_response(req_id, std::move(payload)));
          if (after_ok)
            after_ok();
        } catch (const PermissionDenied &e) {
          audit(call_ctx, eff_host, method, scope_text, audit_target, "deny",
                "permission_denied");
          reply_by_cookie(cfd, cookie,
                          make_err_response(req_id, "permission_denied", e.what()));
        } catch (const Problem &e) {
          reply_by_cookie(cfd, cookie,
                          make_err_response(req_id, map_error_code(e.code, e.what()),
                                            e.what()));
        } catch (const std::exception &e) {
          reply_by_cookie(cfd, cookie,
                          make_err_response(req_id, "io", e.what()));
        }
      };

      if (remote_host) {
        if (!host.dispatch_fleet)
          throw Problem(ErrorCode::Io, "fleet routing unavailable");
        host.dispatch_fleet(target_host, call_ctx, std::move(msg), std::move(cb));
      } else {
        host.dispatch_local(call_ctx, std::move(msg), std::move(cb));
      }
    };

    FleetPeersListing peer_snapshot;
    auto edit_workspace = [&]() -> const WorkspaceState & {
      if (!remote_host)
        return host.workspace();
      if (!host.list_fleet_peers)
        throw Problem(ErrorCode::Io, "fleet unavailable");
      // Filled by WorkspaceGet and every peer WorkspaceUpdated.
      peer_snapshot = host.list_fleet_peers();
      for (const auto &peer : peer_snapshot.peers)
        if (peer.id == eff_host && peer.state == FleetPeerState::Connected)
          return peer.workspace;
      throw Problem(ErrorCode::Missing, "peer is offline");
    };

    auto check_session_access = [&](SessionId sid) {
      std::optional<uint64_t> owning_sp =
          (!remote_host && host.workspace)
              ? find_session_space_id(host.workspace(), sid)
              : std::nullopt;
      enforce_resource(call_ctx, eff_host, owning_sp, sid.value);
      audit_target = "session:" + u64_str(sid.value);
    };

    auto filter_event_for_caller = [&](const Message &ev,
                                       EncodedEvent &tr) -> bool {
      if (!allows_host(call_ctx, local_host_id()))
        return false;
      if (const auto *ws = std::get_if<WorkspaceStateUpdated>(&ev)) {
        if (!call_ctx.allowed_space_ids.empty() ||
            !call_ctx.allowed_session_ids.empty()) {
          tr.payload =
              json_workspace(filter_workspace_for_caller(ws->state, call_ctx));
        }
        return true;
      }
      if (const auto *lc = std::get_if<TerminalLifecycleEvent>(&ev)) {
        std::optional<uint64_t> owning_sp =
            host.workspace
                ? find_session_space_id(host.workspace(), lc->session_id)
                : std::nullopt;
        return allows_session(call_ctx, lc->session_id.value, owning_sp);
      }
      if (const auto *st = std::get_if<TerminalStatusUpdate>(&ev)) {
        std::optional<uint64_t> owning_sp =
            host.workspace
                ? find_session_space_id(host.workspace(), st->session_id)
                : std::nullopt;
        return allows_session(call_ctx, st->session_id.value, owning_sp);
      }
      if (const auto *po2 = std::get_if<PromptV2Opened>(&ev))
        return may_see_prompt(call_ctx, po2->session_id);
      if (const auto *po = std::get_if<PromptOpened>(&ev))
        return may_see_prompt(call_ctx, po->session_id);
      if (const auto *pr2 = std::get_if<PromptV2Result>(&ev))
        return may_see_result(call_ctx, pr2->prompt_id, pr2->prompt_epoch);
      if (const auto *pr = std::get_if<PromptResult>(&ev))
        return may_see_result(call_ctx, pr->prompt_id, pr->prompt_epoch);
      return true;
    };

    try {
      if (method == "ping") {
        Json nonce = nullptr;
        if (const Json *n = lookup_param(req, "nonce"))
          nonce = *n;
        send_json(
            c, make_ok_response(
                   req_id,
                   {{"nonce", nonce},
                    {"server_ms", host.now_ms ? host.now_ms() : 0},
                    {"epoch", u64_str(host.epoch ? host.epoch() : 0)},
                    {"cursor",
                     u64_str(host.current_cursor ? host.current_cursor() : 0)}}));
        return;
      }

      if (method == "resume") {
        uint64_t req_epoch = req_u64(req, "epoch");
        uint64_t req_cursor = req_u64(req, "cursor");
        auto res = host.resume_ring(req_epoch, req_cursor);
        Json events = Json::array();
        std::string local_host = local_host_id();
        if (!res.resync_required) {
          for (const auto &[seq, ev] : res.events) {
            auto translated = translate_message_to_event(ev);
            if (!translated)
              continue;
            if (!has_scopes(call_ctx, translated->required_scope))
              continue;
            if (!filter_event_for_caller(ev, *translated))
              continue;
            if (const auto *lc = std::get_if<TerminalLifecycleEvent>(&ev))
              attach_terminal_timestamps(translated->payload, lc->session_id);
            else if (const auto *st = std::get_if<TerminalStatusUpdate>(&ev))
              attach_terminal_timestamps(translated->payload, st->session_id);
            events.push_back(make_event_envelope(translated->name, seq,
                                                 local_host,
                                                 std::move(translated->payload)));
          }
        }
        send_json(c, make_ok_response(req_id,
                                      {{"resync_required", res.resync_required},
                                       {"epoch", u64_str(res.epoch)},
                                       {"cursor", u64_str(res.cursor)},
                                       {"events", std::move(events)}}));
        return;
      }

      if (method == "workspace.get") {
        enforce_resource(call_ctx, eff_host, std::nullopt, std::nullopt);
        dispatch_msg(WorkspaceGet{},
                     [call_ctx, eff_host](const Message &reply) -> Json {
                       if (const auto *ws = std::get_if<WorkspaceState>(&reply)) {
                         Json j = json_workspace(
                             filter_workspace_for_caller(*ws, call_ctx));
                         j["host"] = eff_host;
                         return j;
                       }
                       throw Problem(ErrorCode::Io,
                                     "unexpected reply for workspace.get");
                     });
        return;
      }

      if (method == "workspace.recover_sessions") {
        if (remote_host) {
          send_json(c, make_err_response(
                           req_id, "unsupported",
                           "remote workspace.recover_sessions is not supported"));
          return;
        }
        if (!host.recover_sessions)
          throw Problem(ErrorCode::Io, "reboot recovery unavailable");
        std::optional<SessionId> target_sid;
        if (const Json *sv = lookup_param(req, "session_id");
            sv && !sv->is_null()) {
          uint64_t raw = req_u64(req, "session_id");
          if (raw == 0)
            throw Problem(ErrorCode::Invalid, "session_id must be non-zero");
          target_sid = SessionId{raw};
          check_session_access(*target_sid);
        } else {
          enforce_resource(call_ctx, eff_host, std::nullopt, std::nullopt);
        }
        bool dry_run = req_bool(req, "dry_run", false);
        if (!target_sid && !dry_run &&
            (!call_ctx.allowed_space_ids.empty() ||
             !call_ctx.allowed_session_ids.empty())) {
          throw PermissionDenied(
              "permission_denied: constrained token must specify session_id for workspace.recover_sessions");
        }
        auto st = host.recover_sessions(target_sid, dry_run);
        auto filter_sid = [&](SessionId sid, SpaceId spid) {
          return allows_session(call_ctx, sid.value,
                                spid.value ? std::optional<uint64_t>(spid.value)
                                           : std::nullopt);
        };
        Json pending = Json::array();
        for (const auto &p : st.pending) {
          if (!filter_sid(p.session_id, p.space_id))
            continue;
          pending.push_back({
              {"session_id", u64_str(p.session_id.value)},
              {"space_id", u64_str(p.space_id.value)},
              {"tab_id", u64_str(p.tab_id.value)},
              {"pane_name", p.pane_name},
              {"template_name", p.template_name},
              {"harness", p.harness},
              {"external_session_id", p.external_session_id},
              {"cwd", p.cwd},
          });
          if (!p.holder_error.empty()) {
            pending.back()["kind"] = "holder";
            pending.back()["error"] = p.holder_error;
          }
        }
        Json recovered = Json::array();
        for (const auto &r : st.recovered) {
          if (!filter_sid(r.session_id, r.space_id))
            continue;
          recovered.push_back({
              {"session_id", u64_str(r.session_id.value)},
              {"space_id", u64_str(r.space_id.value)},
              {"tab_id", u64_str(r.tab_id.value)},
              {"pane_name", r.pane_name},
              {"template_name", r.template_name},
              {"harness", r.harness},
              {"external_session_id", r.external_session_id},
              {"cwd", r.cwd},
          });
        }
        Json failed = Json::array();
        for (const auto &f : st.failed) {
          if (!filter_sid(f.session_id, f.space_id))
            continue;
          failed.push_back({
              {"session_id", u64_str(f.session_id.value)},
              {"space_id", u64_str(f.space_id.value)},
              {"tab_id", u64_str(f.tab_id.value)},
              {"pane_name", f.pane_name},
              {"template_name", f.template_name},
              {"harness", f.harness},
              {"external_session_id", f.external_session_id},
              {"cwd", f.cwd},
              {"error", f.error},
          });
        }
        audit(call_ctx, eff_host, method, scope_text, audit_target, "allow",
              "ok");
        send_json(c, make_ok_response(
                         req_id,
                         {{"mode", reboot_recovery_mode_str(st.mode)},
                          {"pending", std::move(pending)},
                          {"recovered", std::move(recovered)},
                          {"failed", std::move(failed)}}));
        return;
      }

      // Desktop extensions use the daemon's existing message handlers. The
      // bridge is restricted to same-user local connections, never TCP tokens.
      if (method == "space.select" || method == "tab.select" ||
          method == "tab.update" || method.starts_with("buffer.") ||
          method.starts_with("fleet.peer.") || method == "agent.list") {
        if (c.is_network || call_ctx.auth_kind != "uds_peercred" ||
            !call_ctx.allowed_space_ids.empty() ||
            !call_ctx.allowed_session_ids.empty())
          throw PermissionDenied("permission_denied: local desktop required");
        enforce_resource(call_ctx, eff_host, std::nullopt, std::nullopt);
        auto ack = [](const Message &) -> Json { return {{"applied", true}}; };
        if (method == "space.select") {
          dispatch_msg(SpaceSelect{SpaceId{req_u64(req, "space_id")}}, ack);
        } else if (method == "tab.select") {
          dispatch_msg(TabSelect{SpaceId{req_u64(req, "space_id")},
                                 TabId{req_u64(req, "tab_id")}}, ack);
        } else if (method == "tab.update") {
          // Node origins let the client reorder or drop shells without
          // copying or losing keep specs, labels or opaque restart metadata.
          const auto tid = TabId{req_u64(req, "tab_id")};
          const auto revision = req_u64(req, "workspace_rev");
          const auto active = req_u64(req, "active_leaf");
          const auto *nodes = lookup_param(req, "nodes");
          if (!nodes || !nodes->is_array() || nodes->empty() ||
              nodes->size() > 64 || active >= nodes->size())
            throw Problem(ErrorCode::Invalid, "invalid flat tab");
          const auto &ws = edit_workspace();
          if (ws.workspace_rev != revision)
            throw Problem(ErrorCode::RevisionConflict, "workspace changed");
          auto it = std::find_if(ws.tabs.begin(), ws.tabs.end(),
                                 [tid](const TabState &t){ return t.tab_id == tid; });
          if (it == ws.tabs.end())
            throw Problem(ErrorCode::Missing, "unknown tab");
          TabState tab = *it;
          flatten_tab_nodes(tab);
          std::vector<SplitNode> next;
          for (const auto &node : *nodes) {
            if (node.contains("origin")) {
              auto idx = req_u64(node, "origin");
              if (idx >= tab.nodes.size())
                throw Problem(ErrorCode::Invalid, "invalid shell origin");
              next.push_back(tab.nodes[idx]);
            } else {
              SplitNode leaf{};
              leaf.kind = parse_pane_kind(req_str(node, "kind", "terminal"));
              leaf.session_id = SessionId{req_u64(node, "session_id", 0)};
              leaf.buffer_id = BufferId{req_u64(node, "buffer_id", 0)};
              next.push_back(std::move(leaf));
            }
          }
          TabUpdate update{tid, req_str(req, "title", tab.title),
                           req_bool(req, "pinned", tab.pinned), uint32_t(active),
                           std::move(next), tab.labels, tab.meta_json};
          dispatch_msg(TabUpdateIfRevision{revision, std::move(update)},
                       [](const Message &m) {
            return json_tab(std::get<TabState>(m));
          });
        } else if (method.starts_with("fleet.peer.")) {
          if (remote_host)
            throw PermissionDenied("permission_denied: configure local fleet only");
          auto id = req_str(req, "peer_id");
          if (method == "fleet.peer.upsert") {
            FleetPeerSpec spec{};
            spec.id = id;
            spec.label = req_str(req, "label", id);
            spec.ssh = req_str(req, "ssh");
            spec.auto_connect = req_bool(req, "auto_connect", true);
            dispatch_msg(FleetPeerUpsert{std::move(spec)}, ack);
          } else if (method == "fleet.peer.remove")
            dispatch_msg(FleetPeerRemove{id}, ack);
          else
            dispatch_msg(FleetPeerReconnect{id}, ack);
        } else if (method == "agent.list") {
          dispatch_msg(AgentStatusList{}, [this, remote_host](const Message &m) -> Json {
            Json items = Json::array();
            for (const auto &a : std::get<AgentStatusListing>(m).items) {
              Json item = json_agent(a);
              if (!remote_host)
                attach_terminal_timestamps(item, a.session_id);
              items.push_back(std::move(item));
            }
            return {{"agents", std::move(items)}};
          });
        } else if (method == "buffer.list") {
          dispatch_msg(BufferList{}, [](const Message &m) -> Json {
            Json items = Json::array();
            for (const auto &b : std::get<BufferListing>(m).buffers)
              items.push_back({{"id", u64_str(b.buffer_id.value)}, {"path", b.path},
                               {"revision", u64_str(b.buffer_rev.value)}, {"dirty", b.dirty}});
            return {{"buffers", std::move(items)}};
          });
        } else if (method == "buffer.open") {
          dispatch_msg(BufferOpen{req_str(req, "path")}, json_buffer_reply);
        } else {
          auto id = BufferId{req_u64(req, "buffer_id")};
          if (method == "buffer.get")
            dispatch_msg(BufferGet{id}, json_buffer_reply);
          else if (method == "buffer.proposals")
            dispatch_msg(BufferListProposals{id}, json_buffer_reply);
          else if (method == "buffer.highlights")
            dispatch_msg(BufferHighlightsRead{id, 0, UINT32_MAX}, json_buffer_reply);
          else if (method == "buffer.diagnostics")
            dispatch_msg(DiagnosticsRead{id}, json_buffer_reply);
          else if (method == "buffer.annotations")
            dispatch_msg(AnnotationsRead{id}, json_buffer_reply);
          else if (method == "buffer.resolve") {
            auto index = req_u64(req, "index");
            if (index > UINT32_MAX || !lookup_param(req, "accept") ||
                !lookup_param(req, "accept")->is_boolean())
              throw Problem(ErrorCode::Invalid, "invalid hunk decision");
            dispatch_msg(BufferResolveHunk{id, req_u64(req, "proposal_id"),
                                           uint32_t(index), req_bool(req, "accept", false)}, ack);
          } else
            throw Problem(ErrorCode::Invalid, "unknown buffer operation");
        }
        return;
      }

      if (method == "space.create") {
        enforce_resource(call_ctx, eff_host, std::nullopt, std::nullopt);
        if (!call_ctx.allowed_space_ids.empty()) {
          throw PermissionDenied(
              "permission_denied: space-constrained token cannot create spaces");
        }
        SpaceCreate sc;
        sc.name = req_str(req, "name");
        sc.cwd = req_str(req, "cwd", "");
        sc.labels = parse_labels(req);
        sc.meta_json = req_str(req, "meta_json", "");
        audit_target = "space:new";
        dispatch_msg(std::move(sc), [](const Message &reply) -> Json {
          if (const auto *s = std::get_if<SpaceState>(&reply))
            return json_space(*s);
          throw Problem(ErrorCode::Io, "unexpected reply for space.create");
        });
        return;
      }

      if (method == "space.rename") {
        SpaceId spid{req_u64(req, "space_id")};
        enforce_resource(call_ctx, eff_host, spid.value, std::nullopt);
        audit_target = "space:" + u64_str(spid.value);
        std::string name = req_str(req, "name");
        const auto &ws = edit_workspace();
        const SpaceState *existing = nullptr;
        for (const auto &s : ws.spaces) {
          if (s.space_id == spid) {
            existing = &s;
            break;
          }
        }
        if (!existing)
          throw Problem(ErrorCode::Missing, "unknown space");
        SpaceUpdate su{spid, name, existing->cwd, existing->active_tab_id,
                       existing->labels, existing->meta_json};
        dispatch_msg(SpaceUpdateIfRevision{ws.workspace_rev, std::move(su)},
                     [](const Message &reply) -> Json {
          if (const auto *s = std::get_if<SpaceState>(&reply))
            return json_space(*s);
          throw Problem(ErrorCode::Io, "unexpected reply for space.rename");
        });
        return;
      }

      if (method == "space.delete") {
        SpaceId spid{req_u64(req, "space_id")};
        enforce_resource(call_ctx, eff_host, spid.value, std::nullopt);
        audit_target = "space:" + u64_str(spid.value);
        dispatch_msg(SpaceDelete{spid}, [spid](const Message &) -> Json {
          return {{"deleted", true}, {"space_id", u64_str(spid.value)}};
        });
        return;
      }

      if (method == "tab.create") {
        TabCreate tc;
        tc.space_id = SpaceId{req_u64(req, "space_id")};
        enforce_resource(call_ctx, eff_host, tc.space_id.value, std::nullopt);
        audit_target = "space:" + u64_str(tc.space_id.value);
        tc.title = req_str(req, "title");
        tc.pinned = req_bool(req, "pinned", false);
        tc.labels = parse_labels(req);
        tc.meta_json = req_str(req, "meta_json", "");
        if (const Json *nodes_v = lookup_param(req, "nodes");
            nodes_v && nodes_v->is_array() && !nodes_v->empty()) {
          for (const auto &el : *nodes_v) {
            if (!el.is_object())
              continue;
            SplitNode n{};
            if (el.contains("is_split") && el["is_split"].is_boolean())
              n.is_split = el["is_split"].get<bool>();
            if (el.contains("vertical") && el["vertical"].is_boolean())
              n.vertical = el["vertical"].get<bool>();
            if (el.contains("ratio_milli") && el["ratio_milli"].is_number_unsigned())
              n.ratio_milli = el["ratio_milli"].get<uint32_t>();
            if (el.contains("first") && el["first"].is_number_unsigned())
              n.first = el["first"].get<uint32_t>();
            if (el.contains("second") && el["second"].is_number_unsigned())
              n.second = el["second"].get<uint32_t>();
            if (el.contains("kind") && el["kind"].is_string())
              n.kind = parse_pane_kind(el["kind"].get<std::string>());
            if (el.contains("session_id")) {
              if (auto v = parse_u64_val(el["session_id"]))
                n.session_id = SessionId{*v};
            }
            if (el.contains("buffer_id")) {
              if (auto v = parse_u64_val(el["buffer_id"]))
                n.buffer_id = BufferId{*v};
            }
            if (el.contains("pane_name") && el["pane_name"].is_string())
              n.pane_name = el["pane_name"].get<std::string>();
            if (!n.is_split && n.kind == PaneKind::Terminal && n.session_id.value)
              check_session_access(n.session_id);
            tc.nodes.push_back(std::move(n));
          }
        }
        if (tc.nodes.empty()) {
          SplitNode leaf{};
          leaf.kind = PaneKind::Terminal;
          if (const Json *sid_v = lookup_param(req, "session_id");
              sid_v && !sid_v->is_null()) {
            if (auto v = parse_u64_val(*sid_v))
              leaf.session_id = SessionId{*v};
          }
          if (leaf.session_id.value)
            check_session_access(leaf.session_id);
          leaf.pane_name = req_str(req, "pane_name", "");
          tc.nodes.push_back(std::move(leaf));
        }
        dispatch_msg(std::move(tc), [](const Message &reply) -> Json {
          if (const auto *t = std::get_if<TabState>(&reply))
            return json_tab(*t);
          throw Problem(ErrorCode::Io, "unexpected reply for tab.create");
        });
        return;
      }

      if (method == "tab.rename") {
        TabId tid{req_u64(req, "tab_id")};
        std::string title = req_str(req, "title");
        const auto &ws = edit_workspace();
        const TabState *existing = nullptr;
        for (const auto &t : ws.tabs) {
          if (t.tab_id == tid) {
            existing = &t;
            break;
          }
        }
        if (!existing) {
          if (!call_ctx.allowed_space_ids.empty())
            throw PermissionDenied("permission_denied: tab not permitted");
          throw Problem(ErrorCode::Missing, "unknown tab");
        }
        enforce_resource(call_ctx, eff_host, existing->space_id.value,
                         std::nullopt);
        audit_target = "tab:" + u64_str(tid.value);
        TabUpdate tu{tid, title, existing->pinned, existing->active_leaf,
                     existing->nodes, existing->labels, existing->meta_json};
        dispatch_msg(TabUpdateIfRevision{ws.workspace_rev, std::move(tu)},
                     [](const Message &reply) -> Json {
          if (const auto *t = std::get_if<TabState>(&reply))
            return json_tab(*t);
          throw Problem(ErrorCode::Io, "unexpected reply for tab.rename");
        });
        return;
      }

      if (method == "tab.close") {
        TabId tid{req_u64(req, "tab_id")};
        std::optional<uint64_t> tab_sp =
            (!remote_host && host.workspace)
                ? find_tab_space_id(host.workspace(), tid)
                : std::nullopt;
        if (!tab_sp && !call_ctx.allowed_space_ids.empty())
          throw PermissionDenied("permission_denied: tab not permitted");
        enforce_resource(call_ctx, eff_host, tab_sp, std::nullopt);
        audit_target = "tab:" + u64_str(tid.value);
        dispatch_msg(TabClose{tid}, [tid](const Message &) -> Json {
          return {{"closed", true}, {"tab_id", u64_str(tid.value)}};
        });
        return;
      }

      if (method == "tab.add_shell") {
        // Do not start a command on a peer that cannot safely attach it.
        if (remote_host) {
          edit_workspace();
          for (const auto &peer : peer_snapshot.peers)
            if (peer.id == eff_host &&
                !(peer.capabilities & WireCapWorkspaceEdits))
              throw Problem(ErrorCode::Version, "peer lacks revision-checked workspace edits");
        }
        TabId tid{req_u64(req, "tab_id")};
        if (!call_ctx.allowed_session_ids.empty()) {
          throw PermissionDenied(
              "permission_denied: session-constrained token cannot create shells");
        }
        std::string pane_name = req_str(req, "name", "");
        if (pane_name.empty())
          pane_name = req_str(req, "pane_name", "");
        if (pane_name.size() > 256 || !valid_utf8(pane_name))
          throw Problem(ErrorCode::Invalid, "invalid shell name");
        std::string req_cwd = req_str(req, "cwd", "");
        if (req_cwd.size() > 4096 || req_cwd.find('\0') != std::string::npos ||
            !valid_utf8(req_cwd))
          throw Problem(ErrorCode::Invalid, "invalid cwd");
        std::string cmd_str = req_str(req, "command", "");
        if (cmd_str.size() > 8192 || cmd_str.find('\0') != std::string::npos ||
            !valid_utf8(cmd_str))
          throw Problem(ErrorCode::Invalid, "invalid command");
        std::vector<std::string> argv;
        if (const Json *av = lookup_param(req, "argv"); av && av->is_array()) {
          if (!cmd_str.empty())
            throw Problem(ErrorCode::Invalid,
                          "argv and command are mutually exclusive");
          for (const auto &el : *av) {
            if (!el.is_string())
              throw Problem(ErrorCode::Invalid, "argv entries must be strings");
            argv.push_back(el.get<std::string>());
          }
        } else if (!cmd_str.empty()) {
          const char *sh =
              ::access("/bin/bash", X_OK) == 0 ? "/bin/bash" : "/bin/sh";
          argv = {sh, "-lc", cmd_str};
        }
        uint16_t cols =
            uint16_t(std::clamp<uint64_t>(req_u64(req, "cols", 80), 1, 1000));
        uint16_t rows =
            uint16_t(std::clamp<uint64_t>(req_u64(req, "rows", 24), 1, 500));
        audit_target = "tab:" + u64_str(tid.value);

        auto run_on_workspace = [this, cfd, cookie, req_id, call_ctx, eff_host,
                                 target_host, remote_host, method, scope_text,
                                 should_audit, audit_target, tid, pane_name,
                                 req_cwd, argv, cols,
                                 rows](const WorkspaceState &ws) mutable {
          const TabState *existing = nullptr;
          for (const auto &t : ws.tabs) {
            if (t.tab_id == tid) {
              existing = &t;
              break;
            }
          }
          if (!existing) {
            if (!call_ctx.allowed_space_ids.empty()) {
              audit(call_ctx, eff_host, method, scope_text, audit_target,
                    "deny", "permission_denied");
              reply_by_cookie(cfd, cookie,
                              make_err_response(
                                  req_id, "permission_denied",
                                  "permission_denied: tab not permitted"));
              return;
            }
            reply_by_cookie(cfd, cookie,
                            make_err_response(req_id, "missing", "unknown tab"));
            return;
          }
          try {
            enforce_resource(call_ctx, eff_host, existing->space_id.value,
                             std::nullopt);
          } catch (const PermissionDenied &e) {
            audit(call_ctx, eff_host, method, scope_text, audit_target, "deny",
                  "permission_denied");
            reply_by_cookie(cfd, cookie,
                            make_err_response(req_id, "permission_denied",
                                              e.what()));
            return;
          }
          TabState flat = *existing;
          flatten_tab_nodes(flat);
          if (flat.nodes.size() >= 64) {
            reply_by_cookie(cfd, cookie,
                            make_err_response(req_id, "limit",
                                              "tab shell limit reached"));
            return;
          }
          std::string cwd = req_cwd;
          if (cwd.empty()) {
            for (const auto &sp : ws.spaces) {
              if (sp.space_id == flat.space_id && !sp.cwd.empty()) {
                cwd = sp.cwd;
                break;
              }
            }
          }
          if (cwd.empty()) {
            if (const char *home = std::getenv("HOME"); home && *home)
              cwd = home;
            else
              cwd = "/";
          }
          auto send_step = [this, remote_host, target_host,
                            call_ctx](Message m,
                                      std::function<void(Message)> cb) {
            if (remote_host)
              host.dispatch_fleet(target_host, call_ctx, std::move(m),
                                  std::move(cb));
            else
              host.dispatch_local(call_ctx, std::move(m), std::move(cb));
          };
          send_step(
              TabAddShellIfRevision{ws.workspace_rev, tid, cols, rows, pane_name,
                  KeepSpec{argv.empty(), argv.empty() ? "shell" : "", cwd, argv, "", ""}},
              [this, cfd, cookie, req_id, call_ctx, eff_host, remote_host, method,
               scope_text, should_audit, audit_target, pane_name](Message reply) {
                if (const auto *err = std::get_if<ErrorResponse>(&reply)) {
                  auto code = map_error_code(err->code, err->message);
                  if (code == "io")
                    code = "outcome_unknown";
                  if (should_audit)
                    audit(call_ctx, eff_host, method, scope_text, audit_target, "allow", code);
                  reply_by_cookie(cfd, cookie, make_err_response(req_id, code, err->message));
                  return;
                }
                auto *tab = std::get_if<TabState>(&reply);
                if (!tab || tab->active_leaf >= tab->nodes.size()) {
                  reply_by_cookie(cfd, cookie, make_err_response(req_id, "outcome_unknown",
                                  "unexpected reply for tab.add_shell"));
                  return;
                }
                auto sid = tab->nodes[tab->active_leaf].session_id;
                if (should_audit)
                  audit(call_ctx, eff_host, method, scope_text, audit_target, "allow", "ok");
                Json payload = {{"tab_id", u64_str(tab->tab_id.value)},
                                {"session_id", u64_str(sid.value)},
                                {"pane_name", pane_name},
                                {"active_leaf", tab->active_leaf},
                                {"active_shell_index", tab->active_leaf}};
                if (!remote_host)
                  attach_terminal_timestamps(payload, sid);
                reply_by_cookie(cfd, cookie,
                                make_ok_response(req_id, std::move(payload)));
              });
        };

        if (remote_host) {
          if (!host.dispatch_fleet)
            throw Problem(ErrorCode::Io, "fleet routing unavailable");
          host.dispatch_fleet(
              target_host, call_ctx, WorkspaceGet{},
              [this, cfd, cookie, req_id,
               run_on_workspace = std::move(run_on_workspace)](
                  Message reply) mutable {
                if (const auto *err = std::get_if<ErrorResponse>(&reply)) {
                  reply_by_cookie(
                      cfd, cookie,
                      make_err_response(req_id,
                                        map_error_code(err->code, err->message),
                                        err->message));
                  return;
                }
                if (const auto *ws = std::get_if<WorkspaceState>(&reply)) {
                  run_on_workspace(*ws);
                  return;
                }
                reply_by_cookie(
                    cfd, cookie,
                    make_err_response(req_id, "io",
                                      "unexpected reply for workspace.get"));
              });
        } else {
          run_on_workspace(host.workspace());
        }
        return;
      }

      if (method == "tab.select_shell") {
        TabId tid{req_u64(req, "tab_id")};
        std::optional<uint64_t> req_sid;
        std::optional<uint32_t> req_idx;
        if (const Json *sv = lookup_param(req, "session_id");
            sv && !sv->is_null()) {
          auto parsed = parse_u64_val(*sv);
          if (!parsed || !*parsed)
            throw Problem(ErrorCode::Invalid, "invalid session_id");
          req_sid = *parsed;
        }
        if (const Json *iv = lookup_param(req, "index");
            iv && !iv->is_null()) {
          if (!iv->is_number_unsigned())
            throw Problem(ErrorCode::Invalid, "index must be an unsigned integer");
          uint64_t raw_i = iv->get<uint64_t>();
          if (raw_i > 64)
            throw Problem(ErrorCode::Invalid, "shell index out of range");
          req_idx = uint32_t(raw_i);
        }
        if (!req_sid && !req_idx)
          throw Problem(ErrorCode::Invalid,
                        "tab.select_shell requires session_id or index");
        audit_target = "tab:" + u64_str(tid.value);

        auto run_select = [this, cfd, cookie, req_id, call_ctx, eff_host,
                           target_host, remote_host, method, scope_text,
                           should_audit, audit_target, tid, req_sid,
                           req_idx](const WorkspaceState &ws) mutable {
          const TabState *existing = nullptr;
          for (const auto &t : ws.tabs) {
            if (t.tab_id == tid) {
              existing = &t;
              break;
            }
          }
          if (!existing) {
            if (!call_ctx.allowed_space_ids.empty()) {
              audit(call_ctx, eff_host, method, scope_text, audit_target,
                    "deny", "permission_denied");
              reply_by_cookie(cfd, cookie,
                              make_err_response(
                                  req_id, "permission_denied",
                                  "permission_denied: tab not permitted"));
              return;
            }
            reply_by_cookie(cfd, cookie,
                            make_err_response(req_id, "missing", "unknown tab"));
            return;
          }
          TabState flat = *existing;
          flatten_tab_nodes(flat);
          uint32_t target_idx = UINT32_MAX;
          if (req_sid) {
            for (uint32_t i = 0; i < flat.nodes.size(); ++i) {
              if (flat.nodes[i].kind == PaneKind::Terminal &&
                  flat.nodes[i].session_id.value == *req_sid) {
                target_idx = i;
                break;
              }
            }
            if (target_idx == UINT32_MAX) {
              reply_by_cookie(
                  cfd, cookie,
                  make_err_response(req_id, "missing", "session not in tab"));
              return;
            }
          } else {
            if (*req_idx >= flat.nodes.size()) {
              reply_by_cookie(
                  cfd, cookie,
                  make_err_response(req_id, "invalid",
                                    "shell index out of range"));
              return;
            }
            target_idx = *req_idx;
          }
          std::optional<uint64_t> sel_sid;
          if (flat.nodes[target_idx].kind == PaneKind::Terminal &&
              flat.nodes[target_idx].session_id.value)
            sel_sid = flat.nodes[target_idx].session_id.value;
          try {
            enforce_resource(call_ctx, eff_host, flat.space_id.value, sel_sid);
          } catch (const PermissionDenied &e) {
            audit(call_ctx, eff_host, method, scope_text, audit_target, "deny",
                  "permission_denied");
            reply_by_cookie(cfd, cookie,
                            make_err_response(req_id, "permission_denied",
                                              e.what()));
            return;
          }
          TabUpdate tu{flat.tab_id, flat.title, flat.pinned, target_idx,
                       std::move(flat.nodes), flat.labels, flat.meta_json};
          auto cb = [this, cfd, cookie, req_id, call_ctx, eff_host, method,
                     scope_text, should_audit, audit_target,
                     sel_sid](Message reply) mutable {
            if (const auto *err = std::get_if<ErrorResponse>(&reply)) {
              std::string ec = map_error_code(err->code, err->message);
              if (should_audit)
                audit(call_ctx, eff_host, method, scope_text, audit_target,
                      "allow", ec);
              reply_by_cookie(cfd, cookie,
                              make_err_response(req_id, ec, err->message));
              return;
            }
            const auto *updated = std::get_if<TabState>(&reply);
            if (!updated) {
              reply_by_cookie(
                  cfd, cookie,
                  make_err_response(req_id, "io",
                                    "unexpected reply for tab.select_shell"));
              return;
            }
            if (should_audit)
              audit(call_ctx, eff_host, method, scope_text, audit_target,
                    "allow", "ok");
            reply_by_cookie(
                cfd, cookie,
                make_ok_response(
                    req_id,
                    {{"tab_id", u64_str(updated->tab_id.value)},
                     {"active_leaf", updated->active_leaf},
                     {"active_shell_index", updated->active_leaf},
                     {"session_id",
                      sel_sid ? Json(u64_str(*sel_sid)) : Json(nullptr)}}));
          };
          TabUpdateIfRevision edit{ws.workspace_rev, std::move(tu)};
          if (remote_host)
            host.dispatch_fleet(target_host, call_ctx, std::move(edit),
                                std::move(cb));
          else
            host.dispatch_local(call_ctx, std::move(edit), std::move(cb));
        };

        if (remote_host) {
          if (!host.dispatch_fleet)
            throw Problem(ErrorCode::Io, "fleet routing unavailable");
          host.dispatch_fleet(
              target_host, call_ctx, WorkspaceGet{},
              [this, cfd, cookie, req_id,
               run_select = std::move(run_select)](Message reply) mutable {
                if (const auto *err = std::get_if<ErrorResponse>(&reply)) {
                  reply_by_cookie(
                      cfd, cookie,
                      make_err_response(req_id,
                                        map_error_code(err->code, err->message),
                                        err->message));
                  return;
                }
                if (const auto *ws = std::get_if<WorkspaceState>(&reply)) {
                  run_select(*ws);
                  return;
                }
                reply_by_cookie(
                    cfd, cookie,
                    make_err_response(req_id, "io",
                                      "unexpected reply for workspace.get"));
              });
        } else {
          run_select(host.workspace());
        }
        return;
      }

      if (method == "terminal.list") {
        enforce_resource(call_ctx, eff_host, std::nullopt, std::nullopt);
        if (!remote_host && host.list_terminals) {
          const WorkspaceState *cur_ws =
              host.workspace ? &host.workspace() : nullptr;
          Json arr = Json::array();
          for (const auto &ti : host.list_terminals()) {
            std::optional<uint64_t> owning_sp =
                cur_ws ? find_session_space_id(*cur_ws, ti.summary.session_id)
                       : std::nullopt;
            if (!allows_session(call_ctx, ti.summary.session_id.value,
                                owning_sp))
              continue;
            Json entry = json_terminal_info(ti);
            entry["host"] = eff_host;
            arr.push_back(std::move(entry));
          }
          send_json(c, make_ok_response(
                           req_id,
                           {{"host", eff_host}, {"terminals", std::move(arr)}}));
          return;
        }
        // An unopened peer in the desktop sidebar still needs lifecycle and
        // status updates. Bind once before the snapshot. Frames and transcripts
        // still require their own explicit attachments or subscriptions.
        const bool watch_peer = remote_host && !c.is_network &&
                                call_ctx.auth_kind == "uds_peercred" &&
                                !call_ctx.resource_scoped();
        if (watch_peer)
          ensure_peer_binding(c, eff_host);

        dispatch_msg(TerminalList{}, [this, call_ctx, eff_host, remote_host,
                                      watch_peer](const Message &reply) -> Json {
          const auto *tl = std::get_if<TerminalListing>(&reply);
          if (!tl)
            throw Problem(ErrorCode::Io, "unexpected reply for terminal.list");

          Json arr = Json::array();
          std::map<SessionId, size_t> rows;
          for (const auto &s : tl->terminals) {
            if (!allows_session(call_ctx, s.session_id.value, std::nullopt))
              continue;
            rows.emplace(s.session_id, arr.size());
            Json entry = json_terminal_summary(s);
            entry["host"] = eff_host;
            arr.push_back(std::move(entry));
          }

          // Merge at reply time so a slow list cannot overwrite a newer push.
          // Only enrich sessions present in this caller's filtered snapshot.
          if (remote_host && host.list_fleet_peers) {
            for (const auto &peer : host.list_fleet_peers().peers) {
              if (peer.id != eff_host || peer.state != FleetPeerState::Connected)
                continue;
              for (const auto &a : peer.agent_statuses)
                if (auto it = rows.find(a.session_id); it != rows.end())
                  arr[it->second].update(json_agent(a));
              if (watch_peer) {
                for (const auto &st : peer.statuses) {
                  if (auto it = rows.find(st.session_id); it != rows.end()) {
                    arr[it->second]["attention"] = st.attention;
                    arr[it->second]["unread"] = st.unread;
                  }
                }
              }
              break;
            }
          }
          return {{"host", eff_host}, {"terminals", std::move(arr)}};
        });
        return;
      }

      if (method == "terminal.create") {
        enforce_resource(call_ctx, eff_host, std::nullopt, std::nullopt);
        if (!call_ctx.allowed_session_ids.empty()) {
          throw PermissionDenied(
              "permission_denied: session-constrained token cannot create terminals");
        }
        TerminalCreate tc;
        tc.cols = uint16_t(std::clamp<uint64_t>(req_u64(req, "cols", 80), 1, 1000));
        tc.rows = uint16_t(std::clamp<uint64_t>(req_u64(req, "rows", 24), 1, 500));
        tc.cwd = req_str(req, "cwd", "");
        if (const Json *av = lookup_param(req, "argv"); av && av->is_array()) {
          for (const auto &el : *av) {
            if (!el.is_string())
              throw Problem(ErrorCode::Invalid, "argv entries must be strings");
            tc.argv.push_back(el.get<std::string>());
          }
        }
        audit_target = "terminal:new";
        dispatch_msg(std::move(tc), [this, remote_host](const Message &reply) -> Json {
          if (const auto *cr = std::get_if<TerminalCreated>(&reply)) {
            Json payload = {
                {"session_id", u64_str(cr->session_id.value)},
                {"cols", cr->frame.cols},
                {"rows", cr->frame.rows},
                {"generation", u64_str(cr->frame.generation.value)},
                {"alive", true},
                {"exit_status", -1},
            };
            if (!remote_host)
              attach_terminal_timestamps(payload, cr->session_id);
            return payload;
          }
          throw Problem(ErrorCode::Io, "unexpected reply for terminal.create");
        });
        return;
      }

      if (method == "terminal.attach") {
        SessionId sid{req_u64(req, "session_id")};
        check_session_access(sid);
        bool binary_frames = req_bool(req, "binary_frames", false);
        uint64_t stream_id = binary_frames ? req_u64(req, "stream_id", 0) : 0;
        bool has_cols = lookup_param(req, "cols") != nullptr &&
                        !lookup_param(req, "cols")->is_null();
        bool has_rows = lookup_param(req, "rows") != nullptr &&
                        !lookup_param(req, "rows")->is_null();
        std::string sizing_policy = req_str(req, "sizing_policy", "");
        if (remote_host) {
          if (!host.bind_peer_client || !host.forward_peer_packet)
            throw Problem(ErrorCode::Io, "fleet peer streaming unavailable");
          bool want_resize =
              has_cols && has_rows && (sizing_policy == "follow-active");
          uint16_t resize_cols = 0;
          uint16_t resize_rows = 0;
          uint16_t cell_w = 0;
          uint16_t cell_h = 0;
          if (want_resize) {
            if (!has_scopes(call_ctx, Scope::TermWrite))
              throw PermissionDenied(
                  "permission_denied: missing scope [term:write] for resize in terminal.attach");
            resize_cols =
                uint16_t(std::clamp<uint64_t>(req_u64(req, "cols"), 1, 1000));
            resize_rows =
                uint16_t(std::clamp<uint64_t>(req_u64(req, "rows"), 1, 500));
            cell_w = uint16_t(req_u64(req, "cell_w_px", 0));
            cell_h = uint16_t(req_u64(req, "cell_h_px", 0));
          }

          auto pit = ensure_peer_binding(c, eff_host);
          if (auto old = pit->second.attached.find(sid);
              old != pit->second.attached.end() && old->second.snapshot_request) {
            finish_attach(c, pit->second, old->second.snapshot_request, nullptr,
                          "cancelled", "superseded by another attach");
            pit = ensure_peer_binding(c, eff_host);
          }
          if (pit->second.pending_attach_reqs.size() >= 64)
            throw Problem(ErrorCode::Limit, "too many pending terminal attachments");
          uint64_t pcookie = pit->second.peer_cookie;
          uint64_t att_rid = pit->second.next_req_id++;
          pit->second.attached[sid] = RemoteAttachedTerm{binary_frames, stream_id, att_rid};
          pit->second.pending_attach_reqs.emplace(
              att_rid, PendingAttach{sid, host.now_ms() + 4000, req_id, scope_text});

          if (want_resize) {
            host.forward_peer_packet(
                pcookie,
                Packet{RequestId{0},
                       TerminalResize{sid, resize_cols, resize_rows, cell_w,
                                      cell_h}});
          }
          host.forward_peer_packet(
              pcookie,
              Packet{RequestId{att_rid}, TerminalAttach{sid, Generation{0}}});
          // A synchronous peer close already completed the pending request.
          return;
        }
        if (host.ensure_session_recovered)
          (void)host.ensure_session_recovered(sid);
        if (has_cols && has_rows) {
          if (!has_scopes(call_ctx, Scope::TermWrite))
            throw PermissionDenied(
                "permission_denied: missing scope [term:write] for resize in terminal.attach");
          uint16_t cols = uint16_t(std::clamp<uint64_t>(req_u64(req, "cols"), 1, 1000));
          uint16_t rows = uint16_t(std::clamp<uint64_t>(req_u64(req, "rows"), 1, 500));
          host.dispatch_local(call_ctx, TerminalResize{sid, cols, rows, 0, 0},
                              [](Message) {});
        }
        auto summary = host.terminal_summary ? host.terminal_summary(sid)
                                             : std::nullopt;
        if (!summary)
          throw Problem(ErrorCode::Missing, "unknown terminal");
        TerminalFrame frame = host.snapshot_terminal(sid, Generation{0});
        c.attached[sid] = AttachedTerm{binary_frames, frame.generation, stream_id};
        c.pending_frames.erase(sid);
        audit(call_ctx, eff_host, method, scope_text, audit_target, "allow",
              "ok");
        Json attach_payload = {{"session_id", u64_str(sid.value)},
                               {"host", eff_host},
                               {"attached", true},
                               {"cols", frame.cols},
                               {"rows", frame.rows},
                               {"generation", u64_str(frame.generation.value)},
                               {"binary_frames", binary_frames},
                               {"alive", summary->alive},
                               {"exit_status", summary->exit_status}};
        attach_terminal_timestamps(attach_payload, sid);
        send_json(c, make_ok_response(req_id, std::move(attach_payload)));
        send_terminal_frame_to_client(c, sid, frame);
        return;
      }

      if (method == "terminal.detach") {
        SessionId sid{req_u64(req, "session_id")};
        if (remote_host) {
          check_session_access(sid);
          if (auto pit = c.peer_bindings.find(eff_host);
              pit != c.peer_bindings.end()) {
            uint64_t pcookie = pit->second.peer_cookie;
            auto removed = pit->second.attached.extract(sid);
            if (!removed.empty() && removed.mapped().snapshot_request)
              finish_attach(c, pit->second, removed.mapped().snapshot_request, nullptr,
                            "cancelled", "detached before snapshot");
            if (host.forward_peer_packet) {
              host.forward_peer_packet(
                  pcookie, Packet{RequestId{0}, TerminalDetach{sid}});
            }
          }
          send_json(c, make_ok_response(req_id,
                                        {{"session_id", u64_str(sid.value)},
                                         {"host", eff_host},
                                         {"detached", true}}));
          return;
        }
        c.attached.erase(sid);
        c.pending_frames.erase(sid);
        send_json(c, make_ok_response(req_id,
                                      {{"session_id", u64_str(sid.value)},
                                       {"host", eff_host},
                                       {"detached", true}}));
        return;
      }

      if (method == "terminal.input") {
        SessionId sid{req_u64(req, "session_id")};
        check_session_access(sid);
        std::string data;
        if (lookup_param(req, "data"))
          data = req_str(req, "data");
        else if (lookup_param(req, "bytes"))
          data = req_str(req, "bytes");
        else
          data = req_str(req, "text");
        dispatch_msg(TerminalInputBytes{sid, std::move(data)},
                     [sid](const Message &) -> Json {
                       return {{"session_id", u64_str(sid.value)}};
                     });
        return;
      }

      if (method == "terminal.key") {
        TerminalKeyEvent ke;
        ke.session_id = SessionId{req_u64(req, "session_id")};
        check_session_access(ke.session_id);
        ke.action = uint8_t(req_u64(req, "action", 1));
        ke.mods = parse_key_mods(lookup_param(req, "mods"));
        ke.utf8 = req_str(req, "utf8", "");
        const Json *key_v = lookup_param(req, "key");
        if (!key_v || key_v->is_null()) {
          ke.key = 0;
        } else if (key_v->is_number_unsigned() || key_v->is_number_integer()) {
          auto parsed = parse_u64_val(*key_v);
          if (!parsed)
            throw Problem(ErrorCode::Invalid, "invalid uint32 field: key");
          ke.key = uint32_t(*parsed);
        } else if (key_v->is_string()) {
          const auto &s = key_v->get_ref<const std::string &>();
          auto k = key_spec(s, (ke.mods & GHOSTTY_MODS_SHIFT) != 0);
          if (k.ok) {
            ke.key = k.key;
            if (ke.utf8.empty())
              ke.utf8 = std::move(k.utf8);
          } else if (auto num = parse_u64_val(*key_v)) {
            ke.key = uint32_t(*num);
          } else {
            throw Problem(ErrorCode::Invalid, "unknown key: " + s);
          }
        } else {
          throw Problem(ErrorCode::Invalid, "invalid key field");
        }
        SessionId sid = ke.session_id;
        dispatch_msg(std::move(ke), [sid](const Message &) -> Json {
          return {{"session_id", u64_str(sid.value)}};
        });
        return;
      }

      if (method == "terminal.paste") {
        SessionId sid{req_u64(req, "session_id")};
        check_session_access(sid);
        std::string utf8 = lookup_param(req, "text") ? req_str(req, "text")
                                                     : req_str(req, "utf8");
        dispatch_msg(TerminalPaste{sid, std::move(utf8)},
                     [sid](const Message &) -> Json {
                       return {{"session_id", u64_str(sid.value)}};
                     });
        return;
      }

      if (method == "terminal.resize") {
        TerminalResize tr;
        tr.session_id = SessionId{req_u64(req, "session_id")};
        check_session_access(tr.session_id);
        tr.cols = uint16_t(std::clamp<uint64_t>(req_u64(req, "cols"), 1, 1000));
        tr.rows = uint16_t(std::clamp<uint64_t>(req_u64(req, "rows"), 1, 500));
        tr.cell_w_px = uint16_t(req_u64(req, "cell_w_px", 0));
        tr.cell_h_px = uint16_t(req_u64(req, "cell_h_px", 0));
        SessionId sid = tr.session_id;
        dispatch_msg(std::move(tr), [sid](const Message &) -> Json {
          return {{"session_id", u64_str(sid.value)}};
        });
        return;
      }

      if (method == "terminal.signal") {
        SessionId sid{req_u64(req, "session_id")};
        check_session_access(sid);
        int sig = parse_signal_value(req, "signal");
        dispatch_msg(TerminalSendSignal{sid, sig}, [sid, sig](const Message &reply) -> Json {
          if (!std::holds_alternative<Ack>(reply))
            throw Problem(ErrorCode::Io, "unexpected terminal signal response");
          return {{"session_id", u64_str(sid.value)}, {"signal", sig}};
        });
        return;
      }

      if (method == "terminal.rename") {
        SessionId sid{req_u64(req, "session_id")};
        check_session_access(sid);
        std::string name = req_str(req, "name");
        dispatch_msg(TerminalRename{sid, name},
                     [sid, name](const Message &) -> Json {
                       return {{"session_id", u64_str(sid.value)},
                               {"name", name}};
                     });
        return;
      }

      if (method == "terminal.close") {
        SessionId sid{req_u64(req, "session_id")};
        check_session_access(sid);
        int sig = parse_signal_value(req, "signal", 0);
        dispatch_msg(TerminalClose{sid, sig}, [sid](const Message &) -> Json {
          return {{"session_id", u64_str(sid.value)}, {"closed", true}};
        });
        return;
      }

      if (method == "terminal.clear_flags") {
        SessionId sid{req_u64(req, "session_id")};
        check_session_access(sid);
        dispatch_msg(TerminalClearFlags{sid}, [sid](const Message &) -> Json {
          return {{"session_id", u64_str(sid.value)}};
        });
        return;
      }

      if (method == "terminal.scrollback") {
        TerminalScrollbackRead sr;
        sr.session_id = SessionId{req_u64(req, "session_id")};
        check_session_access(sr.session_id);
        sr.start_row = uint32_t(req_u64(req, "start_row", 0));
        sr.max_rows = uint32_t(std::clamp<uint64_t>(
            req_u64(req, "max_rows", 200), 1, 10000));
        uint32_t start_row = sr.start_row;
        dispatch_msg(std::move(sr), [start_row](const Message &reply) -> Json {
          if (const auto *rows = std::get_if<ScrollbackRows>(&reply)) {
            Json out_rows = Json::array();
            for (const auto &r : rows->rows)
              out_rows.push_back({{"y", r.y}, {"text", row_plain_text(r)}});
            return {
                {"session_id", u64_str(rows->session_id.value)},
                {"start_row", start_row},
                {"total", u64_str(rows->total)},
                {"rows", std::move(out_rows)},
            };
          }
          throw Problem(ErrorCode::Io,
                        "unexpected reply for terminal.scrollback");
        });
        return;
      }

      if (method == "prompt.list") {
        enforce_resource(call_ctx, eff_host, std::nullopt, std::nullopt);
        dispatch_msg(PromptsV2Read{}, [this, call_ctx](const Message &reply) -> Json {
          if (const auto *pl2 = std::get_if<PromptV2Listing>(&reply)) {
            Json arr = Json::array();
            for (const auto &p : pl2->prompts) {
              if (!may_see_prompt(call_ctx, p.session_id))
                continue;
              arr.push_back(json_prompt_v2(p));
            }
            return {{"prompts", std::move(arr)}};
          }
          if (const auto *pl = std::get_if<PromptListing>(&reply)) {
            Json arr = Json::array();
            for (const auto &p : pl->prompts) {
              if (!may_see_prompt(call_ctx, p.session_id))
                continue;
              arr.push_back(json_prompt(p));
            }
            return {{"prompts", std::move(arr)}};
          }
          throw Problem(ErrorCode::Io, "unexpected reply for prompt.list");
        });
        return;
      }

      if (method == "prompt.answer") {
        enforce_resource(call_ctx, eff_host, std::nullopt, std::nullopt);
        PromptV2Answer pa;
        pa.prompt_id = req_u64(req, "prompt_id");
        pa.prompt_epoch = req_u64(req, "prompt_epoch", 0);
        if (!may_see_result(call_ctx, pa.prompt_id, pa.prompt_epoch))
          throw PermissionDenied("permission_denied: prompt outside grant");
        pa.request_id = req_str(req, "request_id", "");

        const Json *cancel_p = lookup_param(req, "cancel");
        const Json *opt_p = lookup_param(req, "option_index");
        const Json *sel_p = lookup_param(req, "selected_indices");
        const Json *custom_p = lookup_param(req, "custom_text");
        const Json *answers_p = lookup_param(req, "answers");
        bool has_cancel = cancel_p && !cancel_p->is_null();
        bool has_opt = opt_p && !opt_p->is_null();
        bool has_sel = sel_p && !sel_p->is_null();
        bool has_custom = custom_p && !custom_p->is_null();
        bool has_answers = answers_p && !answers_p->is_null();

        auto parse_i32_array = [](const Json &arr, const char *field) {
          if (!arr.is_array())
            throw Problem(ErrorCode::Invalid,
                          std::string("expected array field: ") + field);
          std::vector<int32_t> out;
          out.reserve(arr.size());
          for (const auto &el : arr) {
            if (!el.is_number_integer())
              throw Problem(ErrorCode::Invalid,
                            std::string("expected integer in ") + field);
            int64_t v = el.get<int64_t>();
            if (v < INT32_MIN || v > INT32_MAX)
              throw Problem(ErrorCode::Invalid,
                            std::string("integer out of range in ") + field);
            out.push_back(int32_t(v));
          }
          return out;
        };

        if (has_cancel && req_bool(req, "cancel", false)) {
          pa.cancel = true;
        } else if (has_answers) {
          if (!answers_p->is_array())
            throw Problem(ErrorCode::Invalid,
                          "expected array field: answers");
          pa.answers.reserve(answers_p->size());
          for (size_t i = 0; i < answers_p->size(); ++i) {
            const auto &item = (*answers_p)[i];
            if (!item.is_object())
              throw Problem(ErrorCode::Invalid,
                            "expected object in answers array");
            PromptQuestionAnswer qa;
            if (auto it = item.find("id");
                it != item.end() && !it->is_null()) {
              if (!it->is_string())
                throw Problem(ErrorCode::Invalid,
                              "expected string field: id");
              qa.id = it->get<std::string>();
            }
            if (auto it = item.find("question_index");
                it != item.end() && !it->is_null()) {
              auto qi = parse_u64_val(*it);
              if (!qi || *qi > UINT32_MAX)
                throw Problem(ErrorCode::Invalid,
                              "invalid uint32 field: question_index");
              qa.question_index = uint32_t(*qi);
            } else if (qa.id.empty()) {
              qa.question_index = uint32_t(i);
            }
            if (auto it = item.find("option_index");
                it != item.end() && !it->is_null()) {
              if (!it->is_number_integer())
                throw Problem(ErrorCode::Invalid,
                              "expected integer field: option_index");
              int64_t v = it->get<int64_t>();
              if (v < INT32_MIN || v > INT32_MAX)
                throw Problem(ErrorCode::Invalid,
                              "integer out of range: option_index");
              qa.option_index = int32_t(v);
            }
            if (auto it = item.find("selected_indices");
                it != item.end() && !it->is_null()) {
              qa.selected_indices = parse_i32_array(*it, "selected_indices");
            }
            if (auto it = item.find("custom_text");
                it != item.end() && !it->is_null()) {
              if (!it->is_string())
                throw Problem(ErrorCode::Invalid,
                              "expected string field: custom_text");
              qa.custom_text = it->get<std::string>();
            }
            pa.answers.push_back(std::move(qa));
          }
        } else if (has_opt && !has_cancel && !has_sel && !has_custom) {
          int64_t opt = req_i64(req, "option_index");
          if (opt < INT32_MIN || opt > INT32_MAX)
            throw Problem(ErrorCode::Invalid,
                          "integer out of range: option_index");
          if (opt == -1) {
            pa.cancel = true;
          } else {
            PromptQuestionAnswer qa;
            qa.question_index = 0;
            qa.option_index = int32_t(opt);
            qa.selected_indices.push_back(int32_t(opt));
            pa.answers.push_back(std::move(qa));
          }
        } else if (has_opt || has_sel || has_custom) {
          PromptQuestionAnswer qa;
          qa.question_index = 0;
          if (has_opt) {
            int64_t opt = req_i64(req, "option_index");
            if (opt < INT32_MIN || opt > INT32_MAX)
              throw Problem(ErrorCode::Invalid,
                            "integer out of range: option_index");
            qa.option_index = int32_t(opt);
          }
          if (has_sel)
            qa.selected_indices = parse_i32_array(*sel_p, "selected_indices");
          if (has_custom) {
            if (!custom_p->is_string())
              throw Problem(ErrorCode::Invalid,
                            "expected string field: custom_text");
            qa.custom_text = custom_p->get<std::string>();
          }
          pa.answers.push_back(std::move(qa));
        } else {
          throw Problem(ErrorCode::Invalid,
                        "missing answer payload for prompt.answer");
        }

        audit_target = "prompt:" + u64_str(pa.prompt_id);
        dispatch_msg(std::move(pa), [](const Message &reply) -> Json {
          if (const auto *pr2 = std::get_if<PromptV2Result>(&reply))
            return json_prompt_result_v2(*pr2);
          if (const auto *pr = std::get_if<PromptResult>(&reply))
            return json_prompt_result(*pr);
          throw Problem(ErrorCode::Io, "unexpected reply for prompt.answer");
        });
        return;
      }

      if (method == "image.upload") {
        // Routing and authorization use top-level fields only. Never accept
        // nested destinations or names from the client.
        for (const auto &[key, value] : req.items()) {
          if (key != "id" && key != "type" && key != "host" &&
              key != "session_id" && key != "mime_type" && key != "data_base64")
            throw Problem(ErrorCode::Invalid, "unexpected image upload field");
        }
        SessionId sid{req_u64(req, "session_id")};
        if (!sid.value || (req.contains("host") &&
                           (target_host.empty() || target_host != eff_host)))
          throw Problem(ErrorCode::Invalid, "expected a canonical image destination");
        check_session_access(sid);
        if (req_str(req, "mime_type") != "image/png")
          throw Problem(ErrorCode::Invalid, "expected image/png");
        auto bytes = upload_bytes(req_str(req, "data_base64"));
        auto size = bytes.size();
        dispatch_msg(ImageUpload{sid, std::move(bytes)},
                     [sid, size, eff_host](const Message &reply) -> Json {
          auto *file = std::get_if<ImageUploaded>(&reply);
          if (!file || file->session_id != sid || file->size_bytes != size)
            throw Problem(ErrorCode::Io, "unexpected image upload response");
          return {{"session_id", u64_str(sid.value)}, {"host", eff_host},
                  {"mime_type", "image/png"}, {"path", file->path},
                  {"size_bytes", file->size_bytes}};
        });
        return;
      }

      if (method == "image.fetch") {
        if (call_ctx.resource_scoped())
          throw PermissionDenied("permission_denied: path has no session ownership");
        enforce_resource(call_ctx, eff_host, std::nullopt, std::nullopt);
        ImageFetch im;
        im.path = req_str(req, "path");
        im.cwd = req_str(req, "cwd", "");
        im.max_bytes = uint32_t(
            req_u64(req, "max_bytes", 2 * 1024 * 1024));
        audit_target = "image:fetch";
        dispatch_msg(std::move(im), [](const Message &reply) -> Json {
          if (const auto *id = std::get_if<ImageData>(&reply)) {
            return {
                {"path", id->path},
                {"mime_type", id->mime_type},
                {"data_base64", base64_encode(id->bytes)},
                {"mtime_ms", u64_str(id->mtime_ms)},
            };
          }
          throw Problem(ErrorCode::Io, "unexpected reply for image.fetch");
        });
        return;
      }

      if (method == "fleet.status") {
        send_json(c, make_ok_response(
                         req_id,
                         {{"local", local_host_id()},
                          {"hosts", build_hosts_json(call_ctx)}}));
        return;
      }

      if (method == "transcript.subscribe") {
        uint64_t sid = req_u64(req, "session_id", 0);
        std::string req_path = req_str(req, "path", "");
        std::string harness = req_str(req, "harness", "");
        uint64_t from_epoch = req_u64(req, "epoch", 0);
        uint64_t from_cursor = req_u64(req, "cursor", 0);
        size_t limit = size_t(req_u64(req, "limit", 0));
        if (call_ctx.resource_scoped() && (!req_path.empty() || !harness.empty()))
          throw PermissionDenied("permission_denied: transcript must be resolved by session");

        if (sid != 0) {
          check_session_access(SessionId{sid});
        } else {
          enforce_resource(call_ctx, eff_host, std::nullopt, std::nullopt);
          if (!call_ctx.allowed_space_ids.empty() ||
              !call_ctx.allowed_session_ids.empty()) {
            throw PermissionDenied(
                "permission_denied: constrained token requires session_id for transcript.subscribe");
          }
        }

        if (remote_host) {
          if (c.is_network || call_ctx.auth_kind != "uds_peercred" ||
              !sid || !req_path.empty())
            throw PermissionDenied("remote transcript requires a local desktop and session");
          auto &pb = ensure_peer_binding(c, eff_host)->second;
          size_t waiting = 0;
          for (const auto &[rid, requests] : pb.transcript_replies)
            waiting += requests.size();
          if (waiting >= TranscriptWatcher::max_watches_per_client)
            throw Problem(ErrorCode::Limit, "too many transcript requests");
          auto rid = pb.next_req_id++;
          pb.transcript_replies[rid].push_back(
              {req_id, sid, from_epoch, from_cursor, limit, harness, eff_host, {}, host.now_ms() + 5000});
          host.forward_peer_packet(pb.peer_cookie, Packet{
              RequestId{rid}, TranscriptFind{SessionId{sid}, harness, {}, {}}});
          return;
        }
        TranscriptRequest r{req_id, sid,     from_epoch, from_cursor,
                            limit,  harness, {},         req_path};
        if (!host.watch_transcript) {
          send_json(c, make_err_response(req_id, "unsupported",
                                         "transcript watcher unavailable"));
          return;
        }
        if (!req_path.empty()) {
          if (sid)
            cancel_local_lookups(c, sid);
          install_local_transcript(c, std::move(r), call_ctx, scope_text);
          return;
        }
        if (!sid || !host.find_transcript)
          throw Problem(ErrorCode::Invalid,
                        "transcript.subscribe requires path or session_id");
        auto lookup_id = ++c.next_lookup;
        auto cancel = host.find_transcript(
            SessionId{sid}, harness,
            [this, cfd, cookie, lookup_id, call_ctx,
             scope_text](Message reply) {
              complete_local_lookup(cfd, cookie, lookup_id, call_ctx,
                                    scope_text, std::move(reply));
            });
        c.local_lookups.emplace(lookup_id,
                                LocalLookup{std::move(r), std::move(cancel)});
        return;
      }

      if (method == "transcript.unsubscribe") {
        uint64_t sub_id = req_u64(req, "subscription_id", 0);
        uint64_t sid = req_u64(req, "session_id", 0);
        std::string req_path = req_str(req, "path", "");
        if (remote_host && !sub_id && sid)
          cancel_transcript_requests(c, eff_host, sid, 0);
        if (!remote_host && !sub_id && sid)
          cancel_local_lookups(c, sid);
        if (!req_path.empty() && !remote_host) {
          std::error_code ec;
          auto canonical = std::filesystem::weakly_canonical(req_path, ec);
          if (!ec)
            req_path = canonical.string();
        }
        std::vector<uint64_t> to_remove;
        for (const auto &[id, info] : transcript_subs) {
          if (info.client_cookie != c.cookie ||
              info.peer != (remote_host ? eff_host : std::string{}))
            continue;
          if ((sub_id && id == sub_id) ||
              (!sub_id && sid && info.session_id == sid) ||
              (!sub_id && !sid && !req_path.empty() &&
               info.canonical_path == req_path)) {
            to_remove.push_back(id);
          }
        }
        for (uint64_t id : to_remove)
          remove_transcript_sub(id);
        send_json(c, make_ok_response(
                         req_id, {{"removed", to_remove.size()}}));
        return;
      }

      if (method == "token.issue") {
        if (!host.auth_store)
          throw Problem(ErrorCode::Io, "auth store unavailable");
        TokenIssueRequest treq;
        treq.label = req_str(req, "label");
        treq.scopes = parse_scopes_param(req, "scopes");
        treq.v1_only = req_bool(req, "v1_only", false);
        treq.ttl_ms = req_u64(req, "ttl_ms", 0);

        std::set<uint64_t> space_id_set;
        if (const Json *sp_names = lookup_param(req, "spaces");
            sp_names && !sp_names->is_null()) {
          if (!sp_names->is_array())
            throw Problem(ErrorCode::Invalid, "spaces must be an array");
          const WorkspaceState *ws =
              host.workspace ? &host.workspace() : nullptr;
          for (const auto &el : *sp_names) {
            if (!el.is_string())
              throw Problem(ErrorCode::Invalid,
                            "spaces entries must be strings");
            std::string name_or_id = el.get<std::string>();
            std::optional<uint64_t> resolved;
            if (ws) {
              for (const auto &sp : ws->spaces) {
                if (sp.name == name_or_id) {
                  resolved = sp.space_id.value;
                  break;
                }
              }
              if (!resolved) {
                if (auto parsed = parse_u64_val(el)) {
                  for (const auto &sp : ws->spaces) {
                    if (sp.space_id.value == *parsed) {
                      resolved = *parsed;
                      break;
                    }
                  }
                }
              }
            }
            if (!resolved)
              throw Problem(ErrorCode::Missing,
                            "unknown space: " + name_or_id);
            space_id_set.insert(*resolved);
          }
        }
        if (const Json *sp_ids = lookup_param(req, "space_ids");
            sp_ids && !sp_ids->is_null()) {
          if (!sp_ids->is_array())
            throw Problem(ErrorCode::Invalid, "space_ids must be an array");
          for (const auto &el : *sp_ids) {
            auto v = parse_u64_val(el);
            if (!v || *v == 0)
              throw Problem(ErrorCode::Invalid, "invalid space_id");
            space_id_set.insert(*v);
          }
        }
        treq.allowed_space_ids.assign(space_id_set.begin(), space_id_set.end());

        std::set<uint64_t> session_id_set;
        if (const Json *sess_ids = lookup_param(req, "session_ids");
            sess_ids && !sess_ids->is_null()) {
          if (!sess_ids->is_array())
            throw Problem(ErrorCode::Invalid, "session_ids must be an array");
          for (const auto &el : *sess_ids) {
            auto v = parse_u64_val(el);
            if (!v || *v == 0)
              throw Problem(ErrorCode::Invalid, "invalid session_id");
            session_id_set.insert(*v);
          }
        }
        treq.allowed_session_ids.assign(session_id_set.begin(),
                                        session_id_set.end());

        if (const Json *hosts_v = lookup_param(req, "hosts");
            hosts_v && !hosts_v->is_null()) {
          if (!hosts_v->is_array())
            throw Problem(ErrorCode::Invalid, "hosts must be an array");
          std::set<std::string> hset;
          for (const auto &el : *hosts_v) {
            if (!el.is_string())
              throw Problem(ErrorCode::Invalid, "hosts entries must be strings");
            std::string h = trim_sv(el.get<std::string>());
            if (!h.empty())
              hset.insert(std::move(h));
          }
          treq.allowed_hosts.assign(hset.begin(), hset.end());
        }

        uint64_t wall = get_wall_now_ms();
        if (call_ctx.resource_scoped() || !call_ctx.allowed_hosts.empty() ||
            !has_scopes(call_ctx, treq.scopes) ||
            (call_ctx.expires_at_ms &&
             (!treq.ttl_ms || wall >= call_ctx.expires_at_ms ||
              treq.ttl_ms > call_ctx.expires_at_ms - wall)))
          throw PermissionDenied("permission_denied: would expand token grant");
        auto issued = host.auth_store->issue_token(treq, wall);
        audit(call_ctx, eff_host, "token.issue", scope_text,
              "token:" + issued.record.token_id, "allow", "ok");
        Json payload = json_token_record(issued.record, wall);
        payload["token"] = issued.secret;
        send_json(c, make_ok_response(req_id, std::move(payload)));
        return;
      }

      if (method == "token.list") {
        if (!host.auth_store)
          throw Problem(ErrorCode::Io, "auth store unavailable");
        uint64_t wall = get_wall_now_ms();
        Json arr = Json::array();
        for (const auto &rec : host.auth_store->list_tokens())
          arr.push_back(json_token_record(rec, wall));
        audit(call_ctx, eff_host, "token.list", scope_text, "tokens", "allow",
              "ok");
        send_json(c, make_ok_response(req_id, {{"tokens", std::move(arr)}}));
        return;
      }

      if (method == "token.revoke") {
        if (!host.auth_store)
          throw Problem(ErrorCode::Io, "auth store unavailable");
        std::string token_id = req_str(req, "token_id");
        uint64_t wall = get_wall_now_ms();
        bool revoked = host.auth_store->revoke_token(token_id, wall);
        audit(call_ctx, eff_host, "token.revoke", scope_text,
              "token:" + token_id, "allow", revoked ? "ok" : "not_found_or_already_revoked");
        send_json(c, make_ok_response(
                         req_id,
                         {{"token_id", token_id}, {"revoked", revoked}}));
        // Drop live WS & IPC clients authenticated with this token_id!
        revoke_token(token_id);
        if (host.on_token_revoked)
          host.on_token_revoked(token_id);
        return;
      }

      if (method == "mesh.identity") {
        if (!host.host_identity)
          throw Problem(ErrorCode::Io, "host identity unavailable");
        const auto &hi = *host.host_identity;
        audit(call_ctx, eff_host, "mesh.identity", scope_text,
              "peer:" + hi.short_id(), "allow", "ok");
        send_json(c, make_ok_response(
                         req_id,
                         {{"peer_id", "peer-" + hi.short_id()},
                          {"label", local_host_id()},
                          {"fingerprint", hi.fingerprint_hex},
                          {"short_id", hi.short_id()},
                          {"pubkey_pem", hi.public_key_pem},
                          {"mesh_listen",
                           host.mesh_listen_addr ? host.mesh_listen_addr()
                                                 : std::string{}}}));
        return;
      }

      if (method == "mesh.invite") {
        if (!host.known_peers || !host.host_identity)
          throw Problem(ErrorCode::Io, "mesh store unavailable");
        std::string label = req_str(req, "label");
        uint64_t scopes = parse_scopes_param(
            req, "scopes",
            Scope::FleetRead | Scope::WorkspaceRead | Scope::TermMeta);
        uint64_t ttl_ms = req_u64(req, "ttl_ms", 15ULL * 60ULL * 1000ULL);
        std::string addr = req_str(
            req, "addr",
            host.mesh_listen_addr ? host.mesh_listen_addr() : std::string{});
        uint64_t wall = get_wall_now_ms();
        auto inv = host.known_peers->create_invite(label, scopes, ttl_ms, wall);
        std::string uri = "side2://mesh-join?addr=" + url_encode(addr) +
                          "&fp=" + inv.inviter_fingerprint +
                          "&invite=" + inv.invite_id +
                          "&token=" + inv.one_time_secret_hex;
        audit(call_ctx, eff_host, "mesh.invite", scope_text,
              "invite:" + inv.invite_id, "allow", "ok");
        send_json(c, make_ok_response(
                         req_id,
                         {{"invite_id", inv.invite_id},
                          {"label", label},
                          {"short_code", inv.short_code},
                          {"fingerprint", inv.inviter_fingerprint},
                          {"secret", inv.one_time_secret_hex},
                          {"addr", addr},
                          {"scopes", format_scopes(scopes)},
                          {"expires_at_ms", inv.expires_at_ms},
                          {"uri", std::move(uri)}}));
        return;
      }

      if (method == "mesh.join") {
        if (!host.known_peers || !host.host_identity)
          throw Problem(ErrorCode::Io, "mesh store unavailable");
        std::string addr = req_str(req, "addr");
        std::string fp = lower_ascii(trim_sv(req_str(req, "fingerprint")));
        std::string invite_id = req_str(req, "invite_id");
        std::string secret = req_str(req, "secret");
        std::string joiner_label = req_str(req, "label", local_host_id());
        uint64_t scopes = parse_scopes_param(
            req, "scopes",
            Scope::FleetRead | Scope::WorkspaceRead | Scope::TermMeta);
        if (fp == host.host_identity->fingerprint_hex)
          throw Problem(ErrorCode::Invalid, "cannot mesh join self");

        std::vector<std::string> endpoints;
        if (const Json *eps = lookup_param(req, "endpoints");
            eps && eps->is_array()) {
          for (const auto &el : *eps) {
            if (el.is_string() && !el.get<std::string>().empty())
              endpoints.push_back(el.get<std::string>());
          }
        }
        if (endpoints.empty() && host.mesh_listen_addr) {
          std::string my_listen = host.mesh_listen_addr();
          if (!my_listen.empty())
            endpoints.push_back(std::move(my_listen));
        }

        run_mesh("mesh:join", [this, identity = host.host_identity, addr, fp,
                               invite_id, secret, joiner_label, endpoints,
                               scopes](std::stop_token cancel) {
          auto reply = mesh_client_join(*identity, addr, fp, invite_id, secret,
                                        joiner_label, endpoints, 5000, cancel);
          return [this, reply = std::move(reply), addr,
                  scopes](const MeshCall &call) {
            auto pinned = host.known_peers->pin_peer(
                reply.label, reply.pubkey_pem, {addr}, scopes,
                get_wall_now_ms(), reply.peer_id);
            audit_mesh(call, "allow", "ok", "peer:" + pinned.peer_id);
            return json_peer_pin(pinned);
          };
        });
        return;
      }

      if (method == "mesh.list") {
        if (!host.known_peers)
          throw Problem(ErrorCode::Io, "mesh store unavailable");
        uint64_t wall = get_wall_now_ms();
        Json peers = Json::array();
        for (const auto &p : host.known_peers->list_peers(true))
          peers.push_back(json_peer_pin(p));
        Json invites = Json::array();
        for (const auto &inv : host.known_peers->list_invites(true))
          invites.push_back(json_mesh_invite(inv, wall));
        audit(call_ctx, eff_host, "mesh.list", scope_text, "mesh", "allow",
              "ok");
        send_json(c, make_ok_response(
                         req_id,
                         {{"peers", std::move(peers)},
                          {"invites", std::move(invites)}}));
        return;
      }

      if (method == "mesh.revoke") {
        if (!host.known_peers)
          throw Problem(ErrorCode::Io, "mesh store unavailable");
        std::string target = req_str(req, "peer_id");
        uint64_t wall = get_wall_now_ms();
        bool revoked = host.known_peers->revoke_peer(target, wall);
        if (revoked && mesh_call)
          mesh_call->cancel.request_stop();
        audit(call_ctx, eff_host, "mesh.revoke", scope_text,
              "peer:" + target, "allow", revoked ? "ok" : "not_found");
        send_json(c, make_ok_response(
                         req_id,
                         {{"peer_id", target}, {"revoked", revoked}}));
        return;
      }

      if (method == "mesh.ping") {
        if (!host.known_peers || !host.host_identity)
          throw Problem(ErrorCode::Io, "mesh store unavailable");
        std::string addr = req_str(req, "addr", "");
        std::string fp = lower_ascii(trim_sv(req_str(req, "fingerprint", "")));
        std::string peer_id = req_str(req, "peer_id", "");
        if (!peer_id.empty() && (addr.empty() || fp.empty())) {
          auto peer = host.known_peers->find_peer(peer_id);
          if (!peer)
            throw Problem(ErrorCode::Missing, "unknown mesh peer: " + peer_id);
          if (fp.empty())
            fp = peer->fingerprint;
          if (addr.empty() && !peer->endpoints.empty())
            addr = peer->endpoints.front();
        }
        if (addr.empty() || fp.empty())
          throw Problem(ErrorCode::Invalid,
                        "mesh.ping requires peer_id or (addr, fingerprint)");
        run_mesh("mesh:ping", [identity = host.host_identity, addr,
                               fp](std::stop_token cancel) {
          auto reply = mesh_client_ping(*identity, addr, fp, 5000, cancel);
          return [reply = std::move(reply)](const MeshCall &) {
            return Json{{"ok", true},
                        {"peer_id", reply.peer_id},
                        {"label", reply.label},
                        {"fingerprint", reply.fingerprint}};
          };
        });
        return;
      }

      if (method == "mesh.publish_release") {
        if (!host.release_cache || !host.release_trust)
          throw Problem(ErrorCode::Io, "release store unavailable");
        std::string binary_path = req_str(req, "binary_path");
        std::string manifest_path = req_str(req, "manifest_path", "");
        std::string manifest_json = req_str(req, "manifest_json", "");
        if (manifest_json.empty()) {
          if (const Json *mj = lookup_param(req, "manifest");
              mj && mj->is_object()) {
            manifest_json = mj->dump();
          } else if (!manifest_path.empty()) {
            manifest_json = read_small_text_file(manifest_path, 64 * 1024);
          } else {
            throw Problem(
                ErrorCode::Invalid,
                "mesh.publish_release requires manifest_path or manifest_json");
          }
        }

        run_mesh("release:publish", [this, binary_path, manifest_json,
                                     trust = host.release_trust,
                                     cache = host.release_cache,
                                     wall = get_wall_now_ms()](
                                        std::stop_token cancel) {
          auto keys = current_release_keys();
          if (cancel.stop_requested())
            throw Problem(ErrorCode::Io, "mesh operation cancelled");
          auto published =
              cache->publish_local(binary_path, manifest_json, keys,
                                   HostReleaseCaps::local_default(), wall,
                                   trust, /*allow_same_seq=*/true,
                                   /*defer_publication=*/true);
          auto cached = cache->get(published.sha256);
          return [this, published = std::move(published),
                  path = cached ? cached->binary_path
                                : std::string{}](MeshCall &call) -> Json {
            auto canon = canonical_signed_manifest_json(published);
            auto now = recheck_release(canon, true);
            host.release_trust->record_accepted(published, now, "published");
            host.release_cache->make_available(published);
            audit_mesh(call, "allow", "ok",
                       "release:" + published.sha256.substr(0, 12));
            // Best-effort announcements follow local publication. Cancelling
            // notifications cannot undo a publication already accepted.
            Json payload{{"ok", true},
                         {"manifest", Json::parse(canon)},
                         {"binary_path", path},
                         {"notified_peers", 0}};
            if (!host.known_peers || !host.host_identity)
              return payload;
            auto peers = host.known_peers->list_peers(false);
            if (peers.empty())
              return payload;
            call.target = "release:announce";
            call.start([identity = host.host_identity, peers = std::move(peers),
                        canon, payload](std::stop_token token) {
              size_t notified = 0;
              for (const auto &peer : peers) {
                if (token.stop_requested())
                  break;
                if (peer.is_active() && !peer.endpoints.empty() &&
                    mesh_client_announce_release(
                        *identity, peer.endpoints.front(), peer.fingerprint,
                        canon, 1000, token))
                  ++notified;
              }
              return [payload, notified](const MeshCall &) mutable {
                payload["notified_peers"] = notified;
                return std::move(payload);
              };
            });
            return nullptr;
          };
        });
        return;
      }

      if (method == "mesh.sync_release") {
        if (!host.release_cache || !host.release_trust || !host.host_identity ||
            !host.known_peers)
          throw Problem(ErrorCode::Io, "release sync store unavailable");

        std::string mode = host.auto_update_mode.empty()
                               ? std::string("stage")
                               : host.auto_update_mode;
        if (mode == "off") {
          audit(call_ctx, eff_host, "mesh.sync_release", scope_text,
                "release:sync", "deny", "auto_update_off");
          send_json(
              c,
              make_ok_response(
                  req_id,
                  {{"status", "auto_update_off"},
                   {"auto_update_mode", "off"},
                   {"message",
                    "auto-update is disabled (SIDE2_AUTO_UPDATE=off)"}}));
          return;
        }

        std::string channel = req_str(
            req, "channel",
            host.update_channel.empty() ? std::string("stable")
                                        : host.update_channel);
        bool explicit_apply = req_bool(req, "apply", false);
        bool want_apply = (mode == "apply") || explicit_apply;

        std::string peer_addr = req_str(req, "peer_addr", "");
        if (peer_addr.empty())
          peer_addr = req_str(req, "addr", "");
        std::string peer_fp =
            lower_ascii(trim_sv(req_str(req, "peer_fingerprint", "")));
        if (peer_fp.empty())
          peer_fp = lower_ascii(trim_sv(req_str(req, "fingerprint", "")));
        std::string peer_id = req_str(req, "peer_id", "");

        struct TargetPeer {
          std::string addr;
          std::string fp;
        };
        std::vector<TargetPeer> targets;
        if (!peer_id.empty()) {
          auto p = host.known_peers->find_peer(peer_id);
          if (!p || !p->is_active())
            throw Problem(ErrorCode::Missing,
                          "unknown or revoked mesh peer: " + peer_id);
          std::string a = !peer_addr.empty()
                              ? peer_addr
                              : (!p->endpoints.empty() ? p->endpoints.front()
                                                       : std::string{});
          std::string f = !peer_fp.empty() ? peer_fp : p->fingerprint;
          if (a.empty() || f.empty())
            throw Problem(ErrorCode::Invalid,
                          "mesh peer has no endpoint address: " + peer_id);
          targets.push_back({std::move(a), std::move(f)});
        } else if (!peer_addr.empty() || !peer_fp.empty()) {
          if (peer_fp.empty() && !peer_addr.empty()) {
            for (const auto &p : host.known_peers->list_peers(false)) {
              if (!p.is_active())
                continue;
              if (std::find(p.endpoints.begin(), p.endpoints.end(),
                            peer_addr) != p.endpoints.end()) {
                peer_fp = p.fingerprint;
                break;
              }
            }
          } else if (peer_addr.empty() && !peer_fp.empty()) {
            if (auto p = host.known_peers->find_active_peer_by_fingerprint(
                    peer_fp);
                p && !p->endpoints.empty()) {
              peer_addr = p->endpoints.front();
            }
          }
          if (peer_addr.empty() || peer_fp.empty())
            throw Problem(
                ErrorCode::Invalid,
                "mesh.sync_release requires pinned peer (peer_addr & peer_fingerprint)");
          targets.push_back({std::move(peer_addr), std::move(peer_fp)});
        } else {
          for (const auto &p : host.known_peers->list_peers(false)) {
            if (p.is_active() && !p.endpoints.empty())
              targets.push_back({p.endpoints.front(), p.fingerprint});
          }
          if (targets.empty()) {
            audit(call_ctx, eff_host, "mesh.sync_release", scope_text,
                  "release:sync", "allow", "no_peers");
            send_json(c, make_ok_response(
                             req_id,
                             {{"status", "no_peers"},
                              {"auto_update_mode", mode},
                              {"channel", channel},
                              {"message", "no active pinned peers with endpoints"}}));
            return;
          }
        }

        run_mesh("release:sync",
                 [this, targets = std::move(targets), channel, mode, want_apply,
                  identity = host.host_identity, trust = host.release_trust,
                  cache = host.release_cache, wall = get_wall_now_ms()](
                     std::stop_token cancel) -> MeshFinish {
                   auto trusted = current_release_keys();
                   auto caps = HostReleaseCaps::local_default();
                   std::string last_err;
                   for (const auto &t : targets) {
                     if (cancel.stop_requested())
                       throw Problem(ErrorCode::Io, "mesh operation cancelled");
                     try {
                       auto pulled = mesh_client_pull_release(
                           *identity, t.addr, t.fp, channel, caps, trusted,
                           *trust, *cache, wall, /*allow_same_seq=*/false,
                           30000, cancel);
                       if (!pulled.has_release)
                         continue;
                       return [this, chosen = t, pulled = std::move(pulled),
                               mode, channel, want_apply](MeshCall &call) {
                         recheck_release(pulled.manifest_json, false);
                         call.start(check_candidate(std::move(pulled),
                                                    chosen.addr, chosen.fp,
                                                    mode, channel, want_apply));
                         return Json(nullptr);
                       };
                     } catch (const std::exception &e) {
                       last_err = e.what();
                       if (targets.size() == 1)
                         throw;
                     }
                   }
                   if (!last_err.empty())
                     throw Problem(ErrorCode::Invalid, last_err);
                   return [this, mode, channel](const MeshCall &call) {
                     audit_mesh(call, "allow", "no_release");
                     return Json{{"status", "no_release"},
                                 {"auto_update_mode", mode},
                                 {"channel", channel}};
                   };
                 });
        return;
      }

      if (method == "mesh.update_status") {
        if (!host.release_cache || !host.release_trust)
          throw Problem(ErrorCode::Io, "release store unavailable");
        try {
          host.release_trust->load();
        } catch (const std::exception &e) {
          SIDE2_LOG_WARN("release",
                         "reload update_trust.json warning: " << e.what());
        }
        std::string mode = host.auto_update_mode.empty()
                               ? std::string("stage")
                               : host.auto_update_mode;
        std::string channel = host.update_channel.empty()
                                  ? std::string("stable")
                                  : host.update_channel;
        Json trust_j =
            Json::parse(host.release_trust->status_json(), nullptr, false);
        auto latest = host.release_cache->latest_for(
            channel, current_target_os(), current_target_arch(),
            host.release_trust);
        Json staged_latest =
            latest ? json_cached_release(*latest) : Json(nullptr);
        Json key_ids = Json::array();
        if (!host.trusted_release_keys_path.empty()) {
          try {
            auto tk =
                TrustedReleaseKeys::load_file(host.trusted_release_keys_path);
            for (const auto &[kid, _] : tk.keys())
              key_ids.push_back(kid);
          } catch (...) {
          }
        }
        send_json(
            c, make_ok_response(
                   req_id,
                   {{"auto_update_mode", mode},
                    {"channel", channel},
                    {"release_root", host.release_root},
                    {"trusted_keys_path", host.trusted_release_keys_path},
                    {"trusted_key_ids", std::move(key_ids)},
                    {"trust_status", std::move(trust_j)},
                    {"staged_latest", std::move(staged_latest)},
                    {"current_version", current_release_version()},
                    {"current_sha256", host.current_exe_sha256}}));
        return;
      }

      if (method == "mesh.config_publish") {
        if (!host.mesh_config)
          throw Problem(ErrorCode::Io, "mesh config store unavailable");
        std::string bundle_str = req_str(req, "bundle_json", "");
        if (bundle_str.empty()) {
          if (const Json *bj = lookup_param(req, "bundle");
              bj && bj->is_object()) {
            bundle_str = bj->dump();
          } else {
            throw Problem(
                ErrorCode::Invalid,
                "mesh.config_publish requires bundle_json or bundle object");
          }
        }
        bool force_resolve = req_bool(req, "force_resolve", false);
        try {
          host.mesh_config->reload_trusted_keys();
        } catch (const std::exception &e) {
          SIDE2_LOG_WARN("mesh_config",
                         "reload trusted config keys: " << e.what());
        }
        uint64_t wall = get_wall_now_ms();
        auto res = host.mesh_config->verify_and_apply(bundle_str, wall,
                                                      force_resolve);
        std::string st_name(config_apply_status_name(res.status));
        audit(call_ctx, eff_host, "mesh.config_publish", scope_text,
              res.applied ? ("config:" + res.applied->ns)
                          : (res.conflict ? ("config:" + res.conflict->ns)
                                          : "config:publish"),
              res.ok() ? "allow" : "deny", st_name);

        if (res.ok()) {
          send_json(c, make_ok_response(
                           req_id,
                           {{"applied", true},
                            {"status", st_name},
                            {"message", res.message},
                            {"namespace", res.applied->ns},
                            {"revision", res.applied->revision},
                            {"sha256", res.applied->sha256}}));
          return;
        }
        if (res.status == ConfigApplyStatus::Conflict && res.conflict) {
          send_json(c, make_ok_response(
                           req_id,
                           {{"applied", false},
                            {"status", st_name},
                            {"message", res.message},
                            {"conflict", json_config_conflict(*res.conflict)}}));
          return;
        }
        throw Problem(ErrorCode::Invalid,
                      "config publish rejected (" + st_name +
                          "): " + res.message);
      }

      if (method == "mesh.config_sync") {
        if (!host.mesh_config || !host.host_identity || !host.known_peers)
          throw Problem(ErrorCode::Io, "mesh config sync unavailable");

        std::string peer_addr = req_str(req, "peer_addr", "");
        if (peer_addr.empty())
          peer_addr = req_str(req, "addr", "");
        std::string peer_fp =
            lower_ascii(trim_sv(req_str(req, "peer_fingerprint", "")));
        if (peer_fp.empty())
          peer_fp = lower_ascii(trim_sv(req_str(req, "fingerprint", "")));
        std::string peer_id = req_str(req, "peer_id", "");
        std::string ns = req_str(req, "namespace", "");
        bool force_resolve = req_bool(req, "force_resolve", false);

        if (!peer_id.empty()) {
          auto p = host.known_peers->find_peer(peer_id);
          if (!p || !p->is_active())
            throw Problem(ErrorCode::Missing,
                          "unknown or revoked mesh peer: " + peer_id);
          if (peer_addr.empty() && !p->endpoints.empty())
            peer_addr = p->endpoints.front();
          if (peer_fp.empty())
            peer_fp = p->fingerprint;
        } else if (peer_addr.empty() && peer_fp.empty()) {
          for (const auto &p : host.known_peers->list_peers(false)) {
            if (p.is_active() && !p.endpoints.empty()) {
              peer_addr = p.endpoints.front();
              peer_fp = p.fingerprint;
              break;
            }
          }
        } else if (peer_fp.empty() && !peer_addr.empty()) {
          for (const auto &p : host.known_peers->list_peers(false)) {
            if (p.is_active() &&
                std::find(p.endpoints.begin(), p.endpoints.end(), peer_addr) !=
                    p.endpoints.end()) {
              peer_fp = p.fingerprint;
              break;
            }
          }
        } else if (peer_addr.empty() && !peer_fp.empty()) {
          if (auto p = host.known_peers->find_active_peer_by_fingerprint(
                  peer_fp);
              p && !p->endpoints.empty()) {
            peer_addr = p->endpoints.front();
          }
        }
        if (peer_addr.empty() || peer_fp.empty())
          throw Problem(
              ErrorCode::Invalid,
              "mesh.config_sync requires a pinned peer (peer_addr & peer_fingerprint)");

        std::vector<std::string> namespaces;
        if (!ns.empty()) {
          if (!is_allowed_config_namespace(ns))
            throw Problem(ErrorCode::Invalid,
                          "unknown config namespace: " + ns);
          namespaces.push_back(ns);
        } else {
          namespaces = allowed_config_namespaces();
        }

        run_mesh("config:sync", [this, identity = host.host_identity, peer_addr,
                                 peer_fp, namespaces,
                                 force_resolve](std::stop_token cancel) {
          std::vector<MeshConfigPullReply> bundles;
          for (const auto &ns : namespaces)
            bundles.push_back(mesh_client_pull_config(
                *identity, peer_addr, peer_fp, ns, 5000, cancel));
          return [this, peer_addr, peer_fp, force_resolve,
                  bundles = std::move(bundles)](const MeshCall &call) {
            // Verify against the current keys only after the last network wait.
            host.mesh_config->reload_trusted_keys();
            uint64_t wall = get_wall_now_ms();
            Json results = Json::array();
            for (const auto &pulled : bundles) {
              const auto &target_ns = pulled.ns;
              if (!pulled.has_bundle) {
                results.push_back({{"namespace", target_ns},
                                   {"has_bundle", false},
                                   {"applied", false},
                                   {"status", "none"}});
                continue;
              }
              auto res = host.mesh_config->verify_and_apply(
                  pulled.bundle_json, wall, force_resolve);
              std::string st_name(config_apply_status_name(res.status));
              audit_mesh(call, res.ok() ? "allow" : "deny", st_name,
                         "config:" + target_ns);

              if (!res.ok() && res.status != ConfigApplyStatus::Conflict &&
                  res.status != ConfigApplyStatus::StaleRevision &&
                  bundles.size() == 1) {
                throw Problem(ErrorCode::Invalid, "config sync rejected (" +
                                                      st_name +
                                                      "): " + res.message);
              }

              Json item{
                  {"namespace", target_ns}, {"has_bundle", true},
                  {"applied", res.ok()},    {"status", st_name},
                  {"message", res.message},
              };
              if (res.applied) {
                item["revision"] = res.applied->revision;
                item["sha256"] = res.applied->sha256;
              }
              if (res.conflict)
                item["conflict"] = json_config_conflict(*res.conflict);
              results.push_back(std::move(item));
            }

            Json resp{
                {"peer_addr", peer_addr},
                {"peer_fingerprint", peer_fp},
                {"results", results},
            };
            if (bundles.size() == 1 && !results.empty()) {
              const auto &first = results[0];
              resp["namespace"] = first["namespace"];
              resp["has_bundle"] = first["has_bundle"];
              resp["applied"] = first["applied"];
              resp["status"] = first["status"];
              if (first.contains("message"))
                resp["message"] = first["message"];
              if (first.contains("revision"))
                resp["revision"] = first["revision"];
              if (first.contains("sha256"))
                resp["sha256"] = first["sha256"];
              if (first.contains("conflict"))
                resp["conflict"] = first["conflict"];
            }
            return resp;
          };
        });
        return;
      }

      if (method == "mesh.config_status") {
        if (!host.mesh_config)
          throw Problem(ErrorCode::Io, "mesh config store unavailable");
        try {
          host.mesh_config->reload_local_overrides();
        } catch (const std::exception &e) {
          SIDE2_LOG_WARN("mesh_config",
                         "reload local_overrides.json: " << e.what());
        }
        send_json(c, make_ok_response(req_id, host.mesh_config->status_json()));
        return;
      }

      if (method == "mesh.config_rollback") {
        if (!host.mesh_config)
          throw Problem(ErrorCode::Io, "mesh config store unavailable");
        std::string ns = req_str(req, "namespace");
        std::string err;
        bool ok = host.mesh_config->rollback(ns, &err);
        audit(call_ctx, eff_host, "mesh.config_rollback", scope_text,
              "config:" + ns, ok ? "allow" : "deny",
              ok ? "ok" : "rollback_failed");
        if (!ok)
          throw Problem(ErrorCode::Missing,
                        err.empty() ? "config rollback failed" : err);
        auto act = host.mesh_config->active_bundle(ns);
        send_json(c, make_ok_response(
                         req_id,
                         {{"ok", true},
                          {"namespace", ns},
                          {"rolled_back", true},
                          {"revision", act ? act->revision : uint64_t{0}},
                          {"sha256", act ? act->sha256 : std::string{}}}));
        return;
      }

      send_json(c, make_err_response(req_id, "unsupported",
                                     "unknown method: " + method));
    } catch (const PermissionDenied &e) {
      audit(call_ctx, eff_host, method, scope_text, audit_target, "deny",
            "permission_denied");
      send_json(c, make_err_response(req_id, "permission_denied", e.what()));
    } catch (const Problem &e) {
      send_json(c, make_err_response(req_id, map_error_code(e.code, e.what()),
                                     e.what()));
    } catch (const std::exception &e) {
      send_json(c, make_err_response(req_id, "io", e.what()));
    }
  }

  void process_frames(Client &c) {
    while (!c.drop && !c.closing) {
      if (c.rx.size() < 2)
        return;
      uint8_t b0 = c.rx[0];
      uint8_t b1 = c.rx[1];
      bool fin = (b0 & 0x80) != 0;
      uint8_t rsv = (b0 & 0x70);
      uint8_t opcode = (b0 & 0x0f);
      bool masked = (b1 & 0x80) != 0;
      uint64_t plen = (b1 & 0x7f);

      if (rsv != 0) {
        send_close_and_drop(c, 1002, "non-zero RSV bits");
        return;
      }
      if (!masked) {
        send_close_and_drop(c, 1002, "client frames must be masked");
        return;
      }

      size_t hdr_len = 2;
      if (plen == 126) {
        if (c.rx.size() < 4)
          return;
        plen = (uint64_t(c.rx[2]) << 8) | uint64_t(c.rx[3]);
        hdr_len = 4;
      } else if (plen == 127) {
        if (c.rx.size() < 10)
          return;
        if ((c.rx[2] & 0x80) != 0) {
          send_close_and_drop(c, 1002, "invalid 64-bit length");
          return;
        }
        plen = 0;
        for (int i = 0; i < 8; ++i)
          plen = (plen << 8) | uint64_t(c.rx[2 + i]);
        hdr_len = 10;
      }

      bool is_control = (opcode & 0x08) != 0;
      if (is_control) {
        if (!fin || plen > 125) {
          send_close_and_drop(c, 1002, "invalid control frame");
          return;
        }
      } else if (plen > kMaxWsFrameBytes) {
        send_close_and_drop(c, 1009, "frame exceeds 4 MiB limit");
        return;
      }

      size_t total_len = hdr_len + 4 + size_t(plen);
      if (c.rx.size() < total_len)
        return;

      uint8_t mask[4];
      std::memcpy(mask, c.rx.data() + hdr_len, 4);
      std::string payload;
      payload.resize(size_t(plen));
      const uint8_t *src = c.rx.data() + hdr_len + 4;
      for (size_t i = 0; i < payload.size(); ++i)
        payload[i] = char(src[i] ^ mask[i & 3]);

      c.rx.erase(c.rx.begin(), c.rx.begin() + ptrdiff_t(total_len));
      if (c.is_network && !c.pong_by)
        c.ping_at = host.now_ms() + host.idle_ping_ms;

      if (is_control) {
        if (opcode == 0x8) { // Close
          uint16_t code = 1000;
          if (payload.size() == 1) {
            send_close_and_drop(c, 1002, "invalid close payload");
            return;
          }
          if (payload.size() >= 2) {
            code = uint16_t((uint8_t(payload[0]) << 8) | uint8_t(payload[1]));
            if (payload.size() > 2 &&
                !valid_utf8(std::string_view(payload).substr(2))) {
              send_close_and_drop(c, 1007, "invalid UTF-8 in close reason");
              return;
            }
          }
          send_close_and_drop(c, code);
          return;
        }
        if (opcode == 0x9) { // Ping -> Pong with exact payload
          auto pong = std::make_shared<const Bytes>(build_ws_frame(
              0xA, std::span<const uint8_t>(
                       reinterpret_cast<const uint8_t *>(payload.data()),
                       payload.size())));
          queue_raw(c, std::move(pong), /*is_control=*/true);
          continue;
        }
        if (opcode == 0xA) { // Pong
          if (c.is_network && payload.empty()) {
            c.pong_by = 0;
            c.ping_at = host.now_ms() + host.idle_ping_ms;
          }
          continue;
        }
        send_close_and_drop(c, 1002, "unknown control opcode");
        return;
      }

      // Data frames: 0x0 (continuation), 0x1 (text), 0x2 (binary)
      if (opcode != 0x0 && opcode != 0x1 && opcode != 0x2) {
        send_close_and_drop(c, 1002, "unknown data opcode");
        return;
      }

      std::string complete_msg;
      uint8_t msg_opcode = opcode;
      if (opcode == 0x0) {
        if (!c.frag_active) {
          send_close_and_drop(c, 1002, "unexpected continuation frame");
          return;
        }
        if (c.frag_buf.size() + payload.size() > kMaxWsFrameBytes) {
          send_close_and_drop(c, 1009, "fragmented message exceeds 4 MiB limit");
          return;
        }
        c.frag_buf.append(payload);
        if (!fin)
          continue;
        complete_msg = std::move(c.frag_buf);
        c.frag_buf.clear();
        msg_opcode = c.frag_opcode;
        c.frag_active = false;
      } else {
        if (c.frag_active) {
          send_close_and_drop(c, 1002,
                              "new data frame while fragmented message open");
          return;
        }
        if (!fin) {
          c.frag_active = true;
          c.frag_opcode = opcode;
          c.frag_buf = std::move(payload);
          continue;
        }
        complete_msg = std::move(payload);
      }

      if (msg_opcode == 0x1) {
        if (!valid_utf8(complete_msg)) {
          send_close_and_drop(c, 1007, "invalid UTF-8 in text frame");
          return;
        }
        handle_request(c, complete_msg);
      } else if (msg_opcode == 0x2) {
        send_json(c, make_err_response(
                         nullptr, "unsupported",
                         "binary client-to-server frames are not supported"));
      }
    }
  }

  void accept_client() {
    for (unsigned accepted = 0; accepted < 32; ++accepted) {
      auto s = accept_ready(listener.fd);
      if (s.fd < 0) {
        if (errno == EINTR)
          continue;
        if (errno == EAGAIN || errno == EWOULDBLOCK)
          return;
        return;
      }
      // Verify peer UID via SO_PEERCRED BEFORE reading or upgrading HTTP.
      if (clients.size() >= kMaxWsClients || !peer_is(s.fd, geteuid())) {
        SIDE2_LOG_WARN("ws_v2", "rejected connection (peercred mismatch or limit)");
        continue;
      }
      int fd = s.fd;
      Client cl;
      cl.sock = std::move(s);
      cl.cookie = next_cookie++;
      cl.handshake_deadline = host.now_ms() + kHandshakeMs;
      cl.caller.principal = "uid:" + std::to_string(geteuid());
      cl.caller.auth_kind = "uds_peercred";
      cl.caller.scopes = default_scopes_from_env("SIDE2_WS_V2_DEFAULT_SCOPES");
      cl.caller.conn_generation = cl.cookie;
      epoll_ctl_fd(fd, EPOLLIN | EPOLLRDHUP, EPOLL_CTL_ADD);
      clients.emplace(fd, std::move(cl));
    }
  }

  void accept_tcp_client(int listen_fd, bool use_tls) {
    for (unsigned accepted = 0; accepted < 32; ++accepted) {
      auto s = accept_ready(listen_fd);
      if (s.fd < 0) {
        if (errno == EINTR)
          continue;
        return;
      }
      if (clients.size() >= kMaxWsClients - kReservedLocalSlots) {
        SIDE2_LOG_WARN("ws_v2", "rejected TCP connection (client limit)");
        continue;
      }
      int one = 1;
      setsockopt(s.fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
      int fd = s.fd;
      Client cl;
      cl.sock = std::move(s);
      cl.cookie = next_cookie++;
      cl.handshake_deadline = host.now_ms() + kHandshakeMs;
      cl.is_network = true;
      cl.caller.principal = "network:unauthenticated";
      cl.caller.auth_kind = "network_pending";
      cl.caller.scopes = Scope::None;
      cl.caller.conn_generation = cl.cookie;
      if (use_tls) {
        cl.use_tls = true;
        try {
          cl.tls = tls_ctx.accept(fd);
        } catch (const std::exception &) {
          SIDE2_LOG_WARN("ws_v2", "TLS setup failed");
          continue;
        }
      }
      epoll_ctl_fd(fd, EPOLLIN | EPOLLRDHUP, EPOLL_CTL_ADD);
      auto [it, _] = clients.emplace(fd, std::move(cl));
      if (it->second.use_tls) {
        try {
          drive_tls_handshake(it->second);
        } catch (const std::exception &) {
          it->second.drop = true;
        }
        if (it->second.drop)
          cleanup_dropped();
      }
    }
  }

  void drive_tls_handshake(Client &c) {
    if (!c.use_tls || c.tls_ready || c.drop)
      return;
    auto st = c.tls.handshake_step();
    if (st == TlsStepResult::Ok) {
      c.tls_ready = true;
      arm(c);
      return;
    }
    if (st == TlsStepResult::WantRead || st == TlsStepResult::WantWrite) {
      arm(c);
      return;
    }
    SIDE2_LOG_WARN("ws_v2", "TLS handshake failed: " << c.tls.last_error());
    c.drop = true;
  }

  void read_client(Client &c) {
    if (c.use_tls && !c.tls_ready) {
      drive_tls_handshake(c);
      if (!c.tls_ready || c.drop)
        return;
    }
    uint8_t buf[32768];
    // Yield to other clients even when a peer can always provide input.
    // Drain buffered TLS plaintext before waiting for kernel readability.
    for (unsigned batch = 0; batch < 8 || (c.use_tls && c.tls.has_pending_read());
         ++batch) {
      ssize_t n = 0;
      if (c.use_tls) {
        auto rd = c.tls.read(buf);
        if (rd.status == TlsStepResult::Ok) {
          n = ssize_t(rd.bytes);
        } else if (rd.status == TlsStepResult::WantRead ||
                   rd.status == TlsStepResult::WantWrite) {
          arm(c);
          break;
        } else if (rd.status == TlsStepResult::Closed) {
          n = 0;
        } else {
          c.drop = true;
          return;
        }
      } else {
        n = recv(c.sock.fd, buf, sizeof(buf), 0);
        if (n < 0) {
          if (errno == EINTR)
            continue;
          if (errno == EAGAIN || errno == EWOULDBLOCK)
            break;
          c.drop = true;
          return;
        }
      }
      if (n == 0) {
        c.closing = true;
        if (c.tx.empty())
          c.drop = true;
        else
          arm(c);
        return;
      }
      c.rx.insert(c.rx.end(), buf, buf + n);
      if (!c.upgraded) {
        handle_upgrade(c);
        if (c.drop || c.closing)
          return;
      }
      if (c.upgraded) {
        process_frames(c);
        if (c.drop || c.closing)
          return;
      }
      if (c.use_tls && !c.tls.has_pending_read())
        break;
    }
  }

  void write_client(Client &c) {
    if (c.use_tls && !c.tls_ready) {
      drive_tls_handshake(c);
      if (!c.tls_ready || c.drop)
        return;
    }
    size_t budget = 256 * 1024;
    while (budget > 0 && !c.tx.empty()) {
      const auto &blob = *c.tx.front();
      // A retried SSL_write must use exactly the original pointer and
      // length even if this event loop turn has a different budget left.
      size_t to_send = std::min(c.use_tls ? size_t(16384) : budget,
                                blob.size() - c.tx_offset);
      if (to_send > budget)
        break;
      ssize_t n = 0;
      if (c.use_tls) {
        auto wr = c.tls.write(
            std::span<const uint8_t>(blob.data() + c.tx_offset, to_send));
        if (wr.status == TlsStepResult::Ok) {
          n = ssize_t(wr.bytes);
        } else if (wr.status == TlsStepResult::WantRead ||
                   wr.status == TlsStepResult::WantWrite) {
          break;
        } else {
          c.drop = true;
          return;
        }
      } else {
        n = send(c.sock.fd, blob.data() + c.tx_offset, to_send, MSG_NOSIGNAL);
        if (n < 0 &&
            (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR))
          break;
        if (n <= 0) {
          c.drop = true;
          return;
        }
      }
      budget -= size_t(n);
      c.tx_offset += size_t(n);
      c.tx_queued -= size_t(n);
      c.drain_by = c.tx_queued ? host.now_ms() + 30000 : 0;
      if (c.tx_offset == blob.size()) {
        c.tx_offset = 0;
        c.tx.pop_front();
      }
    }
    if (c.closing && c.tx.empty()) {
      if (c.use_tls)
        (void)c.tls.shutdown();
      c.drop = true;
      return;
    }
    if (!c.pending_frames.empty() && c.tx_queued < kMaxClientSendQueue / 4)
      flush_client_frames(c);
    arm(c);
  }

  void revoke_token(std::string_view token_id) {
    if (token_id.empty())
      return;
    for (auto &[fd, c] : clients) {
      if (!c.caller.token_id.empty() && c.caller.token_id == token_id) {
        send_close_and_drop(c, 1008, "token revoked");
        if (!c.use_tls || c.tls_ready)
          write_client(c);
      }
    }
    cleanup_dropped();
  }

  // One view per client/peer/session. Path-only views use the canonical
  // filename. A refresh reads the same stream without rewinding its watcher.
  void cancel_local_lookups(Client &c, uint64_t sid) {
    std::erase_if(c.local_lookups, [&](auto &pair) {
      auto &lookup = pair.second;
      if (lookup.request.sid != sid)
        return false;
      lookup.cancel.request_stop();
      send_json(c, make_err_response(lookup.request.req_id, "cancelled",
                                     "subscription cancelled"));
      return true;
    });
  }

  void install_local_transcript(Client &c, TranscriptRequest r,
                                const CallerContext &caller,
                                const std::string &scope) {
    if (!host.watch_transcript)
      throw Problem(ErrorCode::Invalid, "transcript watcher unavailable");
    if (r.harness.empty())
      r.harness = "claude";
    std::error_code ec;
    auto path = std::filesystem::weakly_canonical(r.path, ec);
    if (!ec && !path.empty())
      r.path = path.string();
    if (transcript_path_refs.contains(r.path)) {
      install_transcript(c, r, nullptr);
    } else {
      auto initial = host.watch_transcript(kWsV2TranscriptCookie, r.path,
                                           TranscriptWatcher::recent_offset,
                                           TranscriptWatcher::max_chunk_bytes);
      install_transcript(c, r, &initial);
    }
    audit(caller, local_host_id(), "transcript.subscribe", scope,
          r.sid ? ("session:" + u64_str(r.sid)) : "transcript:path", "allow",
          "ok");
  }

  void complete_local_lookup(int fd, uint64_t cookie, uint64_t lookup_id,
                             const CallerContext &caller,
                             const std::string &scope, Message message) {
    auto it = clients.find(fd);
    if (it == clients.end() || it->second.cookie != cookie)
      return;
    auto &c = it->second;
    auto node = c.local_lookups.extract(lookup_id);
    if (!node || c.drop || c.closing || timed_out(c, host.now_ms()))
      return;
    auto &r = node.mapped().request;
    auto id = r.req_id;
    try {
      if (!caller.token_id.empty() &&
          (!host.auth_store || !host.auth_store->is_token_active(
                                   caller.token_id, get_wall_now_ms())))
        throw PermissionDenied("permission_denied: inactive transcript reader");
      auto space = host.workspace ? find_session_space_id(host.workspace(),
                                                          SessionId{r.sid})
                                  : std::nullopt;
      enforce_resource(caller, local_host_id(), space, r.sid);
      if (const auto *err = std::get_if<ErrorResponse>(&message))
        throw Problem(err->code, err->message);
      auto &found = std::get<TranscriptPath>(message);
      if (found.path.empty())
        throw Problem(ErrorCode::Missing, "no transcript found for session");
      r.path = std::move(found.path);
      if (r.harness.empty())
        r.harness = std::move(found.harness);
      install_local_transcript(c, std::move(r), caller, scope);
    } catch (const PermissionDenied &e) {
      audit(caller, local_host_id(), "transcript.subscribe", scope,
            "session:" + u64_str(r.sid), "deny", "permission_denied");
      send_json(c, make_err_response(id, "permission_denied", e.what()));
    } catch (const Problem &e) {
      send_json(
          c, make_err_response(id, map_error_code(e.code, e.what()), e.what()));
    } catch (const std::exception &e) {
      send_json(c, make_err_response(id, "io", e.what()));
    }
  }

  void install_transcript(Client &c, const TranscriptRequest &r,
                          const TranscriptUpdate *initial) {
    const auto key = r.peer.empty() ? r.path : peer_transcript_key(c.cookie, r.peer, r.path);
    uint64_t id = 0, previous = 0;
    for (const auto &[sub_id, sub] : transcript_subs) {
      if (sub.client_cookie != c.cookie || sub.peer != r.peer || sub.session_id != r.sid)
        continue;
      if (sub.canonical_path == key)
        id = sub_id;
      else if (r.sid)
        previous = sub_id;
    }
    const bool fresh = !transcript_path_refs.contains(key);
    if (!id) {
      if (fresh && !initial) {
        send_json(c, make_err_response(r.req_id, "io", "transcript snapshot missing"));
        return;
      }
      id = next_transcript_sub_id++;
      // The requested snapshot is taken once below after the initial data.
      transcript_mgr.subscribe(id, r.harness, key, 0, 0, 1, c.cookie);
      transcript_path_refs[key]++;
      transcript_subs[id] = TranscriptSubInfo{id, c.cookie, r.sid, r.harness,
                                             key, r.peer, r.peer.empty() ? "" : r.path};
      if (fresh)
        transcript_mgr.ingest_bytes(key, initial->data, initial->truncated,
                                    initial->next_offset > initial->data.size());
    }
    if (previous)
      remove_transcript_sub(previous);
    // A stream recreated after the last unsubscribe has a new UID namespace,
    // even if its numeric epoch and cursor happen to match the old values.
    const bool replace = fresh || previous || !r.from_epoch;
    auto snap = transcript_mgr.resume(id, replace ? 0 : r.from_epoch,
                                      replace ? 0 : r.from_cursor, r.limit);
    if (replace && r.from_epoch)
      snap.resync_required = true;
    auto payload = to_json(snap);
    payload["subscription_id"] = u64_str(id);
    payload["session_id"] = u64_str(r.sid);
    payload["path"] = r.path;
    payload["host"] = r.peer.empty() ? local_host_id() : r.peer;
    payload["epoch"] = u64_str(snap.epoch);
    payload["cursor"] = payload["watermark_cursor"] = u64_str(snap.watermark_cursor);
    payload["reset"] = replace || snap.resync_required;
    send_json(c, make_ok_response(r.req_id, std::move(payload)));
  }

  void handle_transcript_reply(Client &c, PeerBinding &peer, TranscriptRequest &r,
                               const Message &msg) {
    if (r.path.empty()) {
      auto *found = std::get_if<TranscriptPath>(&msg);
      if (!found || found->path.empty()) {
        send_json(c, make_err_response(r.req_id, "not_found", "no transcript found for peer session"));
        return;
      }
      r.path = found->path;
      r.harness = found->harness.empty() ? "claude" : found->harness;
      if (transcript_path_refs.contains(peer_transcript_key(c.cookie, r.peer, r.path))) {
        install_transcript(c, r, nullptr);
        return;
      }
      for (auto &[rid, waiting] : peer.transcript_replies) {
        if (waiting.front().path == r.path) {
          waiting.push_back(r);
          return;
        }
      }
      auto rid = peer.next_req_id++;
      peer.transcript_replies[rid].push_back(r);
      host.forward_peer_packet(peer.peer_cookie, Packet{RequestId{rid},
          TranscriptWatch{r.path, TranscriptWatcher::recent_offset,
                          TranscriptWatcher::max_chunk_bytes}});
      return;
    }
    auto *initial = std::get_if<TranscriptUpdate>(&msg);
    if (!initial || initial->path != r.path) {
      send_json(c, make_err_response(r.req_id, "io", "remote transcript watch failed"));
      if (!transcript_path_refs.contains(peer_transcript_key(c.cookie, r.peer, r.path)))
        host.forward_peer_packet(peer.peer_cookie, Packet{
            RequestId{peer.next_req_id++}, TranscriptUnwatch{r.path}});
      return;
    }
    install_transcript(c, r, initial);
  }

  void cancel_transcript_requests(Client &c, const std::string &peer_id,
                                  uint64_t sid, uint64_t deadline) {
    auto it = c.peer_bindings.find(peer_id);
    if (it == c.peer_bindings.end())
      return;
    auto &peer = it->second;
    auto cookie = peer.peer_cookie;
    std::vector<Packet> releases;
    for (auto iter = peer.transcript_replies.begin(); iter != peer.transcript_replies.end();) {
      auto &waiting = iter->second;
      std::string path = waiting.front().path;
      std::erase_if(waiting, [&](const auto &r) {
        if (deadline ? r.deadline_ms > deadline : r.sid != sid)
          return false;
        send_json(c, make_err_response(r.req_id, deadline ? "io" : "cancelled",
                  deadline ? "transcript request timed out" : "subscription cancelled"));
        return true;
      });
      if (!waiting.empty()) {
        ++iter;
        continue;
      }
      if (!path.empty())
        releases.push_back(Packet{RequestId{peer.next_req_id++}, TranscriptUnwatch{path}});
      iter = peer.transcript_replies.erase(iter);
    }
    for (auto &packet : releases)
      host.forward_peer_packet(cookie, std::move(packet));
  }

  void remove_transcript_sub(uint64_t sub_id) {
    auto it = transcript_subs.find(sub_id);
    if (it == transcript_subs.end())
      return;
    auto info = std::move(it->second);
    const auto &canon = info.canonical_path;
    transcript_subs.erase(it);
    transcript_mgr.unsubscribe(sub_id);
    auto pit = transcript_path_refs.find(canon);
    if (pit != transcript_path_refs.end()) {
      if (pit->second <= 1) {
        transcript_path_refs.erase(pit);
        if (info.peer.empty()) {
          if (host.unwatch_transcript)
            host.unwatch_transcript(kWsV2TranscriptCookie, canon);
        } else {
          for (auto &[fd, c] : clients) {
            if (c.cookie != info.client_cookie)
              continue;
            auto peer = c.peer_bindings.find(info.peer);
            if (peer != c.peer_bindings.end() && host.forward_peer_packet)
              host.forward_peer_packet(peer->second.peer_cookie, Packet{
                  RequestId{peer->second.next_req_id++}, TranscriptUnwatch{info.remote_path}});
            break;
          }
        }
      } else {
        pit->second--;
      }
    }
  }

  void cleanup_client_transcripts(uint64_t client_cookie) {
    std::vector<uint64_t> ids;
    for (const auto &[id, info] : transcript_subs) {
      if (info.client_cookie == client_cookie)
        ids.push_back(id);
    }
    for (uint64_t id : ids)
      remove_transcript_sub(id);
    transcript_mgr.remove_client(client_cookie);
  }

  static std::string peer_transcript_key(uint64_t cookie, const std::string &peer,
                                         const std::string &path) {
    return "peer:" + u64_str(cookie) + ":" + peer + ":" + path;
  }

  void on_transcript_update(const TranscriptUpdate &upd,
                            const std::string &peer = {}, uint64_t cookie = 0) {
    if (transcript_subs.empty())
      return;
    std::string canon;
    if (peer.empty()) {
      std::error_code ec;
      canon = std::filesystem::weakly_canonical(upd.path, ec).string();
      if (ec || canon.empty())
        canon = upd.path;
    } else {
      canon = peer_transcript_key(cookie, peer, upd.path);
    }
    auto deltas = transcript_mgr.ingest_bytes(canon, upd.data, upd.truncated,
                                               upd.truncated && upd.next_offset > upd.data.size());
    if (deltas.empty())
      return;
    const std::string source = peer.empty() ? local_host_id() : peer;
    for (const auto &sd : deltas) {
      auto sit = transcript_subs.find(sd.sub_id);
      if (sit == transcript_subs.end())
        continue;
      const auto &info = sit->second;
      for (auto &[fd, c] : clients) {
        if (c.cookie != info.client_cookie)
          continue;
        if (!c.upgraded || c.drop || c.closing)
          break;
        if (!has_scopes(c.caller, Scope::TranscriptRead))
          break;
        if (!allows_host(c.caller, source))
          break;
        if (peer.empty() && info.session_id != 0) {
          std::optional<uint64_t> owning_sp =
              host.workspace
                  ? find_session_space_id(host.workspace(),
                                          SessionId{info.session_id})
                  : std::nullopt;
          if (!allows_session(c.caller, info.session_id, owning_sp))
            break;
        }
        Json dj = to_json(sd.delta);
        Json payload{
            {"subscription_id", u64_str(info.sub_id)},
            {"session_id", u64_str(info.session_id)},
            {"harness", info.harness},
            {"path", peer.empty() ? info.canonical_path : info.remote_path},
            {"epoch", u64_str(sd.delta.epoch)},
            {"change_cursor", u64_str(sd.delta.change_cursor)},
            {"reset", sd.delta.reset},
            {"meta", dj["meta"]},
            {"entries", dj["entries"]},
        };
        send_json(c, make_event_envelope("transcript.entries",
                                         sd.delta.change_cursor, source,
                                         std::move(payload)));
        break;
      }
    }
  }

  void cleanup_dropped() {
    if (in_client_dispatch)
      return;
    for (auto it = clients.begin(); it != clients.end();) {
      if (it->second.drop) {
        cleanup_client_peers(it->second);
        for (auto &[id, lookup] : it->second.local_lookups)
          lookup.cancel.request_stop();
        cleanup_client_transcripts(it->second.cookie);
        if (ep >= 0 && it->first >= 0)
          epoll_ctl(ep, EPOLL_CTL_DEL, it->first, nullptr);
        it = clients.erase(it);
      } else {
        ++it;
      }
    }
  }

  void handle_fd(int fd, uint32_t events) {
    if (listener.fd >= 0 && fd == listener.fd) {
      accept_client();
      return;
    }
    if (tcp_listener.fd >= 0 && fd == tcp_listener.fd) {
      accept_tcp_client(fd, host.tcp_tls);
      return;
    }
    if (tls_listener.fd >= 0 && fd == tls_listener.fd) {
      accept_tcp_client(fd, true);
      return;
    }
    auto it = clients.find(fd);
    if (it == clients.end())
      return;
    auto &c = it->second;
    if (timed_out(c, host.now_ms())) {
      c.drop = true;
      cleanup_dropped();
      return;
    }
    in_client_dispatch = true;
    try {
      dispatch_io(c, events);
    } catch (const std::exception &) {
      SIDE2_LOG_WARN("ws_v2", "closing failed client connection");
      c.drop = true;
    }
    in_client_dispatch = false;
    cleanup_dropped();
  }

  void dispatch_io(Client &c, uint32_t events) {
    if (c.use_tls && !c.tls_ready && !c.drop) {
      drive_tls_handshake(c);
      if (c.tls_ready && !c.drop && !c.closing)
        read_client(c);
      if (!c.drop && c.tls_ready && !c.tx.empty())
        write_client(c);
    } else {
      if (!c.drop && !c.closing && (events & (EPOLLIN | EPOLLRDHUP)))
        read_client(c);
      if (!c.drop && (events & EPOLLOUT))
        write_client(c);
    }
    if (events & (EPOLLHUP | EPOLLERR))
      c.drop = true;
  }

  void on_event(uint64_t seq, const Message &msg) {
    if (clients.empty())
      return;
    // Send invalidations only to the local desktop. Buffer text stays pull-only.
    BufferId changed{};
    if (auto *b = std::get_if<BufferUpdated>(&msg)) changed = b->buffer_id;
    if (auto *b = std::get_if<ProposalsUpdated>(&msg)) changed = b->listing.buffer_id;
    if (auto *b = std::get_if<AnnotationsUpdated>(&msg)) changed = b->buffer_id;
    if (auto *b = std::get_if<BufferDiagnostics>(&msg)) changed = b->buffer_id;
    auto *agent = std::get_if<AgentStatusUpdate>(&msg);
    if (changed.value || agent) {
      Json agent_payload;
      if (agent) {
        agent_payload = json_agent(*agent);
        attach_terminal_timestamps(agent_payload, agent->session_id);
        record_activity_emitted(agent->session_id, agent_payload);
      }
      for (auto &[fd, c] : clients) {
        if (!c.upgraded || c.drop || c.closing ||
            (!agent && (c.is_network || c.caller.auth_kind != "uds_peercred" ||
                        c.caller.resource_scoped())) ||
            (agent && !allows_session(c.caller, agent->session_id.value,
                host.workspace ? find_session_space_id(host.workspace(), agent->session_id)
                               : std::nullopt)) ||
            !allows_host(c.caller, local_host_id()) ||
            !has_scopes(c.caller, agent ? Scope::TermMeta : Scope::BufferRead))
          continue;
        send_json(c, make_event_envelope(agent ? "terminal.status" : "buffer.changed",
                                         seq, local_host_id(),
                                         agent ? agent_payload
                                               : Json{{"buffer_id", u64_str(changed.value)}}));
      }
      return;
    }
    auto translated = translate_message_to_event(msg);
    if (!translated)
      return;
    if (const auto *lc = std::get_if<TerminalLifecycleEvent>(&msg)) {
      attach_terminal_timestamps(translated->payload, lc->session_id);
      if (lc->kind != TerminalLifecycleKind::Removed)
        record_activity_emitted(lc->session_id, translated->payload);
    } else if (const auto *st = std::get_if<TerminalStatusUpdate>(&msg)) {
      attach_terminal_timestamps(translated->payload, st->session_id);
      record_activity_emitted(st->session_id, translated->payload);
    }
    std::string local_host = local_host_id();
    uint64_t cur = seq ? seq : (host.current_cursor ? host.current_cursor() : 0);
    const WorkspaceState *cur_ws = host.workspace ? &host.workspace() : nullptr;
    std::shared_ptr<const Bytes> shared_frame;
    for (auto &[fd, c] : clients) {
      if (!c.upgraded || c.drop || c.closing)
        continue;
      if (!has_scopes(c.caller, translated->required_scope))
        continue;
      if (!allows_host(c.caller, local_host))
        continue;
      bool constrained = !c.caller.allowed_space_ids.empty() ||
                         !c.caller.allowed_session_ids.empty();
      if (const auto *ws_ev = std::get_if<WorkspaceStateUpdated>(&msg)) {
        if (constrained) {
          Json filtered = json_workspace(
              filter_workspace_for_caller(ws_ev->state, c.caller));
          Json env = make_event_envelope(translated->name, cur, local_host,
                                         std::move(filtered));
          queue_raw(c, std::make_shared<const Bytes>(build_ws_text(env.dump())));
          continue;
        }
      } else if (const auto *lc = std::get_if<TerminalLifecycleEvent>(&msg)) {
        if (constrained) {
          std::optional<uint64_t> owning_sp =
              cur_ws ? find_session_space_id(*cur_ws, lc->session_id)
                     : std::nullopt;
          if (!allows_session(c.caller, lc->session_id.value, owning_sp))
            continue;
        }
      } else if (const auto *st = std::get_if<TerminalStatusUpdate>(&msg)) {
        if (constrained) {
          std::optional<uint64_t> owning_sp =
              cur_ws ? find_session_space_id(*cur_ws, st->session_id)
                     : std::nullopt;
          if (!allows_session(c.caller, st->session_id.value, owning_sp))
            continue;
        }
      } else if (const auto *po2 = std::get_if<PromptV2Opened>(&msg)) {
        if (!may_see_prompt(c.caller, po2->session_id))
          continue;
      } else if (const auto *po = std::get_if<PromptOpened>(&msg)) {
        if (!may_see_prompt(c.caller, po->session_id))
          continue;
      } else if (const auto *pr2 = std::get_if<PromptV2Result>(&msg)) {
        if (!may_see_result(c.caller, pr2->prompt_id, pr2->prompt_epoch))
          continue;
      } else if (const auto *pr = std::get_if<PromptResult>(&msg)) {
        if (!may_see_result(c.caller, pr->prompt_id, pr->prompt_epoch))
          continue;
      }
      if (!shared_frame) {
        Json env = make_event_envelope(translated->name, cur, local_host,
                                       translated->payload);
        shared_frame = std::make_shared<const Bytes>(build_ws_text(env.dump()));
      }
      queue_raw(c, shared_frame);
    }
    cleanup_dropped();
  }

  void on_fleet_update(const FleetPeerInfo &peer) {
    if (clients.empty())
      return;
    std::string local_host = local_host_id();
    uint64_t cur = host.current_cursor ? host.current_cursor() : 0;
    std::shared_ptr<const Bytes> frame;
    for (auto &[fd, c] : clients) {
      if (!c.upgraded || c.drop || c.closing)
        continue;
      if (!has_scopes(c.caller, Scope::FleetRead))
        continue;
      if (!allows_host(c.caller, peer.id))
        continue;
      if (!frame) {
        Json env = make_event_envelope("fleet.updated", cur, local_host,
                                       json_fleet_peer(peer));
        frame = std::make_shared<const Bytes>(build_ws_text(env.dump()));
      }
      queue_raw(c, frame);
    }
    cleanup_dropped();
  }

  void on_terminal_frame(SessionId sid) {
    for (auto &[fd, c] : clients) {
      if (!c.upgraded || c.drop || c.closing)
        continue;
      if (!c.attached.contains(sid))
        continue;
      c.pending_frames.insert(sid);
      if (c.tx_queued == 0)
        flush_client_frames(c, true);
    }
    cleanup_dropped();
  }

  void on_terminal_activity(SessionId sid, TerminalTimestamps ts) {
    if (!sid.value || ts.last_activity_ms <= 0 || clients.empty())
      return;
    auto &st = activity_throttle[sid];
    if (ts.last_activity_ms <= st.last_emit_wall_ms)
      return;
    uint64_t now_mono = host.now_ms ? host.now_ms() : 0;
    if (st.last_emit_mono_ms == 0 ||
        (now_mono >= st.last_emit_mono_ms &&
         now_mono - st.last_emit_mono_ms >= kActivityNotifyIntervalMs)) {
      emit_activity_status(sid, ts, now_mono);
    } else {
      st.pending = true;
      st.pending_ts = ts;
    }
  }

  void on_terminal_removed(SessionId sid) {
    activity_throttle.erase(sid);
    for (auto &[fd, c] : clients) {
      c.attached.erase(sid);
      c.pending_frames.erase(sid);
    }
  }

  bool timed_out(const Client &c, uint64_t now) const {
    return (!c.upgraded && now >= c.handshake_deadline) ||
           (c.pong_by && now >= c.pong_by) || (c.drain_by && now >= c.drain_by) ||
           (c.caller.expires_at_ms && get_wall_now_ms() >= c.caller.expires_at_ms);
  }

  void tick(uint64_t now_ms) {
    for (auto &[fd, c] : clients) {
      if (timed_out(c, now_ms)) {
        c.drop = true;
        continue;
      }
      if (!c.drop && !c.closing && !c.peer_bindings.empty()) {
        // Detach may synchronously drop a binding. Resolve it again each time.
        std::vector<std::pair<std::string, uint64_t>> overdue;
        std::set<std::string> expired;
        for (const auto &[peer, pb] : c.peer_bindings) {
          for (const auto &[rid, pending] : pb.pending_attach_reqs)
            if (now_ms >= pending.deadline_ms)
              overdue.emplace_back(peer, rid);
          for (const auto &[rid, waiting] : pb.transcript_replies)
            for (const auto &r : waiting)
              if (now_ms >= r.deadline_ms)
                expired.insert(peer);
        }
        for (const auto &peer : expired)
          cancel_transcript_requests(c, peer, 0, now_ms);
        for (const auto &[peer, rid] : overdue)
          if (auto it = c.peer_bindings.find(peer); it != c.peer_bindings.end())
            finish_attach(c, it->second, rid, nullptr, "io", "remote attach timed out");
      }
      if (!c.drop && !c.closing && c.ping_at && now_ms >= c.ping_at) {
        c.ping_at = 0;
        c.pong_by = now_ms + std::min<uint64_t>(host.idle_ping_ms, 30000);
        queue_raw(c, std::make_shared<const Bytes>(build_ws_frame(0x9, {})), true);
      }
      if (!c.pending_frames.empty() && !c.drop && !c.closing)
        flush_client_frames(c);
    }
    for (auto &[sid, st] : activity_throttle) {
      if (!st.pending)
        continue;
      if (st.last_emit_mono_ms == 0 ||
          (now_ms >= st.last_emit_mono_ms &&
           now_ms - st.last_emit_mono_ms >= kActivityNotifyIntervalMs)) {
        if (st.pending_ts.last_activity_ms > st.last_emit_wall_ms &&
            !clients.empty()) {
          emit_activity_status(sid, st.pending_ts, now_ms);
        } else {
          st.pending = false;
        }
      }
    }
    poll_mesh(now_ms);
    cleanup_dropped();
  }

  int next_timeout_ms(uint64_t now_ms) const {
    int best = mesh_call ? 10 : -1;
    auto schedule = [&](uint64_t end, uint64_t now) {
      int wait = end <= now ? 0 : int(std::min<uint64_t>(end - now, 60000));
      if (best < 0 || wait < best)
        best = wait;
    };
    for (const auto &[fd, c] : clients) {
      if (!c.closing && !c.drop)
        for (const auto &[peer, pb] : c.peer_bindings) {
          for (const auto &[rid, pending] : pb.pending_attach_reqs)
            schedule(pending.deadline_ms, now_ms);
          for (const auto &[rid, waiting] : pb.transcript_replies)
            for (const auto &r : waiting)
              schedule(r.deadline_ms, now_ms);
        }
      if (!c.upgraded)
        schedule(c.handshake_deadline, now_ms);
      if (c.ping_at && !c.closing)
        schedule(c.ping_at, now_ms);
      if (c.pong_by)
        schedule(c.pong_by, now_ms);
      if (c.drain_by)
        schedule(c.drain_by, now_ms);
      if (c.caller.expires_at_ms)
        schedule(c.caller.expires_at_ms, get_wall_now_ms());
      if (!c.pending_frames.empty() && !c.drop && !c.closing &&
          c.tx_queued < kMaxClientSendQueue / 2) {
        uint64_t elapsed =
            now_ms >= c.last_frame_ms ? now_ms - c.last_frame_ms : 0;
        uint64_t rem = elapsed < kDefaultFrameIntervalMs
                           ? kDefaultFrameIntervalMs - elapsed
                           : 1;
        int d = int(std::clamp<uint64_t>(rem, 1, 50));
        best = best < 0 ? d : std::min(best, d);
      }
    }
    if (!clients.empty()) {
      for (const auto &[sid, st] : activity_throttle) {
        if (st.pending)
          schedule(st.last_emit_mono_ms + kActivityNotifyIntervalMs, now_ms);
      }
    }
    return best;
  }
};

WsV2Server::WsV2Server(int epoll_fd, std::string socket_path, WsV2Host host)
    : impl(std::make_unique<Impl>(epoll_fd, std::move(socket_path),
                                  std::move(host))) {}

WsV2Server::~WsV2Server() = default;

const std::string &WsV2Server::socket_path() const { return impl->sock_path; }

const std::string &WsV2Server::tcp_listen_address() const {
  return impl->bound_tcp_addr;
}

bool WsV2Server::owns_fd(int fd) const {
  return (impl->listener.fd >= 0 && fd == impl->listener.fd) ||
         (impl->tcp_listener.fd >= 0 && fd == impl->tcp_listener.fd) ||
         (impl->tls_listener.fd >= 0 && fd == impl->tls_listener.fd) ||
         impl->clients.contains(fd);
}

void WsV2Server::revoke_token(std::string_view token_id) {
  impl->revoke_token(token_id);
}

void WsV2Server::handle_fd(int fd, uint32_t events) {
  impl->handle_fd(fd, events);
}

void WsV2Server::tick(uint64_t now_ms) { impl->tick(now_ms); }

int WsV2Server::next_timeout_ms(uint64_t now_ms) const {
  return impl->next_timeout_ms(now_ms);
}

void WsV2Server::on_event(uint64_t seq, const Message &msg) {
  impl->on_event(seq, msg);
}

void WsV2Server::on_fleet_update(const FleetPeerInfo &peer) {
  impl->on_fleet_update(peer);
}

void WsV2Server::on_terminal_frame(SessionId sid) {
  impl->on_terminal_frame(sid);
}

void WsV2Server::on_terminal_activity(SessionId sid, TerminalTimestamps ts) {
  impl->on_terminal_activity(sid, ts);
}

void WsV2Server::on_terminal_removed(SessionId sid) {
  impl->on_terminal_removed(sid);
}

void WsV2Server::on_transcript_update(const TranscriptUpdate &upd) {
  impl->on_transcript_update(upd);
}

} // namespace side2
