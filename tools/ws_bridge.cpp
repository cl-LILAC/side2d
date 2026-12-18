// `side2ctl ws-serve` — Phone Protocol v1 bridge. See docs/PHONE_PROTOCOL.md.
#include "tools/ws_bridge.hpp"
#include "daemon/config_store.hpp"
#include "daemon/crypto.hpp"
#include "daemon/ops.hpp"
#include "shared/fleet_config.hpp"
#include "shared/io.hpp"
#include "shared/workspace_util.hpp"
#include <algorithm>
#include <arpa/inet.h>
#include <cerrno>
#include <chrono>
#include <csignal>
#include <cstring>
#include <fcntl.h>
#include <filesystem>
#include <fstream>
#include <functional>
#include <ghostty/vt.h>
#include <iostream>
#include <limits.h>
#include <map>
#include <memory>
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <nlohmann/json.hpp>
#include <optional>
#include <set>
#include <sys/epoll.h>
#include <sys/random.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <unistd.h>
#include <vector>

namespace side2::phone {
using json = nlohmann::json;

// ---------------------------------------------------------------------------
// SHA-1 / Base64 (only for Sec-WebSocket-Accept)
// ---------------------------------------------------------------------------
std::string sha1(std::string_view data) {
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
  for (uint32_t v : h)
    for (int i = 3; i >= 0; --i)
      out.push_back(char((v >> (i * 8)) & 0xff));
  return out;
}

std::string base64(std::string_view data) {
  static const char *tbl =
      "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
  std::string out;
  size_t i = 0;
  for (; i + 2 < data.size(); i += 3) {
    uint32_t v = uint32_t(uint8_t(data[i])) << 16 |
                 uint32_t(uint8_t(data[i + 1])) << 8 | uint8_t(data[i + 2]);
    out += tbl[(v >> 18) & 63];
    out += tbl[(v >> 12) & 63];
    out += tbl[(v >> 6) & 63];
    out += tbl[v & 63];
  }
  if (i < data.size()) {
    uint32_t v = uint32_t(uint8_t(data[i])) << 16;
    if (i + 1 < data.size())
      v |= uint32_t(uint8_t(data[i + 1])) << 8;
    out += tbl[(v >> 18) & 63];
    out += tbl[(v >> 12) & 63];
    out += i + 1 < data.size() ? tbl[(v >> 6) & 63] : '=';
    out += '=';
  }
  return out;
}

std::string websocket_accept(std::string_view client_key) {
  return base64(
      sha1(std::string(client_key) + "258EAFA5-E914-47DA-95CA-C5AB0DC85B11"));
}

bool constant_time_equal(std::string_view a, std::string_view b) {
  // Length is not secret (tokens have a fixed format); content is.
  unsigned diff = unsigned(a.size() ^ b.size());
  for (size_t i = 0; i < a.size(); ++i)
    diff |= unsigned(uint8_t(a[i]) ^ uint8_t(i < b.size() ? b[i] : 0));
  return diff == 0;
}

size_t utf8_complete_prefix(std::string_view s) {
  size_t n = s.size();
  for (size_t back = 1; back <= 3 && back <= n; ++back) {
    uint8_t c = uint8_t(s[n - back]);
    if ((c & 0xC0) == 0x80)
      continue; // continuation byte: keep looking for the lead
    size_t need = (c & 0xE0) == 0xC0   ? 2
                  : (c & 0xF0) == 0xE0 ? 3
                  : (c & 0xF8) == 0xF0 ? 4
                                       : 1;
    return back < need ? n - back : n;
  }
  return n;
}

std::string default_token_path() {
  if (const char *ov = getenv("SIDE2_PHONE_TOKEN_FILE"); ov && *ov)
    return ov;
  const char *xdg = getenv("XDG_CONFIG_HOME");
  std::string base = xdg && *xdg ? std::string(xdg)
                                 : std::string(getenv("HOME") ? getenv("HOME")
                                                              : ".") +
                                       "/.config";
  return base + "/side2/phone_token";
}

uint64_t token_clock_ms() {
  return std::chrono::duration_cast<std::chrono::milliseconds>(
             std::chrono::system_clock::now().time_since_epoch()).count();
}

// The bridge can only act with the complete legacy grant. Keep a digest
// per live client and re-check it whenever the daemon replaces the store.
// Raw request headers and token values need not survive the upgrade.
struct V1Grant {
  std::string hash;
  bool standalone_eligible{};
  bool stored{};
  uint64_t expires_at_ms{};
};

std::optional<std::string> read_private_file(const std::string &path, size_t max) {
  Fd fd(open(path.c_str(), O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC));
  if (fd.fd < 0 && errno == ENOENT)
    return {};
  struct stat st {};
  if (fd.fd < 0 || fstat(fd.fd, &st) != 0 || !S_ISREG(st.st_mode) ||
      st.st_uid != geteuid() || (st.st_mode & 0077) || st.st_size < 0 ||
      uint64_t(st.st_size) > max)
    throw std::runtime_error("expected a private user-owned token file: " + path);
  std::string text;
  char buf[4096];
  for (;;) {
    auto n = read(fd.fd, buf, sizeof(buf));
    if (n < 0 && errno == EINTR)
      continue;
    if (n < 0 || text.size() + size_t(n) > max)
      throw std::runtime_error("failed to read token file: " + path);
    if (!n)
      return text;
    text.append(buf, size_t(n));
  }
}

bool verify_v1_grant(V1Grant &grant, const json &store,
                     const std::string &standalone_hash, bool explicit_token) {
  try {
    const auto &records = store.at("tokens");
    if (!records.is_array())
      return false;
    bool imported = store.value("legacy_phone_imported", false);
    for (const auto &item : records) {
      if (!item.is_object())
        return false;
      if (item.at("token_id").get<std::string>() == "legacy-phone")
        imported = true;
      if (!constant_time_equal(item.at("sha256_hash").get_ref<const std::string &>(),
                               grant.hash))
        continue;
      grant.stored = true;
      grant.expires_at_ms = item.value("expires_at_ms", uint64_t{});
      constexpr auto legacy = side2::Scope::V1LegacyAllowlist;
      auto unrestricted = [&](const char *key) {
        return !item.contains(key) || (item[key].is_array() && item[key].empty());
      };
      return item.value("v1_only", false) &&
             (item.value("scopes", uint64_t{}) & legacy) == legacy &&
             unrestricted("allowed_hosts") && unrestricted("allowed_space_ids") &&
             unrestricted("allowed_session_ids") &&
             item.value("revoked_at_ms", uint64_t{}) == 0 &&
             (!grant.expires_at_ms || token_clock_ms() < grant.expires_at_ms);
    }
    // A previously managed credential cannot become an independent one.
    return !grant.stored && grant.standalone_eligible &&
           (!imported || explicit_token) &&
           constant_time_equal(standalone_hash, grant.hash);
  } catch (const json::exception &) {
    return false;
  }
}

namespace {

std::string trim(std::string s, const char *whitespace = " \t\r\n") {
  auto b = s.find_first_not_of(whitespace);
  auto e = s.find_last_not_of(whitespace);
  return b == s.npos ? std::string{} : s.substr(b, e - b + 1);
}

std::string lower(std::string s) {
  for (auto &ch : s)
    ch = char(std::tolower(uint8_t(ch)));
  return s;
}

std::string hex(const uint8_t *p, size_t n) {
  static const char *d = "0123456789abcdef";
  std::string out;
  for (size_t i = 0; i < n; ++i) {
    out += d[p[i] >> 4];
    out += d[p[i] & 15];
  }
  return out;
}

// Reads (or creates, 0600) the bearer token file.
std::string load_token(const std::string &path) {
  if (auto data = read_private_file(path, 512)) {
    auto tok = trim(*data);
    if (tok.size() < 16)
      throw std::runtime_error("token in " + path +
                               " is too short (need >= 16 chars)");
    return tok;
  }
  if (auto dir = std::filesystem::path(path).parent_path(); !dir.empty())
    std::filesystem::create_directories(dir);
  uint8_t raw[32];
  size_t got = 0;
  while (got < sizeof raw) {
    auto n = getrandom(raw + got, sizeof raw - got, 0);
    if (n < 0 && errno == EINTR)
      continue;
    sys_check(n > 0, "getrandom");
    got += size_t(n);
  }
  auto tok = hex(raw, sizeof raw);
  int fd = open(path.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC,
                0600);
  sys_check(fd >= 0, "create token file");
  auto line = tok + "\n";
  bool ok = write(fd, line.data(), line.size()) == ssize_t(line.size());
  close(fd);
  if (!ok)
    throw std::runtime_error("failed writing token file: " + path);
  std::cerr << "side2 phone bridge: generated a new token in " << path << '\n';
  return tok;
}

std::string url_decode(std::string_view s) {
  std::string out;
  for (size_t i = 0; i < s.size(); ++i) {
    if (s[i] == '%' && i + 2 < s.size() && std::isxdigit(uint8_t(s[i + 1])) &&
        std::isxdigit(uint8_t(s[i + 2]))) {
      out.push_back(char(std::stoi(std::string(s.substr(i + 1, 2)), nullptr, 16)));
      i += 2;
    } else if (s[i] == '+') {
      out.push_back(' ');
    } else {
      out.push_back(s[i]);
    }
  }
  return out;
}

std::string query_param(std::string_view target, std::string_view key) {
  auto q = target.find('?');
  if (q == target.npos)
    return {};
  auto query = target.substr(q + 1);
  while (!query.empty()) {
    auto amp = query.find('&');
    auto pair = query.substr(0, amp);
    auto eq = pair.find('=');
    if (pair.substr(0, eq) == key)
      return eq == pair.npos ? std::string{} : url_decode(pair.substr(eq + 1));
    if (amp == query.npos)
      break;
    query.remove_prefix(amp + 1);
  }
  return {};
}

void set_nonblock(int fd) {
  int flags = fcntl(fd, F_GETFL, 0);
  if (flags >= 0)
    fcntl(fd, F_SETFL, flags | O_NONBLOCK);
}

// ---------------------------------------------------------------------------
// side2d -> JSON
// ---------------------------------------------------------------------------
const char *error_name(ErrorCode c) {
  switch (c) {
  case ErrorCode::Invalid:
    return "invalid";
  case ErrorCode::Version:
    return "version";
  case ErrorCode::Missing:
    return "missing";
  case ErrorCode::RevisionConflict:
    return "revision_conflict";
  case ErrorCode::Limit:
    return "limit";
  case ErrorCode::Io:
    return "io";
  }
  return "invalid";
}

const char *agent_state_name(AgentState s) {
  switch (s) {
  case AgentState::Idle:
    return "idle";
  case AgentState::Working:
    return "working";
  case AgentState::Blocked:
    return "blocked";
  case AgentState::Exited:
    return "exited";
  default:
    return "unknown";
  }
}

void append_utf8(std::string &out, uint32_t cp) {
  if (cp < 0x80) {
    out.push_back(char(cp));
  } else if (cp < 0x800) {
    out.push_back(char(0xC0 | (cp >> 6)));
    out.push_back(char(0x80 | (cp & 0x3F)));
  } else if (cp < 0x10000) {
    out.push_back(char(0xE0 | (cp >> 12)));
    out.push_back(char(0x80 | ((cp >> 6) & 0x3F)));
    out.push_back(char(0x80 | (cp & 0x3F)));
  } else if (cp <= 0x10FFFF) {
    out.push_back(char(0xF0 | (cp >> 18)));
    out.push_back(char(0x80 | ((cp >> 12) & 0x3F)));
    out.push_back(char(0x80 | ((cp >> 6) & 0x3F)));
    out.push_back(char(0x80 | (cp & 0x3F)));
  }
}

json color_json(const Color &c) {
  if (c.tag == ColorTag::Palette)
    return c.index;
  if (c.tag == ColorTag::RGB) {
    char buf[8];
    snprintf(buf, sizeof buf, "#%02x%02x%02x", c.r, c.g, c.b);
    return buf;
  }
  return nullptr;
}

bool same_style(const Cell &a, const Cell &b) {
  return a.fg.tag == b.fg.tag && a.fg.index == b.fg.index && a.fg.r == b.fg.r &&
         a.fg.g == b.fg.g && a.fg.b == b.fg.b && a.bg.tag == b.bg.tag &&
         a.bg.index == b.bg.index && a.bg.r == b.bg.r && a.bg.g == b.bg.g &&
         a.bg.b == b.bg.b && a.attrs == b.attrs && a.underline == b.underline;
}

// One screen row as plain text plus styled runs whose "t" fields concatenate
// to the untrimmed row text. Wide-character spacer cells are skipped.
json row_json(const Row &row) {
  json runs = json::array();
  std::string text, cur;
  const Cell *style = nullptr;
  auto flush = [&] {
    if (!style || cur.empty())
      return;
    json r{{"t", cur}};
    if (auto fg = color_json(style->fg); !fg.is_null())
      r["fg"] = fg;
    if (auto bg = color_json(style->bg); !bg.is_null())
      r["bg"] = bg;
    if (style->attrs)
      r["a"] = style->attrs;
    if (style->underline)
      r["u"] = style->underline;
    runs.push_back(std::move(r));
    cur.clear();
  };
  for (const auto &c : row.cells) {
    if (c.wide >= 2)
      continue;
    if (style && !same_style(*style, c))
      flush();
    style = &c;
    std::string g;
    for (uint32_t cp : c.grapheme)
      append_utf8(g, cp);
    if (g.empty())
      g = " ";
    cur += g;
    text += g;
  }
  flush();
  // Trailing blanks with no background or attributes carry no information
  // (inverse or underlined spaces are visible, so those runs are kept).
  while (!runs.empty() && !runs.back().contains("bg") &&
         !runs.back().contains("a") && !runs.back().contains("u")) {
    auto t = runs.back()["t"].get<std::string>();
    auto e = t.find_last_not_of(' ');
    if (e == t.npos) {
      runs.erase(runs.size() - 1);
      continue;
    }
    if (e + 1 < t.size())
      runs.back()["t"] = t.substr(0, e + 1);
    break;
  }
  while (!text.empty() && text.back() == ' ')
    text.pop_back();
  return {{"y", row.y}, {"text", text}, {"runs", runs}};
}

json scrollback_json(const ScrollbackRows &sr, uint32_t start_row,
                     const std::string &host = {}) {
  json lines = json::array();
  for (const auto &r : sr.rows)
    lines.push_back(row_json(r));
  json out{{"session_id", sr.session_id.value},
           {"total", sr.total},
           {"start_row", start_row},
           {"lines", std::move(lines)}};
  if (!host.empty())
    out["host"] = host;
  return out;
}

json frame_json(const TerminalFrame &f) {
  json lines = json::array();
  for (const auto &r : f.changed)
    lines.push_back(row_json(r));
  return {{"type", f.is_full_snapshot ? "terminal.snapshot" : "terminal.diff"},
          {"session_id", f.session_id.value},
          {"generation", f.generation.value},
          {"cols", f.cols},
          {"rows", f.rows},
          {"active_screen", f.active_screen},
          {"cursor",
           {{"x", f.cursor.x},
            {"y", f.cursor.y},
            {"visible", f.cursor.visible},
            {"style", f.cursor.style}}},
          {"lines", std::move(lines)}};
}

TerminalFrame extract_terminal_frame(const Message &m) {
  if (auto *cf = std::get_if<CompactTerminalFrame>(&m))
    return unpack_frame(*cf);
  return std::get<TerminalFrame>(m);
}

json transcript_update_json(const TranscriptUpdate &u,
                            const std::string &host = {}) {
  json out{{"path", u.path},
           {"data", u.data},
           {"next_offset", u.next_offset},
           {"file_size", u.file_size},
           {"truncated", u.truncated}};
  if (!host.empty())
    out["host"] = host;
  return out;
}

json agent_json(const AgentStatusUpdate &a) {
  return {{"state", agent_state_name(a.state)},
          {"harness", a.harness},
          {"detail", a.detail},
          {"source", a.source},
          {"external_session_id", a.external_session_id},
          {"seq", a.seq}};
}

json prompt_json(const PromptOpened &p) {
  return {{"prompt_id", p.prompt_id},     {"prompt_epoch", p.prompt_epoch},
          {"session_id", p.session_id.value}, {"question", p.question},
          {"options", p.options},         {"daemon_id", p.daemon_id.value}};
}

json labels_json(const std::vector<Label> &labels) {
  json out = json::object();
  for (const auto &l : labels)
    out[l.key] = l.value;
  return out;
}

json space_json(const SpaceState &s) {
  json order = json::array();
  for (auto t : s.tab_order)
    order.push_back(t.value);
  return {{"space_id", s.space_id.value}, {"name", s.name}, {"cwd", s.cwd},
          {"active_tab_id", s.active_tab_id.value}, {"tab_order", std::move(order)},
          {"labels", labels_json(s.labels)}};
}

json tab_json(const TabState &t) {
  TabState flat = t;
  flatten_tab_nodes(flat);
  json panes = json::array();
  uint32_t active_idx =
      flat.nodes.empty()
          ? 0
          : std::min<uint32_t>(flat.active_leaf, uint32_t(flat.nodes.size() - 1));
  std::optional<uint64_t> active_sid;
  for (uint32_t i = 0; i < flat.nodes.size(); ++i) {
    const auto &n = flat.nodes[i];
    if (i == active_idx && n.kind == PaneKind::Terminal && n.session_id.value)
      active_sid = n.session_id.value;
    json p{{"kind", n.kind == PaneKind::Editor   ? "editor"
                    : n.kind == PaneKind::Custom ? "custom"
                                                 : "terminal"}};
    if (n.session_id.value)
      p["session_id"] = n.session_id.value;
    if (n.buffer_id.value)
      p["buffer_id"] = n.buffer_id.value;
    if (!n.pane_name.empty())
      p["pane_name"] = n.pane_name;
    if (!n.keep.harness.empty())
      p["harness"] = n.keep.harness;
    if (!n.keep.cwd.empty())
      p["cwd"] = n.keep.cwd;
    panes.push_back(std::move(p));
  }
  return {{"tab_id", flat.tab_id.value},
          {"space_id", flat.space_id.value},
          {"title", flat.title},
          {"pinned", flat.pinned},
          {"active_leaf", active_idx},
          {"active_shell_index", active_idx},
          {"active_session_id",
           active_sid ? json(*active_sid) : json(nullptr)},
          {"shells", panes},
          {"panes", std::move(panes)},
          {"labels", labels_json(flat.labels)}};
}

json workspace_json(const WorkspaceState &ws) {
  json spaces = json::array(), tabs = json::array();
  for (const auto &s : ws.spaces)
    spaces.push_back(space_json(s));
  for (const auto &t : ws.tabs)
    tabs.push_back(tab_json(t));
  return {{"workspace_rev", ws.workspace_rev},
          {"active_space_id", ws.active_space_id.value},
          {"spaces", std::move(spaces)},
          {"tabs", std::move(tabs)}};
}

// ---------------------------------------------------------------------------
// terminal.key names -> Ghostty key codes (encoded by side2d's key encoder,
// so cursor-key and keypad modes are honored like on the desktop)
// ---------------------------------------------------------------------------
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
  auto l = lower(name);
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
      std::all_of(l.begin() + 1, l.end(), [](char c) { return std::isdigit(uint8_t(c)); })) {
    int n = std::stoi(l.substr(1));
    if (n >= 1 && n <= 12) {
      k.key = GHOSTTY_KEY_F1 + uint32_t(n - 1);
      k.ok = true;
    }
    return k;
  }
  if (name.size() == 1) {
    char c = name[0];
    if (std::isalpha(uint8_t(c))) {
      char lc = char(std::tolower(uint8_t(c)));
      k.key = GHOSTTY_KEY_A + uint32_t(lc - 'a');
      k.utf8 = std::string(1, (shift || std::isupper(uint8_t(c)))
                                  ? char(std::toupper(uint8_t(lc)))
                                  : lc);
    } else if (c == '0') {
      k.key = GHOSTTY_KEY_DIGIT_0;
      k.utf8 = "0";
    } else if (c >= '1' && c <= '9') {
      k.key = GHOSTTY_KEY_DIGIT_1 + uint32_t(c - '1');
      k.utf8 = std::string(1, c);
    } else if (uint8_t(c) >= 0x20 && uint8_t(c) < 0x7f) {
      k.key = 0; // no physical key: the encoder emits the text
      k.utf8 = std::string(1, c);
    } else {
      return k;
    }
    k.ok = true;
    return k;
  }
  // A single non-ASCII character (e.g. "é") is sent as text.
  if (!name.empty() && name.size() <= 4 && valid_utf8(name) &&
      utf8_complete_prefix(name) == name.size() && uint8_t(name[0]) >= 0xC0) {
    k.key = 0;
    k.utf8 = name;
    k.ok = true;
  }
  return k;
}

