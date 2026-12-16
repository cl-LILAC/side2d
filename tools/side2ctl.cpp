#include "daemon/agent_status.hpp"
#include "shared/io.hpp"
#include "tools/ws_bridge.hpp"
#include <algorithm>
#include <array>
#include <cctype>
#include <chrono>
#include <csignal>
#include <cstring>
#include <deque>
#include <fcntl.h>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <nlohmann/json.hpp>
#include <poll.h>
#include <sstream>
#include <sys/random.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <unistd.h>

using namespace side2;
int mcp_bridge(side2::Fd sock, std::string socket_path, uint16_t hello_version,
               std::string client_name, std::string profile = "default",
               std::string token_file = {});

namespace {
void set_nonblock(int fd) {
  int flags = fcntl(fd, F_GETFL, 0);
  if (flags >= 0)
    fcntl(fd, F_SETFL, flags | O_NONBLOCK);
}

std::string cell_utf8(const Cell &c) {
  std::string out;
  for (uint32_t cp : c.grapheme) {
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
  return out.empty() ? " " : out;
}

std::string row_plain(const Row &row) {
  std::string line;
  for (const auto &c : row.cells) {
    if (c.wide >= 2)
      continue;
    line += cell_utf8(c);
  }
  while (!line.empty() && line.back() == ' ')
    line.pop_back();
  return line;
}

int stdio_connect_bridge(int sock_fd) {
  signal(SIGPIPE, SIG_IGN);
  set_nonblock(STDIN_FILENO);
  set_nonblock(STDOUT_FILENO);
  set_nonblock(sock_fd);

  std::deque<char> to_sock, to_out;
  bool in_eof = false, sock_eof = false;
  constexpr size_t kHighWater = 1 << 20;
  std::array<char, 32768> buf{};

  while (!(in_eof && to_sock.empty()) && !(sock_eof && to_out.empty())) {
    pollfd pfds[3]{};
    pfds[0].fd = (!in_eof && to_sock.size() < kHighWater) ? STDIN_FILENO : -1;
    pfds[0].events = POLLIN;
    pfds[1].fd = sock_fd;
    pfds[1].events =
        ((!sock_eof && to_out.size() < kHighWater) ? POLLIN : 0) |
        (!to_sock.empty() ? POLLOUT : 0);
    pfds[2].fd = !to_out.empty() ? STDOUT_FILENO : -1;
    pfds[2].events = POLLOUT;

    int rc = poll(pfds, 3, -1);
    if (rc < 0) {
      if (errno == EINTR)
        continue;
      return 1;
    }

    if (pfds[0].fd >= 0 && (pfds[0].revents & (POLLIN | POLLHUP | POLLERR))) {
      ssize_t n = read(STDIN_FILENO, buf.data(), buf.size());
      if (n > 0)
        to_sock.insert(to_sock.end(), buf.data(), buf.data() + n);
      else if (n == 0 || (errno != EAGAIN && errno != EINTR))
        in_eof = true;
    }

    if (pfds[1].revents & (POLLIN | POLLHUP | POLLERR)) {
      ssize_t n = read(sock_fd, buf.data(), buf.size());
      if (n > 0)
        to_out.insert(to_out.end(), buf.data(), buf.data() + n);
      else if (n == 0 || (errno != EAGAIN && errno != EINTR))
        sock_eof = true;
    }

    if (!to_sock.empty() && (pfds[1].revents & POLLOUT)) {
      size_t chunk = std::min(to_sock.size(), buf.size());
      for (size_t k = 0; k < chunk; ++k)
        buf[k] = to_sock[k];
      ssize_t n = write(sock_fd, buf.data(), chunk);
      if (n > 0)
        to_sock.erase(to_sock.begin(), to_sock.begin() + n);
      else if (n < 0 && errno != EAGAIN && errno != EINTR)
        return 1;
    }

    if (!to_out.empty() && (pfds[2].revents & (POLLOUT | POLLERR | POLLHUP))) {
      size_t chunk = std::min(to_out.size(), buf.size());
      for (size_t k = 0; k < chunk; ++k)
        buf[k] = to_out[k];
      ssize_t n = write(STDOUT_FILENO, buf.data(), chunk);
      if (n > 0)
        to_out.erase(to_out.begin(), to_out.begin() + n);
      else if (n < 0 && errno != EAGAIN && errno != EINTR)
        return 1;
    }
  }
  return 0;
}

void usage() {
  throw std::runtime_error(
      "commands:\n"
      "  connect | mcp [--profile NAME] [--token-file PATH] | status | "
      "activity\n"
      "  term-list | term-new [program args...] | term-rename <id> [name]\n"
      "  buf-list | buf-open [path]\n"
      "  space ls | space new <name> [--cwd DIR] | space rm <id>\n"
      "  tab ls [--space ID] | tab new [--space ID] [--title T] [--cwd DIR] "
      "[--cmd ...] | tab close <id>\n"
      "  run [--space ID] [--cwd DIR] [--title T] [--label k=v] [--keep] "
      "[--bg] <cmd...>\n"
      "  read <session_id> [--lines N]\n"
      "  send [--safe] [--force] <session_id> <text> | interrupt <session_id>\n"
      "  report-agent <session_id|env> --state "
      "<working|idle|blocked|unknown|exited> [--source S] [--detail D] "
      "[--harness H] [--external-id ID | --external-id-from-hook] [--seq N]\n"
      "  wait <session_id> [--timeout SEC]\n"
      "  hook-install <claude|codex|agy> [--dry-run] [--config-path PATH]\n"
      "  mcp-install <claude|codex|agy> [--profile NAME] [--dry-run] "
      "[--config-path PATH]\n"
      "  register-session <session_id> --harness <name> --external-id <id> "
      "[--cwd DIR]\n"
      "  fleet [list [--json] | reconnect <id>]\n"
      "  token issue <label> --scopes <csv> [--space <name-or-id>] "
      "[--session <id>] [--host <id>] [--ttl <dur>] [--v1-only] [--json]\n"
      "  token list [--json] | token revoke <token_id> [--json]\n"
      "  mesh identity [--json] | mesh list [--json] | mesh revoke <peer_id_or_fp>\n"
      "  mesh invite --label <name> [--scopes <csv>] [--ttl <dur>] [--addr <host:port>] [--json]\n"
      "  mesh join [<uri>] [--invite-file <path>] [--label <name>] [--scopes <csv>] [--json]\n"
      "  mesh ping <peer_id_or_fp> [--addr <host:port>] [--fp <hex>] [--json]\n"
      "  ws-serve [--listen ADDR:PORT] [--token TOK | --token-file PATH] "
      "[--socket SOCK] [--state-dir DIR] [--print-token]\n"
      "           Phone Protocol v1 WebSocket bridge (docs/PHONE_PROTOCOL.md)");
}

std::string trim_ascii_ctl(std::string_view sv) {
  size_t a = 0, b = sv.size();
  while (a < b && std::isspace(static_cast<unsigned char>(sv[a])))
    ++a;
  while (b > a && std::isspace(static_cast<unsigned char>(sv[b - 1])))
    --b;
  return std::string(sv.substr(a, b - a));
}

std::string read_secret_file_ctl(const std::string &path) {
  std::ifstream in(path, std::ios::binary);
  if (!in)
    throw std::runtime_error("cannot open file: " + path);
  std::string raw((std::istreambuf_iterator<char>(in)), {});
  if (raw.size() > 8192)
    throw std::runtime_error("file exceeds 8192 bytes: " + path);
  std::string trimmed = trim_ascii_ctl(raw);
  if (trimmed.empty())
    throw std::runtime_error("file is empty: " + path);
  return trimmed;
}

uint64_t parse_ttl_ms(std::string_view raw) {
  std::string s = trim_ascii_ctl(raw);
  if (s.empty())
    throw std::runtime_error("empty --ttl value");
  uint64_t mult = 1000ULL; // default seconds
  if (s.ends_with("ms")) {
    mult = 1ULL;
    s.resize(s.size() - 2);
  } else if (s.ends_with("s") || s.ends_with("S")) {
    mult = 1000ULL;
    s.pop_back();
  } else if (s.ends_with("m") || s.ends_with("M")) {
    mult = 60ULL * 1000ULL;
    s.pop_back();
  } else if (s.ends_with("h") || s.ends_with("H")) {
    mult = 3600ULL * 1000ULL;
    s.pop_back();
  } else if (s.ends_with("d") || s.ends_with("D")) {
    mult = 86400ULL * 1000ULL;
    s.pop_back();
  }
  if (s.empty())
    throw std::runtime_error("invalid --ttl value: " + std::string(raw));
  for (char c : s) {
    if (c < '0' || c > '9')
      throw std::runtime_error("invalid --ttl value: " + std::string(raw));
  }
  uint64_t n = std::stoull(s);
  if (n > UINT64_MAX / mult)
    throw std::runtime_error("--ttl overflow: " + std::string(raw));
  return n * mult;
}

std::string url_decode_ctl(std::string_view sv) {
  auto hex_val = [](char c) -> int {
    if (c >= '0' && c <= '9')
      return c - '0';
    if (c >= 'a' && c <= 'f')
      return 10 + (c - 'a');
    if (c >= 'A' && c <= 'F')
      return 10 + (c - 'A');
    return -1;
  };
  std::string out;
  out.reserve(sv.size());
  for (size_t i = 0; i < sv.size(); ++i) {
    if (sv[i] == '%' && i + 2 < sv.size()) {
      int hi = hex_val(sv[i + 1]);
      int lo = hex_val(sv[i + 2]);
      if (hi >= 0 && lo >= 0) {
        out.push_back(char((hi << 4) | lo));
        i += 2;
        continue;
      }
    }
    if (sv[i] == '+')
      out.push_back(' ');
    else
      out.push_back(sv[i]);
  }
  return out;
}

struct ParsedMeshUri {
  std::string addr;
  std::string fp;
  std::string invite_id;
  std::string secret;
};

ParsedMeshUri parse_mesh_join_uri(std::string_view raw) {
  std::string s = trim_ascii_ctl(raw);
  constexpr std::string_view kPrefix = "side2://mesh-join";
  if (!s.starts_with(kPrefix))
    throw std::runtime_error(
        "invalid mesh invite URI (expected side2://mesh-join?...)");
  auto q = s.find('?');
  if (q == std::string::npos)
    throw std::runtime_error("mesh invite URI missing query parameters");
  std::string_view qs = std::string_view(s).substr(q + 1);
  ParsedMeshUri out;
  size_t pos = 0;
  while (pos < qs.size()) {
    size_t amp = qs.find('&', pos);
    std::string_view pair = amp == std::string_view::npos
                                ? qs.substr(pos)
                                : qs.substr(pos, amp - pos);
    pos = amp == std::string_view::npos ? qs.size() : amp + 1;
    size_t eq = pair.find('=');
    if (eq == std::string_view::npos)
      continue;
    std::string k = url_decode_ctl(pair.substr(0, eq));
    std::string v = url_decode_ctl(pair.substr(eq + 1));
    if (k == "addr")
      out.addr = std::move(v);
    else if (k == "fp" || k == "fingerprint")
      out.fp = std::move(v);
    else if (k == "invite" || k == "invite_id")
      out.invite_id = std::move(v);
    else if (k == "token" || k == "secret")
      out.secret = std::move(v);
  }
  if (out.addr.empty() || out.fp.empty() || out.invite_id.empty() ||
      out.secret.empty()) {
    throw std::runtime_error(
        "mesh invite URI missing required fields (addr, fp, invite, token)");
  }
  return out;
}

std::string derive_ws_unix_path(const std::string &ipc_sock_path,
                                const std::string &explicit_ws_sock) {
  if (!explicit_ws_sock.empty())
    return explicit_ws_sock;
  if (const char *env = getenv("SIDE2_WS_UNIX"); env && *env)
    return env;
  return (std::filesystem::path(ipc_sock_path).parent_path() / "ws.sock")
      .string();
}

void write_all_ctl(int fd, std::span<const uint8_t> data) {
  size_t off = 0;
  while (off < data.size()) {
    ssize_t n = send(fd, data.data() + off, data.size() - off, MSG_NOSIGNAL);
    if (n < 0 && errno == EINTR)
      continue;
    if (n <= 0)
      throw std::runtime_error("ws_v2 send failed");
    off += size_t(n);
  }
}

void send_ws_masked_frame(int fd, uint8_t opcode, std::string_view payload) {
  uint8_t mask[4]{};
  if (getrandom(mask, sizeof(mask), 0) != sizeof(mask))
    throw std::runtime_error("getrandom failed for ws mask");
  std::vector<uint8_t> frame;
  frame.reserve(14 + payload.size());
  frame.push_back(uint8_t(0x80 | (opcode & 0x0f)));
  size_t len = payload.size();
  if (len < 126) {
    frame.push_back(uint8_t(0x80 | len));
  } else if (len <= 0xffff) {
    frame.push_back(uint8_t(0x80 | 126));
    frame.push_back(uint8_t((len >> 8) & 0xff));
    frame.push_back(uint8_t(len & 0xff));
  } else {
    frame.push_back(uint8_t(0x80 | 127));
    for (int b = 7; b >= 0; --b)
      frame.push_back(uint8_t((uint64_t(len) >> (b * 8)) & 0xff));
  }
  frame.insert(frame.end(), mask, mask + 4);
  for (size_t k = 0; k < len; ++k)
    frame.push_back(uint8_t(uint8_t(payload[k]) ^ mask[k & 3]));
  write_all_ctl(fd, frame);
}

std::pair<uint8_t, std::string> read_ws_frame(int fd, std::string &buf) {
  auto ensure = [&](size_t need) {
    uint8_t tmp[8192];
    while (buf.size() < need) {
      ssize_t n = recv(fd, tmp, sizeof(tmp), 0);
      if (n < 0 && errno == EINTR)
        continue;
      if (n <= 0)
        throw std::runtime_error("ws_v2 connection closed unexpectedly");
      buf.append(reinterpret_cast<const char *>(tmp), size_t(n));
    }
  };
  ensure(2);
  uint8_t b0 = uint8_t(buf[0]);
  uint8_t b1 = uint8_t(buf[1]);
  uint8_t op = b0 & 0x0f;
  uint64_t plen = b1 & 0x7f;
  size_t hdr = 2;
  if (plen == 126) {
    ensure(4);
    plen = (uint64_t(uint8_t(buf[2])) << 8) | uint64_t(uint8_t(buf[3]));
    hdr = 4;
  } else if (plen == 127) {
    ensure(10);
    plen = 0;
    for (int k = 0; k < 8; ++k)
      plen = (plen << 8) | uint64_t(uint8_t(buf[2 + k]));
    hdr = 10;
  }
  bool masked = (b1 & 0x80) != 0;
  size_t total = hdr + (masked ? 4 : 0) + size_t(plen);
  ensure(total);
  std::string out(buf.data() + hdr + (masked ? 4 : 0), size_t(plen));
  if (masked) {
    for (size_t k = 0; k < out.size(); ++k)
      out[k] = char(uint8_t(out[k]) ^ uint8_t(buf[hdr + (k & 3)]));
  }
  buf.erase(0, total);
  return {op, std::move(out)};
}

nlohmann::json ws_v2_call(const std::string &ws_sock_path,
                          const std::string &method,
                          const nlohmann::json &params) {
  Fd fd = connect_local(ws_sock_path);
  timeval tv{10, 0};
  setsockopt(fd.fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
  setsockopt(fd.fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof tv);

  std::string upgrade =
      "GET /v2 HTTP/1.1\r\n"
      "Host: localhost\r\n"
      "Upgrade: websocket\r\n"
      "Connection: Upgrade\r\n"
      "Sec-WebSocket-Key: dGhlIHNhbXBsZSBub25jZQ==\r\n"
      "Sec-WebSocket-Version: 13\r\n"
      "Sec-WebSocket-Protocol: side2.v2\r\n\r\n";
  write_all_ctl(fd.fd, std::span<const uint8_t>(
                           reinterpret_cast<const uint8_t *>(upgrade.data()),
                           upgrade.size()));

  std::string buf;
  uint8_t tmp[4096];
  size_t hdr_end = std::string::npos;
  while ((hdr_end = buf.find("\r\n\r\n")) == std::string::npos) {
    ssize_t n = recv(fd.fd, tmp, sizeof(tmp), 0);
    if (n < 0 && errno == EINTR)
      continue;
    if (n <= 0)
      throw std::runtime_error("ws_v2 handshake closed unexpectedly");
    buf.append(reinterpret_cast<const char *>(tmp), size_t(n));
    if (buf.size() > 16384)
      throw std::runtime_error("ws_v2 handshake header too large");
  }
  std::string head = buf.substr(0, hdr_end);
  buf.erase(0, hdr_end + 4);
  if (head.find(" 101 ") == std::string::npos) {
    auto eol = head.find("\r\n");
    throw std::runtime_error("ws_v2 upgrade rejected: " +
                             head.substr(0, eol));
  }

  // Send request immediately (Welcome arrives first and is skipped below).
  nlohmann::json req{
      {"id", 1},
      {"type", method},
      {"payload", params},
  };
  send_ws_masked_frame(fd.fd, 0x1, req.dump());

  for (;;) {
    auto [op, payload] = read_ws_frame(fd.fd, buf);
    if (op == 0x9) {
      send_ws_masked_frame(fd.fd, 0xA, payload);
      continue;
    }
    if (op == 0x8)
      throw std::runtime_error("ws_v2 closed before response");
    if (op != 0x1)
      continue;
    auto msg = nlohmann::json::parse(payload);
    if (msg.value("type", "") != "response")
      continue;
    if (!msg.contains("id") || msg["id"] != 1)
      continue;
    if (!msg.value("ok", false)) {
      std::string emsg = "request failed";
      if (msg.contains("error") && msg["error"].is_object())
        emsg = msg["error"].value("message", emsg);
      throw std::runtime_error(emsg);
    }
    return msg.value("payload", nlohmann::json::object());
  }
}

void validate_mcp_profile(std::string_view profile) {
  if (profile.empty() || profile.size() > 64 || profile.front() == '.')
    throw std::runtime_error("invalid MCP profile name: " +
                             std::string(profile));
  for (unsigned char ch : profile) {
    if (!(std::isalnum(ch) || ch == '-' || ch == '_' || ch == '.'))
      throw std::runtime_error("invalid MCP profile name: " +
                               std::string(profile));
  }
}

int install_mcp_config(const std::string &harness, bool dry_run,
                       std::string config_path, std::string profile) {
  if (!profile.empty())
    validate_mcp_profile(profile);
  const char *home = getenv("HOME");
  std::string h = home ? home : ".";
  std::string bin = "side2ctl";
  if (std::filesystem::exists(h + "/.local/bin/side2ctl"))
    bin = h + "/.local/bin/side2ctl";
  nlohmann::json mcp_args = nlohmann::json::array({"mcp"});
  if (!profile.empty()) {
    mcp_args.push_back("--profile");
    mcp_args.push_back(profile);
  }
  if (harness == "codex") {
    if (config_path.empty())
      config_path = h + "/.codex/config.toml";
    std::string raw;
    if (std::filesystem::exists(config_path)) {
      std::ifstream in(config_path);
      raw.assign((std::istreambuf_iterator<char>(in)), {});
    }
    const std::string header = "[mcp_servers.side2]";
    const std::string transport = "command = " + nlohmann::json(bin).dump() +
                                  "\nargs = " + mcp_args.dump() + "\n";
    const std::string runtime =
        "env_vars = [\"XDG_RUNTIME_DIR\", \"SIDE2_SOCKET\", "
        "\"SIDE2_SESSION_ID\", \"SIDE2_MCP_PROFILE\", "
        "\"SIDE2_MCP_TOKEN_FILE\"]\n";
    std::istringstream lines(raw);
    std::string line;
    bool found = false;
    size_t offset = 0;
    while (std::getline(lines, line)) {
      offset += line.size() + 1;
      // Ignore indentation and trailing TOML comments on a table header.
      const auto comment = line.find('#');
      if (comment != line.npos)
        line.erase(comment);
      const auto first = line.find_first_not_of(" \t\r");
      const auto last = line.find_last_not_of(" \t\r");
      if (first != line.npos && line.compare(first, last - first + 1, header) == 0) {
        found = true;
        break;
      }
    }
    if (!found) {
      if (!raw.empty() && raw.back() != '\n') raw.push_back('\n');
      raw += "\n" + header + "\n" + transport + runtime;
    } else {
      size_t sec_start = std::min(offset, raw.size());
      size_t sec_end = raw.find("\n[", sec_start);
      if (sec_end == std::string::npos)
        sec_end = raw.size();
      else
        sec_end += 1; // keep leading newline before next table header
      std::string section = raw.substr(sec_start, sec_end - sec_start);
      if (section.starts_with(transport)) {
        // Upgrade an existing generated stanza while preserving custom env lists.
        if (section.find("env_vars") == std::string::npos)
          raw.insert(sec_start + transport.size(), runtime);
      } else if (!profile.empty()) {
        // Update args line in existing stanza when an explicit --profile is requested.
        std::string new_args = "args = " + mcp_args.dump() + "\n";
        auto args_pos = section.find("args = ");
        if (args_pos != std::string::npos) {
          auto eol = section.find('\n', args_pos);
          size_t line_end = eol == std::string::npos ? section.size() : eol + 1;
          section.replace(args_pos, line_end - args_pos, new_args);
        } else {
          section = transport + section;
        }
        if (section.find("env_vars") == std::string::npos)
          section += runtime;
        raw.replace(sec_start, sec_end - sec_start, section);
      }
    }
    if (dry_run) {
      std::cout << "# dry-run target: " << config_path << "\n" << raw;
      return 0;
    }
    std::filesystem::path p(config_path);
    if (p.has_parent_path())
      std::filesystem::create_directories(p.parent_path());
    std::string tmp = config_path + ".side2tmp";
    {
      std::ofstream out(tmp, std::ios::binary | std::ios::trunc);
      out << raw;
      if (!out)
        throw std::runtime_error("failed writing " + tmp);
    }
    if (std::filesystem::exists(p))
      std::filesystem::permissions(tmp, std::filesystem::status(p).permissions());
    std::filesystem::rename(tmp, config_path);
    std::cout << "installed SIDE2 MCP server for codex -> " << config_path
              << "\n";
    return 0;
  }
  if (config_path.empty()) {
    if (harness == "claude")
      config_path = h + "/.claude.json";
    else if (harness == "agy")
      config_path = h + "/.gemini/config/mcp_config.json";
    else
      throw std::runtime_error("unknown harness (expected claude|codex|agy): " +
                               harness);
  }
  nlohmann::json root = nlohmann::json::object();
  if (std::filesystem::exists(config_path)) {
    std::ifstream in(config_path);
    std::string raw((std::istreambuf_iterator<char>(in)), {});
    if (!raw.empty())
      root = nlohmann::json::parse(raw);
    if (!root.is_object())
      throw std::runtime_error("existing config is not a JSON object: " +
                               config_path);
  }
  if (!root.contains("mcpServers") || !root["mcpServers"].is_object())
    root["mcpServers"] = nlohmann::json::object();
  nlohmann::json entry{
      {"command", bin},
      {"args", std::move(mcp_args)},
  };
  if (harness == "claude")
    entry["type"] = "stdio";
  root["mcpServers"]["side2"] = std::move(entry);

  std::string out_str = root.dump(2) + "\n";
  if (dry_run) {
    std::cout << "# dry-run target: " << config_path << "\n" << out_str;
    return 0;
  }
  std::filesystem::path p(config_path);
  if (p.has_parent_path())
    std::filesystem::create_directories(p.parent_path());
  struct stat prev_st {};
  bool has_prev_mode = stat(config_path.c_str(), &prev_st) == 0;
  std::string tmp = config_path + ".side2tmp";
  {
    std::ofstream out(tmp, std::ios::binary | std::ios::trunc);
    out << out_str;
    if (!out)
      throw std::runtime_error("failed writing " + tmp);
  }
  if (has_prev_mode)
    chmod(tmp.c_str(), prev_st.st_mode & 0777);
  std::filesystem::rename(tmp, config_path);
  std::cout << "installed SIDE2 MCP server for " << harness << " -> "
            << config_path << "\n";
  return 0;
}

int install_harness_hooks(const std::string &harness, bool dry_run,
                          std::string config_path) {
  const char *home = getenv("HOME");
  std::string h = home ? home : ".";
  if (config_path.empty()) {
    if (harness == "claude")
      config_path = h + "/.claude/settings.json";
    else if (harness == "codex")
      config_path = h + "/.codex/hooks.json";
    else if (harness == "agy")
      config_path = h + "/.gemini/antigravity/hooks.json";
    else
      throw std::runtime_error("unknown harness (expected claude|codex|agy): " +
                               harness);
  }
  nlohmann::json root = nlohmann::json::object();
  if (std::filesystem::exists(config_path)) {
    std::ifstream in(config_path);
    std::string raw((std::istreambuf_iterator<char>(in)), {});
    if (!raw.empty())
      root = nlohmann::json::parse(raw);
    if (!root.is_object())
      throw std::runtime_error("existing config is not a JSON object: " +
                               config_path);
  }
  if (!root.contains("hooks") || !root["hooks"].is_object())
    root["hooks"] = nlohmann::json::object();

  // Fail-open shell snippet: only fires inside a SIDE2 terminal (SIDE2_SESSION_ID set)
  auto make_cmd = [&](const char *state, bool read_id = true) {
    return std::string("[ -n \"${SIDE2_SESSION_ID:-}\" ] && "
                       "(side2ctl --socket \"${SIDE2_SOCKET:-}\" report-agent "
                       "\"$SIDE2_SESSION_ID\" --state ") +
           state + " --source hook --harness " + harness +
           (read_id ? " --external-id-from-hook" : "") +
           " >/dev/null 2>&1 || true)";
  };

  auto ensure_hook = [&](const char *event_name, const char *state) {
    auto cmd_str = make_cmd(state);
    auto &arr = root["hooks"][event_name];
    if (!arr.is_array())
      arr = nlohmann::json::array();
    for (auto &entry : arr) {
      if (harness == "claude" && entry.is_object() && entry.contains("hooks") &&
          entry["hooks"].is_array()) {
        for (auto &hook : entry["hooks"]) {
          if (!hook.is_object())
            continue;
          auto command = hook.value("command", std::string{});
          if (command == cmd_str)
            return;
          if (command == make_cmd(state, false) ||
              (std::string_view(event_name) == "Notification" &&
               (command == make_cmd("blocked") ||
                command == make_cmd("blocked", false)))) {
            hook["command"] = cmd_str;
            return;
          }
        }
      } else if (entry.is_object()) {
        auto command = entry.value("command", std::string{});
        if (command == cmd_str || command == make_cmd(state, false)) {
          entry["command"] = cmd_str;
          return;
        }
      }
    }
    if (harness == "claude") {
      arr.push_back(nlohmann::json{
          {"matcher", ""},
          {"hooks",
           nlohmann::json::array({nlohmann::json{
               {"type", "command"}, {"command", cmd_str}, {"timeout", 3}}})}});
    } else {
      arr.push_back(nlohmann::json{
          {"type", "command"}, {"command", cmd_str}, {"timeout", 3}});
    }
  };

  if (harness == "claude") {
    ensure_hook("UserPromptSubmit", "working");
    ensure_hook("PreToolUse", "working");
    ensure_hook("Notification", "claude-notification");
    ensure_hook("Stop", "idle");
  } else {
    ensure_hook("on_turn_start", "working");
    ensure_hook("on_approval_required", "blocked");
    ensure_hook("on_turn_end", "idle");
  }

  std::string out_str = root.dump(2) + "\n";
  if (dry_run) {
    std::cout << "# dry-run target: " << config_path << "\n" << out_str;
    return 0;
  }
  std::filesystem::path p(config_path);
  if (p.has_parent_path())
    std::filesystem::create_directories(p.parent_path());
  std::string tmp = config_path + ".side2tmp";
  {
    std::ofstream out(tmp, std::ios::binary | std::ios::trunc);
    out << out_str;
    out.flush();
    if (!out)
      throw std::runtime_error("failed writing " + tmp);
  }
  std::filesystem::rename(tmp, config_path);
  std::cout << "installed fail-open " << harness << " hooks -> " << config_path
            << "\n";
  return 0;
}
const char *fleet_state_name(FleetPeerState s) {
  switch (s) {
  case FleetPeerState::Disconnected:
    return "disconnected";
  case FleetPeerState::Connecting:
    return "connecting";
  case FleetPeerState::Connected:
    return "connected";
  case FleetPeerState::Reconnecting:
    return "reconnecting";
  }
  return "unknown";
}
} // namespace

#ifdef SIDE2_UNIFIED_BINARY
int side2_ctl_main(int argc, char **argv) {
#else
int main(int argc, char **argv) {
#endif
  try {
    int i = 1;
    std::string path = default_socket();
    std::string ws_sock_override;
    while (i + 1 < argc) {
      std::string_view opt = argv[i];
      if (opt == "--socket") {
        path = argv[i + 1];
        i += 2;
      } else if (opt == "--ws-socket") {
        ws_sock_override = argv[i + 1];
        i += 2;
      } else {
        break;
      }
    }
    std::string cmd = i < argc ? argv[i++] : "status";
    if (cmd == "--help" || cmd == "-h") {
      usage();
    }
    if (cmd == "hook-install") {
      if (i >= argc)
        throw std::runtime_error(
            "hook-install requires <claude|codex|agy>");
      std::string harness = argv[i++];
      bool dry_run = false;
      std::string cfg;
      while (i < argc) {
        std::string a = argv[i++];
        if (a == "--dry-run")
          dry_run = true;
        else if (a == "--config-path" && i < argc)
          cfg = argv[i++];
        else
          throw std::runtime_error("unknown option: " + a);
      }
      return install_harness_hooks(harness, dry_run, std::move(cfg));
    }
    if (cmd == "mcp-install") {
      if (i >= argc)
        throw std::runtime_error("mcp-install requires <claude|codex|agy>");
      std::string harness = argv[i++];
      bool dry_run = false;
      std::string cfg;
      std::string profile;
      while (i < argc) {
        std::string a = argv[i++];
        if (a == "--dry-run")
          dry_run = true;
        else if (a == "--config-path" && i < argc)
          cfg = argv[i++];
        else if (a == "--profile" && i < argc)
          profile = argv[i++];
        else
          throw std::runtime_error("unknown option: " + a);
      }
      return install_mcp_config(harness, dry_run, std::move(cfg),
                                std::move(profile));
    }
    if (cmd == "mcp") {
      std::string profile = "default";
      if (const char *env_prof = getenv("SIDE2_MCP_PROFILE");
          env_prof && *env_prof)
        profile = env_prof;
      std::string token_file;
      if (const char *env_tf = getenv("SIDE2_MCP_TOKEN_FILE");
          env_tf && *env_tf)
        token_file = env_tf;
      while (i < argc) {
        std::string a = argv[i++];
        if (a == "--profile" && i < argc)
          profile = argv[i++];
        else if (a == "--token-file" && i < argc)
          token_file = argv[i++];
        else if (a == "--socket" && i < argc)
          path = argv[i++];
        else
          throw std::runtime_error("unknown mcp option: " + a);
      }
      validate_mcp_profile(profile);
      std::string client_name = "side2-mcp";
      if (const char *env_sid = getenv("SIDE2_SESSION_ID");
          env_sid && *env_sid) {
        try {
          size_t pos = 0;
          uint64_t sid = std::stoull(env_sid, &pos);
          if (sid > 0 && pos == std::strlen(env_sid))
            client_name += ":sid=" + std::to_string(sid);
        } catch (...) {
        }
      }
      // Cold-start resilient: enter mcp_bridge() immediately even if local
      // side2d is not yet reachable (passing invalid Fd{}).
      Fd sock;
      try {
        Fd candidate = connect_local(path);
        timeval tv{2, 0};
        setsockopt(candidate.fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
        setsockopt(candidate.fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof tv);
        uint64_t seq = 0;
        send_packet(candidate.fd, {{++seq}, Hello{protocol_version, client_name}});
        for (;;) {
          auto p = receive_packet(candidate.fd);
          if (p.request_id.value != seq)
            continue;
          if (auto *e = std::get_if<ErrorResponse>(&p.message))
            throw std::runtime_error(e->message);
          std::get<Welcome>(p.message);
          break;
        }
        if (!token_file.empty()) {
          std::string secret = read_secret_file_ctl(token_file);
          send_packet(candidate.fd, {{++seq}, AuthenticateToken{std::move(secret)}});
          for (;;) {
            auto p = receive_packet(candidate.fd);
            if (p.request_id.value != seq)
              continue;
            if (auto *e = std::get_if<ErrorResponse>(&p.message))
              throw std::runtime_error(e->message);
            if (!std::holds_alternative<Ack>(p.message))
              throw std::runtime_error("unexpected reply to AuthenticateToken");
            break;
          }
        }
        timeval zero{0, 0};
        setsockopt(candidate.fd, SOL_SOCKET, SO_RCVTIMEO, &zero, sizeof zero);
        setsockopt(candidate.fd, SOL_SOCKET, SO_SNDTIMEO, &zero, sizeof zero);
        sock = std::move(candidate);
      } catch (const std::exception &) {
        sock = Fd{};
      }
      return mcp_bridge(std::move(sock), std::move(path), protocol_version,
                        std::move(client_name), std::move(profile),
                        std::move(token_file));
    }
    if (cmd == "ws-serve") // connects per phone; must not hold a socket here
      return side2::phone::ws_serve_main(argc - i, argv + i, path);
    if (cmd == "token") {
      if (i >= argc)
        usage();
      std::string sub = argv[i++];
      std::string ws_sock = derive_ws_unix_path(path, ws_sock_override);
      if (sub == "issue") {
        if (i >= argc)
          throw std::runtime_error("token issue requires <label> --scopes <csv>");
        std::string label;
        std::string scopes;
        std::vector<std::string> spaces;
        std::vector<uint64_t> session_ids;
        std::vector<std::string> hosts;
        uint64_t ttl_ms = 0;
        bool v1_only = false;
        bool json_out = false;
        while (i < argc) {
          std::string a = argv[i++];
          if (a == "--scopes" && i < argc)
            scopes = argv[i++];
          else if (a == "--space" && i < argc)
            spaces.push_back(argv[i++]);
          else if (a == "--session" && i < argc)
            session_ids.push_back(std::stoull(argv[i++]));
          else if (a == "--host" && i < argc)
            hosts.push_back(argv[i++]);
          else if (a == "--ttl" && i < argc)
            ttl_ms = parse_ttl_ms(argv[i++]);
          else if (a == "--v1-only")
            v1_only = true;
          else if (a == "--json")
            json_out = true;
          else if (a == "--ws-socket" && i < argc)
            ws_sock = argv[i++];
          else if (!a.starts_with("-") && label.empty())
            label = std::move(a);
          else
            throw std::runtime_error("unknown token issue option: " + a);
        }
        if (label.empty() || scopes.empty())
          throw std::runtime_error(
              "token issue requires <label> and --scopes <csv>");
        nlohmann::json params{
            {"label", label},
            {"scopes", scopes},
            {"v1_only", v1_only},
            {"ttl_ms", ttl_ms},
        };
        if (!spaces.empty())
          params["spaces"] = spaces;
        if (!session_ids.empty())
          params["session_ids"] = session_ids;
        if (!hosts.empty())
          params["hosts"] = hosts;
        auto res = ws_v2_call(ws_sock, "token.issue", params);
        if (json_out) {
          std::cout << res.dump(2) << '\n';
        } else {
          std::cout << "token_id=" << res.value("token_id", "") << '\n'
                    << "label=" << res.value("label", "") << '\n'
                    << "scopes=" << res.value("scopes", "") << '\n'
                    << "token=" << res.value("token", "") << '\n';
        }
        return 0;
      }
      if (sub == "list" || sub == "ls") {
        bool json_out = false;
        while (i < argc) {
          std::string a = argv[i++];
          if (a == "--json")
            json_out = true;
          else if (a == "--ws-socket" && i < argc)
            ws_sock = argv[i++];
          else
            throw std::runtime_error("unknown token list option: " + a);
        }
        auto res = ws_v2_call(ws_sock, "token.list", nlohmann::json::object());
        if (json_out) {
          std::cout << res.dump(2) << '\n';
        } else {
          const auto &toks = res["tokens"];
          if (!toks.is_array() || toks.empty()) {
            std::cout << "no tokens\n";
          } else {
            for (const auto &t : toks) {
              std::cout << t.value("token_id", "") << "\t"
                        << t.value("label", "") << "\t"
                        << (t.value("active", false) ? "active" : "revoked")
                        << "\t" << t.value("scopes", "") << '\n';
            }
          }
        }
        return 0;
      }
      if (sub == "revoke") {
        std::string token_id;
        bool json_out = false;
        while (i < argc) {
          std::string a = argv[i++];
          if (a == "--json")
            json_out = true;
          else if (a == "--ws-socket" && i < argc)
            ws_sock = argv[i++];
          else if (!a.starts_with("-") && token_id.empty())
            token_id = std::move(a);
          else
            throw std::runtime_error("unknown token revoke option: " + a);
        }
        if (token_id.empty())
          throw std::runtime_error("token revoke requires <token_id>");
        auto res = ws_v2_call(ws_sock, "token.revoke",
                              nlohmann::json{{"token_id", token_id}});
        if (json_out)
          std::cout << res.dump(2) << '\n';
        else
          std::cout << "revoked=" << (res.value("revoked", false) ? "true" : "false")
                    << " token_id=" << token_id << '\n';
        return 0;
      }
      usage();
    }
    if (cmd == "mesh") {
      if (i >= argc)
        usage();
      std::string sub = argv[i++];
      std::string ws_sock = derive_ws_unix_path(path, ws_sock_override);
      if (sub == "identity") {
        bool json_out = false;
        while (i < argc) {
          std::string a = argv[i++];
          if (a == "--json")
            json_out = true;
          else if (a == "--ws-socket" && i < argc)
            ws_sock = argv[i++];
          else
            throw std::runtime_error("unknown mesh identity option: " + a);
        }
        auto res =
            ws_v2_call(ws_sock, "mesh.identity", nlohmann::json::object());
        if (json_out) {
          std::cout << res.dump(2) << '\n';
        } else {
          std::cout << "peer_id=" << res.value("peer_id", "") << '\n'
                    << "short_id=" << res.value("short_id", "") << '\n'
                    << "fingerprint=" << res.value("fingerprint", "") << '\n'
                    << "mesh_listen=" << res.value("mesh_listen", "") << '\n';
        }
        return 0;
      }
      if (sub == "invite") {
        std::string label;
        std::string scopes;
        std::string addr;
        uint64_t ttl_ms = 0;
        bool json_out = false;
        while (i < argc) {
          std::string a = argv[i++];
          if (a == "--label" && i < argc)
            label = argv[i++];
          else if (a == "--scopes" && i < argc)
            scopes = argv[i++];
          else if (a == "--ttl" && i < argc)
            ttl_ms = parse_ttl_ms(argv[i++]);
          else if (a == "--addr" && i < argc)
            addr = argv[i++];
          else if (a == "--json")
            json_out = true;
          else if (a == "--ws-socket" && i < argc)
            ws_sock = argv[i++];
          else if (!a.starts_with("-") && label.empty())
            label = std::move(a);
          else
            throw std::runtime_error("unknown mesh invite option: " + a);
        }
        if (label.empty())
          throw std::runtime_error("mesh invite requires --label <name>");
        nlohmann::json params{{"label", label}};
        if (!scopes.empty())
          params["scopes"] = scopes;
        if (ttl_ms > 0)
          params["ttl_ms"] = ttl_ms;
        if (!addr.empty())
          params["addr"] = addr;
        auto res = ws_v2_call(ws_sock, "mesh.invite", params);
        if (json_out) {
          std::cout << res.dump(2) << '\n';
        } else {
          std::cout << "invite_id=" << res.value("invite_id", "") << '\n'
                    << "short_code=" << res.value("short_code", "") << '\n'
                    << "fingerprint=" << res.value("fingerprint", "") << '\n'
                    << "uri=" << res.value("uri", "") << '\n';
        }
        return 0;
      }
      if (sub == "join") {
        std::string uri_arg;
        std::string invite_file;
        std::string label;
        std::string scopes;
        bool json_out = false;
        while (i < argc) {
          std::string a = argv[i++];
          if (a == "--invite-file" && i < argc)
            invite_file = argv[i++];
          else if (a == "--label" && i < argc)
            label = argv[i++];
          else if (a == "--scopes" && i < argc)
            scopes = argv[i++];
          else if (a == "--json")
            json_out = true;
          else if (a == "--ws-socket" && i < argc)
            ws_sock = argv[i++];
          else if (a == "-" || (!a.starts_with("-") && uri_arg.empty()))
            uri_arg = std::move(a);
          else
            throw std::runtime_error("unknown mesh join option: " + a);
        }
        std::string uri;
        if (!invite_file.empty()) {
          uri = read_secret_file_ctl(invite_file);
        } else if (!uri_arg.empty() && uri_arg != "-") {
          uri = uri_arg;
        } else {
          std::string raw((std::istreambuf_iterator<char>(std::cin)), {});
          uri = trim_ascii_ctl(raw);
        }
        auto parsed = parse_mesh_join_uri(uri);
        nlohmann::json params{
            {"addr", parsed.addr},
            {"fingerprint", parsed.fp},
            {"invite_id", parsed.invite_id},
            {"secret", parsed.secret},
        };
        if (!label.empty())
          params["label"] = label;
        if (!scopes.empty())
          params["scopes"] = scopes;
        auto res = ws_v2_call(ws_sock, "mesh.join", params);
        if (json_out) {
          std::cout << res.dump(2) << '\n';
        } else {
          std::cout << "paired peer_id=" << res.value("peer_id", "")
                    << " label=" << res.value("label", "")
                    << " fingerprint=" << res.value("fingerprint", "") << '\n';
        }
        return 0;
      }
      if (sub == "list" || sub == "ls") {
        bool json_out = false;
        while (i < argc) {
          std::string a = argv[i++];
          if (a == "--json")
            json_out = true;
          else if (a == "--ws-socket" && i < argc)
            ws_sock = argv[i++];
          else
            throw std::runtime_error("unknown mesh list option: " + a);
        }
        auto res = ws_v2_call(ws_sock, "mesh.list", nlohmann::json::object());
        if (json_out) {
          std::cout << res.dump(2) << '\n';
        } else {
          const auto &peers = res["peers"];
          if (!peers.is_array() || peers.empty()) {
            std::cout << "no mesh peers\n";
          } else {
            for (const auto &p : peers) {
              std::cout << p.value("peer_id", "") << "\t"
                        << p.value("label", "") << "\t"
                        << (p.value("active", false) ? "active" : "revoked")
                        << "\t" << p.value("short_id", "") << '\n';
            }
          }
        }
        return 0;
      }
      if (sub == "revoke") {
        std::string target;
        bool json_out = false;
        while (i < argc) {
          std::string a = argv[i++];
          if (a == "--json")
            json_out = true;
          else if (a == "--ws-socket" && i < argc)
            ws_sock = argv[i++];
          else if (!a.starts_with("-") && target.empty())
            target = std::move(a);
          else
            throw std::runtime_error("unknown mesh revoke option: " + a);
        }
        if (target.empty())
          throw std::runtime_error("mesh revoke requires <peer_id_or_fp>");
        auto res = ws_v2_call(ws_sock, "mesh.revoke",
                              nlohmann::json{{"peer_id", target}});
        if (json_out)
          std::cout << res.dump(2) << '\n';
        else
          std::cout << "revoked=" << (res.value("revoked", false) ? "true" : "false")
                    << " peer_id=" << target << '\n';
        return 0;
      }
      if (sub == "ping") {
        std::string peer_id, addr, fp;
        bool json_out = false;
        while (i < argc) {
          std::string a = argv[i++];
          if (a == "--addr" && i < argc)
            addr = argv[i++];
          else if ((a == "--fp" || a == "--fingerprint") && i < argc)
            fp = argv[i++];
          else if (a == "--json")
            json_out = true;
          else if (a == "--ws-socket" && i < argc)
            ws_sock = argv[i++];
          else if (!a.starts_with("-") && peer_id.empty())
            peer_id = std::move(a);
          else
            throw std::runtime_error("unknown mesh ping option: " + a);
        }
        nlohmann::json params = nlohmann::json::object();
        if (!peer_id.empty())
          params["peer_id"] = peer_id;
        if (!addr.empty())
          params["addr"] = addr;
        if (!fp.empty())
          params["fingerprint"] = fp;
        auto res = ws_v2_call(ws_sock, "mesh.ping", params);
        if (json_out)
          std::cout << res.dump(2) << '\n';
        else
          std::cout << "pong peer_id=" << res.value("peer_id", "")
                    << " fingerprint=" << res.value("fingerprint", "") << '\n';
        return 0;
      }
      usage();
    }
    if (cmd == "activity") {
      if (i != argc)
        usage();
      auto observer = connect_local(path + ".activity");
      std::string data;
      std::array<char, 4096> block{};
      while (data.size() < 128 * 1024 && !data.ends_with('\n')) {
        pollfd f{observer.fd, POLLIN, 0};
        if (poll(&f, 1, 3000) <= 0)
          break;
        auto n = read(observer.fd, block.data(), block.size());
        if (n <= 0)
          break;
        data.append(block.data(), size_t(n));
      }
      if (!data.ends_with('\n') || !nlohmann::json::accept(data))
        throw std::runtime_error("incomplete activity snapshot");
      std::cout << data;
      return 0;
    }
    auto sock = connect_local(path);
    if (cmd == "connect")
      return stdio_connect_bridge(sock.fd);

    uint64_t seq = 0;
    auto call = [&](Message m) {
      send_packet(sock.fd, {{++seq}, std::move(m)});
      for (;;) {
        auto p = receive_packet(sock.fd);
        if (p.request_id.value != seq)
          continue;
        if (auto *e = std::get_if<ErrorResponse>(&p.message))
          throw std::runtime_error(e->message);
        return p.message;
      }
    };
    std::string client_name = "side2ctl";
    uint16_t hello_ver =
        (cmd == "fleet") ? wire_v5_server_revision : protocol_version;
    auto w = std::get<Welcome>(call(Hello{hello_ver, client_name}));

    if (cmd == "status") {
      auto ws = std::get<WorkspaceState>(call(WorkspaceGet{}));
      std::cout << "daemon " << w.daemon_id.value << "  spaces "
                << ws.spaces.size() << "  tabs " << ws.tabs.size()
                << "  terminals " << w.terminals.size() << "  buffers "
                << w.buffers.size() << "  layout rev " << w.layout.layout_rev
                << '\n';
    } else if (cmd == "buf-list") {
      for (auto &b : w.buffers)
        std::cout << b.buffer_id.value << " rev " << b.buffer_rev.value << " "
                  << (b.dirty ? "modified " : "") << b.path << '\n';
    } else if (cmd == "term-list") {
      for (auto &t : w.terminals)
        std::cout << t.session_id.value << " " << t.cols << "x" << t.rows << " "
                  << (t.alive ? "running" : "exited") << '\n';
    } else if (cmd == "term-new") {
      TerminalCreate create;
      while (i < argc)
        create.argv.emplace_back(argv[i++]);
      std::cout << std::get<TerminalCreated>(call(create)).session_id.value
                << '\n';
    } else if (cmd == "term-rename") {
      if (i >= argc)
        throw std::runtime_error("term-rename requires <session_id> [name]");
      uint64_t sid = std::stoull(argv[i++]);
      std::string name;
      while (i < argc) {
        if (!name.empty())
          name.push_back(' ');
        name += argv[i++];
      }
      call(TerminalRename{SessionId{sid}, std::move(name)});
      std::cout << "ok\n";
    } else if (cmd == "buf-open") {
      std::cout << std::get<BufferSnapshot>(
                       call(BufferOpen{i < argc ? argv[i] : ""}))
                       .buffer_id.value
                << '\n';
    } else if (cmd == "space") {
      if (i >= argc)
        usage();
      std::string sub = argv[i++];
      if (sub == "ls") {
        auto ws = std::get<WorkspaceState>(call(WorkspaceGet{}));
        for (const auto &sp : ws.spaces) {
          std::cout << sp.space_id.value << "\t" << sp.name << "\t" << sp.cwd
                    << "\ttabs=" << sp.tab_order.size()
                    << (sp.space_id == ws.active_space_id ? "\t*" : "") << '\n';
        }
      } else if (sub == "new") {
        if (i >= argc)
          throw std::runtime_error("space new requires <name>");
        SpaceCreate req;
        req.name = argv[i++];
        req.cwd = std::filesystem::current_path().string();
        while (i < argc) {
          std::string a = argv[i++];
          if (a == "--cwd" && i < argc)
            req.cwd = argv[i++];
          else if (a == "--label" && i < argc) {
            std::string kv = argv[i++];
            auto eq = kv.find('=');
            req.labels.push_back(
                {kv.substr(0, eq), eq == kv.npos ? "" : kv.substr(eq + 1)});
          } else
            throw std::runtime_error("unknown option: " + a);
        }
        auto sp = std::get<SpaceState>(call(req));
        std::cout << sp.space_id.value << '\n';
      } else if (sub == "rm") {
        if (i >= argc)
          throw std::runtime_error("space rm requires <id>");
        call(SpaceDelete{{std::stoull(argv[i++])}});
      } else {
        usage();
      }
    } else if (cmd == "tab") {
      if (i >= argc)
        usage();
      std::string sub = argv[i++];
      if (sub == "ls") {
        uint64_t filter_space = 0;
        while (i < argc) {
          std::string a = argv[i++];
          if (a == "--space" && i < argc)
            filter_space = std::stoull(argv[i++]);
          else
            throw std::runtime_error("unknown option: " + a);
        }
        auto ws = std::get<WorkspaceState>(call(WorkspaceGet{}));
        for (const auto &t : ws.tabs) {
          if (filter_space && t.space_id.value != filter_space)
            continue;
          std::cout << t.tab_id.value << "\tspace=" << t.space_id.value << "\t"
                    << t.title << "\tnodes=" << t.nodes.size() << '\n';
        }
      } else if (sub == "new") {
        SpaceId sid{};
        std::string title = "Shell", cwd = std::filesystem::current_path().string();
        std::vector<std::string> cmd_argv;
        while (i < argc) {
          std::string a = argv[i++];
          if (a == "--space" && i < argc)
            sid.value = std::stoull(argv[i++]);
          else if (a == "--title" && i < argc)
            title = argv[i++];
          else if (a == "--cwd" && i < argc)
            cwd = argv[i++];
          else if (a == "--cmd") {
            while (i < argc)
              cmd_argv.emplace_back(argv[i++]);
          } else
            throw std::runtime_error("unknown option: " + a);
        }
        auto ws = std::get<WorkspaceState>(call(WorkspaceGet{}));
        if (!sid.value) {
          if (ws.active_space_id.value)
            sid = ws.active_space_id;
          else if (!ws.spaces.empty())
            sid = ws.spaces.front().space_id;
          else
            sid = std::get<SpaceState>(call(SpaceCreate{"default", cwd, {}, ""}))
                      .space_id;
        }
        auto term_id =
            std::get<TerminalCreated>(call(TerminalCreate{80, 24, cwd, cmd_argv}))
                .session_id;
        SplitNode leaf;
        leaf.kind = PaneKind::Terminal;
        leaf.session_id = term_id;
        leaf.keep = KeepSpec{true, "shell", cwd, cmd_argv, "", ""};
        auto tab =
            std::get<TabState>(call(TabCreate{sid, title, false, {leaf}, {}, ""}));
        call(TabSelect{sid, tab.tab_id});
        std::cout << tab.tab_id.value << '\n';
      } else if (sub == "close") {
        if (i >= argc)
          throw std::runtime_error("tab close requires <id>");
        call(TabClose{{std::stoull(argv[i++])}});
      } else {
        usage();
      }
    } else if (cmd == "run") {
      SpaceId sid{};
      std::string cwd = std::filesystem::current_path().string();
      std::string title;
      std::vector<Label> labels;
      bool keep = false, bg = false;
      std::vector<std::string> cmd_argv;
      while (i < argc) {
        std::string a = argv[i];
        if (a == "--") {
          ++i;
          while (i < argc)
            cmd_argv.emplace_back(argv[i++]);
          break;
        } else if (a == "--space" && i + 1 < argc) {
          sid.value = std::stoull(argv[i + 1]);
          i += 2;
        } else if (a == "--cwd" && i + 1 < argc) {
          cwd = argv[i + 1];
          i += 2;
        } else if (a == "--title" && i + 1 < argc) {
          title = argv[i + 1];
          i += 2;
        } else if (a == "--label" && i + 1 < argc) {
          std::string kv = argv[i + 1];
          auto eq = kv.find('=');
          labels.push_back(
              {kv.substr(0, eq), eq == kv.npos ? "" : kv.substr(eq + 1)});
          i += 2;
        } else if (a == "--keep") {
          keep = true;
          ++i;
        } else if (a == "--bg") {
          bg = true;
          ++i;
        } else {
          while (i < argc)
            cmd_argv.emplace_back(argv[i++]);
          break;
        }
      }
      if (cmd_argv.empty())
        throw std::runtime_error("run requires <cmd...>");
      if (title.empty())
        title = std::filesystem::path(cmd_argv.front()).filename().string();
      auto term_id =
          std::get<TerminalCreated>(call(TerminalCreate{80, 24, cwd, cmd_argv}))
              .session_id;
      auto ws = std::get<WorkspaceState>(call(WorkspaceGet{}));
      if (!sid.value) {
        if (ws.active_space_id.value)
          sid = ws.active_space_id;
        else if (!ws.spaces.empty())
          sid = ws.spaces.front().space_id;
      }
      if (sid.value) {
        SplitNode leaf;
        leaf.kind = PaneKind::Terminal;
        leaf.session_id = term_id;
        leaf.keep = KeepSpec{keep, title, cwd, cmd_argv, "", ""};
        auto tab = std::get<TabState>(
            call(TabCreate{sid, title, false, {leaf}, labels, ""}));
        if (!bg)
          call(TabSelect{sid, tab.tab_id});
      }
      std::cout << term_id.value << '\n';
    } else if (cmd == "read") {
      if (i >= argc)
        throw std::runtime_error("read requires <session_id>");
      SessionId sid{std::stoull(argv[i++])};
      uint32_t lines = 0;
      while (i < argc) {
        std::string a = argv[i++];
        if (a == "--lines" && i < argc)
          lines = uint32_t(std::stoul(argv[i++]));
        else
          throw std::runtime_error("unknown option: " + a);
      }
      auto screen = std::get<TerminalFrame>(call(TerminalAttach{sid, {}}));
      if (lines > 0) {
        auto count =
            std::get<ScrollbackRows>(call(TerminalScrollbackRead{sid, 0, 1}))
                .total;
        uint32_t n = uint32_t(std::min<uint64_t>(lines, count));
        if (n > 0) {
          auto hist = std::get<ScrollbackRows>(
              call(TerminalScrollbackRead{sid, uint32_t(count - n), n}));
          for (const auto &r : hist.rows)
            std::cout << row_plain(r) << '\n';
        }
      }
      for (const auto &r : screen.changed)
        std::cout << row_plain(r) << '\n';
    } else if (cmd == "send") {
      bool safe = false, force = false;
      while (i < argc && std::string_view(argv[i]).starts_with("--")) {
        std::string a = argv[i++];
        if (a == "--safe")
          safe = true;
        else if (a == "--force")
          force = true;
        else
          throw std::runtime_error("unknown send option: " + a);
      }
      if (i + 1 >= argc)
        throw std::runtime_error("send requires <session_id> <text>");
      SessionId sid{std::stoull(argv[i++])};
      std::string text;
      while (i < argc) {
        if (!text.empty())
          text += ' ';
        text += argv[i++];
      }
      if (safe && !force) {
        auto agents = std::get<AgentStatusListing>(call(AgentStatusList{}));
        AgentState st = AgentState::Unknown;
        for (const auto &a : agents.items) {
          if (a.session_id == sid) {
            st = a.state;
            break;
          }
        }
        if (st == AgentState::Blocked || st == AgentState::Unknown ||
            st == AgentState::Exited) {
          std::cerr << "side2ctl: refusing --safe send to session " << sid.value
                    << " in state " << agent_state_name(st)
                    << " (pass --force to override)\n";
          return 2;
        }
      }
      call(TerminalInputBytes{sid, text});
    } else if (cmd == "report-agent") {
      if (i >= argc)
        throw std::runtime_error("report-agent requires <session_id|env>");
      AgentReport req;
      std::string sid_arg = argv[i++];
      if (sid_arg == "env") {
        const char *env_id = getenv("SIDE2_SESSION_ID");
        if (!env_id || !*env_id)
          throw std::runtime_error("SIDE2_SESSION_ID not set");
        req.session_id.value = std::stoull(env_id);
      } else {
        req.session_id.value = std::stoull(sid_arg);
      }
      std::string state;
      bool hook_input = false;
      while (i < argc) {
        std::string a = argv[i++];
        if (a == "--external-id-from-hook")
          hook_input = true;
        else if (a == "--state" && i < argc)
          state = argv[i++];
        else if (a == "--source" && i < argc)
          req.source = argv[i++];
        else if (a == "--detail" && i < argc)
          req.detail = argv[i++];
        else if (a == "--harness" && i < argc)
          req.harness = argv[i++];
        else if (a == "--external-id" && i < argc)
          req.external_session_id = argv[i++];
        else if (a == "--seq" && i < argc)
          req.seq = std::stoull(argv[i++]);
        else
          throw std::runtime_error("unknown report-agent option: " + a);
      }
      if (hook_input || state == "claude-notification") {
        auto payload = nlohmann::json::parse(std::cin, nullptr, false);
        if (payload.is_object() && req.external_session_id.empty()) {
          for (auto key : {"session_id", "thread_id", "conversation_id",
                           "conversationId"}) {
            auto it = payload.find(key);
            if (it != payload.end() && it->is_string() &&
                !it->get_ref<const std::string &>().empty()) {
              req.external_session_id = it->get<std::string>();
              break;
            }
          }
        }
        if (state == "claude-notification") {
          if (!payload.is_object())
            return 0;
          auto type = payload.find("notification_type");
          if (type == payload.end())
            return 0;
          if (*type == "idle_prompt")
            state = "idle";
          else if (*type == "permission_prompt" ||
                   *type == "elicitation_dialog")
            state = "blocked";
          else
            return 0;
        }
      }
      auto parsed = parse_agent_state(state);
      if (!parsed)
        throw std::runtime_error("report-agent requires a valid --state");
      req.state = *parsed;
      auto st = std::get<AgentStatusUpdate>(call(req));
      std::cout << agent_state_name(st.state) << "\tsource=" << st.source
                << "\tdetail=" << st.detail << '\n';
    } else if (cmd == "wait") {
      if (i >= argc)
        throw std::runtime_error("wait requires <session_id>");
      SessionId sid{std::stoull(argv[i++])};
      double timeout_sec = 60.0;
      while (i < argc) {
        std::string a = argv[i++];
        if (a == "--timeout" && i < argc)
          timeout_sec = std::stod(argv[i++]);
        else
          throw std::runtime_error("unknown wait option: " + a);
      }
      auto is_terminal_wait_state = [](AgentState st) {
        return st == AgentState::Idle || st == AgentState::Blocked ||
               st == AgentState::Exited;
      };
      auto check_now = [&]() -> std::optional<AgentStatusUpdate> {
        auto agents = std::get<AgentStatusListing>(call(AgentStatusList{}));
        for (const auto &a : agents.items)
          if (a.session_id == sid && is_terminal_wait_state(a.state))
            return a;
        return {};
      };
      if (auto hit = check_now()) {
        std::cout << agent_state_name(hit->state) << "\tsource=" << hit->source
                  << "\tdetail=" << hit->detail << '\n';
        return 0;
      }
      auto deadline = std::chrono::steady_clock::now() +
                      std::chrono::milliseconds(int64_t(timeout_sec * 1000));
      for (;;) {
        auto now = std::chrono::steady_clock::now();
        if (now >= deadline) {
          std::cerr << "side2ctl: wait timed out\n";
          return 124;
        }
        int rem_ms = int(std::chrono::duration_cast<std::chrono::milliseconds>(
                             deadline - now)
                             .count());
        pollfd p{sock.fd, POLLIN, 0};
        int r = poll(&p, 1, std::min(rem_ms, 250));
        if (r > 0 && (p.revents & POLLIN)) {
          auto pkt = receive_packet(sock.fd);
          if (auto *ag = std::get_if<AgentStatusUpdate>(&pkt.message)) {
            if (ag->session_id == sid && is_terminal_wait_state(ag->state)) {
              std::cout << agent_state_name(ag->state)
                        << "\tsource=" << ag->source
                        << "\tdetail=" << ag->detail << '\n';
              return 0;
            }
          } else if (auto *ex = std::get_if<TerminalExited>(&pkt.message)) {
            if (ex->session_id == sid) {
              std::cout << "exited\tsource=process\tdetail=exit="
                        << ex->exit_code << '\n';
              return 0;
            }
          }
        }
      }
    } else if (cmd == "interrupt") {
      if (i >= argc)
        throw std::runtime_error("interrupt requires <session_id>");
      SessionId sid{std::stoull(argv[i++])};
      call(TerminalInputBytes{sid, "\x03"});
    } else if (cmd == "register-session") {
      if (i >= argc)
        throw std::runtime_error("register-session requires <session_id>");
      TerminalSessionRegister req;
      req.session_id.value = std::stoull(argv[i++]);
      while (i < argc) {
        std::string a = argv[i++];
        if (a == "--harness" && i < argc)
          req.harness = argv[i++];
        else if (a == "--external-id" && i < argc)
          req.external_session_id = argv[i++];
        else if (a == "--cwd" && i < argc)
          req.cwd = argv[i++];
        else
          throw std::runtime_error("unknown option: " + a);
      }
      if (req.harness.empty() || req.external_session_id.empty())
        throw std::runtime_error(
            "register-session requires --harness and --external-id");
      call(req);
    } else if (cmd == "fleet") {
      std::string sub = "list";
      bool json_out = false;
      if (i < argc) {
        std::string_view first(argv[i]);
        if (first == "--json") {
          json_out = true;
          ++i;
        } else {
          sub = argv[i++];
        }
      }
      if (sub == "list" || sub == "ls") {
        while (i < argc) {
          std::string a = argv[i++];
          if (a == "--json")
            json_out = true;
          else
            throw std::runtime_error("unknown fleet option: " + a);
        }
        auto listing = std::get<FleetPeersListing>(call(FleetPeersList{}));
        if (json_out) {
          nlohmann::json arr = nlohmann::json::array();
          for (const auto &p : listing.peers) {
            arr.push_back(nlohmann::json{
                {"id", p.id},
                {"label", p.label},
                {"state", fleet_state_name(p.state)},
                {"transport", p.transport},
                {"rtt_ms", p.rtt_ms},
                {"spaces", p.workspace.spaces.size()},
                {"terminals", p.terminals.size()},
                {"active_target", p.active_target},
                {"ssh", p.ssh},
                {"error", p.error},
                {"protocol_version", p.protocol_version},
                {"capabilities", p.capabilities},
            });
          }
          std::cout << arr.dump(2) << '\n';
        } else if (listing.peers.empty()) {
          std::cout << "no fleet peers\n";
        } else {
          struct RowCols {
            std::string id, state, transport, rtt, spaces, terminals, target,
                error;
          };
          std::vector<RowCols> rows;
          rows.push_back({"ID", "STATE", "TRANSPORT", "RTT", "SPACES",
                          "TERMINALS", "TARGET", "ERROR"});
          for (const auto &p : listing.peers) {
            rows.push_back(
                {p.id, fleet_state_name(p.state),
                 p.transport.empty() ? "-" : p.transport,
                 p.rtt_ms > 0 ? std::to_string(p.rtt_ms) + "ms" : "-",
                 std::to_string(p.workspace.spaces.size()),
                 std::to_string(p.terminals.size()),
                 p.active_target.empty() ? "-" : p.active_target, p.error});
          }
          std::array<size_t, 7> col_w{};
          auto bump = [&](size_t col, const std::string &s) {
            col_w[col] = std::max(col_w[col], s.size());
          };
          for (const auto &r : rows) {
            bump(0, r.id);
            bump(1, r.state);
            bump(2, r.transport);
            bump(3, r.rtt);
            bump(4, r.spaces);
            bump(5, r.terminals);
            bump(6, r.target);
          }
          auto pad = [](const std::string &s, size_t width) {
            std::cout << s;
            if (s.size() < width)
              std::cout << std::string(width - s.size(), ' ');
            std::cout << "  ";
          };
          for (const auto &r : rows) {
            pad(r.id, col_w[0]);
            pad(r.state, col_w[1]);
            pad(r.transport, col_w[2]);
            pad(r.rtt, col_w[3]);
            pad(r.spaces, col_w[4]);
            pad(r.terminals, col_w[5]);
            if (r.error.empty()) {
              std::cout << r.target << '\n';
            } else {
              pad(r.target, col_w[6]);
              std::cout << r.error << '\n';
            }
          }
        }
      } else if (sub == "reconnect") {
        if (i >= argc)
          throw std::runtime_error("fleet reconnect requires <id>");
        std::string peer_id = argv[i++];
        if (i < argc)
          throw std::runtime_error(std::string("unknown fleet option: ") +
                                   argv[i]);
        call(FleetPeerReconnect{peer_id});
        std::cout << "reconnecting " << peer_id << '\n';
      } else {
        usage();
      }
    } else {
      usage();
    }
    return 0;
  } catch (const std::exception &e) {
    std::cerr << "side2ctl: " << e.what() << '\n';
    return 1;
  }
}
