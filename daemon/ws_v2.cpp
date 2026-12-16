#include "daemon/ws_v2.hpp"
#include "daemon/log.hpp"
#include "daemon/transcript_parser.hpp"
#include "daemon/transcript_watch.hpp"
#include <algorithm>
#include <array>
#include <cctype>
#include <cerrno>
#include <csignal>
#include <cstring>
#include <deque>
#include <filesystem>
#include <map>
#include <nlohmann/json.hpp>
#include <set>
#include <sys/epoll.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <unistd.h>

namespace side2 {
namespace {

using Json = nlohmann::json;

constexpr size_t kMaxHttpHeaderBytes = 8 * 1024;
constexpr size_t kMaxWsFrameBytes = 4 * 1024 * 1024;
constexpr size_t kMaxClientSendQueue = 8 * 1024 * 1024;
constexpr size_t kMaxWsClients = 64;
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
  Json nodes = Json::array();
  for (const auto &n : t.nodes)
    nodes.push_back(json_split_node(n));
  return {
      {"tab_id", u64_str(t.tab_id.value)},
      {"space_id", u64_str(t.space_id.value)},
      {"title", t.title},
      {"pinned", t.pinned},
      {"active_leaf", t.active_leaf},
      {"nodes", std::move(nodes)},
      {"labels", json_labels(t.labels)},
      {"meta_json", t.meta_json},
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

Json json_terminal_info(const WsV2TerminalInfo &ti) {
  return {
      {"session_id", u64_str(ti.summary.session_id.value)},
      {"cols", ti.summary.cols},
      {"rows", ti.summary.rows},
      {"alive", ti.summary.alive},
      {"exit_status", ti.summary.exit_status},
      {"generation", u64_str(ti.summary.generation.value)},
      {"attention", ti.attention},
      {"unread", ti.unread},
      {"agent_state", agent_state_str(ti.agent.state)},
      {"harness", ti.agent.harness},
      {"external_session_id", ti.agent.external_session_id},
  };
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

Json json_prompt(const PromptOpened &p) {
  return {
      {"daemon_id", u64_str(p.daemon_id.value)},
      {"session_id", u64_str(p.session_id.value)},
      {"prompt_id", u64_str(p.prompt_id)},
      {"prompt_epoch", u64_str(p.prompt_epoch)},
      {"question", p.question},
      {"options", p.options},
  };
}

Json json_prompt_result(const PromptResult &r) {
  return {
      {"prompt_id", u64_str(r.prompt_id)},
      {"prompt_epoch", u64_str(r.prompt_epoch)},
      {"status", r.status},
      {"option_index", r.option_index},
  };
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
  if (msg.find("permission_denied") != std::string::npos)
    return "permission_denied";
  switch (code) {
  case ErrorCode::Missing:
    return "not_found";
  case ErrorCode::Io:
    if (msg.find("outcome unknown") != std::string::npos)
      return "outcome_unknown";
    return "io";
  case ErrorCode::Invalid:
  case ErrorCode::Version:
  case ErrorCode::RevisionConflict:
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
  if (const auto *po = std::get_if<PromptOpened>(&msg)) {
    return EncodedEvent{"prompt.created", Scope::PromptRead, json_prompt(*po)};
  }
  if (const auto *pr = std::get_if<PromptResult>(&msg)) {
    return EncodedEvent{"prompt.resolved", Scope::PromptRead,
                        json_prompt_result(*pr)};
  }
  return std::nullopt;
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

struct WsV2Server::Impl {
  struct AttachedTerm {
    bool binary_frames{false};
    Generation last_sent{};
  };

  struct Client {
    Fd sock;
    uint64_t cookie{};
    CallerContext caller;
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
  };

  int ep{-1};
  std::string sock_path;
  WsV2Host host;
  Fd sock_lock;
  Fd listener;
  bool bound{};
  uint64_t next_cookie{1};
  std::map<int, Client> clients;

  struct TranscriptSubInfo {
    uint64_t sub_id{};
    uint64_t client_cookie{};
    uint64_t session_id{};
    std::string harness;
    std::string canonical_path;
  };
  TranscriptStreamManager transcript_mgr;
  uint64_t next_transcript_sub_id{1};
  std::map<uint64_t, TranscriptSubInfo> transcript_subs;
  std::map<std::string, size_t> transcript_path_refs;

  Impl(int epoll_fd, std::string path, WsV2Host h)
      : ep(epoll_fd), sock_path(std::move(path)), host(std::move(h)) {
    if (sock_path.empty())
      return;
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

  ~Impl() {
    for (auto &[fd, c] : clients) {
      if (ep >= 0 && fd >= 0)
        epoll_ctl(ep, EPOLL_CTL_DEL, fd, nullptr);
    }
    clients.clear();
    if (ep >= 0 && listener.fd >= 0)
      epoll_ctl(ep, EPOLL_CTL_DEL, listener.fd, nullptr);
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
    uint32_t ev = (c.closing ? 0u : (EPOLLIN | EPOLLRDHUP)) |
                  (!c.tx.empty() ? EPOLLOUT : 0u);
    epoll_ctl_fd(c.sock.fd, ev, EPOLL_CTL_MOD);
  }

  bool queue_raw(Client &c, std::shared_ptr<const Bytes> blob,
                 bool is_control = false) {
    if (c.drop)
      return false;
    if (c.closing && !is_control)
      return false;
    if (!is_control && blob->size() > kMaxClientSendQueue - c.tx_queued) {
      // Queue overflow: try to emit a clean WS Close (1011) if room, then close.
      if (c.upgraded) {
        auto cl = std::make_shared<const Bytes>(
            build_ws_close(1011, "send queue overflow"));
        if (cl->size() <= kMaxClientSendQueue - c.tx_queued) {
          c.tx_queued += cl->size();
          c.tx.push_back(std::move(cl));
        }
      }
      c.closing = true;
      arm(c);
      return false;
    }
    bool first = c.tx.empty();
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
                       const char *body) {
    std::string resp = "HTTP/1.1 " + std::to_string(status) + " " +
                       status_text +
                       "\r\nContent-Type: text/plain\r\nConnection: close\r\n"
                       "Content-Length: " +
                       std::to_string(std::strlen(body)) + "\r\n\r\n" + body;
    auto b = std::make_shared<const Bytes>(resp.begin(), resp.end());
    queue_raw(c, std::move(b), /*is_control=*/true);
    c.closing = true;
    arm(c);
  }

  Json build_hosts_json() const {
    Json arr = Json::array();
    std::string local_id = host.peer_id ? host.peer_id() : "local";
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
    if (host.list_fleet_peers) {
      auto listing = host.list_fleet_peers();
      for (const auto &p : listing.peers)
        arr.push_back(json_fleet_peer(p));
    }
    return arr;
  }

  Json build_welcome(const CallerContext &caller) const {
    Json ws = Json::object();
    if (has_scopes(caller, Scope::WorkspaceRead) && host.workspace)
      ws = json_workspace(host.workspace());
    Json terms = Json::array();
    if (has_scopes(caller, Scope::TermMeta) && host.list_terminals) {
      for (const auto &ti : host.list_terminals())
        terms.push_back(json_terminal_info(ti));
    }
    Json hosts = Json::array();
    if (has_scopes(caller, Scope::FleetRead))
      hosts = build_hosts_json();

    return {
        {"type", "welcome"},
        {"protocol", "side2.v2"},
        {"peer_id", host.peer_id ? host.peer_id() : "local"},
        {"daemon_id", u64_str(host.daemon_id().value)},
        {"boot_id", host.boot_id ? host.boot_id() : ""},
        {"epoch", u64_str(host.epoch ? host.epoch() : 0)},
        {"cursor", u64_str(host.current_cursor ? host.current_cursor() : 0)},
        {"capabilities",
         Json::array({"binary_frames", "lifecycle_events", "transcript_stream",
                      "scrollback", "rename"})},
        {"workspace", std::move(ws)},
        {"terminals", std::move(terms)},
        {"hosts", std::move(hosts)},
    };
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
    c.rx.erase(c.rx.begin(), c.rx.begin() + ptrdiff_t(hdr_end + 4));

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
    c.upgraded = true;
    queue_raw(c, std::make_shared<const Bytes>(resp.begin(), resp.end()));
    send_json(c, build_welcome(c.caller));
  }

  void send_terminal_frame_to_client(Client &c, SessionId sid,
                                     const TerminalFrame &frame) {
    auto it = c.attached.find(sid);
    if (it == c.attached.end())
      return;
    if (it->second.binary_frames) {
      Bytes payload = encode_s2f2_frame(frame);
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

  void handle_request(Client &c, const std::string &text) {
    Json req = Json::parse(text, nullptr, false);
    if (!req.is_object()) {
      send_json(c, make_err_response(nullptr, "invalid",
                                     "expected JSON object request"));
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

    CallerContext call_ctx = c.caller;
    if (req_id.is_number_unsigned())
      call_ctx.req_id = req_id.get<uint64_t>();
    else if (req_id.is_string())
      call_ctx.op_id = req_id.get<std::string>();

    try {
      (void)authorize_ws_v2_method(call_ctx, method, remote_host);
    } catch (const PermissionDenied &e) {
      send_json(c, make_err_response(req_id, "permission_denied", e.what()));
      return;
    } catch (const Problem &e) {
      send_json(c, make_err_response(req_id, map_error_code(e.code, e.what()),
                                     e.what()));
      return;
    }

    int cfd = c.sock.fd;
    uint64_t cookie = c.cookie;

    auto dispatch_msg = [&](Message msg,
                            std::function<Json(const Message &)> to_json,
                            std::function<void()> after_ok = {}) {
      auto cb = [this, cfd, cookie, req_id, to_json = std::move(to_json),
                 after_ok = std::move(after_ok)](Message reply) mutable {
        if (const auto *err = std::get_if<ErrorResponse>(&reply)) {
          reply_by_cookie(
              cfd, cookie,
              make_err_response(req_id, map_error_code(err->code, err->message),
                                err->message));
          return;
        }
        try {
          Json payload = to_json(reply);
          reply_by_cookie(cfd, cookie, make_ok_response(req_id, std::move(payload)));
          if (after_ok)
            after_ok();
        } catch (const PermissionDenied &e) {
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
        std::string local_host = host.peer_id ? host.peer_id() : "local";
        if (!res.resync_required) {
          for (const auto &[seq, ev] : res.events) {
            auto translated = translate_message_to_event(ev);
            if (!translated)
              continue;
            if (!has_scopes(call_ctx, translated->required_scope))
              continue;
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
        dispatch_msg(WorkspaceGet{}, [](const Message &reply) -> Json {
          if (const auto *ws = std::get_if<WorkspaceState>(&reply))
            return json_workspace(*ws);
          throw Problem(ErrorCode::Io, "unexpected reply for workspace.get");
        });
        return;
      }

      if (method == "space.create") {
        SpaceCreate sc;
        sc.name = req_str(req, "name");
        sc.cwd = req_str(req, "cwd", "");
        sc.labels = parse_labels(req);
        sc.meta_json = req_str(req, "meta_json", "");
        dispatch_msg(std::move(sc), [](const Message &reply) -> Json {
          if (const auto *s = std::get_if<SpaceState>(&reply))
            return json_space(*s);
          throw Problem(ErrorCode::Io, "unexpected reply for space.create");
        });
        return;
      }

      if (method == "space.rename") {
        SpaceId spid{req_u64(req, "space_id")};
        std::string name = req_str(req, "name");
        if (remote_host) {
          send_json(c, make_err_response(
                           req_id, "unsupported",
                           "remote space.rename requires workspace snapshot"));
          return;
        }
        const auto &ws = host.workspace();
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
        dispatch_msg(std::move(su), [](const Message &reply) -> Json {
          if (const auto *s = std::get_if<SpaceState>(&reply))
            return json_space(*s);
          throw Problem(ErrorCode::Io, "unexpected reply for space.rename");
        });
        return;
      }

      if (method == "space.delete") {
        SpaceId spid{req_u64(req, "space_id")};
        dispatch_msg(SpaceDelete{spid}, [spid](const Message &) -> Json {
          return {{"deleted", true}, {"space_id", u64_str(spid.value)}};
        });
        return;
      }

      if (method == "tab.create") {
        TabCreate tc;
        tc.space_id = SpaceId{req_u64(req, "space_id")};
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
        if (remote_host) {
          send_json(c, make_err_response(
                           req_id, "unsupported",
                           "remote tab.rename requires workspace snapshot"));
          return;
        }
        const auto &ws = host.workspace();
        const TabState *existing = nullptr;
        for (const auto &t : ws.tabs) {
          if (t.tab_id == tid) {
            existing = &t;
            break;
          }
        }
        if (!existing)
          throw Problem(ErrorCode::Missing, "unknown tab");
        TabUpdate tu{tid, title, existing->pinned, existing->active_leaf,
                     existing->nodes, existing->labels, existing->meta_json};
        dispatch_msg(std::move(tu), [](const Message &reply) -> Json {
          if (const auto *t = std::get_if<TabState>(&reply))
            return json_tab(*t);
          throw Problem(ErrorCode::Io, "unexpected reply for tab.rename");
        });
        return;
      }

      if (method == "tab.close") {
        TabId tid{req_u64(req, "tab_id")};
        dispatch_msg(TabClose{tid}, [tid](const Message &) -> Json {
          return {{"closed", true}, {"tab_id", u64_str(tid.value)}};
        });
        return;
      }

      if (method == "terminal.list") {
        if (!remote_host && host.list_terminals) {
          Json arr = Json::array();
          for (const auto &ti : host.list_terminals())
            arr.push_back(json_terminal_info(ti));
          send_json(c, make_ok_response(req_id, {{"terminals", std::move(arr)}}));
          return;
        }
        dispatch_msg(TerminalList{}, [](const Message &reply) -> Json {
          if (const auto *tl = std::get_if<TerminalListing>(&reply)) {
            Json arr = Json::array();
            for (const auto &s : tl->terminals)
              arr.push_back(json_terminal_summary(s));
            return {{"terminals", std::move(arr)}};
          }
          throw Problem(ErrorCode::Io, "unexpected reply for terminal.list");
        });
        return;
      }

      if (method == "terminal.create") {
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
        dispatch_msg(std::move(tc), [](const Message &reply) -> Json {
          if (const auto *cr = std::get_if<TerminalCreated>(&reply)) {
            return {
                {"session_id", u64_str(cr->session_id.value)},
                {"cols", cr->frame.cols},
                {"rows", cr->frame.rows},
                {"generation", u64_str(cr->frame.generation.value)},
                {"alive", true},
                {"exit_status", -1},
            };
          }
          throw Problem(ErrorCode::Io, "unexpected reply for terminal.create");
        });
        return;
      }

      if (method == "terminal.attach") {
        SessionId sid{req_u64(req, "session_id")};
        bool binary_frames = req_bool(req, "binary_frames", false);
        bool has_cols = lookup_param(req, "cols") != nullptr &&
                        !lookup_param(req, "cols")->is_null();
        bool has_rows = lookup_param(req, "rows") != nullptr &&
                        !lookup_param(req, "rows")->is_null();
        if (has_cols && has_rows) {
          if (!has_scopes(call_ctx, Scope::TermWrite))
            throw PermissionDenied(
                "permission_denied: missing scope [term:write] for resize in terminal.attach");
          uint16_t cols = uint16_t(std::clamp<uint64_t>(req_u64(req, "cols"), 1, 1000));
          uint16_t rows = uint16_t(std::clamp<uint64_t>(req_u64(req, "rows"), 1, 500));
          host.dispatch_local(call_ctx, TerminalResize{sid, cols, rows, 0, 0},
                              [](Message) {});
        }
        if (remote_host) {
          send_json(c, make_err_response(
                           req_id, "unsupported",
                           "remote terminal.attach streaming not enabled yet"));
          return;
        }
        auto summary = host.terminal_summary ? host.terminal_summary(sid)
                                             : std::nullopt;
        if (!summary)
          throw Problem(ErrorCode::Missing, "unknown terminal");
        TerminalFrame frame = host.snapshot_terminal(sid, Generation{0});
        c.attached[sid] = AttachedTerm{binary_frames, frame.generation};
        c.pending_frames.erase(sid);
        send_json(c, make_ok_response(
                         req_id,
                         {{"session_id", u64_str(sid.value)},
                          {"cols", frame.cols},
                          {"rows", frame.rows},
                          {"generation", u64_str(frame.generation.value)},
                          {"binary_frames", binary_frames},
                          {"alive", summary->alive},
                          {"exit_status", summary->exit_status}}));
        send_terminal_frame_to_client(c, sid, frame);
        return;
      }

      if (method == "terminal.detach") {
        SessionId sid{req_u64(req, "session_id")};
        c.attached.erase(sid);
        c.pending_frames.erase(sid);
        send_json(c, make_ok_response(req_id,
                                      {{"session_id", u64_str(sid.value)},
                                       {"detached", true}}));
        return;
      }

      if (method == "terminal.input") {
        SessionId sid{req_u64(req, "session_id")};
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
        ke.key = uint32_t(req_u64(req, "key", 0));
        ke.action = uint8_t(req_u64(req, "action", 1));
        ke.mods = uint16_t(req_u64(req, "mods", 0));
        ke.utf8 = req_str(req, "utf8", "");
        SessionId sid = ke.session_id;
        dispatch_msg(std::move(ke), [sid](const Message &) -> Json {
          return {{"session_id", u64_str(sid.value)}};
        });
        return;
      }

      if (method == "terminal.paste") {
        SessionId sid{req_u64(req, "session_id")};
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
        int sig = parse_signal_value(req, "signal");
        if (remote_host) {
          dispatch_msg(TerminalClose{sid, sig},
                       [sid, sig](const Message &) -> Json {
                         return {{"session_id", u64_str(sid.value)},
                                 {"signal", sig}};
                       });
          return;
        }
        host.signal_terminal(sid, sig);
        send_json(c, make_ok_response(req_id,
                                      {{"session_id", u64_str(sid.value)},
                                       {"signal", sig}}));
        return;
      }

      if (method == "terminal.rename") {
        SessionId sid{req_u64(req, "session_id")};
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
        int sig = parse_signal_value(req, "signal", 0);
        dispatch_msg(TerminalClose{sid, sig}, [sid](const Message &) -> Json {
          return {{"session_id", u64_str(sid.value)}, {"closed", true}};
        });
        return;
      }

      if (method == "terminal.clear_flags") {
        SessionId sid{req_u64(req, "session_id")};
        dispatch_msg(TerminalClearFlags{sid}, [sid](const Message &) -> Json {
          return {{"session_id", u64_str(sid.value)}};
        });
        return;
      }

      if (method == "terminal.scrollback") {
        TerminalScrollbackRead sr;
        sr.session_id = SessionId{req_u64(req, "session_id")};
        sr.start_row = uint32_t(req_u64(req, "start_row", 0));
        sr.max_rows = uint32_t(std::clamp<uint64_t>(
            req_u64(req, "max_rows", 200), 1, 10000));
        dispatch_msg(std::move(sr), [](const Message &reply) -> Json {
          if (const auto *rows = std::get_if<ScrollbackRows>(&reply)) {
            Json out_rows = Json::array();
            for (const auto &r : rows->rows)
              out_rows.push_back({{"y", r.y}, {"text", row_plain_text(r)}});
            return {
                {"session_id", u64_str(rows->session_id.value)},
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
        dispatch_msg(PromptsRead{}, [](const Message &reply) -> Json {
          if (const auto *pl = std::get_if<PromptListing>(&reply)) {
            Json arr = Json::array();
            for (const auto &p : pl->prompts)
              arr.push_back(json_prompt(p));
            return {{"prompts", std::move(arr)}};
          }
          throw Problem(ErrorCode::Io, "unexpected reply for prompt.list");
        });
        return;
      }

      if (method == "prompt.answer") {
        PromptAnswer pa;
        pa.prompt_id = req_u64(req, "prompt_id");
        pa.prompt_epoch = req_u64(req, "prompt_epoch", 0);
        pa.request_id = req_str(req, "request_id", "");
        pa.option_index = int32_t(req_i64(req, "option_index"));
        dispatch_msg(std::move(pa), [](const Message &reply) -> Json {
          if (const auto *pr = std::get_if<PromptResult>(&reply))
            return json_prompt_result(*pr);
          throw Problem(ErrorCode::Io, "unexpected reply for prompt.answer");
        });
        return;
      }

      if (method == "image.fetch") {
        ImageFetch im;
        im.path = req_str(req, "path");
        im.cwd = req_str(req, "cwd", "");
        im.max_bytes = uint32_t(
            req_u64(req, "max_bytes", 2 * 1024 * 1024));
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
                         {{"local", host.peer_id ? host.peer_id() : "local"},
                          {"hosts", build_hosts_json()}}));
        return;
      }

      if (method == "transcript.subscribe") {
        uint64_t sid = req_u64(req, "session_id", 0);
        std::string req_path = req_str(req, "path", "");
        std::string harness = req_str(req, "harness", "");
        uint64_t from_epoch = req_u64(req, "epoch", 0);
        uint64_t from_cursor = req_u64(req, "cursor", 0);
        size_t limit = size_t(req_u64(req, "limit", 0));

        if (req_path.empty()) {
          if (!sid || !host.find_transcript) {
            send_json(c, make_err_response(
                             req_id, "invalid",
                             "transcript.subscribe requires path or session_id"));
            return;
          }
          auto found = host.find_transcript(SessionId{sid}, harness);
          if (found.path.empty()) {
            send_json(c, make_err_response(req_id, "not_found",
                                           "no transcript found for session"));
            return;
          }
          req_path = found.path;
          if (harness.empty() && !found.harness.empty())
            harness = found.harness;
        }
        if (harness.empty())
          harness = "claude";

        if (!host.watch_transcript) {
          send_json(c, make_err_response(req_id, "unsupported",
                                         "transcript watcher unavailable"));
          return;
        }
        std::error_code ec;
        std::string canon =
            std::filesystem::weakly_canonical(req_path, ec).string();
        if (ec || canon.empty())
          canon = req_path;

        uint64_t sub_id = next_transcript_sub_id++;
        bool first_for_path = (transcript_path_refs[canon] == 0);
        if (first_for_path) {
          auto initial = host.watch_transcript(
              kWsV2TranscriptCookie, req_path, 0,
              TranscriptWatcher::max_chunk_bytes);
          // Register subscription first so stream exists with the right harness,
          // then ingest initial snapshot bytes into the stream!
          (void)transcript_mgr.subscribe(sub_id, harness, canon, 0, 0, 0,
                                         c.cookie);
          if (!initial.data.empty() || initial.truncated) {
            (void)transcript_mgr.ingest_bytes(canon, initial.data,
                                              initial.truncated);
          }
          transcript_path_refs[canon] = 1;
          auto snap = transcript_mgr.resume(sub_id, from_epoch, from_cursor,
                                            limit);
          transcript_subs[sub_id] =
              TranscriptSubInfo{sub_id, c.cookie, sid, harness, canon};
          Json sj = to_json(snap);
          send_json(c, make_ok_response(
                           req_id,
                           {{"subscription_id", u64_str(sub_id)},
                            {"session_id", u64_str(sid)},
                            {"harness", snap.harness},
                            {"path", snap.path},
                            {"epoch", u64_str(snap.epoch)},
                            {"cursor", u64_str(snap.watermark_cursor)},
                            {"watermark_cursor",
                             u64_str(snap.watermark_cursor)},
                            {"resync_required", snap.resync_required},
                            {"meta", sj["meta"]},
                            {"entries", sj["entries"]}}));
        } else {
          auto snap = transcript_mgr.subscribe(sub_id, harness, canon,
                                               from_epoch, from_cursor, limit,
                                               c.cookie);
          transcript_path_refs[canon]++;
          transcript_subs[sub_id] =
              TranscriptSubInfo{sub_id, c.cookie, sid, harness, canon};
          Json sj = to_json(snap);
          send_json(c, make_ok_response(
                           req_id,
                           {{"subscription_id", u64_str(sub_id)},
                            {"session_id", u64_str(sid)},
                            {"harness", snap.harness},
                            {"path", snap.path},
                            {"epoch", u64_str(snap.epoch)},
                            {"cursor", u64_str(snap.watermark_cursor)},
                            {"watermark_cursor",
                             u64_str(snap.watermark_cursor)},
                            {"resync_required", snap.resync_required},
                            {"meta", sj["meta"]},
                            {"entries", sj["entries"]}}));
        }
        return;
      }

      if (method == "transcript.unsubscribe") {
        uint64_t sub_id = req_u64(req, "subscription_id", 0);
        uint64_t sid = req_u64(req, "session_id", 0);
        std::string req_path = req_str(req, "path", "");
        std::vector<uint64_t> to_remove;
        for (const auto &[id, info] : transcript_subs) {
          if (info.client_cookie != c.cookie)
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

      send_json(c, make_err_response(req_id, "unsupported",
                                     "unknown method: " + method));
    } catch (const PermissionDenied &e) {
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
    for (;;) {
      Fd s(accept4(listener.fd, nullptr, nullptr,
                   SOCK_NONBLOCK | SOCK_CLOEXEC));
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
      cl.caller.principal = "uid:" + std::to_string(geteuid());
      cl.caller.auth_kind = "uds_peercred";
      cl.caller.scopes = default_scopes_from_env("SIDE2_WS_V2_DEFAULT_SCOPES");
      cl.caller.conn_generation = cl.cookie;
      epoll_ctl_fd(fd, EPOLLIN | EPOLLRDHUP, EPOLL_CTL_ADD);
      clients.emplace(fd, std::move(cl));
    }
  }

  void read_client(Client &c) {
    uint8_t buf[32768];
    for (;;) {
      auto n = recv(c.sock.fd, buf, sizeof(buf), 0);
      if (n < 0) {
        if (errno == EINTR)
          continue;
        if (errno == EAGAIN || errno == EWOULDBLOCK)
          break;
        c.drop = true;
        return;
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
    }
  }

  void write_client(Client &c) {
    size_t budget = 256 * 1024;
    while (budget > 0 && !c.tx.empty()) {
      const auto &blob = *c.tx.front();
      auto n = send(c.sock.fd, blob.data() + c.tx_offset,
                    std::min(budget, blob.size() - c.tx_offset), MSG_NOSIGNAL);
      if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK || errno == EINTR))
        break;
      if (n <= 0) {
        c.drop = true;
        return;
      }
      budget -= size_t(n);
      c.tx_offset += size_t(n);
      c.tx_queued -= size_t(n);
      if (c.tx_offset == blob.size()) {
        c.tx_offset = 0;
        c.tx.pop_front();
      }
    }
    if (c.closing && c.tx.empty()) {
      c.drop = true;
      return;
    }
    if (!c.pending_frames.empty() && c.tx_queued < kMaxClientSendQueue / 4)
      flush_client_frames(c);
    arm(c);
  }

  void remove_transcript_sub(uint64_t sub_id) {
    auto it = transcript_subs.find(sub_id);
    if (it == transcript_subs.end())
      return;
    std::string canon = it->second.canonical_path;
    transcript_subs.erase(it);
    transcript_mgr.unsubscribe(sub_id);
    auto pit = transcript_path_refs.find(canon);
    if (pit != transcript_path_refs.end()) {
      if (pit->second <= 1) {
        transcript_path_refs.erase(pit);
        if (host.unwatch_transcript)
          host.unwatch_transcript(kWsV2TranscriptCookie, canon);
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

  void on_transcript_update(const TranscriptUpdate &upd) {
    if (transcript_subs.empty())
      return;
    std::error_code ec;
    std::string canon =
        std::filesystem::weakly_canonical(upd.path, ec).string();
    if (ec || canon.empty())
      canon = upd.path;
    auto deltas = transcript_mgr.ingest_bytes(canon, upd.data, upd.truncated);
    if (deltas.empty())
      return;
    std::string local_host = host.peer_id ? host.peer_id() : "local";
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
        Json dj = to_json(sd.delta);
        Json payload{
            {"subscription_id", u64_str(info.sub_id)},
            {"session_id", u64_str(info.session_id)},
            {"harness", info.harness},
            {"path", info.canonical_path},
            {"epoch", u64_str(sd.delta.epoch)},
            {"change_cursor", u64_str(sd.delta.change_cursor)},
            {"reset", sd.delta.reset},
            {"meta", dj["meta"]},
            {"entries", dj["entries"]},
        };
        send_json(c, make_event_envelope("transcript.entries",
                                         sd.delta.change_cursor, local_host,
                                         std::move(payload)));
        break;
      }
    }
  }

  void cleanup_dropped() {
    for (auto it = clients.begin(); it != clients.end();) {
      if (it->second.drop) {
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
    auto it = clients.find(fd);
    if (it == clients.end())
      return;
    auto &c = it->second;
    if (!c.drop && !c.closing && (events & (EPOLLIN | EPOLLRDHUP)))
      read_client(c);
    if (!c.drop && (events & EPOLLOUT))
      write_client(c);
    if (events & (EPOLLHUP | EPOLLERR))
      c.drop = true;
    cleanup_dropped();
  }

  void on_event(uint64_t seq, const Message &msg) {
    if (clients.empty())
      return;
    auto translated = translate_message_to_event(msg);
    if (!translated)
      return;
    std::string local_host = host.peer_id ? host.peer_id() : "local";
    uint64_t cur = seq ? seq : (host.current_cursor ? host.current_cursor() : 0);
    std::shared_ptr<const Bytes> frame;
    for (auto &[fd, c] : clients) {
      if (!c.upgraded || c.drop || c.closing)
        continue;
      if (!has_scopes(c.caller, translated->required_scope))
        continue;
      if (!frame) {
        Json env = make_event_envelope(translated->name, cur, local_host,
                                       translated->payload);
        frame = std::make_shared<const Bytes>(build_ws_text(env.dump()));
      }
      queue_raw(c, frame);
    }
    cleanup_dropped();
  }

  void on_fleet_update(const FleetPeerInfo &peer) {
    if (clients.empty())
      return;
    std::string local_host = host.peer_id ? host.peer_id() : "local";
    uint64_t cur = host.current_cursor ? host.current_cursor() : 0;
    std::shared_ptr<const Bytes> frame;
    for (auto &[fd, c] : clients) {
      if (!c.upgraded || c.drop || c.closing)
        continue;
      if (!has_scopes(c.caller, Scope::FleetRead))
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

  void on_terminal_removed(SessionId sid) {
    for (auto &[fd, c] : clients) {
      c.attached.erase(sid);
      c.pending_frames.erase(sid);
    }
  }

  void tick(uint64_t /*now_ms*/) {
    for (auto &[fd, c] : clients) {
      if (!c.pending_frames.empty() && !c.drop && !c.closing)
        flush_client_frames(c);
    }
    cleanup_dropped();
  }

  int next_timeout_ms(uint64_t now_ms) const {
    int best = -1;
    for (const auto &[fd, c] : clients) {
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
    return best;
  }
};

WsV2Server::WsV2Server(int epoll_fd, std::string socket_path, WsV2Host host)
    : impl(std::make_unique<Impl>(epoll_fd, std::move(socket_path),
                                  std::move(host))) {}

WsV2Server::~WsV2Server() = default;

const std::string &WsV2Server::socket_path() const { return impl->sock_path; }

bool WsV2Server::owns_fd(int fd) const {
  return (impl->listener.fd >= 0 && fd == impl->listener.fd) ||
         impl->clients.contains(fd);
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

void WsV2Server::on_terminal_removed(SessionId sid) {
  impl->on_terminal_removed(sid);
}

void WsV2Server::on_transcript_update(const TranscriptUpdate &upd) {
  impl->on_transcript_update(upd);
}

} // namespace side2