uint16_t parse_mods(const json &m) {
  uint16_t out = 0;
  auto one = [&](std::string s) {
    s = lower(trim(s));
    if (s == "shift")
      out |= GHOSTTY_MODS_SHIFT;
    else if (s == "ctrl" || s == "control")
      out |= GHOSTTY_MODS_CTRL;
    else if (s == "alt" || s == "meta" || s == "option")
      out |= GHOSTTY_MODS_ALT;
    else if (s == "super" || s == "cmd")
      out |= GHOSTTY_MODS_SUPER;
    else if (!s.empty())
      throw std::invalid_argument("unknown modifier: " + s);
  };
  if (m.is_array()) {
    for (const auto &x : m)
      if (x.is_string())
        one(x.get<std::string>());
  } else if (m.is_string()) {
    std::string s = m.get<std::string>();
    size_t start = 0;
    while (start <= s.size()) {
      auto plus = s.find('+', start);
      one(s.substr(start, plus == s.npos ? s.npos : plus - start));
      if (plus == s.npos)
        break;
      start = plus + 1;
    }
  } else if (m.is_number_unsigned()) {
    out = uint16_t(m.get<uint32_t>());
  }
  return out;
}

// ---------------------------------------------------------------------------
// Server
// ---------------------------------------------------------------------------
constexpr size_t max_http_header = 16 * 1024;
constexpr size_t max_message = 1024 * 1024;   // client -> bridge JSON
constexpr size_t pause_daemon_at = 4u << 20;  // stop reading side2d above this
constexpr size_t drop_client_at = 64u << 20;  // hard ceiling per phone
constexpr size_t max_clients = 32;
constexpr uint32_t max_tail_bytes = 1024 * 1024;
constexpr uint32_t max_watch_bytes = 2 * 1024 * 1024;
constexpr uint64_t phone_wire_caps =
    WireCapCompactFrames | WireCapEventReplay | WireCapTranscriptPush |
    WireCapHeartbeat | WireCapImageFetch | WireCapTerminalRename |
    WireCapTabUpdateIfRevision | WireCapWorkspaceEdits;

volatile sig_atomic_t g_stop = 0;
void on_signal(int) { g_stop = 1; }

struct PeerSpec {
  std::string name;
  std::string socket_path;
  std::vector<std::string> ssh_targets;
  std::string color;
};

struct Options {
  std::string listen = "127.0.0.1:8782";
  std::string token, token_file, socket, state_dir;
  bool print_token{};
  bool allow_query_token{}, allow_cleartext{};
  std::string tls_cert, tls_key;
  bool fleet{};
  std::vector<PeerSpec> cli_peers;
};

uint64_t now_ms() {
  using namespace std::chrono;
  return uint64_t(duration_cast<milliseconds>(steady_clock::now().time_since_epoch()).count());
}

std::string short_host_key(std::string_view raw) {
  std::string h = lower(trim(std::string(raw)));
  if (auto at = h.find('@'); at != h.npos)
    h = h.substr(at + 1);
  if (auto colon = h.find(':'); colon != h.npos)
    h = h.substr(0, colon);
  bool is_ip = !h.empty() && std::all_of(h.begin(), h.end(), [](char c) {
    return std::isdigit(uint8_t(c)) || c == '.';
  });
  if (!is_ip) {
    if (auto dot = h.find('.'); dot != h.npos)
      h = h.substr(0, dot);
  }
  return h;
}

std::string ssh_host_part(std::string_view target) {
  std::string h = lower(trim(std::string(target)));
  if (auto at = h.find('@'); at != h.npos)
    h = h.substr(at + 1);
  if (auto colon = h.find(':'); colon != h.npos)
    h = h.substr(0, colon);
  return h;
}

std::string ssh_user_part(std::string_view target) {
  std::string s = trim(std::string(target));
  if (auto at = s.find('@'); at != s.npos)
    return s.substr(0, at);
  return {};
}

bool is_rfc1918_ip(const std::string &h) {
  if (h.rfind("192.168.", 0) == 0 || h.rfind("10.", 0) == 0)
    return true;
  if (h.rfind("172.", 0) == 0) {
    auto dot2 = h.find('.', 4);
    if (dot2 != h.npos) {
      int second = std::atoi(h.substr(4, dot2 - 4).c_str());
      return second >= 16 && second <= 31;
    }
  }
  return false;
}

std::string classify_peer_transport(const std::string &target) {
  std::string h = ssh_host_part(target);
  if (h.empty())
    return "custom";
  if (h.rfind("100.", 0) == 0) {
    auto dot2 = h.find('.', 4);
    if (dot2 != h.npos) {
      int second = std::atoi(h.substr(4, dot2 - 4).c_str());
      if (second >= 64 && second <= 127)
        return "tailscale";
    }
  }
  if (h.size() > 7 && h.compare(h.size() - 7, 7, ".ts.net") == 0)
    return "tailscale";
  if (is_rfc1918_ip(h) || (h.size() > 4 && h.compare(h.size() - 4, 4, ".lan") == 0))
    return "lan";
  if (h.find('.') == h.npos)
    return "tailscale";
  return "custom";
}

struct HostConfigEntry {
  std::string id, label, hostname, ssh, tailscale, color;
  std::vector<std::string> ssh_fallbacks;
  bool auto_connect{true};
  bool disabled{};
  bool no_tailscale_fallback{};
};

void read_hosts_config_file(const std::filesystem::path &path,
                            std::map<std::string, HostConfigEntry> &out,
                            std::vector<std::string> &order) {
  for (const auto &raw : side2::read_fleet_config_file(path)) {
    HostConfigEntry e;
    e.id = raw.id;
    e.label = raw.label;
    e.hostname = !raw.hostname.empty() ? raw.hostname : raw.expected_hostname;
    e.ssh = raw.ssh;
    e.tailscale = raw.tailscale;
    e.color = raw.color;
    e.ssh_fallbacks = raw.ssh_fallbacks;
    e.auto_connect = raw.auto_connect;
    e.disabled = raw.disabled;
    e.no_tailscale_fallback = raw.no_tailscale_fallback;
    std::string key = !e.id.empty()
                          ? e.id
                          : (!e.label.empty() ? e.label : ssh_host_part(e.ssh));
    if (key.empty())
      continue;
    if (!out.contains(key))
      order.push_back(key);
    auto &dst = out[key];
    if (!e.id.empty()) dst.id = e.id;
    if (!e.label.empty()) dst.label = e.label;
    if (!e.hostname.empty()) dst.hostname = e.hostname;
    if (!e.ssh.empty()) dst.ssh = e.ssh;
    if (!e.tailscale.empty()) dst.tailscale = e.tailscale;
    if (!e.color.empty()) dst.color = e.color;
    if (!e.ssh_fallbacks.empty()) dst.ssh_fallbacks = e.ssh_fallbacks;
    dst.auto_connect = e.auto_connect;
    dst.disabled = e.disabled;
    dst.no_tailscale_fallback = e.no_tailscale_fallback;
  }
}

std::filesystem::path side2_config_dir() {
  if (const char *xdg = getenv("XDG_CONFIG_HOME"); xdg && *xdg)
    return std::filesystem::path(xdg) / "side2";
  if (const char *home = getenv("HOME"); home && *home)
    return std::filesystem::path(home) / ".config/side2";
  return "/tmp";
}

std::vector<PeerSpec> load_fleet_specs(const std::string &self_host,
                                       const std::string &local_socket,
                                       bool load_config_files,
                                       const std::vector<PeerSpec> &cli_peers) {
  std::vector<PeerSpec> specs;
  PeerSpec local;
  local.name = self_host.empty() ? "local" : self_host;
  local.socket_path = local_socket;
  specs.push_back(local);

  if (load_config_files) {
    std::map<std::string, HostConfigEntry> entries;
    std::vector<std::string> order;
    auto cfg = side2_config_dir();
    if (const char *ff = getenv("SIDE2_FLEET_FILE"); ff && *ff)
      read_hosts_config_file(ff, entries, order);
    else
      read_hosts_config_file(cfg / "fleet.lua", entries, order);
    read_hosts_config_file(cfg / "hosts.lua", entries, order);

    std::string me = short_host_key(self_host);
    for (const auto &k : order) {
      const auto &e = entries[k];
      if (e.disabled)
        continue;
      bool is_self = !me.empty() &&
                     (short_host_key(e.id) == me || short_host_key(e.label) == me ||
                      short_host_key(e.hostname) == me || short_host_key(e.ssh) == me);
      if (is_self) {
        if (!e.label.empty())
          specs[0].name = e.label;
        if (!e.color.empty())
          specs[0].color = e.color;
        continue;
      }
      if (!e.auto_connect || e.ssh.empty())
        continue;
      PeerSpec p;
      p.name = !e.label.empty() ? e.label : (!e.id.empty() ? e.id : ssh_host_part(e.ssh));
      p.color = e.color;
      auto push_unique = [&](const std::string &t) {
        if (t.empty())
          return;
        if (std::find(p.ssh_targets.begin(), p.ssh_targets.end(), t) == p.ssh_targets.end())
          p.ssh_targets.push_back(t);
      };
      push_unique(e.ssh);
      for (const auto &fb : e.ssh_fallbacks)
        push_unique(fb);
      if (!e.tailscale.empty()) {
        if (e.tailscale.find('@') != std::string::npos)
          push_unique(e.tailscale);
        else {
          auto u = ssh_user_part(e.ssh);
          push_unique(u.empty() ? e.tailscale : (u + "@" + e.tailscale));
        }
      }
      if (!e.no_tailscale_fallback && is_rfc1918_ip(ssh_host_part(e.ssh))) {
        std::string cand = !e.hostname.empty() ? e.hostname : (!e.label.empty() ? e.label : e.id);
        if (!cand.empty() && !is_rfc1918_ip(cand)) {
          auto u = ssh_user_part(e.ssh);
          push_unique(u.empty() ? cand : (u + "@" + cand));
        }
      }
      if (!p.ssh_targets.empty())
        specs.push_back(std::move(p));
    }
  }

  for (const auto &cp : cli_peers) {
    bool replaced = false;
    for (size_t i = 1; i < specs.size(); ++i) {
      if (specs[i].name == cp.name) {
        specs[i] = cp;
        replaced = true;
        break;
      }
    }
    if (!replaced)
      specs.push_back(cp);
  }
  return specs;
}

std::pair<Fd, pid_t> spawn_ssh_connect(const std::string &target) {
  std::vector<std::string> argv = {
      "ssh", "-o", "BatchMode=yes", "-o", "ConnectTimeout=4",
      "-o", "ServerAliveInterval=10", "-o", "ServerAliveCountMax=3",
      "--", target,
      "sh -lc 'if command -v side2d >/dev/null 2>&1; then exec side2d connect; "
      "else exec side2ctl connect; fi'"};
  int sv[2]{-1, -1};
  if (socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, sv) != 0)
    throw std::runtime_error("socketpair failed");
  pid_t pid = fork();
  if (pid < 0) {
    close(sv[0]);
    close(sv[1]);
    throw std::runtime_error("fork failed");
  }
  if (pid == 0) {
    close(sv[0]);
    dup2(sv[1], STDIN_FILENO);
    dup2(sv[1], STDOUT_FILENO);
    close(sv[1]);
    int devnull = open("/dev/null", O_WRONLY);
    if (devnull >= 0) {
      dup2(devnull, STDERR_FILENO);
      close(devnull);
    }
    std::vector<char *> cargv;
    cargv.reserve(argv.size() + 1);
    for (auto &a : argv)
      cargv.push_back(a.data());
    cargv.push_back(nullptr);
    execvp(cargv[0], cargv.data());
    _exit(127);
  }
  close(sv[1]);
  set_nonblock(sv[0]);
  return {Fd(sv[0]), pid};
}

struct Job {
  std::string request; // JSON request type, "" for internal jobs
  json id;             // echoed; null when the client sent none
  size_t remaining{};
  std::vector<Message> parts;
  std::vector<bool> failed;
  std::string err_code, err_msg;
  SessionId attaching{}; // explicit terminal.attach still awaiting its reply
  bool soft{}; // failed parts are tolerated (older daemons)
  std::function<void(Job &)> done;
};

struct Upstream {
  PeerSpec spec;
  bool is_local{};
  Fd fd;
  pid_t pid{-1};
  std::string status{"connecting"}; // connecting | connected | offline
  std::string active_target, transport;
  uint64_t next_retry_ms{};
  int backoff_ms{1000};
  size_t target_idx{};
  std::vector<uint8_t> din, dout;
  uint64_t seq{};
  std::map<uint64_t, std::pair<std::shared_ptr<Job>, size_t>> pending;
  bool ready{};
  uint64_t server_capabilities{};
  Welcome hello;
  WorkspaceState workspace;
  std::map<uint64_t, TerminalSummary> terminals;
  std::map<uint64_t, AgentStatusUpdate> agents;
  std::map<uint64_t, PromptOpened> prompts;
  std::map<uint64_t, std::pair<bool, bool>> flags;
  std::map<uint64_t, std::set<uint64_t>> attached_phones; // sid -> set<cid>
  std::map<std::string, std::set<uint64_t>> watched_transcripts; // path -> set<cid>
  ~Upstream() {
    if (pid > 0) {
      kill(pid, SIGTERM);
      waitpid(pid, nullptr, WNOHANG);
    }
  }
};

struct AttachedPolicy {
  std::string policy;
  uint64_t daemon_id{};
};

struct Answer {
  std::string host;
  uint64_t daemon_id{};
  PromptAnswer request;
  std::optional<std::string> option; // text that resolves to this exact index
  bool complete{};
  json result;
  std::string err_code, err_msg;
  std::vector<json> waiting;
};

struct Conn {
  V1Grant grant;
  TlsChannel tls;
  size_t write_retry{};
  uint64_t upgrade_by{}, drain_by{};
  bool expired() const {
    return (!upgraded && now_ms() >= upgrade_by) ||
           (drain_by && now_ms() >= drain_by) ||
           (grant.expires_at_ms && token_clock_ms() >= grant.expires_at_ms);
  }
  uint64_t cid{};
  Fd tcp, daemon;
  std::string peer;
  std::string in, out;
  bool upgraded{}, close_after_flush{}, dead{}, daemon_paused{};
  std::vector<uint8_t> din, dout;
  uint64_t seq{};
  std::map<uint64_t, std::pair<std::shared_ptr<Job>, size_t>> pending;
  std::string msg;
  bool in_msg{};
  uint8_t msg_op{};
  bool welcomed{}, waiting_welcome{};
  uint64_t server_capabilities{};
  uint64_t welcome_deadline_ms{}, drain_deadline_ms{};
  Welcome hello;
  std::map<uint64_t, std::string> policy;                          // single-host session -> sizing policy
  std::map<std::pair<std::string, uint64_t>, AttachedPolicy> fleet_policy;
  std::set<std::string> watched_transcripts;                       // single-host transcript push subscriptions
  std::vector<std::shared_ptr<Answer>> recent_answers;
  std::map<uint64_t, PromptOpened> prompts;                        // open questions
  std::map<uint64_t, std::pair<bool, bool>> flags;                 // session -> attention, unread
  uint64_t answers{};
};

bool is_create_request(std::string_view type) {
  return type == "space.create" || type == "tab.create" ||
         type == "tab.add_shell";
}

// State carried between the daemon replies for one phone creation request.
struct PhoneCreate {
  uint64_t cid{};
  Upstream *upstream{};
  std::string type;
  json id;
  SpaceId space_id;
  TabId tab_id;
  uint16_t cols{80}, rows{24};
  std::string title;
  SplitNode pane;
  json result;
};

class Server {
public:
  Server(Options o, const std::string &token)
      : opt(std::move(o)), standalone_hash(side2::sha256_hex(token)) {
    if (opt.state_dir.empty()) {
      const char *env = getenv("SIDE2_STATE_DIR");
      opt.state_dir = env && *env ? env : side2::default_state();
    }
    store_path = opt.state_dir + "/tokens.json";
    explicit_token = !opt.token.empty();
    opt.token.clear();
  }
  int run();

private:
  Options opt;
  std::string standalone_hash, host_name, store_path;
  bool explicit_token{}, saw_store{};
  json grants;
  struct Revision {
    dev_t dev{};
    ino_t ino{};
    time_t sec{};
    long nsec{};
    int error{};
    bool operator==(const Revision &) const = default;
  };
  std::optional<std::pair<Revision, Revision>> auth_revision;

  static Revision revision(const std::string &path) {
    struct stat st {};
    if (lstat(path.c_str(), &st) != 0)
      return {0, 0, 0, 0, errno};
    return {st.st_dev, st.st_ino, st.st_ctim.tv_sec, st.st_ctim.tv_nsec, 0};
  }

  void refresh_grants() {
    auto current = std::make_pair(revision(store_path),
                                  explicit_token ? Revision{} : revision(opt.token_file));
    if (auth_revision && *auth_revision == current)
      return;
    auth_revision = current;
    try {
      auto raw = read_private_file(store_path, 4 * 1024 * 1024);
      if (raw) {
        saw_store = true;
        grants = json::parse(*raw, nullptr, false);
      } else {
        grants = saw_store ? json(nullptr) : json{{"tokens", json::array()}};
      }
    } catch (const std::exception &) {
      grants = nullptr;
    }
    if (!explicit_token) {
      standalone_hash.clear();
      try {
        auto raw = read_private_file(opt.token_file, 512);
        if (raw && trim(*raw).size() >= 16)
          standalone_hash = side2::sha256_hex(trim(*raw));
      } catch (const std::exception &) {
        // Only a standalone file grant depends on this file after import.
      }
    }
    for (auto &[id, cp] : conns) {
      auto &c = *cp;
      if (!c.upgraded || c.dead || c.tcp.fd < 0 ||
          verify_v1_grant(c.grant, grants, standalone_hash, explicit_token))
        continue;
      // Do not flush previously queued application data after revocation.
      // If a frame has been partially written, close the socket immediately.
      if (c.out.empty()) {
        ws_close(c, 1008, "credential no longer active");
        flush_tcp(c);
      }
      c.dead = true;
    }
  }

  Fd ep, listener;
  MeshTlsContext tls;
  uint64_t next_cid{1};
  std::map<uint64_t, std::unique_ptr<Conn>> conns;
  std::map<int, uint64_t> by_fd;
  std::vector<std::unique_ptr<Upstream>> upstreams;
  std::map<int, Upstream *> upstream_by_fd;
  uint64_t last_config_check_ms{};
  std::filesystem::file_time_type fleet_mtime{}, hosts_mtime{};
  bool fleet_mtime_set{}, hosts_mtime_set{};

  bool is_aggregator() const { return opt.fleet || !opt.cli_peers.empty(); }

  void watch(int fd, uint32_t events, int op) {
    epoll_event ev{};
    ev.events = events;
    ev.data.fd = fd;
    epoll_ctl(ep.fd, op, fd, &ev);
  }
  void rearm(Conn &c) {
    if (c.tcp.fd >= 0) {
      uint32_t ev = EPOLLIN | EPOLLRDHUP;
      if (c.tls.want_write() || (!c.out.empty() &&
          (!c.write_retry || !c.tls.want_read())))
        ev |= EPOLLOUT;
      watch(c.tcp.fd, ev, EPOLL_CTL_MOD);
    }
    if (c.daemon.fd >= 0) {
      uint32_t ev = c.dout.empty() ? 0u : unsigned(EPOLLOUT);
      if (!c.daemon_paused)
        ev |= EPOLLIN;
      watch(c.daemon.fd, ev | EPOLLRDHUP, EPOLL_CTL_MOD);
    }
  }
  void rearm_upstream(Upstream &u) {
    if (u.fd.fd >= 0) {
      uint32_t ev = EPOLLIN | EPOLLRDHUP | (u.dout.empty() ? 0u : unsigned(EPOLLOUT));
      watch(u.fd.fd, ev, EPOLL_CTL_MOD);
    }
  }

  void init_upstreams();
  void reconcile_fleet_configs();
  void connect_upstream(Upstream &u);
  void disconnect_upstream(Upstream &u, bool schedule_retry);
  void flush_upstream(Upstream &u);
  void on_upstream(Upstream &u, uint32_t events);
  void handle_upstream_packet(Upstream &u, Packet p);
  void handle_upstream_push(Upstream &u, Message &m);
  std::shared_ptr<Job> upstream_job(Upstream &u, std::string type, json id,
                                    std::vector<Message> parts,
                                    std::function<void(Job &)> done, bool soft = false);
  void send_upstream_hello(Upstream &u, uint16_t version);
  void fetch_upstream_state(Upstream &u);
  Upstream *find_upstream(const std::string &name);
  json hosts_json() const;
  json upstream_terminals_json(const Upstream &u) const;
  void broadcast_json(const json &j);
  void send_fleet_welcome(Conn &c);
  void handle_fleet_json(Conn &c, const std::string &type, const json &id, const json &j);
  void detach_phone_from_all(Conn &c);

  void bind_listener();
  void accept_all();
  void on_tcp(Conn &c, uint32_t events);
  void on_daemon(Conn &c, uint32_t events);
  void flush_tcp(Conn &c);
  void flush_daemon(Conn &c);
  void handle_http(Conn &c);
  void http_reply(Conn &c, const std::string &status, const std::string &body,
                  const std::string &extra = {});
  void handle_ws(Conn &c);
  void ws_send(Conn &c, uint8_t op, std::string_view payload);
  void ws_close(Conn &c, uint16_t code, std::string_view reason);
  void send_json(Conn &c, const json &j);
  void respond(Conn &c, const std::string &type, const json &id, json result);
  void fail(Conn &c, const std::string &type, const json &id,
            const std::string &code, const std::string &message,
            json result = nullptr);
  std::shared_ptr<Job> job(Conn &c, std::string type, json id,
                           std::vector<Message> parts,
                           std::function<void(Job &)> done, bool soft = false);
  void start_daemon(Conn &c);
  void finish_daemon_startup(Conn &c);
  void send_hello(Conn &c, uint16_t version);
  void handle_json(Conn &c, std::string_view text);
  void create_item(Conn &c, Upstream *u, const std::string &type, const json &id, const json &j);
  void create_rpc(const std::shared_ptr<PhoneCreate> &op, std::vector<Message> parts);
  void answer_question(Conn &c, Upstream *u, const json &id, const json &j,
                       uint64_t pid, uint64_t epoch);
  void send_answer(Conn &c, const json &id, const Answer &a);
  void handle_packet(Conn &c, Packet p);
  void handle_push(Conn &c, Message &m);
  json inbox(Conn &c, Job &j, size_t terminals, size_t agents, size_t prompts,
             size_t workspace);
  void drop(Conn &c) { c.dead = true; }
};

void Server::bind_listener() {
  if (!opt.tls_cert.empty() || !opt.tls_key.empty())
    tls = MeshTlsContext::make_tls_server_files(opt.tls_cert, opt.tls_key);
  else if (auto files = installed_websocket_identity(side2_config_dir().string()))
    tls = MeshTlsContext::make_tls_server_files(files->certificate, files->private_key);
  std::string host = opt.listen, port;
  if (!host.empty() && host[0] == '[') {
    auto close = host.find(']');
    if (close == host.npos)
      throw std::runtime_error("bad --listen address: " + opt.listen);
    port = close + 2 <= host.size() ? host.substr(close + 2) : "";
    host = host.substr(1, close - 1);
  } else if (auto colon = host.rfind(':'); colon != host.npos) {
    port = host.substr(colon + 1);
    host = host.substr(0, colon);
  } else if (!host.empty() &&
             std::all_of(host.begin(), host.end(), [](char c) { return std::isdigit(uint8_t(c)); })) {
    port = host;
    host.clear();
  }
  if (host.empty())
    host = "127.0.0.1";
  if (port.empty())
    port = "8782";
  addrinfo hints{}, *res = nullptr;
  hints.ai_family = AF_UNSPEC;
  hints.ai_socktype = SOCK_STREAM;
  hints.ai_flags = AI_PASSIVE | AI_NUMERICSERV;
  if (int rc = getaddrinfo(host.c_str(), port.c_str(), &hints, &res); rc != 0)
    throw std::runtime_error("cannot resolve --listen " + opt.listen + ": " +
                             gai_strerror(rc));
  std::string last = "no address";
  for (auto *ai = res; ai; ai = ai->ai_next) {
    if (!tls.valid() && !opt.allow_cleartext && !is_loopback_address(ai->ai_addr)) {
      last = "network WebSockets require WSS or explicit --allow-cleartext-ws";
      continue;
    }
    Fd s(socket(ai->ai_family, ai->ai_socktype | SOCK_CLOEXEC | SOCK_NONBLOCK,
                ai->ai_protocol));
    if (s.fd < 0)
      continue;
    int one = 1;
    setsockopt(s.fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof one);
    if (bind(s.fd, ai->ai_addr, ai->ai_addrlen) == 0 && listen(s.fd, 16) == 0) {
      listener = std::move(s);
      break;
    }
    last = strerror(errno);
  }
  freeaddrinfo(res);
  if (listener.fd < 0)
    throw std::runtime_error("cannot listen on " + opt.listen + ": " + last);
  sockaddr_storage ss{};
  socklen_t n = sizeof ss;
  getsockname(listener.fd, reinterpret_cast<sockaddr *>(&ss), &n);
  char addr[INET6_ADDRSTRLEN]{};
  int actual = 0;
  bool loopback = false, tailnet = false;
  if (ss.ss_family == AF_INET) {
    auto *a = reinterpret_cast<sockaddr_in *>(&ss);
    inet_ntop(AF_INET, &a->sin_addr, addr, sizeof addr);
    actual = ntohs(a->sin_port);
    uint32_t ip = ntohl(a->sin_addr.s_addr);
    loopback = (ip >> 24) == 127;
    tailnet = (ip & 0xFFC00000u) == 0x64400000u; // 100.64.0.0/10
  } else {
    auto *a = reinterpret_cast<sockaddr_in6 *>(&ss);
    inet_ntop(AF_INET6, &a->sin6_addr, addr, sizeof addr);
    actual = ntohs(a->sin6_port);
    loopback = IN6_IS_ADDR_LOOPBACK(&a->sin6_addr);
    tailnet = addr[0] == 'f' && addr[1] == 'd' && addr[2] == '7' && addr[3] == 'a';
  }
  std::string shown = ss.ss_family == AF_INET6 ? "[" + std::string(addr) + "]" : addr;
  std::cout << "side2 phone bridge: listening on "
            << (tls.valid() ? "wss://" : "ws://") << shown << ":" << actual
            << "/v1 (daemon " << opt.socket << ")" << std::endl;
  if (!tls.valid() && !loopback && !tailnet)
    std::cerr << "side2 phone bridge: warning: " << shown
              << " is not loopback or Tailscale; traffic is plain ws:// — keep it "
                 "on a trusted network or put TLS in front\n";
}

void Server::accept_all() {
  for (unsigned count = 0; count < 32; ++count) {
    sockaddr_storage ss{};
    socklen_t n = sizeof ss;
    int fd = accept4(listener.fd, reinterpret_cast<sockaddr *>(&ss), &n,
                     SOCK_CLOEXEC | SOCK_NONBLOCK);
    if (fd < 0) {
      if (errno == EINTR)
        continue;
      return; // EAGAIN or transient error
    }
    if (conns.size() >= max_clients) {
      const char busy[] = "HTTP/1.1 503 Service Unavailable\r\nContent-Length: "
                          "0\r\nConnection: close\r\n\r\n";
      if (!tls.valid())
        (void)!send(fd, busy, sizeof busy - 1, MSG_NOSIGNAL);
      close(fd);
      continue;
    }
    int one = 1;
    setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof one);
    auto c = std::make_unique<Conn>();
    c->cid = next_cid++;
    c->tcp = Fd(fd);
    c->upgrade_by = now_ms() + 5000;
    if (tls.valid()) {
      try {
        c->tls = tls.accept(fd);
      } catch (const std::exception &) {
        continue;
      }
    }
    by_fd[fd] = c->cid;
    watch(fd, EPOLLIN | EPOLLRDHUP, EPOLL_CTL_ADD);
    conns.emplace(c->cid, std::move(c));
  }
}

void Server::http_reply(Conn &c, const std::string &status,
                        const std::string &body, const std::string &extra) {
  c.out += "HTTP/1.1 " + status + "\r\n" + extra +
           "Content-Type: text/plain; charset=utf-8\r\nContent-Length: " +
           std::to_string(body.size()) + "\r\nConnection: close\r\n\r\n" + body;
  c.close_after_flush = true;
}

void Server::handle_http(Conn &c) {
  auto end = c.in.find("\r\n\r\n");
  if (end == c.in.npos) {
    if (c.in.size() > max_http_header)
      http_reply(c, "431 Request Header Fields Too Large", "headers too large\n");
    return;
  }
  if (end + 4 > max_http_header) {
    http_reply(c, "431 Request Header Fields Too Large", "headers too large\n");
    return;
  }
  std::string head = c.in.substr(0, end);
  c.in.erase(0, end + 4);
  std::string method, target, version;
  std::map<std::string, std::string> headers;
  size_t pos = 0;
  bool first = true;
  while (pos <= head.size()) {
    auto eol = head.find("\r\n", pos);
    std::string line = head.substr(pos, eol == head.npos ? head.npos : eol - pos);
    if (first) {
      auto a = line.find(' '), b = line.rfind(' ');
      if (a == line.npos || b == a) {
        http_reply(c, "400 Bad Request", "bad request line\n");
        return;
      }
      method = line.substr(0, a);
      target = line.substr(a + 1, b - a - 1);
      version = line.substr(b + 1);
      first = false;
    } else if (auto colon = line.find(':'); colon != line.npos) {
      headers[lower(trim(line.substr(0, colon)))] = trim(line.substr(colon + 1));
    }
    if (eol == head.npos)
      break;
    pos = eol + 2;
  }
  // Auth first: never reveal anything (not even protocol errors) without it.
  std::string presented;
  if (auto it = headers.find("authorization"); it != headers.end()) {
    auto v = it->second;
    if (v.size() > 7 && lower(v.substr(0, 7)) == "bearer ")
      presented = trim(v.substr(7));
  }
  auto query = query_param(target, "token");
  if (opt.allow_query_token && presented.empty() && !headers.contains("authorization"))
    presented = query;
  c.grant.hash = side2::sha256_hex(presented);
  c.grant.standalone_eligible = !presented.starts_with("s2t_");
  if (presented.empty() || (!query.empty() && !opt.allow_query_token) ||
      !verify_v1_grant(c.grant, grants, standalone_hash, explicit_token)) {
    std::cerr << "side2 phone bridge: rejected unauthenticated request\n";
    http_reply(c, "401 Unauthorized", "missing or invalid token\n",
               "WWW-Authenticate: Bearer realm=\"side2\"\r\n");
    return;
  }
  std::cerr << "side2 phone bridge: authenticated via "
            << (headers.contains("authorization") ? "header" : "legacy query") << '\n';
  auto has = [&](const char *k) { return headers.contains(k); };
  if (method != "GET" || !has("upgrade") || lower(headers["upgrade"]) != "websocket" ||
      lower(headers["connection"]).find("upgrade") == std::string::npos ||
      !has("sec-websocket-key")) {
    http_reply(c, "400 Bad Request", "expected a WebSocket upgrade (GET /v1)\n");
    return;
  }
  if (headers["sec-websocket-version"] != "13") {
    http_reply(c, "426 Upgrade Required", "unsupported WebSocket version\n",
               "Sec-WebSocket-Version: 13\r\n");
    return;
  }
  if (!is_aggregator()) {
    try {
      c.daemon = connect_local(opt.socket);
    } catch (const std::exception &e) {
      http_reply(c, "503 Service Unavailable",
                 std::string("side2d is not reachable: ") + e.what() + "\n");
      return;
    }
    set_nonblock(c.daemon.fd);
    by_fd[c.daemon.fd] = c.cid;
    watch(c.daemon.fd, EPOLLIN | EPOLLRDHUP, EPOLL_CTL_ADD);
  }
  std::string extra;
  if (auto it = headers.find("sec-websocket-protocol");
      it != headers.end() && it->second.find("side2.phone.v1") != std::string::npos)
    extra = "Sec-WebSocket-Protocol: side2.phone.v1\r\n";
  c.out += "HTTP/1.1 101 Switching Protocols\r\nUpgrade: websocket\r\n"
           "Connection: Upgrade\r\nSec-WebSocket-Accept: " +
           websocket_accept(headers["sec-websocket-key"]) + "\r\n" + extra +
           "\r\n";
  c.upgraded = true;
  if (is_aggregator()) {
    bool all_ready = !upstreams.empty();
    bool local_ready = false;
    for (const auto &u : upstreams) {
      if (u->is_local && u->ready)
        local_ready = true;
      if (!u->ready && u->status == "connecting")
        all_ready = false;
    }
    if (all_ready || (local_ready && upstreams.size() == 1)) {
      send_fleet_welcome(c);
    } else {
      c.waiting_welcome = true;
      c.welcome_deadline_ms = now_ms() + 1200;
    }
  } else {
    start_daemon(c);
  }
  if (!c.in.empty())
    handle_ws(c);
}

void Server::ws_send(Conn &c, uint8_t op, std::string_view payload) {
  if (c.tcp.fd < 0)
    return;
  std::string h;
  h.push_back(char(0x80 | op));
  if (payload.size() < 126) {
    h.push_back(char(payload.size()));
  } else if (payload.size() <= 0xFFFF) {
    h.push_back(char(126));
    h.push_back(char(payload.size() >> 8));
    h.push_back(char(payload.size() & 0xff));
  } else {
    h.push_back(char(127));
    for (int i = 7; i >= 0; --i)
      h.push_back(char((uint64_t(payload.size()) >> (i * 8)) & 0xff));
  }
  c.out += h;
  c.out.append(payload);
  if (c.out.size() > drop_client_at) {
    std::cerr << "side2 phone bridge: dropping slow client " << c.cid << '\n';
    drop(c);
  }
}

void Server::ws_close(Conn &c, uint16_t code, std::string_view reason) {
  std::string p;
  p.push_back(char(code >> 8));
  p.push_back(char(code & 0xff));
  p.append(reason.substr(0, 120));
  ws_send(c, 0x8, p);
  c.close_after_flush = true;
}

void Server::send_json(Conn &c, const json &j) {
  ws_send(c, 0x1, j.dump(-1, ' ', false, json::error_handler_t::replace));
}

void Server::respond(Conn &c, const std::string &type, const json &id,
                     json result) {
  json r{{"type", "response"}, {"request", type}, {"ok", true},
         {"result", std::move(result)}};
  if (!id.is_null())
    r["id"] = id;
  send_json(c, r);
}

void Server::fail(Conn &c, const std::string &type, const json &id,
                  const std::string &code, const std::string &message,
                  json result) {
  json r{{"type", "response"},
         {"request", type},
         {"ok", false},
         {"error", {{"code", code}, {"message", message}}}};
  if (!result.is_null())
    r["result"] = std::move(result);
  if (!id.is_null())
    r["id"] = id;
  send_json(c, r);
}

std::shared_ptr<Job> Server::job(Conn &c, std::string type, json id,
                                 std::vector<Message> parts,
                                 std::function<void(Job &)> done, bool soft) {
  auto j = std::make_shared<Job>();
  j->request = std::move(type);
  j->id = std::move(id);
  j->remaining = parts.size();
  j->parts.resize(parts.size());
  j->failed.assign(parts.size(), false);
  j->soft = soft;
  j->done = std::move(done);
  for (size_t i = 0; i < parts.size(); ++i) {
    uint64_t rid = ++c.seq;
    auto bytes = encode({{rid}, std::move(parts[i])});
    c.dout.insert(c.dout.end(), bytes.begin(), bytes.end());
    c.pending[rid] = {j, i};
  }
  return j;
}

void Server::send_hello(Conn &c, uint16_t version) {
  job(c, "", nullptr, {Hello{version, "side2-phone"}},
      [this, &c, version](Job &j) {
        if (auto *w = std::get_if<Welcome>(&j.parts[0])) {
          c.hello = std::move(*w);
          if (c.hello.version >= wire_v5_server_revision) {
            job(c, "", nullptr,
                {ClientNegotiate{phone_wire_caps, 50, 512 * 1024, 0}},
                [&c](Job &nj) {
                  if (!nj.failed[0])
                    if (auto *sc = std::get_if<ServerCapabilities>(&nj.parts[0]))
                      c.server_capabilities = sc->capabilities;
                },
                true);
          }
          finish_daemon_startup(c);
          return;
        }
        if (j.err_code == "version") {
          if (version > wire_v5_server_revision) {
            send_hello(c, wire_v5_server_revision);
            return;
          }
          if (version > transcript_server_revision) {
            send_hello(c, transcript_server_revision);
            return;
          }
          if (version > protocol_version) {
            send_hello(c, protocol_version);
            return;
          }
        }
        ws_close(c, 1011, "side2d rejected the handshake: " + j.err_msg);
      });
}

json Server::inbox(Conn &c, Job &j, size_t ti, size_t ai, size_t pi, size_t wi) {
  std::map<uint64_t, AgentStatusUpdate> agents;
  if (auto *a = std::get_if<AgentStatusListing>(&j.parts[ai]))
    for (auto &x : a->items)
      agents[x.session_id.value] = x;
  std::map<uint64_t, json> where;
  if (auto *ws = std::get_if<WorkspaceState>(&j.parts[wi]))
    for (const auto &t : ws->tabs)
      for (const auto &n : t.nodes)
        if (!n.is_split && n.session_id.value && !where.contains(n.session_id.value))
          where[n.session_id.value] = {{"tab_id", t.tab_id.value},
                                       {"space_id", t.space_id.value},
                                       {"title", !n.pane_name.empty() ? n.pane_name : t.title},
                                       {"pane_name", n.pane_name},
                                       {"tab_title", t.title},
                                       {"keep_harness", n.keep.harness}};
  json terminals = json::array();
  if (auto *tl = std::get_if<TerminalListing>(&j.parts[ti]))
    for (const auto &t : tl->terminals) {
      auto sid = t.session_id.value;
      json item{{"session_id", sid},  {"cols", t.cols},
                {"rows", t.rows},     {"alive", t.alive},
                {"exit_status", t.exit_status}, {"generation", t.generation.value}};
      auto f = c.flags.find(sid);
      bool blocked = agents.contains(sid) && agents[sid].state == AgentState::Blocked;
      item["attention"] = blocked || (f != c.flags.end() && f->second.first);
      item["unread"] = f != c.flags.end() && f->second.second;
      if (auto a = agents.find(sid); a != agents.end())
        item["agent"] = agent_json(a->second);
      if (auto w = where.find(sid); w != where.end()) {
        item["tab_id"] = w->second["tab_id"];
        item["space_id"] = w->second["space_id"];
        item["title"] = w->second["title"];
        if (auto pn = w->second.value("pane_name", std::string{}); !pn.empty())
          item["pane_name"] = pn;
        if (auto tt = w->second.value("tab_title", std::string{}); !tt.empty())
          item["tab_title"] = tt;
        if (!item.contains("agent") || item["agent"]["harness"] == "")
          item["harness"] = w->second["keep_harness"];
      }
      if (item.contains("agent") && item["agent"]["harness"] != "")
        item["harness"] = item["agent"]["harness"];
      terminals.push_back(std::move(item));
    }
  json questions = json::array();
  if (auto *pl = std::get_if<PromptListing>(&j.parts[pi])) {
    c.prompts.clear();
    for (const auto &p : pl->prompts) {
      c.prompts[p.prompt_id] = p;
      questions.push_back(prompt_json(p));
    }
  }
  return {{"terminals", std::move(terminals)}, {"questions", std::move(questions)}};
}

void Server::start_daemon(Conn &c) {
  c.server_capabilities = 0;
  send_hello(c, terminal_rename_server_revision);
  rearm(c);
}

void Server::finish_daemon_startup(Conn &c) {
  job(c, "", nullptr,
      {TerminalList{}, AgentStatusList{}, PromptsRead{}, WorkspaceGet{}},
      [this, &c](Job &j) {
        json w = inbox(c, j, 0, 1, 2, 3);
        w["type"] = "welcome";
        w["protocol"] = 1;
        w["server"] = "side2ctl ws-serve";
        w["host"] = host_name;
        w["daemon_id"] = c.hello.daemon_id.value;
        w["daemon_revision"] = c.hello.version;
        w["sizing_policies"] = json::array({"desktop-primary", "follow-active"});
        if (auto *ws = std::get_if<WorkspaceState>(&j.parts[3])) {
          auto wj = workspace_json(*ws);
          w["active_space_id"] = wj["active_space_id"];
          w["spaces"] = wj["spaces"];
          w["tabs"] = wj["tabs"];
        } else {
          w["spaces"] = json::array();
          w["tabs"] = json::array();
        }
        c.welcomed = true;
        send_json(c, w);
      },
      true);
  rearm(c);
}

void Server::handle_ws(Conn &c) {
  while (!c.dead && !c.close_after_flush) {
    if (c.in.size() < 2)
      return;
    auto b0 = uint8_t(c.in[0]), b1 = uint8_t(c.in[1]);
    bool fin = b0 & 0x80;
    uint8_t op = b0 & 0x0f;
    if (b0 & 0x70) {
      ws_close(c, 1002, "reserved bits set");
      return;
    }
    if (!(b1 & 0x80)) {
      ws_close(c, 1002, "client frames must be masked");
      return;
    }
    uint64_t len = b1 & 0x7f;
    size_t hdr = 2;
    if (len == 126) {
      if (c.in.size() < 4)
        return;
      len = uint64_t(uint8_t(c.in[2])) << 8 | uint8_t(c.in[3]);
      hdr = 4;
    } else if (len == 127) {
      if (c.in.size() < 10)
        return;
      len = 0;
      for (int i = 0; i < 8; ++i)
        len = len << 8 | uint8_t(c.in[2 + i]);
      hdr = 10;
    }
    bool control = op & 0x8;
    if ((control && (len > 125 || !fin)) || len > max_message ||
        c.msg.size() + len > max_message) {
      ws_close(c, 1009, "message too large");
      return;
    }
    if (c.in.size() < hdr + 4 + len)
      return;
    const char *mask = c.in.data() + hdr;
    std::string payload = c.in.substr(hdr + 4, size_t(len));
    for (size_t i = 0; i < payload.size(); ++i)
      payload[i] = char(payload[i] ^ mask[i % 4]);
    c.in.erase(0, hdr + 4 + size_t(len));
    switch (op) {
    case 0x0: // continuation
      if (!c.in_msg) {
        ws_close(c, 1002, "unexpected continuation");
        return;
      }
      c.msg += payload;
      break;
    case 0x1:
      if (c.in_msg) {
        ws_close(c, 1002, "interleaved message");
        return;
      }
      c.in_msg = true;
      c.msg_op = op;
      c.msg = std::move(payload);
      break;
    case 0x2:
      ws_close(c, 1003, "binary frames are not supported; send JSON text");
      return;
    case 0x8:
      ws_close(c, 1000, "");
      return;
    case 0x9:
      ws_send(c, 0xA, payload);
      continue;
    case 0xA:
      continue;
    default:
      ws_close(c, 1002, "unknown opcode");
      return;
    }
    if (fin && c.in_msg) {
      c.in_msg = false;
      std::string text = std::move(c.msg);
      c.msg.clear();
      if (!valid_utf8(text)) {
        ws_close(c, 1007, "invalid UTF-8");
        return;
      }
      handle_json(c, text);
    }
  }
}

void Server::create_item(Conn &c, Upstream *u, const std::string &type,
                         const json &id, const json &j) {
  const bool space = (type == "space.create");
  const bool add_shell = (type == "tab.add_shell");
  auto op = std::make_shared<PhoneCreate>();
  op->cid = c.cid;
  op->upstream = u;
  op->type = type;
  op->id = id;
  auto &keep = op->pane.keep;
  keep.cwd = j.value("cwd", std::string{});
  if (keep.cwd.size() > 4096 || keep.cwd.find('\0') != std::string::npos)
    throw std::invalid_argument("invalid cwd (maximum 4096 bytes)");
  if (add_shell) {
    if (!j.contains("tab_id") || !j.at("tab_id").is_number_unsigned() ||
        j.at("tab_id").get<uint64_t>() == 0)
      throw std::invalid_argument("tab_id must be a positive unsigned integer");
    op->tab_id = {j.at("tab_id").get<uint64_t>()};
    auto name = trim(j.value("name", std::string{}), " \t\r\n\v\f");
    if (name.size() > 256 || !valid_utf8(name))
      throw std::invalid_argument("name exceeds 256 bytes or invalid UTF-8");
    op->pane.pane_name = std::move(name);
    if (j.contains("cols") && j["cols"].is_number_unsigned())
      op->cols = uint16_t(std::clamp<uint64_t>(j["cols"].get<uint64_t>(), 1, 1000));
    if (j.contains("rows") && j["rows"].is_number_unsigned())
      op->rows = uint16_t(std::clamp<uint64_t>(j["rows"].get<uint64_t>(), 1, 500));
    std::string cmd = j.value("command", std::string{});
    if (cmd.size() > 8192 || cmd.find('\0') != std::string::npos ||
        !valid_utf8(cmd))
      throw std::invalid_argument("invalid command");
    if (!cmd.empty()) {
      const char *sh = ::access("/bin/bash", X_OK) == 0 ? "/bin/bash" : "/bin/sh";
      keep.argv = {sh, "-lc", std::move(cmd)};
      keep.enabled = false;
    } else {
      keep.template_name = j.value("template", std::string("shell"));
      static const std::map<std::string, std::string> titles{
          {"shell", "Shell"}, {"claude", "Claude"}, {"codex", "Codex"}, {"agy", "Antigravity"}};
      if (titles.find(keep.template_name) == titles.end())
        throw std::invalid_argument("unknown terminal template");
      keep.enabled = true;
      if (keep.template_name != "shell") {
        keep.harness = keep.template_name;
        keep.argv = {keep.harness};
      }
    }
    create_rpc(op, {WorkspaceGet{}});
    return;
  }
  keep.template_name = j.value("template", std::string(space ? "none" : "shell"));
  static const std::map<std::string, std::string> titles{
      {"shell", "Shell"}, {"claude", "Claude"}, {"codex", "Codex"}, {"agy", "Antigravity"}};
  if (auto it = titles.find(keep.template_name); it != titles.end()) {
    keep.enabled = true;
    op->title = it->second;
    if (keep.template_name != "shell") {
      keep.harness = keep.template_name;
      keep.argv = {keep.harness};
    }
  } else if (!space || (!keep.template_name.empty() && keep.template_name != "none")) {
    throw std::invalid_argument("unknown terminal template");
  }
  if (space) {
    auto name = trim(j.value("name", std::string{}), " \t\r\n\v\f");
    if (name.empty() || name.size() > 128)
      throw std::invalid_argument("name must be 1..128 bytes after trimming");
    create_rpc(op, {SpaceCreate{name, keep.cwd, {}, ""}});
  } else {
    if (!j.contains("space_id") || !j.at("space_id").is_number_unsigned())
      throw std::invalid_argument("space_id must be an unsigned integer");
    op->space_id = {j.at("space_id").get<uint64_t>()};
    auto title = j.value("title", std::string{});
    if (title.size() > 256)
      throw std::invalid_argument("title exceeds 256 bytes");
    if (!title.empty())
      op->title = std::move(title);
    create_rpc(op, {WorkspaceGet{}});
  }
}

void Server::create_rpc(const std::shared_ptr<PhoneCreate> &op, std::vector<Message> parts) {
  auto done = [this, op](Job &jb) {
    auto it = conns.find(op->cid);
    Conn *c = it == conns.end() ? nullptr : it->second.get();
    auto *u = op->upstream;
    // The fleet connection owns the outstanding RPC even when the phone leaves.
    auto internal = [&](Message msg) {
      if (u && u->fd.fd >= 0)
        upstream_job(*u, "", nullptr, {std::move(msg)}, [](Job &) {});
      else if (!u && c)
        job(*c, op->type, op->id, {std::move(msg)}, [](Job &) {});
    };
    if (jb.failed[0]) {
      if (op->pane.session_id.value)
        internal(TerminalClose{op->pane.session_id, SIGHUP});
      if (c)
        fail(*c, op->type, op->id, jb.err_code, jb.err_msg, op->result);
      return;
    }
    auto tagged = [&](json obj) {
      if (u)
        obj["host"] = u->spec.name;
      return obj;
    };
    auto &reply = jb.parts[0];
    auto &keep = op->pane.keep;
    if (auto *space = std::get_if<SpaceState>(&reply)) {
      op->space_id = space->space_id;
      op->result["space"] = tagged(space_json(*space));
    } else if (auto *ws = std::get_if<WorkspaceState>(&reply)) {
      if (op->type == "tab.add_shell") {
        auto tit = std::find_if(ws->tabs.begin(), ws->tabs.end(),
                                [&](const auto &t) { return t.tab_id == op->tab_id; });
        if (tit == ws->tabs.end()) {
          if (c)
            fail(*c, op->type, op->id, "not_found", "unknown tab");
          return;
        }
        TabState flat = *tit;
        flatten_tab_nodes(flat);
        if (flat.nodes.size() >= 64) {
          if (c)
            fail(*c, op->type, op->id, "limit", "tab shell limit reached");
          return;
        }
        op->space_id = flat.space_id;
        if (!((u ? u->server_capabilities : c->server_capabilities) & WireCapWorkspaceEdits)) {
          if (c)
            fail(*c, op->type, op->id, "version", "daemon lacks revision-checked workspace edits");
          return;
        }
        if (keep.cwd.empty()) {
          for (const auto &s : ws->spaces) {
            if (s.space_id == op->space_id && !s.cwd.empty()) {
              keep.cwd = s.cwd;
              break;
            }
          }
        }
        create_rpc(op, {TabAddShellIfRevision{ws->workspace_rev, op->tab_id,
                      op->cols, op->rows, op->pane.pane_name, keep}});
        return;
      }
      auto target = std::find_if(ws->spaces.begin(), ws->spaces.end(),
                                 [&](const auto &s) { return s.space_id == op->space_id; });
      if (target == ws->spaces.end()) {
        if (c)
          fail(*c, op->type, op->id, "missing", "unknown space");
        return;
      }
      if (keep.cwd.empty())
        keep.cwd = target->cwd;
    } else if (auto *term = std::get_if<TerminalCreated>(&reply)) {
      auto sid = term->session_id;
      op->pane.session_id = sid;
      if (u) {
        auto &summary = u->terminals[sid.value];
        summary.session_id = sid;
        summary.cols = term->frame.cols;
        summary.rows = term->frame.rows;
        summary.generation = term->frame.generation;
      }
      // TerminalCreate attaches its caller. Phone subscriptions are explicit.
      const auto &pending = u ? u->pending : c->pending;
      bool attaching = std::any_of(pending.begin(), pending.end(), [&](const auto &entry) {
        return entry.second.first->attaching == sid;
      });
      bool subscribed = u ? u->attached_phones.contains(sid.value) : c->policy.contains(sid.value);
      if (!attaching && !subscribed)
        internal(TerminalDetach{sid});
      std::vector<Message> next{TabCreate{op->space_id, op->title, false, {op->pane},
                                          {{"template", keep.template_name}}, ""}};
      if (op->type == "space.create")
        next.emplace_back(WorkspaceGet{}); // include committed tab order in the reply
      create_rpc(op, std::move(next));
      return;
    } else {
      const auto &tab = std::get<TabState>(reply);
      if (op->type == "tab.add_shell") {
        if (tab.active_leaf >= tab.nodes.size()) {
          if (c)
            fail(*c, op->type, op->id, "outcome_unknown", "invalid shell reply");
          return;
        }
        op->pane.session_id = tab.nodes[tab.active_leaf].session_id;
      }
      op->result["tab"] = tagged(tab_json(tab));
      op->result["session_id"] = op->pane.session_id.value;
      if (op->type == "tab.add_shell") {
        op->result["tab_id"] = tab.tab_id.value;
        op->result["pane_name"] = op->pane.pane_name;
        op->result["active_leaf"] = tab.active_leaf;
        op->result["active_shell_index"] = tab.active_leaf;
        if (u)
          op->result["host"] = u->spec.name;
      } else if (op->type == "space.create") {
        if (jb.failed[1]) {
          if (c)
            fail(*c, op->type, op->id, jb.err_code, jb.err_msg, op->result);
          return;
        }
        for (const auto &s : std::get<WorkspaceState>(jb.parts[1]).spaces)
          if (s.space_id == op->space_id)
            op->result["space"] = tagged(space_json(s));
      } else if (u) {
        op->result["host"] = u->spec.name;
      }
      if (c)
        respond(*c, op->type, op->id, std::move(op->result));
      return;
    }
    if (keep.enabled)
      create_rpc(op, {TerminalCreate{80, 24, keep.cwd, keep.argv}});
    else if (c)
      respond(*c, op->type, op->id, std::move(op->result));
  };
  if (op->upstream)
    upstream_job(*op->upstream, op->type, op->id, std::move(parts), std::move(done), true);
  else
    job(*conns.at(op->cid), op->type, op->id, std::move(parts), std::move(done), true);
}

// The prompt leaves the live list as soon as the daemon pushes its resolution.
// Keep the normalized choice and reply together so a retry can use either text
// or an index, even between the push and the response to our original request.
void Server::answer_question(Conn &c, Upstream *u, const json &id, const json &j,
                             uint64_t pid, uint64_t epoch) {
  const std::string type = "question.answer";
  if (!pid || !j.contains("prompt_epoch")) {
    fail(c, type, id, "bad_request", "prompt_id and prompt_epoch are required");
    return;
  }
  const bool cancel = j.value("cancel", false);
  if (int(cancel) + j.contains("choice") + j.contains("option_index") + j.contains("text") != 1) {
    fail(c, type, id, "bad_request", "send one choice (index), text or cancel");
    return;
  }
  std::string rid = j.value("request_id", std::string{});
  if (rid.size() > 128) {
    fail(c, type, id, "bad_request", "request_id exceeds 128 bytes");
    return;
  }
  const std::string host = u ? u->spec.name : "";
  const auto daemon_id = (u ? u->hello : c.hello).daemon_id.value;
  const auto &prompts = u ? u->prompts : c.prompts;
  auto prompt = prompts.find(pid);
  const bool open = prompt != prompts.end() && prompt->second.prompt_epoch == epoch;
  std::shared_ptr<Answer> cached;
  if (!rid.empty()) {
    for (auto &a : c.recent_answers) {
      if (a->host == host && a->daemon_id == daemon_id && a->request.prompt_id == pid &&
          a->request.prompt_epoch == epoch && a->request.request_id == rid) {
        cached = a;
        break;
      }
    }
  }

  int32_t index = -1;
  if (j.contains("text")) {
    auto text = j.at("text").get<std::string>();
    if (cached) {
      if (!cached->option || *cached->option != text) {
        fail(c, type, id, "bad_request", "request_id reused with a different answer");
        return;
      }
      index = cached->request.option_index;
    } else {
      if (!open) {
        fail(c, type, id, "stale", "question is no longer open");
        return;
      }
      const auto &opts = prompt->second.options;
      auto pos = std::find(opts.begin(), opts.end(), text);
      if (pos == opts.end()) {
        fail(c, type, id, "unknown_option", "text does not match an option");
        return;
      }
      index = int32_t(pos - opts.begin());
    }
  } else if (!cancel) {
    const auto &choice = j.at(j.contains("choice") ? "choice" : "option_index");
    if (!choice.is_number_integer() || choice.get<uint64_t>() > INT32_MAX) {
      fail(c, type, id, "bad_request", "expected a non-negative option index");
      return;
    }
    index = choice.get<int32_t>();
  }

  if (cached) {
    if (cached->request.option_index != index)
      fail(c, type, id, "bad_request", "request_id reused with a different answer");
    else if (cached->complete)
      send_answer(c, id, *cached);
    else if (cached->waiting.size() < 16)
      cached->waiting.push_back(id);
    else
      fail(c, type, id, "limit", "too many pending retries");
    return;
  }

  auto a = std::make_shared<Answer>();
  if (!rid.empty()) {
    if (c.recent_answers.size() >= 128) {
      auto &entries = c.recent_answers;
      auto old = std::find_if(entries.begin(), entries.end(),
                              [](const auto &e) { return e->complete; });
      if (old == entries.end()) {
        fail(c, type, id, "limit", "too many pending answers");
        return;
      }
      entries.erase(old);
    }
    c.recent_answers.push_back(a);
  } else {
    rid = "phone-" + std::to_string(c.cid) + "-" + std::to_string(++c.answers);
  }
  a->host = host;
  a->daemon_id = daemon_id;
  a->request = {pid, epoch, rid, index};
  if (open && index >= 0 && size_t(index) < prompt->second.options.size()) {
    const auto &opts = prompt->second.options;
    // Text selects the first match, even if two buttons have the same label.
    if (std::find(opts.begin(), opts.begin() + index, opts[index]) == opts.begin() + index)
      a->option = opts[index];
  }

  auto done = [this, cid = c.cid, a](Job &jb) {
    auto cit = conns.find(cid);
    if (cit == conns.end() || cit->second->dead)
      return;
    auto &conn = *cit->second;
    if (jb.failed[0]) {
      a->err_code = jb.err_code;
      a->err_msg = jb.err_msg;
    } else {
      const auto &r = std::get<PromptResult>(jb.parts[0]);
      a->result = {{"prompt_id", r.prompt_id}, {"prompt_epoch", r.prompt_epoch},
                   {"status", r.status}, {"option_index", r.option_index}};
      if (!a->host.empty())
        a->result["host"] = a->host;
      if (r.status != "answered" && r.status != "cancelled") {
        a->err_code = "stale";
        a->err_msg = "question already resolved (" + r.status + ")";
      }
    }
    a->complete = true;
    send_answer(conn, jb.id, *a);
    for (const auto &retry : a->waiting)
      send_answer(conn, retry, *a);
    a->waiting.clear();
  };
  if (u)
    upstream_job(*u, type, id, {a->request}, done);
  else
    job(c, type, id, {a->request}, done);
}

void Server::send_answer(Conn &c, const json &id, const Answer &a) {
  if (a.err_code.empty())
    respond(c, "question.answer", id, a.result);
  else
    fail(c, "question.answer", id, a.err_code, a.err_msg, a.result);
}

void Server::handle_json(Conn &c, std::string_view text) {
  json j;
  try {
    j = json::parse(text);
  } catch (const std::exception &) {
    fail(c, "", nullptr, "bad_json", "message is not valid JSON");
    return;
  }
  if (!j.is_object() || !j.contains("type") || !j["type"].is_string()) {
    fail(c, "", nullptr, "bad_request", "expected an object with a \"type\"");
    return;
  }
  std::string type = j["type"];
  json id = j.contains("id") ? j["id"] : json(nullptr);
  if (is_aggregator()) {
    handle_fleet_json(c, type, id, j);
    return;
  }
  auto u64 = [&](const char *k, uint64_t def = 0) -> uint64_t {
    if (!j.contains(k))
      return def;
    const auto &v = j[k];
    if (v.is_number_unsigned())
      return v.get<uint64_t>();
    if (v.is_number_integer() && v.get<int64_t>() >= 0)
      return uint64_t(v.get<int64_t>());
    if (v.is_string())
      return std::stoull(v.get<std::string>());
    throw std::invalid_argument(std::string("field ") + k + " must be a number");
  };
  auto str = [&](const char *k) -> std::string {
    return j.contains(k) && j[k].is_string() ? j[k].get<std::string>() : std::string{};
  };
  auto simple = [&](Message m, std::function<json(Message &)> ok) {
    job(c, type, id, {std::move(m)}, [this, &c, ok](Job &jb) {
      if (jb.failed[0]) {
        fail(c, jb.request, jb.id, jb.err_code, jb.err_msg);
        return;
      }
      respond(c, jb.request, jb.id, ok(jb.parts[0]));
    });
  };
  auto ack = [](Message &) { return json::object(); };
  try {
    if (type == "ping") {
      respond(c, type, id, {{"pong", true}});
    } else if (type == "inbox.list") {
      job(c, type, id,
          {TerminalList{}, AgentStatusList{}, PromptsRead{}, WorkspaceGet{}},
          [this, &c](Job &jb) {
            if (jb.failed[0] || jb.failed[2]) {
              fail(c, jb.request, jb.id, jb.err_code, jb.err_msg);
              return;
            }
            respond(c, jb.request, jb.id, inbox(c, jb, 0, 1, 2, 3));
          },
          true);
    } else if (is_create_request(type)) {
      create_item(c, nullptr, type, id, j);
    } else if (type == "workspace.get") {
      simple(WorkspaceGet{}, [](Message &m) {
        return workspace_json(std::get<WorkspaceState>(m));
      });
    } else if (type == "question.answer") {
      answer_question(c, nullptr, id, j, u64("prompt_id"), u64("prompt_epoch"));
    } else if (type == "terminal.attach") {
      uint64_t sid = u64("session_id");
      std::string policy = str("sizing_policy");
      if (policy.empty())
        policy = "desktop-primary";
      if (policy != "desktop-primary" && policy != "follow-active") {
        fail(c, type, id, "bad_request", "sizing_policy must be desktop-primary or follow-active");
        return;
      }
      bool clear_flags =
          !(j.contains("clear_flags") && j["clear_flags"].is_boolean()) ||
          j["clear_flags"].get<bool>();
      std::vector<Message> parts{TerminalAttach{{sid}, {0}}};
      uint16_t cols = uint16_t(u64("cols")), rows = uint16_t(u64("rows"));
      if (policy == "follow-active" && cols >= 2 && rows >= 2 && cols <= 1000 && rows <= 1000)
        parts.push_back(TerminalResize{{sid}, cols, rows, uint16_t(u64("cell_w_px", 8)),
                                       uint16_t(u64("cell_h_px", 16))});
      if (clear_flags)
        parts.push_back(TerminalClearFlags{{sid}});
      job(c, type, id, std::move(parts), [this, &c, sid, policy](Job &jb) {
        if (jb.failed[0]) {
          fail(c, jb.request, jb.id, jb.err_code, jb.err_msg);
          return;
        }
        c.policy[sid] = policy;
        auto f = extract_terminal_frame(jb.parts[0]);
        respond(c, jb.request, jb.id,
                {{"session_id", sid}, {"sizing_policy", policy},
                 {"generation", f.generation.value}, {"cols", f.cols}, {"rows", f.rows}});
        auto snap = frame_json(f);
        snap["type"] = "terminal.snapshot"; // attach always starts a fresh view
        send_json(c, snap);
      }, true)->attaching = {sid};
    } else if (type == "terminal.detach") {
      uint64_t sid = u64("session_id");
      c.policy.erase(sid);
      simple(TerminalDetach{{sid}}, ack);
    } else if (type == "terminal.clear_flags") {
      uint64_t sid = u64("session_id");
      if (!sid) {
        fail(c, type, id, "bad_request", "session_id is required");
        return;
      }
      simple(TerminalClearFlags{{sid}}, [sid](Message &) -> json {
        return {{"session_id", sid}};
      });
    } else if (type == "terminal.input" || type == "terminal.paste") {
      uint64_t sid = u64("session_id");
      std::string text = str("text");
      if (text.empty() || text.size() > 65536) {
        fail(c, type, id, "bad_request", "text must be 1..65536 bytes");
        return;
      }
      if (type == "terminal.paste")
        simple(TerminalPaste{{sid}, std::move(text)}, ack);
      else
        simple(TerminalInputBytes{{sid}, std::move(text)}, ack);
    } else if (type == "terminal.key") {
      uint64_t sid = u64("session_id");
      uint16_t mods = parse_mods(j.contains("mods") ? j["mods"] : json(nullptr));
      auto k = key_spec(str("key"), mods & GHOSTTY_MODS_SHIFT);
      if (!k.ok) {
        fail(c, type, id, "bad_request", "unknown key: " + str("key"));
        return;
      }
      simple(TerminalKeyEvent{{sid}, k.key, 1, mods, k.utf8}, ack);
    } else if (type == "terminal.resize") {
      uint64_t sid = u64("session_id");
      auto it = c.policy.find(sid);
      if (it == c.policy.end() || it->second != "follow-active") {
        fail(c, type, id, "sizing_policy",
             "resize is only honored after terminal.attach with sizing_policy "
             "\"follow-active\"; the desktop owns the size");
        return;
      }
      auto cols = u64("cols"), rows = u64("rows");
      if (cols < 2 || rows < 2 || cols > 1000 || rows > 1000) {
        fail(c, type, id, "bad_request", "cols/rows must be 2..1000");
        return;
      }
      simple(TerminalResize{{sid}, uint16_t(cols), uint16_t(rows),
                            uint16_t(u64("cell_w_px", 8)), uint16_t(u64("cell_h_px", 16))},
             ack);
    } else if (type == "transcript.find") {
      simple(TranscriptFind{{u64("session_id")}, str("harness"), str("cwd"),
                            str("external_session_id")},
             [](Message &m) {
               auto &p = std::get<TranscriptPath>(m);
               return json{{"found", !p.path.empty()},
                           {"path", p.path},
                           {"harness", p.harness},
                           {"external_session_id", p.external_session_id}};
             });
    } else if (type == "transcript.tail") {
      std::string path = str("path");
      if (path.empty()) {
        fail(c, type, id, "bad_request", "path is required");
        return;
      }
      uint64_t offset = u64("offset");
      uint32_t max_bytes = uint32_t(std::min<uint64_t>(u64("max_bytes", 262144), max_tail_bytes));
      // >= 4 bytes so one whole UTF-8 character always fits.
      simple(TranscriptTail{path, offset, std::max<uint32_t>(4, max_bytes)},
             [](Message &m) {
               auto &ch = std::get<TranscriptChunk>(m);
               // JSON text frames carry UTF-8: never split a character. The
               // held-back bytes are re-read on the next tail.
               size_t keep = utf8_complete_prefix(ch.data);
               uint64_t next = ch.next_offset - (ch.data.size() - keep);
               ch.data.resize(keep);
               return json{{"data", ch.data},
                           {"next_offset", next},
                           {"file_size", ch.file_size},
                           {"truncated", ch.truncated}};
             });
    } else if (type == "transcript.watch") {
      std::string path = str("path");
      if (path.empty()) {
        fail(c, type, id, "bad_request", "path is required");
        return;
      }
      if (c.hello.version < wire_v5_server_revision ||
          !(c.server_capabilities & WireCapTranscriptPush)) {
        fail(c, type, id, "version", "daemon does not support transcript push");
        return;
      }
      uint64_t offset = u64("offset");
      uint32_t max_bytes = uint32_t(
          std::clamp<uint64_t>(u64("max_bytes", 262144), 4, max_watch_bytes));
      job(c, type, id, {TranscriptWatch{path, offset, max_bytes}},
          [this, &c, path](Job &jb) {
            if (jb.failed[0]) {
              fail(c, jb.request, jb.id, jb.err_code, jb.err_msg);
              return;
            }
            auto &upd = std::get<TranscriptUpdate>(jb.parts[0]);
            c.watched_transcripts.insert(upd.path);
            if (upd.path != path)
              c.watched_transcripts.insert(path);
            respond(c, jb.request, jb.id, transcript_update_json(upd));
          });
    } else if (type == "transcript.unwatch") {
      std::string path = str("path");
      if (path.empty()) {
        fail(c, type, id, "bad_request", "path is required");
        return;
      }
      c.watched_transcripts.erase(path);
      if (c.hello.version >= wire_v5_server_revision &&
          (c.server_capabilities & WireCapTranscriptPush)) {
        simple(TranscriptUnwatch{path}, ack);
      } else {
        respond(c, type, id, json::object());
      }
    } else if (type == "image.fetch") {
      std::string path = str("path");
      if (path.empty()) {
        fail(c, type, id, "bad_request", "path is required");
        return;
      }
      if (c.hello.version < image_fetch_server_revision) {
        fail(c, type, id, "version", "daemon does not support image.fetch");
        return;
      }
      std::string cwd = str("cwd");
      uint64_t raw_max = u64("max_bytes", 2 * 1024 * 1024);
      uint32_t max_bytes =
          raw_max == 0
              ? uint32_t{2 * 1024 * 1024}
              : uint32_t(std::clamp<uint64_t>(raw_max, 1024, 4 * 1024 * 1024));
      job(c, type, id, {ImageFetch{std::move(path), std::move(cwd), max_bytes}},
          [this, &c](Job &jb) {
            if (jb.failed[0]) {
              fail(c, jb.request, jb.id, jb.err_code, jb.err_msg);
              return;
            }
            const auto &d = std::get<ImageData>(jb.parts[0]);
            json out{{"type", "image.data"},
                     {"host", host_name},
                     {"path", d.path},
                     {"mime_type", d.mime_type},
                     {"data_base64", base64(d.bytes)},
                     {"mtime_ms", d.mtime_ms}};
            if (!jb.id.is_null())
              out["id"] = jb.id;
            send_json(c, out);
          });
    } else if (type == "terminal.rename") {
      auto sid = u64("session_id");
      if (!sid) {
        fail(c, type, id, "bad_request", "session_id is required");
        return;
      }
      std::string name = str("name");
      if (name.size() > 256 || !valid_utf8(name)) {
        fail(c, type, id, "bad_request", "invalid terminal name");
        return;
      }
      if (c.hello.version < terminal_rename_server_revision) {
        fail(c, type, id, "version", "daemon does not support terminal.rename");
        return;
      }
      simple(TerminalRename{SessionId{sid}, name},
             [sid, name](Message &) -> json {
               return {{"session_id", sid}, {"name", name}};
             });
    } else if (type == "terminal.close") {
      auto sid = u64("session_id");
      if (!sid) {
        fail(c, type, id, "bad_request", "session_id is required");
        return;
      }
      auto sig = u64("signal", 0);
      if (sig >= 64) {
        fail(c, type, id, "bad_request", "invalid signal");
        return;
      }
      c.policy.erase(sid);
      simple(TerminalClose{SessionId{sid}, int32_t(sig)},
             [sid](Message &) -> json { return {{"session_id", sid}}; });
    } else if (type == "terminal.scrollback") {
      auto sid = u64("session_id");
      if (!sid) {
        fail(c, type, id, "bad_request", "session_id is required");
        return;
      }
      auto start_row = uint32_t(std::min<uint64_t>(u64("start_row", 0), UINT32_MAX));
      auto max_rows = uint32_t(std::clamp<uint64_t>(u64("max_rows", 200), 1, 512));
      simple(TerminalScrollbackRead{{sid}, start_row, max_rows},
             [start_row](Message &reply) -> json {
               return scrollback_json(std::get<ScrollbackRows>(reply), start_row);
             });
    } else if (type == "tab.rename") {
      auto tid = u64("tab_id");
      if (!tid) {
        fail(c, type, id, "bad_request", "tab_id is required");
        return;
      }
      auto title = trim(str("title"), " \t\r\n\v\f");
      if (title.empty() || title.size() > 256 || !valid_utf8(title)) {
        fail(c, type, id, "bad_request",
             "title must be 1..256 bytes of UTF-8 after trimming");
        return;
      }
      uint64_t cid = c.cid;
      job(c, type, id, {WorkspaceGet{}},
          [this, cid, type, id, tid, title](Job &jb) {
            auto cit = conns.find(cid);
            if (cit == conns.end() || cit->second->dead)
              return;
            auto &conn = *cit->second;
            if (jb.failed[0]) {
              fail(conn, jb.request, jb.id, jb.err_code, jb.err_msg);
              return;
            }
            const auto &ws = std::get<WorkspaceState>(jb.parts[0]);
            auto it = std::find_if(ws.tabs.begin(), ws.tabs.end(),
                                   [&](const auto &t) { return t.tab_id == TabId{tid}; });
            if (it == ws.tabs.end()) {
              fail(conn, type, id, "not_found", "unknown tab");
              return;
            }
            TabUpdate upd{it->tab_id, title, it->pinned, it->active_leaf,
                          it->nodes, it->labels, it->meta_json};
            if (!(conn.server_capabilities & WireCapTabUpdateIfRevision)) {
              fail(conn, type, id, "version", "daemon lacks revision-checked workspace edits");
              return;
            }
            job(conn, type, id, {TabUpdateIfRevision{ws.workspace_rev, std::move(upd)}},
                [this, cid, tid, title](Job &jb2) {
                  auto cit2 = conns.find(cid);
                  if (cit2 == conns.end() || cit2->second->dead)
                    return;
                  auto &conn2 = *cit2->second;
                  if (jb2.failed[0])
                    fail(conn2, jb2.request, jb2.id, jb2.err_code, jb2.err_msg);
                  else
                    respond(conn2, jb2.request, jb2.id,
                            {{"tab_id", tid}, {"title", title}});
                });
          });
    } else if (type == "space.rename") {
      auto spid = u64("space_id");
      if (!spid) {
        fail(c, type, id, "bad_request", "space_id is required");
        return;
      }
      auto name = trim(str("name"), " \t\r\n\v\f");
      if (name.empty() || name.size() > 128 || !valid_utf8(name)) {
        fail(c, type, id, "bad_request",
             "name must be 1..128 bytes of UTF-8 after trimming");
        return;
      }
      uint64_t cid = c.cid;
      job(c, type, id, {WorkspaceGet{}},
          [this, cid, type, id, spid, name](Job &jb) {
            auto cit = conns.find(cid);
            if (cit == conns.end() || cit->second->dead)
              return;
            auto &conn = *cit->second;
            if (jb.failed[0]) {
              fail(conn, jb.request, jb.id, jb.err_code, jb.err_msg);
              return;
            }
            const auto &ws = std::get<WorkspaceState>(jb.parts[0]);
            auto it = std::find_if(ws.spaces.begin(), ws.spaces.end(),
                                   [&](const auto &s) { return s.space_id == SpaceId{spid}; });
            if (it == ws.spaces.end()) {
              fail(conn, type, id, "not_found", "unknown space");
              return;
            }
            SpaceUpdate upd{it->space_id, name, it->cwd, it->active_tab_id,
                            it->labels, it->meta_json};
            if (!(conn.server_capabilities & WireCapWorkspaceEdits)) {
              fail(conn, type, id, "version", "daemon lacks revision-checked workspace edits");
              return;
            }
            job(conn, type, id, {SpaceUpdateIfRevision{ws.workspace_rev, std::move(upd)}},
                [this, cid, spid, name](Job &jb2) {
                  auto cit2 = conns.find(cid);
                  if (cit2 == conns.end() || cit2->second->dead)
                    return;
                  auto &conn2 = *cit2->second;
                  if (jb2.failed[0])
                    fail(conn2, jb2.request, jb2.id, jb2.err_code, jb2.err_msg);
                  else
                    respond(conn2, jb2.request, jb2.id,
                            {{"space_id", spid}, {"name", name}});
                });
          });
    } else if (type == "tab.close") {
      auto tid = u64("tab_id");
      if (!tid) {
        fail(c, type, id, "bad_request", "tab_id is required");
        return;
      }
      simple(TabClose{TabId{tid}},
             [tid](Message &) -> json { return {{"tab_id", tid}}; });
    } else if (type == "space.delete") {
      auto spid = u64("space_id");
      if (!spid) {
        fail(c, type, id, "bad_request", "space_id is required");
        return;
      }
      simple(SpaceDelete{SpaceId{spid}},
             [spid](Message &) -> json { return {{"space_id", spid}}; });
    } else {
      fail(c, type, id, "unknown_type", "unsupported request type: " + type);
    }
  } catch (const std::exception &e) {
    fail(c, type, id, "bad_request", e.what());
  }
  rearm(c);
}

void Server::handle_push(Conn &c, Message &m) {
  if (!c.welcomed)
    return; // welcome carries the state; earlier pushes are folded into it
  std::visit(
      [&]<class T>(T &x) {
        if constexpr (std::is_same_v<T, TerminalFrame>) {
          if (c.policy.contains(x.session_id.value))
            send_json(c, frame_json(x));
        } else if constexpr (std::is_same_v<T, CompactTerminalFrame>) {
          if (c.policy.contains(x.session_id.value))
            send_json(c, frame_json(unpack_frame(x)));
        } else if constexpr (std::is_same_v<T, EventSeqMarker> ||
                             std::is_same_v<T, Pong>) {
          // Protocol v5 control frames: ignored silently.
        } else if constexpr (std::is_same_v<T, TranscriptUpdate>) {
          if (c.watched_transcripts.contains(x.path)) {
            json ev = transcript_update_json(x, host_name);
            ev["type"] = "transcript.update";
            send_json(c, ev);
          }
        } else if constexpr (std::is_same_v<T, WorkspaceStateUpdated>) {
          auto w = workspace_json(x.state);
          w["type"] = "workspace.updated";
          send_json(c, w);
        } else if constexpr (std::is_same_v<T, TerminalStatusUpdate>) {
          c.flags[x.session_id.value] = {x.attention, x.unread};
          send_json(c, {{"type", "terminal.summary"},
                        {"session_id", x.session_id.value},
                        {"attention", x.attention},
                        {"unread", x.unread},
                        {"alive", x.alive},
                        {"exit_status", x.exit_status}});
        } else if constexpr (std::is_same_v<T, AgentStatusUpdate>) {
          json s{{"type", "terminal.summary"},
                 {"session_id", x.session_id.value},
                 {"agent", agent_json(x)}};
          if (!x.harness.empty())
            s["harness"] = x.harness;
          if (x.state == AgentState::Blocked)
            s["attention"] = true;
          send_json(c, s);
        } else if constexpr (std::is_same_v<T, TerminalExited>) {
          send_json(c, {{"type", "terminal.summary"},
                        {"session_id", x.session_id.value},
                        {"alive", false},
                        {"exit_status", x.exit_code},
                        {"term_signal", x.term_signal}});
        } else if constexpr (std::is_same_v<T, PromptOpened>) {
          c.prompts[x.prompt_id] = x;
          send_json(c, {{"type", "inbox.event"},
                        {"event", "question.opened"},
                        {"question", prompt_json(x)}});
        } else if constexpr (std::is_same_v<T, PromptResult>) {
          c.prompts.erase(x.prompt_id);
          send_json(c, {{"type", "inbox.event"},
                        {"event", "question.resolved"},
                        {"prompt_id", x.prompt_id},
                        {"prompt_epoch", x.prompt_epoch},
                        {"status", x.status},
                        {"option_index", x.option_index}});
        } else if constexpr (std::is_same_v<T, TerminalSignal>) {
          if (x.kind == SignalKind::Notification || x.kind == SignalKind::Bell)
            send_json(c, {{"type", "inbox.event"},
                          {"event", x.kind == SignalKind::Bell ? "bell" : "notification"},
                          {"session_id", x.session_id.value},
                          {"title", x.title},
                          {"body", x.body}});
        }
        // Buffers, layout, LSP, config sync: not part of Phone Protocol v1.
      },
      m);
}

void Server::handle_packet(Conn &c, Packet p) {
  if (!p.request_id.value) {
    handle_push(c, p.message);
    return;
  }
  auto it = c.pending.find(p.request_id.value);
  if (it == c.pending.end())
    return;
  auto [jb, idx] = it->second;
  c.pending.erase(it);
  if (auto *e = std::get_if<ErrorResponse>(&p.message)) {
    jb->failed[idx] = true;
    if (jb->err_code.empty()) {
      jb->err_code = error_name(e->code);
      jb->err_msg = e->message;
    }
  } else {
    jb->parts[idx] = std::move(p.message);
  }
  if (--jb->remaining == 0) {
    bool any = std::find(jb->failed.begin(), jb->failed.end(), true) != jb->failed.end();
    if (any && !jb->soft && !jb->request.empty() && jb->parts.size() > 1) {
      fail(c, jb->request, jb->id, jb->err_code, jb->err_msg);
      return;
    }
    jb->done(*jb);
  }
}

void Server::on_daemon(Conn &c, uint32_t events) {
  if (events & EPOLLOUT)
    flush_daemon(c);
  if (events & (EPOLLIN | EPOLLHUP | EPOLLRDHUP | EPOLLERR)) {
    uint8_t block[65536];
    for (;;) {
      auto n = recv(c.daemon.fd, block, sizeof block, 0);
      if (n < 0 && errno == EINTR)
        continue;
      if (n < 0 && errno == EAGAIN)
        break;
      if (n <= 0) {
        if (c.upgraded && !c.close_after_flush)
          ws_close(c, 1011, "side2d disconnected");
        epoll_ctl(ep.fd, EPOLL_CTL_DEL, c.daemon.fd, nullptr);
        by_fd.erase(c.daemon.fd);
        c.daemon = Fd{};
        break;
      }
      c.din.insert(c.din.end(), block, block + n);
      if (c.out.size() > pause_daemon_at)
        break;
    }
    size_t off = 0;
    try {
      while (c.din.size() - off >= 4) {
        auto data = std::span<const uint8_t>(c.din).subspan(off);
        size_t size = payload_size(data);
        if (data.size() < size + 4)
          break;
        auto p = decode(data.subspan(4, size));
        off += 4 + size;
        handle_packet(c, std::move(p));
        if (c.dead)
          break;
      }
    } catch (const std::exception &e) {
      ws_close(c, 1011, std::string("bad daemon frame: ") + e.what());
      off = c.din.size();
    }
    c.din.erase(c.din.begin(), c.din.begin() + std::ptrdiff_t(off));
  }
  // Backpressure: stop reading side2d while the phone is behind, so the
  // daemon coalesces terminal frames instead of us buffering them.
  c.daemon_paused = c.out.size() > pause_daemon_at;
}

void Server::flush_daemon(Conn &c) {
  while (!c.dout.empty() && c.daemon.fd >= 0) {
    auto n = send(c.daemon.fd, c.dout.data(), c.dout.size(), MSG_NOSIGNAL);
    if (n < 0 && errno == EINTR)
      continue;
    if (n < 0 && errno == EAGAIN)
      return;
    if (n <= 0) {
      ws_close(c, 1011, "side2d disconnected");
      return;
    }
    c.dout.erase(c.dout.begin(), c.dout.begin() + n);
  }
}

void Server::flush_tcp(Conn &c) {
  while (!c.out.empty()) {
    if (!c.drain_by)
      c.drain_by = now_ms() + 30000;
    ssize_t n;
    if (c.tls.valid()) {
      // OpenSSL accepts a relocated buffer, but a retry must have the
      // same data and length even when more output has been appended.
      if (!c.write_retry)
        c.write_retry = std::min<size_t>(16384, c.out.size());
      auto result = c.tls.write({reinterpret_cast<const uint8_t *>(c.out.data()),
                                 c.write_retry});
      if (result.status == TlsStepResult::WantRead ||
          result.status == TlsStepResult::WantWrite)
        break;
      c.write_retry = 0;
      n = result.status == TlsStepResult::Ok ? ssize_t(result.bytes) : -1;
    } else {
      n = send(c.tcp.fd, c.out.data(), c.out.size(), MSG_NOSIGNAL);
      if (n < 0 && errno == EINTR)
        continue;
      if (n < 0 && errno == EAGAIN)
        break;
    }
    if (n <= 0) {
      drop(c);
      return;
    }
    c.out.erase(0, size_t(n));
    c.drain_by = c.out.empty() ? 0 : now_ms() + 30000;
  }
  if (c.out.empty() && c.close_after_flush) {
    if (c.tls.valid())
      (void)c.tls.shutdown();
    drop(c);
  }
  if (c.daemon_paused && c.out.size() <= pause_daemon_at / 2)
    c.daemon_paused = false;
}

void Server::on_tcp(Conn &c, uint32_t events) {
  if (c.tls.valid() && !c.tls.handshake_done()) {
    auto progress = c.tls.handshake_step();
    if (progress == TlsStepResult::WantRead || progress == TlsStepResult::WantWrite)
      return;
    if (progress != TlsStepResult::Ok)
      return drop(c);
    events |= EPOLLIN;
  }
  if ((events & EPOLLOUT) || c.write_retry)
    flush_tcp(c);
  if (c.dead || c.write_retry || c.close_after_flush)
    return;
  if ((events & (EPOLLIN | EPOLLRDHUP | EPOLLHUP | EPOLLERR)) ||
      (c.tls.valid() && c.tls.want_write())) {
    char block[65536];
    for (unsigned i = 0; i < 4 || (c.tls.valid() && c.tls.has_pending_read()); ++i) {
      ssize_t n;
      if (c.tls.valid()) {
        auto result = c.tls.read({reinterpret_cast<uint8_t *>(block), sizeof block});
        if (result.status == TlsStepResult::WantRead ||
            result.status == TlsStepResult::WantWrite)
          break;
        n = result.status == TlsStepResult::Ok ? ssize_t(result.bytes) : -1;
      } else {
        n = recv(c.tcp.fd, block, sizeof block, 0);
        if (n < 0 && errno == EINTR)
          continue;
        if (n < 0 && errno == EAGAIN)
          break;
      }
      if (n <= 0) {
        drop(c);
        return;
      }
      if (!c.close_after_flush)
        c.in.append(block, size_t(n));
      if (c.in.size() > max_message + max_http_header) {
        if (c.upgraded)
          ws_close(c, 1009, "message too large");
        else
          drop(c);
        break;
      }
    }
    if (c.close_after_flush || c.dead)
      return;
    if (!c.upgraded)
      handle_http(c);
    else
      handle_ws(c);
  }
}

// ---------------------------------------------------------------------------
// Aggregator / Fleet Hop Mode (`--fleet` / `--peer`)
// ---------------------------------------------------------------------------

void Server::init_upstreams() {
  auto cfg = side2_config_dir();
  std::error_code ec;
  if (std::filesystem::is_regular_file(cfg / "fleet.lua", ec)) {
    fleet_mtime = std::filesystem::last_write_time(cfg / "fleet.lua", ec);
    fleet_mtime_set = !ec;
  }
  if (std::filesystem::is_regular_file(cfg / "hosts.lua", ec)) {
    hosts_mtime = std::filesystem::last_write_time(cfg / "hosts.lua", ec);
    hosts_mtime_set = !ec;
  }
  last_config_check_ms = now_ms();

  auto specs = load_fleet_specs(host_name, opt.socket, opt.fleet, opt.cli_peers);
  for (size_t i = 0; i < specs.size(); ++i) {
    auto u = std::make_unique<Upstream>();
    u->spec = std::move(specs[i]);
    u->is_local = (i == 0);
    if (u->is_local)
      host_name = u->spec.name;
    auto *ptr = u.get();
    upstreams.push_back(std::move(u));
    connect_upstream(*ptr);
  }
  std::cout << "side2 phone bridge: fleet aggregator enabled (" << upstreams.size()
            << " host(s):";
  for (const auto &u : upstreams)
    std::cout << ' ' << u->spec.name;
  std::cout << ")" << std::endl;
}

void Server::reconcile_fleet_configs() {
  auto cfg = side2_config_dir();
  std::error_code ec;
  bool changed = false;
  if (std::filesystem::is_regular_file(cfg / "fleet.lua", ec)) {
    auto mt = std::filesystem::last_write_time(cfg / "fleet.lua", ec);
    if (!ec && (!fleet_mtime_set || mt != fleet_mtime)) {
      fleet_mtime = mt;
      fleet_mtime_set = true;
      changed = true;
    }
  }
  if (std::filesystem::is_regular_file(cfg / "hosts.lua", ec)) {
    auto mt = std::filesystem::last_write_time(cfg / "hosts.lua", ec);
    if (!ec && (!hosts_mtime_set || mt != hosts_mtime)) {
      hosts_mtime = mt;
      hosts_mtime_set = true;
      changed = true;
    }
  }
  if (!changed)
    return;

  auto specs = load_fleet_specs(host_name, opt.socket, opt.fleet, opt.cli_peers);
  std::set<std::string> desired;
  for (const auto &s : specs)
    desired.insert(s.name);

  bool topology_changed = false;
  // Update local color/name if changed.
  if (!specs.empty() && !upstreams.empty() && upstreams[0]->is_local) {
    upstreams[0]->spec.color = specs[0].color;
  }
  // Remove vanished peers.
  for (auto it = upstreams.begin(); it != upstreams.end();) {
    if (!(*it)->is_local && !desired.contains((*it)->spec.name)) {
      disconnect_upstream(**it, false);
      it = upstreams.erase(it);
      topology_changed = true;
    } else {
      ++it;
    }
  }
  // Add new peers or update ssh_targets.
  for (size_t i = 1; i < specs.size(); ++i) {
    auto *existing = find_upstream(specs[i].name);
    if (existing) {
      existing->spec.color = specs[i].color;
      if (existing->spec.ssh_targets != specs[i].ssh_targets ||
          existing->spec.socket_path != specs[i].socket_path) {
        existing->spec.ssh_targets = specs[i].ssh_targets;
        existing->spec.socket_path = specs[i].socket_path;
        existing->target_idx = 0;
        if (existing->status != "connected")
          existing->next_retry_ms = now_ms();
      }
    } else {
      auto u = std::make_unique<Upstream>();
      u->spec = specs[i];
      auto *ptr = u.get();
      upstreams.push_back(std::move(u));
      connect_upstream(*ptr);
      topology_changed = true;
    }
  }
  if (topology_changed)
    broadcast_json({{"type", "hosts.updated"}, {"hosts", hosts_json()}});
}

Upstream *Server::find_upstream(const std::string &name) {
  for (const auto &u : upstreams)
    if (u->spec.name == name)
      return u.get();
  return nullptr;
}

std::shared_ptr<Job> Server::upstream_job(Upstream &u, std::string type, json id,
                                          std::vector<Message> parts,
                                          std::function<void(Job &)> done,
                                          bool soft) {
  auto j = std::make_shared<Job>();
  j->request = std::move(type);
  j->id = std::move(id);
  j->remaining = parts.size();
  j->parts.resize(parts.size());
  j->failed.assign(parts.size(), false);
  j->soft = soft;
  j->done = std::move(done);
  for (size_t i = 0; i < parts.size(); ++i) {
    uint64_t rid = ++u.seq;
    auto bytes = encode({{rid}, std::move(parts[i])});
    u.dout.insert(u.dout.end(), bytes.begin(), bytes.end());
    u.pending[rid] = {j, i};
  }
  rearm_upstream(u);
  return j;
}

void Server::send_upstream_hello(Upstream &u, uint16_t version) {
  std::string uname = u.spec.name;
  upstream_job(u, "", nullptr, {Hello{version, "side2-phone"}},
               [this, uname, version](Job &j) {
                 auto *up = find_upstream(uname);
                 if (!up || up->fd.fd < 0)
                   return;
                 if (auto *w = std::get_if<Welcome>(&j.parts[0])) {
                   up->hello = std::move(*w);
                   if (up->hello.version >= wire_v5_server_revision) {
                     upstream_job(
                         *up, "", nullptr,
                         {ClientNegotiate{phone_wire_caps, 50, 512 * 1024, 0}},
                         [this, uname](Job &nj) {
                           auto *u2 = find_upstream(uname);
                           if (!u2 || u2->fd.fd < 0 || nj.failed[0])
                             return;
                           if (auto *sc =
                                   std::get_if<ServerCapabilities>(&nj.parts[0]))
                             u2->server_capabilities = sc->capabilities;
                         },
                         true);
                   }
                   fetch_upstream_state(*up);
                   return;
                 }
                 if (j.err_code == "version") {
                   if (version > wire_v5_server_revision) {
                     send_upstream_hello(*up, wire_v5_server_revision);
                     return;
                   }
                   if (version > transcript_server_revision) {
                     send_upstream_hello(*up, transcript_server_revision);
                     return;
                   }
                   if (version > protocol_version) {
                     send_upstream_hello(*up, protocol_version);
                     return;
                   }
                 }
                 disconnect_upstream(*up, true);
               });
}

void Server::fetch_upstream_state(Upstream &u) {
  std::string uname = u.spec.name;
  upstream_job(
      u, "", nullptr,
      {TerminalList{}, AgentStatusList{}, PromptsRead{}, WorkspaceGet{}},
      [this, uname](Job &j) {
        auto *up = find_upstream(uname);
        if (!up || up->fd.fd < 0)
          return;
        up->terminals.clear();
        if (auto *tl = std::get_if<TerminalListing>(&j.parts[0]))
          for (const auto &t : tl->terminals)
            up->terminals[t.session_id.value] = t;
        up->agents.clear();
        if (auto *al = std::get_if<AgentStatusListing>(&j.parts[1]))
          for (const auto &a : al->items)
            up->agents[a.session_id.value] = a;
        up->prompts.clear();
        if (auto *pl = std::get_if<PromptListing>(&j.parts[2]))
          for (const auto &p : pl->prompts)
            up->prompts[p.prompt_id] = p;
        if (auto *ws = std::get_if<WorkspaceState>(&j.parts[3]))
          up->workspace = *ws;
        up->ready = true;
        up->status = "connected";
        up->backoff_ms = 1000;

        // Notify any already-welcomed phones that this host is now live.
        broadcast_json({{"type", "hosts.updated"}, {"hosts", hosts_json()}});
        auto wj = workspace_json(up->workspace);
        wj["type"] = "workspace.updated";
        wj["host"] = up->spec.name;
        broadcast_json(wj);
        for (const auto &t : upstream_terminals_json(*up)) {
          json ev = t;
          ev["type"] = "terminal.summary";
          ev["host"] = up->spec.name;
          broadcast_json(ev);
        }
        for (const auto &[pid, p] : up->prompts) {
          json q = prompt_json(p);
          q["host"] = up->spec.name;
          broadcast_json({{"type", "inbox.event"},
                          {"host", up->spec.name},
                          {"event", "question.opened"},
                          {"question", q}});
        }
      },
      true);
}

void Server::connect_upstream(Upstream &u) {
  if (u.fd.fd >= 0)
    return;
  u.next_retry_ms = 0;
  u.ready = false;
  u.server_capabilities = 0;
  u.hello = Welcome{};
  u.din.clear();
  u.dout.clear();
  u.watched_transcripts.clear();
  u.status = "connecting";
  try {
    if (!u.spec.socket_path.empty()) {
      u.fd = connect_local(u.spec.socket_path);
      set_nonblock(u.fd.fd);
      u.active_target = u.spec.socket_path;
      u.transport = u.is_local ? "local" : "unix";
    } else if (!u.spec.ssh_targets.empty()) {
      std::string target = u.spec.ssh_targets[u.target_idx % u.spec.ssh_targets.size()];
      auto [sfd, pid] = spawn_ssh_connect(target);
      u.fd = std::move(sfd);
      u.pid = pid;
      u.active_target = target;
      u.transport = classify_peer_transport(target);
    } else {
      u.status = "offline";
      return;
    }
  } catch (const std::exception &) {
    u.status = "offline";
    if (!u.spec.ssh_targets.empty())
      u.target_idx++;
    u.next_retry_ms = now_ms() + uint64_t(u.backoff_ms);
    u.backoff_ms = std::min(15000, u.backoff_ms < 2000 ? 2000 : u.backoff_ms * 2);
    return;
  }

  upstream_by_fd[u.fd.fd] = &u;
  watch(u.fd.fd, EPOLLIN | EPOLLOUT | EPOLLRDHUP, EPOLL_CTL_ADD);
  send_upstream_hello(u, terminal_rename_server_revision);
}

void Server::disconnect_upstream(Upstream &u, bool schedule_retry) {
  if (u.fd.fd >= 0) {
    epoll_ctl(ep.fd, EPOLL_CTL_DEL, u.fd.fd, nullptr);
    upstream_by_fd.erase(u.fd.fd);
    u.fd = Fd{};
  }
  if (u.pid > 0) {
    kill(u.pid, SIGTERM);
    waitpid(u.pid, nullptr, WNOHANG);
    u.pid = -1;
  }
  bool was_ready = u.ready;
  u.ready = false;
  u.server_capabilities = 0;
  u.status = "offline";
  u.din.clear();
  u.dout.clear();
  u.attached_phones.clear();
  u.watched_transcripts.clear();
  for (auto &[cid, conn] : conns)
    std::erase_if(conn->fleet_policy, [&](const auto &entry) {
      return entry.first.first == u.spec.name;
    });

  // Fail any pending jobs cleanly so phone clients never hang.
  auto old_pending = std::move(u.pending);
  u.pending.clear();
  std::set<Job *> notified;
  for (auto &[rid, pair] : old_pending) {
    auto &[jb, idx] = pair;
    jb->failed[idx] = true;
    if (jb->err_code.empty()) {
      jb->err_code = "io";
      jb->err_msg = "host " + u.spec.name + " disconnected";
    }
    if (jb->remaining > 0 && --jb->remaining == 0 && !notified.contains(jb.get())) {
      notified.insert(jb.get());
      if (jb->done)
        jb->done(*jb);
    }
  }

  if (schedule_retry) {
    bool has_fallback = u.spec.ssh_targets.size() > 1;
    if (has_fallback) {
      u.target_idx++;
      // Try fallback target quickly (500ms) if we haven't cycled all targets yet.
      bool quick = !was_ready && (u.target_idx % u.spec.ssh_targets.size()) != 0;
      u.next_retry_ms = now_ms() + uint64_t(quick ? 500 : u.backoff_ms);
    } else {
      u.next_retry_ms = now_ms() + uint64_t(u.backoff_ms);
    }
    if (was_ready)
      u.backoff_ms = 2000;
    else
      u.backoff_ms = std::min(15000, u.backoff_ms < 2000 ? 2000 : u.backoff_ms * 2);
  }
  if (was_ready)
    broadcast_json({{"type", "hosts.updated"}, {"hosts", hosts_json()}});
}

void Server::flush_upstream(Upstream &u) {
  while (!u.dout.empty() && u.fd.fd >= 0) {
    auto n = send(u.fd.fd, u.dout.data(), u.dout.size(), MSG_NOSIGNAL);
    if (n < 0 && errno == EINTR)
      continue;
    if (n < 0 && errno == EAGAIN)
      return;
    if (n <= 0) {
      disconnect_upstream(u, true);
      return;
    }
    u.dout.erase(u.dout.begin(), u.dout.begin() + n);
  }
}

void Server::on_upstream(Upstream &u, uint32_t events) {
  if (events & EPOLLOUT)
    flush_upstream(u);
  if (u.fd.fd < 0)
    return;
  if (events & (EPOLLIN | EPOLLHUP | EPOLLRDHUP | EPOLLERR)) {
    uint8_t block[65536];
    for (;;) {
      auto n = recv(u.fd.fd, block, sizeof block, 0);
      if (n < 0 && errno == EINTR)
        continue;
      if (n < 0 && errno == EAGAIN)
        break;
      if (n <= 0) {
        disconnect_upstream(u, true);
        return;
      }
      u.din.insert(u.din.end(), block, block + n);
    }
    size_t off = 0;
    try {
      while (u.din.size() - off >= 4) {
        auto data = std::span<const uint8_t>(u.din).subspan(off);
        size_t size = payload_size(data);
        if (data.size() < size + 4)
          break;
        auto p = decode(data.subspan(4, size));
        off += 4 + size;
        handle_upstream_packet(u, std::move(p));
        if (u.fd.fd < 0)
          return;
      }
    } catch (const std::exception &) {
      disconnect_upstream(u, true);
      return;
    }
    u.din.erase(u.din.begin(), u.din.begin() + std::ptrdiff_t(off));
  }
}

void Server::handle_upstream_packet(Upstream &u, Packet p) {
  if (!p.request_id.value) {
    handle_upstream_push(u, p.message);
    return;
  }
  auto it = u.pending.find(p.request_id.value);
  if (it == u.pending.end())
    return;
  auto [jb, idx] = it->second;
  u.pending.erase(it);
  if (auto *e = std::get_if<ErrorResponse>(&p.message)) {
    jb->failed[idx] = true;
    if (jb->err_code.empty()) {
      jb->err_code = error_name(e->code);
      jb->err_msg = e->message;
    }
  } else {
    jb->parts[idx] = std::move(p.message);
  }
  if (--jb->remaining == 0 && jb->done)
    jb->done(*jb);
}

void Server::handle_upstream_push(Upstream &u, Message &m) {
  const std::string &h = u.spec.name;
  auto push_frame = [&](const TerminalFrame &tf) {
    auto it = u.attached_phones.find(tf.session_id.value);
    if (it == u.attached_phones.end() || it->second.empty())
      return;
    json fj = frame_json(tf);
    fj["host"] = h;
    for (uint64_t cid : it->second) {
      if (auto cit = conns.find(cid);
          cit != conns.end() && cit->second->welcomed && !cit->second->dead)
        send_json(*cit->second, fj);
    }
  };
  std::visit(
      [&]<class T>(T &x) {
        if constexpr (std::is_same_v<T, TerminalFrame>) {
          push_frame(x);
        } else if constexpr (std::is_same_v<T, CompactTerminalFrame>) {
          push_frame(unpack_frame(x));
        } else if constexpr (std::is_same_v<T, EventSeqMarker> ||
                             std::is_same_v<T, Pong>) {
          // Protocol v5 control frames: ignored silently.
        } else if constexpr (std::is_same_v<T, TranscriptUpdate>) {
          auto it = u.watched_transcripts.find(x.path);
          if (it == u.watched_transcripts.end() || it->second.empty())
            return;
          json ev = transcript_update_json(x, h);
          ev["type"] = "transcript.update";
          for (uint64_t cid : it->second) {
            if (auto cit = conns.find(cid);
                cit != conns.end() && cit->second->welcomed && !cit->second->dead)
              send_json(*cit->second, ev);
          }
        } else if constexpr (std::is_same_v<T, WorkspaceStateUpdated>) {
          u.workspace = x.state;
          bool has_unreferenced_dead = false;
          for (const auto &[tsid, t] : u.terminals) {
            if (!t.alive) {
              bool still_ref = false;
              for (const auto &tab : x.state.tabs)
                for (const auto &n : tab.nodes)
                  if (!n.is_split && n.kind == PaneKind::Terminal &&
                      n.session_id.value == tsid)
                    still_ref = true;
              if (!still_ref) {
                has_unreferenced_dead = true;
                break;
              }
            }
          }
          if (has_unreferenced_dead) {
            std::string uname_copy = u.spec.name;
            upstream_job(
                u, "", nullptr, {TerminalList{}},
                [this, uname_copy](Job &jb) {
                  if (jb.failed[0])
                    return;
                  if (auto *up = find_upstream(uname_copy)) {
                    up->terminals.clear();
                    for (const auto &t :
                         std::get<TerminalListing>(jb.parts[0]).terminals)
                      up->terminals[t.session_id.value] = t;
                  }
                },
                true);
          }
          if (!u.ready)
            return;
          auto w = workspace_json(x.state);
          w["type"] = "workspace.updated";
          w["host"] = h;
          broadcast_json(w);
        } else if constexpr (std::is_same_v<T, TerminalStatusUpdate>) {
          u.flags[x.session_id.value] = {x.attention, x.unread};
          auto &ts = u.terminals[x.session_id.value];
          ts.session_id = x.session_id;
          ts.alive = x.alive;
          ts.exit_status = x.exit_status;
          if (!u.ready)
            return;
          broadcast_json({{"type", "terminal.summary"},
                          {"host", h},
                          {"session_id", x.session_id.value},
                          {"attention", x.attention},
                          {"unread", x.unread},
                          {"alive", x.alive},
                          {"exit_status", x.exit_status}});
        } else if constexpr (std::is_same_v<T, AgentStatusUpdate>) {
          u.agents[x.session_id.value] = x;
          if (!u.ready)
            return;
          json s{{"type", "terminal.summary"},
                 {"host", h},
                 {"session_id", x.session_id.value},
                 {"agent", agent_json(x)}};
          if (!x.harness.empty())
            s["harness"] = x.harness;
          if (x.state == AgentState::Blocked)
            s["attention"] = true;
          broadcast_json(s);
        } else if constexpr (std::is_same_v<T, TerminalExited>) {
          if (auto tit = u.terminals.find(x.session_id.value); tit != u.terminals.end()) {
            tit->second.alive = false;
            tit->second.exit_status = x.exit_code;
          }
          if (!u.ready)
            return;
          broadcast_json({{"type", "terminal.summary"},
                          {"host", h},
                          {"session_id", x.session_id.value},
                          {"alive", false},
                          {"exit_status", x.exit_code},
                          {"term_signal", x.term_signal}});
        } else if constexpr (std::is_same_v<T, PromptOpened>) {
          u.prompts[x.prompt_id] = x;
          if (!u.ready)
            return;
          json q = prompt_json(x);
          q["host"] = h;
          broadcast_json({{"type", "inbox.event"},
                          {"host", h},
                          {"event", "question.opened"},
                          {"question", q}});
        } else if constexpr (std::is_same_v<T, PromptResult>) {
          u.prompts.erase(x.prompt_id);
          if (!u.ready)
            return;
          broadcast_json({{"type", "inbox.event"},
                          {"host", h},
                          {"event", "question.resolved"},
                          {"prompt_id", x.prompt_id},
                          {"prompt_epoch", x.prompt_epoch},
                          {"status", x.status},
                          {"option_index", x.option_index}});
        } else if constexpr (std::is_same_v<T, TerminalSignal>) {
          if (!u.ready)
            return;
          if (x.kind == SignalKind::Notification || x.kind == SignalKind::Bell)
            broadcast_json({{"type", "inbox.event"},
                            {"host", h},
                            {"event", x.kind == SignalKind::Bell ? "bell" : "notification"},
                            {"session_id", x.session_id.value},
                            {"title", x.title},
                            {"body", x.body}});
        }
      },
      m);
}

json Server::hosts_json() const {
  json arr = json::array();
  for (const auto &u : upstreams) {
    json h{{"host", u->spec.name},
           {"daemon_id", u->hello.daemon_id.value},
           {"status", u->status},
           {"transport", u->transport.empty() ? (u->is_local ? "local" : "ssh") : u->transport}};
    if (!u->spec.color.empty())
      h["color"] = u->spec.color;
    arr.push_back(std::move(h));
  }
  return arr;
}

json Server::upstream_terminals_json(const Upstream &u) const {
  std::map<uint64_t, json> where;
  for (const auto &t : u.workspace.tabs)
    for (const auto &n : t.nodes)
      if (!n.is_split && n.session_id.value && !where.contains(n.session_id.value))
        where[n.session_id.value] = {{"tab_id", t.tab_id.value},
                                     {"space_id", t.space_id.value},
                                     {"title", !n.pane_name.empty() ? n.pane_name : t.title},
                                     {"pane_name", n.pane_name},
                                     {"tab_title", t.title},
                                     {"keep_harness", n.keep.harness}};
  json out = json::array();
  for (const auto &[sid, t] : u.terminals) {
    json item{{"host", u.spec.name},
              {"session_id", sid},
              {"cols", t.cols},
              {"rows", t.rows},
              {"alive", t.alive},
              {"exit_status", t.exit_status},
              {"generation", t.generation.value}};
    auto f = u.flags.find(sid);
    auto a = u.agents.find(sid);
    bool blocked = a != u.agents.end() && a->second.state == AgentState::Blocked;
    item["attention"] = blocked || (f != u.flags.end() && f->second.first);
    item["unread"] = f != u.flags.end() && f->second.second;
    if (a != u.agents.end())
      item["agent"] = agent_json(a->second);
    if (auto w = where.find(sid); w != where.end()) {
      item["tab_id"] = w->second["tab_id"];
      item["space_id"] = w->second["space_id"];
      item["title"] = w->second["title"];
      if (auto pn = w->second.value("pane_name", std::string{}); !pn.empty())
        item["pane_name"] = pn;
      if (auto tt = w->second.value("tab_title", std::string{}); !tt.empty())
        item["tab_title"] = tt;
      if (!item.contains("agent") || item["agent"]["harness"] == "")
        item["harness"] = w->second["keep_harness"];
    }
    if (item.contains("agent") && item["agent"]["harness"] != "")
      item["harness"] = item["agent"]["harness"];
    out.push_back(std::move(item));
  }
  return out;
}

void Server::broadcast_json(const json &j) {
  for (auto &[cid, cp] : conns) {
    if (cp->welcomed && !cp->dead && !cp->close_after_flush)
      send_json(*cp, j);
  }
}

void Server::send_fleet_welcome(Conn &c) {
  json spaces = json::array();
  json tabs = json::array();
  json terminals = json::array();
  json questions = json::array();
  uint64_t local_daemon_id = 0;
  uint16_t local_rev = protocol_version;
  uint64_t active_space = 0;
  for (const auto &u : upstreams) {
    if (u->is_local) {
      local_daemon_id = u->hello.daemon_id.value;
      local_rev = u->hello.version ? u->hello.version : protocol_version;
      active_space = u->workspace.active_space_id.value;
    }
    if (!u->ready)
      continue;
    auto wj = workspace_json(u->workspace);
    for (auto &sp : wj["spaces"]) {
      sp["host"] = u->spec.name;
      spaces.push_back(std::move(sp));
    }
    for (auto &tb : wj["tabs"]) {
      tb["host"] = u->spec.name;
      tabs.push_back(std::move(tb));
    }
    for (auto &tm : upstream_terminals_json(*u))
      terminals.push_back(std::move(tm));
    for (const auto &[pid, p] : u->prompts) {
      json q = prompt_json(p);
      q["host"] = u->spec.name;
      questions.push_back(std::move(q));
    }
  }
  json w{{"type", "welcome"},
         {"protocol", 1},
         {"server", "side2ctl ws-serve (fleet)"},
         {"host", host_name},
         {"daemon_id", local_daemon_id},
         {"daemon_revision", local_rev},
         {"sizing_policies", json::array({"desktop-primary", "follow-active"})},
         {"hosts", hosts_json()},
         {"active_space_id", active_space},
         {"spaces", std::move(spaces)},
         {"tabs", std::move(tabs)},
         {"terminals", std::move(terminals)},
         {"questions", std::move(questions)}};
  c.welcomed = true;
  send_json(c, w);
}

void Server::detach_phone_from_all(Conn &c) {
  for (auto &u : upstreams) {
    for (auto it = u->attached_phones.begin(); it != u->attached_phones.end();) {
      it->second.erase(c.cid);
      if (it->second.empty()) {
        uint64_t sid = it->first;
        it = u->attached_phones.erase(it);
        if (u->fd.fd >= 0 && u->ready)
          upstream_job(*u, "", nullptr, {TerminalDetach{{sid}}}, [](Job &) {}, true);
      } else {
        ++it;
      }
    }
    for (auto it = u->watched_transcripts.begin();
         it != u->watched_transcripts.end();) {
      it->second.erase(c.cid);
      if (it->second.empty()) {
        std::string path = it->first;
        it = u->watched_transcripts.erase(it);
        if (u->fd.fd >= 0 && u->ready &&
            u->hello.version >= wire_v5_server_revision &&
            (u->server_capabilities & WireCapTranscriptPush))
          upstream_job(*u, "", nullptr, {TranscriptUnwatch{std::move(path)}},
                       [](Job &) {}, true);
      } else {
        ++it;
      }
    }
  }
  c.fleet_policy.clear();
}

void Server::handle_fleet_json(Conn &c, const std::string &type, const json &id,
                               const json &j) {
  uint64_t cid = c.cid;
  auto u64 = [&](const char *k, uint64_t def = 0) -> uint64_t {
    if (!j.contains(k))
      return def;
    const auto &v = j[k];
    if (v.is_number_unsigned())
      return v.get<uint64_t>();
    if (v.is_number_integer() && v.get<int64_t>() >= 0)
      return uint64_t(v.get<int64_t>());
    if (v.is_string())
      return std::stoull(v.get<std::string>());
    throw std::invalid_argument(std::string("field ") + k + " must be a number");
  };
  auto str = [&](const char *k) -> std::string {
    return j.contains(k) && j[k].is_string() ? j[k].get<std::string>() : std::string{};
  };
  if (j.contains("host") && !j["host"].is_string()) {
    fail(c, type, id, "bad_request", "host must be a string");
    return;
  }
  const bool creating = is_create_request(type);
  auto target_upstream = [&]() -> Upstream * {
    std::string h = str("host");
    if (h.empty() && (creating || upstreams.size() != 1)) {
      fail(c, type, id, "bad_request", "host is required in aggregator mode");
      return nullptr;
    }
    auto *u = h.empty() ? upstreams.front().get() : find_upstream(h);
    if (!u) {
      fail(c, type, id, creating ? "bad_request" : "missing", "unknown host: " + h);
      return nullptr;
    }
    if (!u->ready || u->fd.fd < 0) {
      fail(c, type, id, "io", "host " + u->spec.name + " is " + u->status);
      return nullptr;
    }
    return u;
  };
  auto simple_on = [&](Upstream &u, Message m, std::function<json(Message &)> ok) {
    upstream_job(u, type, id, {std::move(m)}, [this, cid, ok](Job &jb) {
      auto cit = conns.find(cid);
      if (cit == conns.end() || cit->second->dead)
        return;
      auto &conn = *cit->second;
      if (jb.failed[0]) {
        fail(conn, jb.request, jb.id, jb.err_code, jb.err_msg);
        return;
      }
      respond(conn, jb.request, jb.id, ok(jb.parts[0]));
    });
  };
  auto ack = [](Message &) { return json::object(); };

  try {
    if (type == "ping") {
      respond(c, type, id, {{"pong", true}});
    } else if (type == "inbox.list") {
      std::string filter_host = str("host");
      std::vector<Upstream *> targets;
      if (!filter_host.empty()) {
        auto *u = target_upstream();
        if (!u)
          return;
        targets.push_back(u);
      } else {
        for (const auto &u : upstreams)
          if (u->ready && u->fd.fd >= 0)
            targets.push_back(u.get());
      }
      if (targets.empty()) {
        respond(c, type, id,
                {{"hosts", hosts_json()},
                 {"terminals", json::array()},
                 {"questions", json::array()}});
        return;
      }
      struct Fanout {
        size_t remaining{};
        json terminals = json::array();
        json questions = json::array();
      };
      auto fan = std::make_shared<Fanout>();
      fan->remaining = targets.size();
      for (Upstream *u : targets) {
        std::string uname = u->spec.name;
        upstream_job(
            *u, type, id,
            {TerminalList{}, AgentStatusList{}, PromptsRead{}, WorkspaceGet{}},
            [this, cid, uname, type, id, fan](Job &jb) {
              if (auto *up = find_upstream(uname)) {
                if (!jb.failed[0]) {
                  up->terminals.clear();
                  for (const auto &t : std::get<TerminalListing>(jb.parts[0]).terminals)
                    up->terminals[t.session_id.value] = t;
                }
                if (!jb.failed[1]) {
                  up->agents.clear();
                  for (const auto &a : std::get<AgentStatusListing>(jb.parts[1]).items)
                    up->agents[a.session_id.value] = a;
                }
                if (!jb.failed[2]) {
                  up->prompts.clear();
                  for (const auto &p : std::get<PromptListing>(jb.parts[2]).prompts)
                    up->prompts[p.prompt_id] = p;
                }
                if (!jb.failed[3])
                  up->workspace = std::get<WorkspaceState>(jb.parts[3]);
                for (auto &tm : upstream_terminals_json(*up))
                  fan->terminals.push_back(std::move(tm));
                for (const auto &[pid, p] : up->prompts) {
                  json q = prompt_json(p);
                  q["host"] = up->spec.name;
                  fan->questions.push_back(std::move(q));
                }
              }
              if (--fan->remaining == 0) {
                auto cit = conns.find(cid);
                if (cit == conns.end() || cit->second->dead)
                  return;
                respond(*cit->second, type, id,
                        {{"hosts", hosts_json()},
                         {"terminals", std::move(fan->terminals)},
                         {"questions", std::move(fan->questions)}});
              }
            },
            true);
      }
    } else if (creating) {
      if (auto *u = target_upstream())
        create_item(c, u, type, id, j);
    } else if (type == "workspace.get") {
      auto *u = target_upstream();
      if (!u)
        return;
      std::string uname = u->spec.name;
      simple_on(*u, WorkspaceGet{}, [uname](Message &m) {
        auto wj = workspace_json(std::get<WorkspaceState>(m));
        wj["host"] = uname;
        for (auto &sp : wj["spaces"]) sp["host"] = uname;
        for (auto &tb : wj["tabs"]) tb["host"] = uname;
        return wj;
      });
    } else if (type == "question.answer") {
      auto *u = target_upstream();
      if (!u)
        return;
      answer_question(c, u, id, j, u64("prompt_id"), u64("prompt_epoch"));
    } else if (type == "terminal.attach") {
      auto *u = target_upstream();
      if (!u)
        return;
      uint64_t sid = u64("session_id");
      std::string policy = str("sizing_policy");
      if (policy.empty())
        policy = "desktop-primary";
      if (policy != "desktop-primary" && policy != "follow-active") {
        fail(c, type, id, "bad_request", "sizing_policy must be desktop-primary or follow-active");
        return;
      }
      bool clear_flags =
          !(j.contains("clear_flags") && j["clear_flags"].is_boolean()) ||
          j["clear_flags"].get<bool>();
      std::vector<Message> parts{TerminalAttach{{sid}, {0}}};
      uint16_t cols = uint16_t(u64("cols")), rows = uint16_t(u64("rows"));
      if (policy == "follow-active" && cols >= 2 && rows >= 2 && cols <= 1000 && rows <= 1000)
        parts.push_back(TerminalResize{{sid}, cols, rows, uint16_t(u64("cell_w_px", 8)),
                                       uint16_t(u64("cell_h_px", 16))});
      if (clear_flags)
        parts.push_back(TerminalClearFlags{{sid}});
      std::string uname = u->spec.name;
      upstream_job(
          *u, type, id, std::move(parts),
          [this, cid, uname, sid, policy, daemon_id = u->hello.daemon_id.value](Job &jb) {
            auto cit = conns.find(cid);
            if (cit == conns.end() || cit->second->dead)
              return;
            auto &conn = *cit->second;
            if (jb.failed[0]) {
              fail(conn, jb.request, jb.id, jb.err_code, jb.err_msg);
              return;
            }
            auto *up = find_upstream(uname);
            if (!up || !up->ready || up->hello.daemon_id.value != daemon_id) {
              fail(conn, jb.request, jb.id, "io", "host disconnected during attach");
              return;
            }
            conn.fleet_policy[{uname, sid}] = {policy, daemon_id};
            up->attached_phones[sid].insert(cid);
            auto f = extract_terminal_frame(jb.parts[0]);
            respond(conn, jb.request, jb.id,
                    {{"host", uname},
                     {"session_id", sid},
                     {"sizing_policy", policy},
                     {"generation", f.generation.value},
                     {"cols", f.cols},
                     {"rows", f.rows}});
            auto snap = frame_json(f);
            snap["type"] = "terminal.snapshot";
            snap["host"] = uname;
            send_json(conn, snap);
          },
          true)->attaching = {sid};
    } else if (type == "terminal.detach") {
      auto *u = target_upstream();
      if (!u)
        return;
      uint64_t sid = u64("session_id");
      c.fleet_policy.erase({u->spec.name, sid});
      if (auto it = u->attached_phones.find(sid); it != u->attached_phones.end()) {
        it->second.erase(cid);
        if (it->second.empty()) {
          u->attached_phones.erase(it);
          upstream_job(*u, "", nullptr, {TerminalDetach{{sid}}}, [](Job &) {}, true);
        }
      }
      respond(c, type, id, json::object());
    } else if (type == "terminal.clear_flags") {
      auto *u = target_upstream();
      if (!u)
        return;
      uint64_t sid = u64("session_id");
      if (!sid) {
        fail(c, type, id, "bad_request", "session_id is required");
        return;
      }
      std::string uname = u->spec.name;
      upstream_job(
          *u, type, id, {TerminalClearFlags{{sid}}},
          [this, cid, uname, sid](Job &jb) {
            auto cit = conns.find(cid);
            if (cit == conns.end() || cit->second->dead)
              return;
            auto &conn = *cit->second;
            if (jb.failed[0])
              fail(conn, jb.request, jb.id, jb.err_code, jb.err_msg);
            else
              respond(conn, jb.request, jb.id,
                      {{"host", uname}, {"session_id", sid}});
          });
    } else if (type == "terminal.scrollback") {
      auto *u = target_upstream();
      if (!u)
        return;
      uint64_t sid = u64("session_id");
      if (!sid) {
        fail(c, type, id, "bad_request", "session_id is required");
        return;
      }
      auto start_row = uint32_t(std::min<uint64_t>(u64("start_row", 0), UINT32_MAX));
      auto max_rows = uint32_t(std::clamp<uint64_t>(u64("max_rows", 200), 1, 512));
      std::string uname = u->spec.name;
      upstream_job(
          *u, type, id, {TerminalScrollbackRead{{sid}, start_row, max_rows}},
          [this, cid, uname, start_row](Job &jb) {
            auto cit = conns.find(cid);
            if (cit == conns.end() || cit->second->dead)
              return;
            auto &conn = *cit->second;
            if (jb.failed[0])
              fail(conn, jb.request, jb.id, jb.err_code, jb.err_msg);
            else
              respond(conn, jb.request, jb.id,
                      scrollback_json(std::get<ScrollbackRows>(jb.parts[0]),
                                      start_row, uname));
          });
    } else if (type == "terminal.input" || type == "terminal.paste") {
      auto *u = target_upstream();
      if (!u)
        return;
      uint64_t sid = u64("session_id");
      std::string text = str("text");
      if (text.empty() || text.size() > 65536) {
        fail(c, type, id, "bad_request", "text must be 1..65536 bytes");
        return;
      }
      if (type == "terminal.paste")
        simple_on(*u, TerminalPaste{{sid}, std::move(text)}, ack);
      else
        simple_on(*u, TerminalInputBytes{{sid}, std::move(text)}, ack);
    } else if (type == "terminal.key") {
      auto *u = target_upstream();
      if (!u)
        return;
      uint64_t sid = u64("session_id");
      uint16_t mods = parse_mods(j.contains("mods") ? j["mods"] : json(nullptr));
      auto k = key_spec(str("key"), mods & GHOSTTY_MODS_SHIFT);
      if (!k.ok) {
        fail(c, type, id, "bad_request", "unknown key: " + str("key"));
        return;
      }
      simple_on(*u, TerminalKeyEvent{{sid}, k.key, 1, mods, k.utf8}, ack);
    } else if (type == "terminal.resize") {
      auto *u = target_upstream();
      if (!u)
        return;
      uint64_t sid = u64("session_id");
      auto it = c.fleet_policy.find({u->spec.name, sid});
      if (it == c.fleet_policy.end() || it->second.policy != "follow-active" ||
          it->second.daemon_id != u->hello.daemon_id.value) {
        fail(c, type, id, "sizing_policy",
             "resize is only honored after terminal.attach with sizing_policy "
             "\"follow-active\"; the desktop owns the size");
        return;
      }
      auto cols = u64("cols"), rows = u64("rows");
      if (cols < 2 || rows < 2 || cols > 1000 || rows > 1000) {
        fail(c, type, id, "bad_request", "cols/rows must be 2..1000");
        return;
      }
      simple_on(*u,
                TerminalResize{{sid}, uint16_t(cols), uint16_t(rows),
                               uint16_t(u64("cell_w_px", 8)), uint16_t(u64("cell_h_px", 16))},
                ack);
    } else if (type == "transcript.find") {
      auto *u = target_upstream();
      if (!u)
        return;
      std::string uname = u->spec.name;
      simple_on(*u,
                TranscriptFind{{u64("session_id")}, str("harness"), str("cwd"),
                               str("external_session_id")},
                [uname](Message &m) {
                  auto &p = std::get<TranscriptPath>(m);
                  return json{{"host", uname},
                              {"found", !p.path.empty()},
                              {"path", p.path},
                              {"harness", p.harness},
                              {"external_session_id", p.external_session_id}};
                });
    } else if (type == "transcript.tail") {
      auto *u = target_upstream();
      if (!u)
        return;
      std::string path = str("path");
      if (path.empty()) {
        fail(c, type, id, "bad_request", "path is required");
        return;
      }
      uint64_t offset = u64("offset");
      uint32_t max_bytes = uint32_t(std::min<uint64_t>(u64("max_bytes", 262144), max_tail_bytes));
      std::string uname = u->spec.name;
      simple_on(*u, TranscriptTail{path, offset, std::max<uint32_t>(4, max_bytes)},
                [uname](Message &m) {
                  auto &ch = std::get<TranscriptChunk>(m);
                  size_t keep = utf8_complete_prefix(ch.data);
                  uint64_t next = ch.next_offset - (ch.data.size() - keep);
                  ch.data.resize(keep);
                  return json{{"host", uname},
                              {"data", ch.data},
                              {"next_offset", next},
                              {"file_size", ch.file_size},
                              {"truncated", ch.truncated}};
                });
    } else if (type == "transcript.watch") {
      auto *u = target_upstream();
      if (!u)
        return;
      std::string path = str("path");
      if (path.empty()) {
        fail(c, type, id, "bad_request", "path is required");
        return;
      }
      if (u->hello.version < wire_v5_server_revision ||
          !(u->server_capabilities & WireCapTranscriptPush)) {
        fail(c, type, id, "version", "daemon does not support transcript push");
        return;
      }
      uint64_t offset = u64("offset");
      uint32_t max_bytes = uint32_t(
          std::clamp<uint64_t>(u64("max_bytes", 262144), 4, max_watch_bytes));
      std::string uname = u->spec.name;
      uint64_t daemon_id = u->hello.daemon_id.value;
      upstream_job(
          *u, type, id, {TranscriptWatch{path, offset, max_bytes}},
          [this, cid, uname, daemon_id, path](Job &jb) {
            auto cit = conns.find(cid);
            auto *up = find_upstream(uname);
            if (cit == conns.end() || cit->second->dead) {
              if (!jb.failed[0] && up && up->fd.fd >= 0 && up->ready &&
                  up->hello.daemon_id.value == daemon_id) {
                auto &upd = std::get<TranscriptUpdate>(jb.parts[0]);
                auto wit = up->watched_transcripts.find(upd.path);
                if (wit == up->watched_transcripts.end() || wit->second.empty())
                  upstream_job(*up, "", nullptr, {TranscriptUnwatch{upd.path}},
                               [](Job &) {}, true);
              }
              return;
            }
            auto &conn = *cit->second;
            if (jb.failed[0]) {
              fail(conn, jb.request, jb.id, jb.err_code, jb.err_msg);
              return;
            }
            if (!up || !up->ready || up->hello.daemon_id.value != daemon_id) {
              fail(conn, jb.request, jb.id, "io",
                   "host disconnected during transcript.watch");
              return;
            }
            auto &upd = std::get<TranscriptUpdate>(jb.parts[0]);
            up->watched_transcripts[upd.path].insert(cid);
            if (upd.path != path)
              up->watched_transcripts[path].insert(cid);
            respond(conn, jb.request, jb.id, transcript_update_json(upd, uname));
          });
    } else if (type == "transcript.unwatch") {
      auto *u = target_upstream();
      if (!u)
        return;
      std::string path = str("path");
      if (path.empty()) {
        fail(c, type, id, "bad_request", "path is required");
        return;
      }
      if (auto it = u->watched_transcripts.find(path);
          it != u->watched_transcripts.end()) {
        it->second.erase(cid);
        if (it->second.empty()) {
          u->watched_transcripts.erase(it);
          if (u->hello.version >= wire_v5_server_revision &&
              (u->server_capabilities & WireCapTranscriptPush))
            upstream_job(*u, "", nullptr, {TranscriptUnwatch{path}},
                         [](Job &) {}, true);
        }
      }
      respond(c, type, id, json::object());
    } else if (type == "image.fetch") {
      auto *u = target_upstream();
      if (!u)
        return;
      std::string path = str("path");
      if (path.empty()) {
        fail(c, type, id, "bad_request", "path is required");
        return;
      }
      if (u->hello.version < image_fetch_server_revision) {
        fail(c, type, id, "version", "daemon does not support image.fetch");
        return;
      }
      std::string cwd = str("cwd");
      uint64_t raw_max = u64("max_bytes", 2 * 1024 * 1024);
      uint32_t max_bytes =
          raw_max == 0
              ? uint32_t{2 * 1024 * 1024}
              : uint32_t(std::clamp<uint64_t>(raw_max, 1024, 4 * 1024 * 1024));
      std::string uname = u->spec.name;
      upstream_job(
          *u, type, id, {ImageFetch{std::move(path), std::move(cwd), max_bytes}},
          [this, cid, uname](Job &jb) {
            auto cit = conns.find(cid);
            if (cit == conns.end() || cit->second->dead)
              return;
            auto &conn = *cit->second;
            if (jb.failed[0]) {
              fail(conn, jb.request, jb.id, jb.err_code, jb.err_msg);
              return;
            }
            const auto &d = std::get<ImageData>(jb.parts[0]);
            json out{{"type", "image.data"},
                     {"host", uname},
                     {"path", d.path},
                     {"mime_type", d.mime_type},
                     {"data_base64", base64(d.bytes)},
                     {"mtime_ms", d.mtime_ms}};
            if (!jb.id.is_null())
              out["id"] = jb.id;
            send_json(conn, out);
          });
    } else if (type == "terminal.rename") {
      auto *u = target_upstream();
      if (!u)
        return;
      auto sid = u64("session_id");
      if (!sid) {
        fail(c, type, id, "bad_request", "session_id is required");
        return;
      }
      std::string name = str("name");
      if (name.size() > 256 || !valid_utf8(name)) {
        fail(c, type, id, "bad_request", "invalid terminal name");
        return;
      }
      if (u->hello.version < terminal_rename_server_revision) {
        fail(c, type, id, "version", "daemon does not support terminal.rename");
        return;
      }
      std::string uname = u->spec.name;
      upstream_job(
          *u, type, id, {TerminalRename{SessionId{sid}, name}},
          [this, cid, uname, sid, name](Job &jb) {
            auto cit = conns.find(cid);
            if (cit == conns.end() || cit->second->dead)
              return;
            auto &conn = *cit->second;
            if (jb.failed[0])
              fail(conn, jb.request, jb.id, jb.err_code, jb.err_msg);
            else
              respond(conn, jb.request, jb.id,
                      {{"host", uname}, {"session_id", sid}, {"name", name}});
          });
    } else if (type == "terminal.close") {
      auto *u = target_upstream();
      if (!u)
        return;
      auto sid = u64("session_id");
      if (!sid) {
        fail(c, type, id, "bad_request", "session_id is required");
        return;
      }
      auto sig = u64("signal", 0);
      if (sig >= 64) {
        fail(c, type, id, "bad_request", "invalid signal");
        return;
      }
      std::string uname = u->spec.name;
      c.fleet_policy.erase({uname, sid});
      if (auto it = u->attached_phones.find(sid); it != u->attached_phones.end()) {
        it->second.erase(cid);
        if (it->second.empty())
          u->attached_phones.erase(it);
      }
      upstream_job(
          *u, type, id, {TerminalClose{SessionId{sid}, int32_t(sig)}},
          [this, cid, uname, sid](Job &jb) {
            auto cit = conns.find(cid);
            if (cit == conns.end() || cit->second->dead)
              return;
            auto &conn = *cit->second;
            if (jb.failed[0])
              fail(conn, jb.request, jb.id, jb.err_code, jb.err_msg);
            else {
              if (auto *up = find_upstream(uname)) {
                if (auto tit = up->terminals.find(sid);
                    tit != up->terminals.end() && !tit->second.alive) {
                  up->terminals.erase(tit);
                  up->agents.erase(sid);
                  up->flags.erase(sid);
                }
              }
              respond(conn, jb.request, jb.id,
                      {{"host", uname}, {"session_id", sid}});
            }
          });
    } else if (type == "tab.rename") {
      auto *u = target_upstream();
      if (!u)
        return;
      auto tid = u64("tab_id");
      if (!tid) {
        fail(c, type, id, "bad_request", "tab_id is required");
        return;
      }
      auto title = trim(str("title"), " \t\r\n\v\f");
      if (title.empty() || title.size() > 256 || !valid_utf8(title)) {
        fail(c, type, id, "bad_request",
             "title must be 1..256 bytes of UTF-8 after trimming");
        return;
      }
      std::string uname = u->spec.name;
      upstream_job(
          *u, type, id, {WorkspaceGet{}},
          [this, cid, uname, type, id, tid, title](Job &jb) {
            auto cit = conns.find(cid);
            if (cit == conns.end() || cit->second->dead)
              return;
            auto &conn = *cit->second;
            if (jb.failed[0]) {
              fail(conn, jb.request, jb.id, jb.err_code, jb.err_msg);
              return;
            }
            const auto &ws = std::get<WorkspaceState>(jb.parts[0]);
            auto it = std::find_if(ws.tabs.begin(), ws.tabs.end(),
                                   [&](const auto &t) { return t.tab_id == TabId{tid}; });
            if (it == ws.tabs.end()) {
              fail(conn, type, id, "not_found", "unknown tab");
              return;
            }
            auto *up = find_upstream(uname);
            if (!up || up->fd.fd < 0) {
              fail(conn, type, id, "io", "upstream disconnected");
              return;
            }
            TabUpdate upd{it->tab_id, title, it->pinned, it->active_leaf,
                          it->nodes, it->labels, it->meta_json};
            if (!(up->server_capabilities & WireCapTabUpdateIfRevision)) {
              fail(conn, type, id, "version", "daemon lacks revision-checked workspace edits");
              return;
            }
            upstream_job(
                *up, type, id, {TabUpdateIfRevision{ws.workspace_rev, std::move(upd)}},
                [this, cid, uname, tid, title](Job &jb2) {
                  auto cit2 = conns.find(cid);
                  if (cit2 == conns.end() || cit2->second->dead)
                    return;
                  auto &conn2 = *cit2->second;
                  if (jb2.failed[0])
                    fail(conn2, jb2.request, jb2.id, jb2.err_code, jb2.err_msg);
                  else
                    respond(conn2, jb2.request, jb2.id,
                            {{"host", uname}, {"tab_id", tid}, {"title", title}});
                });
          });
    } else if (type == "space.rename") {
      auto *u = target_upstream();
      if (!u)
        return;
      auto spid = u64("space_id");
      if (!spid) {
        fail(c, type, id, "bad_request", "space_id is required");
        return;
      }
      auto name = trim(str("name"), " \t\r\n\v\f");
      if (name.empty() || name.size() > 128 || !valid_utf8(name)) {
        fail(c, type, id, "bad_request",
             "name must be 1..128 bytes of UTF-8 after trimming");
        return;
      }
      std::string uname = u->spec.name;
      upstream_job(
          *u, type, id, {WorkspaceGet{}},
          [this, cid, uname, type, id, spid, name](Job &jb) {
            auto cit = conns.find(cid);
            if (cit == conns.end() || cit->second->dead)
              return;
            auto &conn = *cit->second;
            if (jb.failed[0]) {
              fail(conn, jb.request, jb.id, jb.err_code, jb.err_msg);
              return;
            }
            const auto &ws = std::get<WorkspaceState>(jb.parts[0]);
            auto it = std::find_if(ws.spaces.begin(), ws.spaces.end(),
                                   [&](const auto &s) { return s.space_id == SpaceId{spid}; });
            if (it == ws.spaces.end()) {
              fail(conn, type, id, "not_found", "unknown space");
              return;
            }
            auto *up = find_upstream(uname);
            if (!up || up->fd.fd < 0) {
              fail(conn, type, id, "io", "upstream disconnected");
              return;
            }
            SpaceUpdate upd{it->space_id, name, it->cwd, it->active_tab_id,
                            it->labels, it->meta_json};
            if (!(up->server_capabilities & WireCapWorkspaceEdits)) {
              fail(conn, type, id, "version", "daemon lacks revision-checked workspace edits");
              return;
            }
            upstream_job(
                *up, type, id, {SpaceUpdateIfRevision{ws.workspace_rev, std::move(upd)}},
                [this, cid, uname, spid, name](Job &jb2) {
                  auto cit2 = conns.find(cid);
                  if (cit2 == conns.end() || cit2->second->dead)
                    return;
                  auto &conn2 = *cit2->second;
                  if (jb2.failed[0])
                    fail(conn2, jb2.request, jb2.id, jb2.err_code, jb2.err_msg);
                  else
                    respond(conn2, jb2.request, jb2.id,
                            {{"host", uname}, {"space_id", spid}, {"name", name}});
                });
          });
    } else if (type == "tab.close") {
      auto *u = target_upstream();
      if (!u)
        return;
      auto tid = u64("tab_id");
      if (!tid) {
        fail(c, type, id, "bad_request", "tab_id is required");
        return;
      }
      std::string uname = u->spec.name;
      upstream_job(
          *u, type, id, {TabClose{TabId{tid}}},
          [this, cid, uname, tid](Job &jb) {
            auto cit = conns.find(cid);
            if (cit == conns.end() || cit->second->dead)
              return;
            auto &conn = *cit->second;
            if (jb.failed[0])
              fail(conn, jb.request, jb.id, jb.err_code, jb.err_msg);
            else
              respond(conn, jb.request, jb.id,
                      {{"host", uname}, {"tab_id", tid}});
          });
    } else if (type == "space.delete") {
      auto *u = target_upstream();
      if (!u)
        return;
      auto spid = u64("space_id");
      if (!spid) {
        fail(c, type, id, "bad_request", "space_id is required");
        return;
      }
      std::string uname = u->spec.name;
      upstream_job(
          *u, type, id, {SpaceDelete{SpaceId{spid}}},
          [this, cid, uname, spid](Job &jb) {
            auto cit = conns.find(cid);
            if (cit == conns.end() || cit->second->dead)
              return;
            auto &conn = *cit->second;
            if (jb.failed[0])
              fail(conn, jb.request, jb.id, jb.err_code, jb.err_msg);
            else
              respond(conn, jb.request, jb.id,
                      {{"host", uname}, {"space_id", spid}});
          });
    } else {
      fail(c, type, id, "unknown_type", "unsupported request type: " + type);
    }
  } catch (const std::exception &e) {
    fail(c, type, id, "bad_request", e.what());
  }
}

int Server::run() {
  signal(SIGPIPE, SIG_IGN);
  struct sigaction sa{};
  sa.sa_handler = on_signal;
  sigemptyset(&sa.sa_mask);
  sigaction(SIGINT, &sa, nullptr);
  sigaction(SIGTERM, &sa, nullptr);
  char hn[HOST_NAME_MAX + 1]{};
  if (gethostname(hn, sizeof hn) == 0)
    host_name = hn;
  ep = Fd(epoll_create1(EPOLL_CLOEXEC));
  sys_check(ep.fd >= 0, "epoll_create1");
  bind_listener();
  watch(listener.fd, EPOLLIN, EPOLL_CTL_ADD);
  if (is_aggregator())
    init_upstreams();
  epoll_event events[64];
  while (!g_stop) {
    int n = epoll_wait(ep.fd, events, 64, is_aggregator() ? 250 : 1000);
    if (n < 0) {
      if (errno == EINTR)
        continue;
      sys_check(false, "epoll_wait");
    }
    // Check the current store before processing any ready phone frames.
    // epoll also wakes within a second to evict idle revoked connections.
    refresh_grants();
    for (int i = 0; i < n; ++i) {
      int fd = events[i].data.fd;
      if (fd == listener.fd) {
        accept_all();
        continue;
      }
      if (auto uit = upstream_by_fd.find(fd); uit != upstream_by_fd.end()) {
        on_upstream(*uit->second, events[i].events);
        continue;
      }
      auto bf = by_fd.find(fd);
      if (bf == by_fd.end())
        continue;
      auto it = conns.find(bf->second);
      if (it == conns.end())
        continue;
      auto &c = *it->second;
      if (c.expired())
        c.dead = true;
      if (c.dead)
        continue;
      try {
        if (fd == c.tcp.fd)
          on_tcp(c, events[i].events);
        else if (fd == c.daemon.fd)
          on_daemon(c, events[i].events);
      } catch (const std::exception &e) {
        std::cerr << "side2 phone bridge: client " << c.cid << ": " << e.what() << '\n';
        drop(c);
      }
    }
    if (is_aggregator()) {
      while (waitpid(-1, nullptr, WNOHANG) > 0) {}
      uint64_t now = now_ms();
      if (opt.fleet && now - last_config_check_ms >= 5000) {
        last_config_check_ms = now;
        reconcile_fleet_configs();
      }
      for (auto &u : upstreams) {
        if (u->fd.fd < 0 && u->next_retry_ms > 0 && now >= u->next_retry_ms)
          connect_upstream(*u);
        if (u->fd.fd >= 0) {
          flush_upstream(*u);
          rearm_upstream(*u);
        }
      }
      for (auto &[cid, cp] : conns) {
        auto &c = *cp;
        if (c.waiting_welcome && !c.dead && !c.welcomed) {
          bool any_connecting = false;
          bool local_ready = false;
          for (const auto &u : upstreams) {
            if (u->is_local && u->ready)
              local_ready = true;
            if (u->status == "connecting")
              any_connecting = true;
          }
          if ((!any_connecting && local_ready) || now >= c.welcome_deadline_ms) {
            c.waiting_welcome = false;
            send_fleet_welcome(c);
          }
        }
      }
    }
    // Flush what the handlers queued, then reap closed connections.
    for (auto it = conns.begin(); it != conns.end();) {
      auto &c = *it->second;
      if (c.expired())
        c.dead = true;
      if (!c.dead) {
        if (!is_aggregator())
          flush_daemon(c);
        flush_tcp(c);
      }
      if (c.dead && c.daemon.fd >= 0 && c.tcp.fd >= 0 &&
          std::any_of(c.pending.begin(), c.pending.end(), [](const auto &entry) {
            return is_create_request(entry.second.first->request);
          })) {
        // A phone can disconnect between terminal creation and tab persistence.
        // Finish its accepted operations on the existing single-host daemon socket.
        by_fd.erase(c.tcp.fd);
        c.tcp = Fd{};
        c.out.clear();
        if (!c.watched_transcripts.empty()) {
          if (c.hello.version >= wire_v5_server_revision &&
              (c.server_capabilities & WireCapTranscriptPush)) {
            for (const auto &p : c.watched_transcripts)
              job(c, "", nullptr, {TranscriptUnwatch{p}}, [](Job &) {}, true);
          }
          c.watched_transcripts.clear();
        }
        c.dead = c.close_after_flush = c.daemon_paused = false;
        c.drain_deadline_ms = now_ms() + 30000;
      }
      if (c.drain_deadline_ms && ((c.pending.empty() && c.dout.empty()) ||
                                  c.daemon.fd < 0 || now_ms() >= c.drain_deadline_ms))
        c.dead = true;
      if (c.dead) {
        if (is_aggregator())
          detach_phone_from_all(c);
        for (int fd : {c.tcp.fd, c.daemon.fd})
          if (fd >= 0) {
            epoll_ctl(ep.fd, EPOLL_CTL_DEL, fd, nullptr);
            by_fd.erase(fd);
          }
        it = conns.erase(it);
        continue;
      }
      rearm(c);
      ++it;
    }
    if (is_aggregator()) {
      for (auto &u : upstreams) {
        if (u->fd.fd >= 0) {
          flush_upstream(*u);
          rearm_upstream(*u);
        }
      }
    }
  }
  std::cout << "side2 phone bridge: stopped" << std::endl;
  return 0;
}

void usage() {
  std::cerr << "usage: side2ctl ws-serve [--listen ADDR:PORT] [--token TOKEN | "
               "--token-file PATH]\n"
               "                        [--socket SIDE2D_SOCKET] [--fleet] "
               "[--peer NAME=unix:SOCK|ssh:TARGET] [--print-token] [--allow-query-token]\n"
               "  [--tls-cert CHAIN --tls-key KEY] [--allow-cleartext-ws]\n"
               "  default listen 127.0.0.1:8782 (pass your Tailscale IP or "
               "0.0.0.0 explicitly)\n"
               "  --fleet aggregates local side2d + peers from fleet.lua/hosts.lua\n"
               "  default token file "
            << default_token_path() << " (created 0600 if missing)\n";
}

} // namespace

int ws_serve_main(int argc, char **argv, const std::string &socket_path) {
  Options o;
  o.socket = socket_path;
  try {
    for (int i = 0; i < argc; ++i) {
      std::string a = argv[i];
      auto value = [&]() -> std::string {
        if (i + 1 >= argc)
          throw std::runtime_error(a + " needs a value");
        return argv[++i];
      };
      if (a == "--listen")
        o.listen = value();
      else if (a == "--token")
        o.token = value();
      else if (a == "--token-file")
        o.token_file = value();
      else if (a == "--socket")
        o.socket = value();
      else if (a == "--state-dir")
        o.state_dir = value();
      else if (a == "--tls-cert")
        o.tls_cert = value();
      else if (a == "--tls-key")
        o.tls_key = value();
      else if (a == "--allow-cleartext-ws")
        o.allow_cleartext = true;
      else if (a == "--allow-query-token")
        o.allow_query_token = true;
      else if (a == "--print-token")
        o.print_token = true;
      else if (a == "--fleet")
        o.fleet = true;
      else if (a == "--no-fleet")
        o.fleet = false;
      else if (a == "--peer") {
        std::string spec = value();
        auto eq = spec.find('=');
        if (eq == spec.npos || eq == 0 || eq + 1 >= spec.size())
          throw std::runtime_error("--peer expects NAME=unix:SOCK or NAME=ssh:TARGET");
        PeerSpec p;
        p.name = spec.substr(0, eq);
        std::string rhs = spec.substr(eq + 1);
        if (rhs.rfind("unix:", 0) == 0)
          p.socket_path = rhs.substr(5);
        else if (rhs.rfind("ssh:", 0) == 0)
          p.ssh_targets.push_back(rhs.substr(4));
        else if (!rhs.empty() && rhs[0] == '/')
          p.socket_path = rhs;
        else
          p.ssh_targets.push_back(rhs);
        o.cli_peers.push_back(std::move(p));
      } else if (a == "--help" || a == "-h") {
        usage();
        return 0;
      } else
        throw std::runtime_error("unknown ws-serve option: " + a);
    }
    if (!o.token.empty() && !o.token_file.empty())
      throw std::runtime_error("use either --token or --token-file, not both");
    std::string token = o.token;
    if (token.empty()) {
      if (o.token_file.empty())
        o.token_file = default_token_path();
      token = load_token(o.token_file);
    } else if (token.size() < 16) {
      throw std::runtime_error("--token must be at least 16 characters");
    }
    if (o.print_token)
      std::cout << "side2 phone bridge: token " << token << std::endl;
    Server s(o, token);
    return s.run();
  } catch (const std::exception &e) {
    std::cerr << "side2ctl ws-serve: " << e.what() << '\n';
    usage();
    return 1;
  }
}

} // namespace side2::phone
