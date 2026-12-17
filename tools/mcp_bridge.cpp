#include "shared/io.hpp"
#include <algorithm>
#include <cctype>
#include <cerrno>
#include <chrono>
#include <csignal>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <map>
#include <nlohmann/json.hpp>
#include <optional>
#include <poll.h>
#include <string>
#include <string_view>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <sys/wait.h>
#include <unistd.h>
#include <vector>

namespace {
uint64_t now_ms() {
  return uint64_t(std::chrono::duration_cast<std::chrono::milliseconds>(
                      std::chrono::steady_clock::now().time_since_epoch())
                      .count());
}

uint64_t wall_now_ms() {
  return uint64_t(std::chrono::duration_cast<std::chrono::milliseconds>(
                      std::chrono::system_clock::now().time_since_epoch())
                      .count());
}

std::string trim_str(std::string_view s) {
  size_t a = 0, b = s.size();
  while (a < b && std::isspace(static_cast<unsigned char>(s[a])))
    ++a;
  while (b > a && std::isspace(static_cast<unsigned char>(s[b - 1])))
    --b;
  return std::string(s.substr(a, b - a));
}

std::string lower_str(std::string_view s) {
  std::string out(s);
  for (char &c : out)
    c = char(std::tolower(static_cast<unsigned char>(c)));
  return out;
}

std::string sanitize_profile(std::string_view raw) {
  std::string out;
  for (unsigned char ch : raw) {
    if (std::isalnum(ch) || ch == '-' || ch == '_' || ch == '.')
      out.push_back(char(ch));
  }
  while (!out.empty() && out.front() == '.')
    out.erase(out.begin());
  if (out.empty())
    return "default";
  if (out.size() > 64)
    out.resize(64);
  return out;
}

void emit_json(const nlohmann::json &j) {
  std::cout << j.dump() << '\n' << std::flush;
}

void emit_json_error(const nlohmann::json &rpc_id, int code,
                     const std::string &message) {
  emit_json({
      {"jsonrpc", "2.0"},
      {"id", rpc_id},
      {"error", {{"code", code}, {"message", message}}},
  });
}

nlohmann::json build_local_initialize_result(const nlohmann::json &params) {
  std::string version = "2025-06-18";
  if (params.is_object() && params.contains("protocolVersion") &&
      params["protocolVersion"].is_string()) {
    auto req = params["protocolVersion"].get<std::string>();
    if (req == "2024-11-05" || req == "2025-03-26" || req == "2025-06-18")
      version = req;
  }
  return {{"protocolVersion", version},
          {"serverInfo", {{"name", "side2d"}, {"version", "1"}}},
          {"capabilities",
           {{"tools", {{"listChanged", true}}},
            {"resources", nlohmann::json::object()}}}};
}

bool is_safe_readonly_failover_tool(std::string_view name) {
  return name == "side2_list_terminals" || name == "side2_terminal_read" ||
         name == "side2_list_spaces" || name == "side2_fleet_status";
}

struct InFlight {
  nlohmann::json rpc_id;
  bool has_id{};
  std::string method;
  bool internal{};
};

struct ParsedLine {
  bool valid_json{};
  bool has_id{};
  nlohmann::json rpc_id;
  std::string method;
  nlohmann::json params = nlohmann::json::object();
  std::string tool_name;
  nlohmann::json tool_args = nlohmann::json::object();
  std::string host;
};

ParsedLine inspect_jsonrpc(const std::string &line) {
  ParsedLine out;
  try {
    auto j = nlohmann::json::parse(line);
    out.valid_json = true;
    if (j.is_object()) {
      if (j.contains("id")) {
        out.has_id = true;
        out.rpc_id = j["id"];
      }
      if (j.contains("method") && j["method"].is_string())
        out.method = j["method"].get<std::string>();
      if (j.contains("params") && j["params"].is_object())
        out.params = j["params"];
      if (out.method == "tools/call") {
        if (out.params.contains("name") && out.params["name"].is_string())
          out.tool_name = out.params["name"].get<std::string>();
        if (out.params.contains("arguments") &&
            out.params["arguments"].is_object()) {
          out.tool_args = out.params["arguments"];
          if (out.tool_args.contains("host") &&
              out.tool_args["host"].is_string())
            out.host = trim_str(out.tool_args["host"].get<std::string>());
        }
      }
    }
  } catch (const std::exception &) {
  }
  return out;
}

struct CachedPeer {
  std::string id;
  std::string label;
  std::string state;
  std::string transport;
  std::string active_target;
  std::string ssh;
  uint32_t rtt_ms{};
  uint64_t terminal_count{};
  uint64_t capabilities{};
};

struct PeerDirectoryCache {
  std::string profile;
  std::string local_host;
  std::string daemon_id;
  uint64_t updated_ms{};
  std::vector<CachedPeer> peers;
};

std::string peers_cache_path(const std::string &profile,
                             bool &is_env_override) {
  if (const char *env = std::getenv("SIDE2_MCP_PEERS_FILE"); env && *env) {
    is_env_override = true;
    return env;
  }
  is_env_override = false;
  return side2::default_state() + "/mcp_peers_" + sanitize_profile(profile) +
         ".json";
}

PeerDirectoryCache load_peer_cache(const std::string &path) {
  PeerDirectoryCache out;
  try {
    std::ifstream in(path);
    if (!in)
      return out;
    auto j = nlohmann::json::parse(in, nullptr, false);
    if (j.is_discarded())
      return out;
    const nlohmann::json *arr = nullptr;
    if (j.is_object()) {
      out.profile = j.value("profile", std::string());
      out.local_host = j.value("local_host", std::string());
      out.daemon_id = j.value("daemon_id", std::string());
      out.updated_ms = j.value("updated_ms", uint64_t(0));
      if (j.contains("peers") && j["peers"].is_array())
        arr = &j["peers"];
    } else if (j.is_array()) {
      arr = &j;
    }
    if (!arr)
      return out;
    for (const auto &item : *arr) {
      if (!item.is_object())
        continue;
      CachedPeer p;
      p.id = item.value("id", std::string());
      p.label = item.value("label", std::string());
      p.state = item.value("state", std::string());
      p.transport = item.value("transport", std::string());
      p.active_target = item.value("active_target", std::string());
      if (p.active_target.empty())
        p.active_target = item.value("target", std::string());
      p.ssh = item.value("ssh", std::string());
      p.rtt_ms = item.value("rtt_ms", uint32_t(0));
      p.terminal_count = item.value("terminal_count", uint64_t(0));
      p.capabilities = item.value("capabilities", uint64_t(0));
      if (!p.id.empty() || !p.label.empty())
        out.peers.push_back(std::move(p));
    }
  } catch (const std::exception &) {
  }
  return out;
}

void save_peer_cache_atomic(const std::string &path,
                            const PeerDirectoryCache &cache) {
  try {
    std::filesystem::path p(path);
    if (p.has_parent_path()) {
      std::error_code ec;
      std::filesystem::create_directories(p.parent_path(), ec);
    }
    nlohmann::json peers = nlohmann::json::array();
    for (const auto &peer : cache.peers) {
      // Never persist credentials or tokens in the peer directory snapshot.
      peers.push_back({{"id", peer.id},
                       {"label", peer.label},
                       {"state", peer.state},
                       {"transport", peer.transport},
                       {"active_target", peer.active_target},
                       {"rtt_ms", peer.rtt_ms},
                       {"terminal_count", peer.terminal_count},
                       {"capabilities", peer.capabilities}});
    }
    nlohmann::json root = {{"profile", cache.profile},
                           {"local_host", cache.local_host},
                           {"daemon_id", cache.daemon_id},
                           {"updated_ms", cache.updated_ms},
                           {"peers", std::move(peers)}};
    std::string payload = root.dump(2) + "\n";

    std::string tmp = path + ".tmp." + std::to_string(getpid());
    int fd = open(tmp.c_str(), O_CREAT | O_WRONLY | O_TRUNC | O_NOFOLLOW |
                                   O_CLOEXEC,
                  0600);
    if (fd < 0)
      return;
    fchmod(fd, 0600);
    size_t pos = 0;
    bool ok = true;
    while (pos < payload.size()) {
      ssize_t n = write(fd, payload.data() + pos, payload.size() - pos);
      if (n < 0 && errno == EINTR)
        continue;
      if (n <= 0) {
        ok = false;
        break;
      }
      pos += size_t(n);
    }
    if (ok)
      (void)fsync(fd);
    close(fd);
    if (!ok) {
      unlink(tmp.c_str());
      return;
    }
    if (rename(tmp.c_str(), path.c_str()) != 0)
      unlink(tmp.c_str());
  } catch (const std::exception &) {
  }
}

std::optional<CachedPeer> find_cached_peer(const PeerDirectoryCache &cache,
                                           std::string_view host) {
  auto needle = lower_str(trim_str(host));
  if (needle.empty())
    return std::nullopt;
  for (const auto &p : cache.peers) {
    if (lower_str(p.id) == needle)
      return p;
  }
  for (const auto &p : cache.peers) {
    if (!p.label.empty() && lower_str(p.label) == needle)
      return p;
  }
  return std::nullopt;
}

bool valid_ssh_target(std::string_view target) {
  if (target.empty() || target.size() > 255 || target.front() == '-')
    return false;
  for (unsigned char ch : target) {
    if (ch <= 0x20 || ch == 0x7f)
      return false;
  }
  return true;
}

struct PeerConnection {
  side2::Fd fd;
  pid_t child_pid{-1};

  PeerConnection() = default;
  PeerConnection(side2::Fd f, pid_t p = -1) : fd(std::move(f)), child_pid(p) {}
  PeerConnection(const PeerConnection &) = delete;
  PeerConnection &operator=(const PeerConnection &) = delete;
  PeerConnection(PeerConnection &&o) noexcept
      : fd(std::move(o.fd)), child_pid(std::exchange(o.child_pid, -1)) {}
  ~PeerConnection() { close_conn(); }

  void close_conn() {
    if (fd.fd >= 0)
      fd = side2::Fd{};
    if (child_pid > 0) {
      int status = 0;
      if (waitpid(child_pid, &status, WNOHANG) == 0) {
        kill(child_pid, SIGTERM);
        for (int k = 0; k < 20; ++k) {
          if (waitpid(child_pid, &status, WNOHANG) != 0) {
            child_pid = -1;
            return;
          }
          usleep(10000);
        }
        kill(child_pid, SIGKILL);
        (void)waitpid(child_pid, &status, 0);
      }
      child_pid = -1;
    }
  }
};

PeerConnection open_peer_connection(const CachedPeer &peer) {
  std::string target = !peer.active_target.empty() ? peer.active_target : peer.ssh;
  if (target.empty())
    throw std::runtime_error("peer '" + peer.id + "' has no cached endpoint");

  constexpr std::string_view kUnixPrefix = "unix://";
  if (target.starts_with(kUnixPrefix)) {
    std::string sock_path = target.substr(kUnixPrefix.size());
    if (sock_path.empty())
      throw std::runtime_error("empty unix:// socket path for peer '" +
                               peer.id + "'");
    side2::Fd fd = side2::connect_local(sock_path);
    timeval tv{3, 0};
    setsockopt(fd.fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
    setsockopt(fd.fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof tv);
    return PeerConnection(std::move(fd), -1);
  }

  if (!valid_ssh_target(target))
    throw std::runtime_error("invalid SSH target for peer '" + peer.id + "'");

  int sv[2]{-1, -1};
  if (socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, sv) != 0)
    throw std::runtime_error("socketpair failed for SSH peer failover");

  pid_t pid = fork();
  if (pid < 0) {
    close(sv[0]);
    close(sv[1]);
    throw std::runtime_error("fork failed for SSH peer failover");
  }
  if (pid == 0) {
    dup2(sv[1], STDIN_FILENO);
    dup2(sv[1], STDOUT_FILENO);
    int devnull = open("/dev/null", O_WRONLY);
    if (devnull >= 0) {
      dup2(devnull, STDERR_FILENO);
      close(devnull);
    }
    close(sv[0]);
    close(sv[1]);
    const char *remote_cmd =
        "sh -lc 'if command -v side2d >/dev/null 2>&1; then exec side2d "
        "connect; else exec side2ctl connect; fi'";
    std::vector<const char *> argv = {
        "ssh",
        "-o",
        "BatchMode=yes",
        "-o",
        "ConnectTimeout=3",
        "-o",
        "ServerAliveInterval=5",
        "-o",
        "ServerAliveCountMax=2",
        "--",
        target.c_str(),
        remote_cmd,
        nullptr,
    };
    execvp("ssh", const_cast<char *const *>(argv.data()));
    _exit(127);
  }
  close(sv[1]);
  side2::Fd fd(sv[0]);
  timeval tv{5, 0};
  setsockopt(fd.fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
  setsockopt(fd.fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof tv);
  return PeerConnection(std::move(fd), pid);
}

void execute_readonly_peer_failover(const ParsedLine &meta,
                                    const CachedPeer &peer,
                                    uint16_t hello_version,
                                    const std::string &client_name,
                                    const std::string &cached_initialize,
                                    const std::string &cached_initialized) {
  using namespace side2;
  PeerConnection conn = open_peer_connection(peer);
  uint64_t peer_seq = 0;
  auto sync_call = [&](Message msg) -> Message {
    uint64_t rid = ++peer_seq;
    send_packet(conn.fd.fd, {{rid}, std::move(msg)});
    for (;;) {
      auto p = receive_packet(conn.fd.fd);
      if (p.request_id.value != rid)
        continue;
      if (auto *e = std::get_if<ErrorResponse>(&p.message))
        throw std::runtime_error(e->message);
      return p.message;
    }
  };

  std::get<Welcome>(sync_call(Hello{hello_version, client_name}));
  std::string init_wire =
      !cached_initialize.empty()
          ? cached_initialize
          : nlohmann::json{
                {"jsonrpc", "2.0"},
                {"id", 1},
                {"method", "initialize"},
                {"params",
                 {{"protocolVersion", "2025-06-18"},
                  {"capabilities", nlohmann::json::object()},
                  {"clientInfo", {{"name", "side2-mcp-failover"}, {"version", "1"}}}}}}
                .dump();
  auto init_resp = sync_call(McpRequest{std::move(init_wire)});
  if (!std::holds_alternative<McpResponse>(init_resp))
    throw std::runtime_error("unexpected peer reply to MCP initialize");

  std::string inited_wire =
      !cached_initialized.empty()
          ? cached_initialized
          : nlohmann::json{{"jsonrpc", "2.0"},
                           {"method", "notifications/initialized"},
                           {"params", nlohmann::json::object()}}
                .dump();
  (void)sync_call(McpRequest{std::move(inited_wire)});

  nlohmann::json fwd_args = meta.tool_args;
  fwd_args.erase("host");
  nlohmann::json fwd_req = {
      {"jsonrpc", "2.0"},
      {"id", 1},
      {"method", "tools/call"},
      {"params", {{"name", meta.tool_name}, {"arguments", std::move(fwd_args)}}}};

  auto call_resp = sync_call(McpRequest{fwd_req.dump()});
  auto *mr = std::get_if<McpResponse>(&call_resp);
  if (!mr)
    throw std::runtime_error("unexpected peer response to failover call");

  auto parsed = nlohmann::json::parse(mr->json);
  parsed["id"] = meta.rpc_id;
  std::string resolved_id = !peer.id.empty() ? peer.id : meta.host;
  if (parsed.contains("result") && parsed["result"].is_object()) {
    auto &res = parsed["result"];
    if (res.contains("structuredContent") &&
        res["structuredContent"].is_object()) {
      res["structuredContent"]["host"] = resolved_id;
      if (res.contains("content") && res["content"].is_array() &&
          !res["content"].empty() && res["content"][0].is_object() &&
          res["content"][0].value("type", "") == "text") {
        res["content"][0]["text"] = res["structuredContent"].dump();
      }
    }
  }
  emit_json(parsed);
}
std::string read_token_file_secret(const std::string &path) {
  std::ifstream in(path, std::ios::binary);
  if (!in)
    throw std::runtime_error("cannot open token file: " + path);
  std::string raw((std::istreambuf_iterator<char>(in)), {});
  if (raw.size() > 4096)
    throw std::runtime_error("token file exceeds 4096 bytes");
  std::string secret = trim_str(raw);
  if (secret.empty())
    throw std::runtime_error("token file is empty: " + path);
  return secret;
}

} // namespace

// Stdio is newline-delimited JSON. Daemon framing stays on its private socket.
// The independent read sides let cancellations and tool-list notifications pass
// while an earlier tools/call is waiting for the user.
//
// Cold-start & warm-disconnect resilience:
// - Starts stdio immediately even when local side2d is unavailable, owning
//   client-facing initialize / notifications/initialized / ping cleanly.
// - On disconnect, explicitly fails any in-flight requests with -32001 (never
//   replaying writes), reconnects with bounded backoff, and silently re-runs
//   Hello + MCP initialize / notifications/initialized.
// - Maintains a profile-scoped peer directory snapshot (mode 0600, no secrets)
//   and supports strict side-effect-free read-only failover for explicitly
//   host-targeted calls when local side2d is unavailable.
int mcp_bridge(side2::Fd sock, std::string socket_path, uint16_t hello_version,
               std::string client_name, std::string profile,
               std::string token_file) {
  using namespace side2;
  signal(SIGPIPE, SIG_IGN);

  profile = sanitize_profile(profile);
  bool peers_env_override = false;
  std::string peers_path = peers_cache_path(profile, peers_env_override);
  PeerDirectoryCache peer_cache = load_peer_cache(peers_path);
  peer_cache.profile = profile;

  uint64_t seq = 10;
  std::string input;
  bool eof = false;
  std::string last_auth_error;

  std::map<uint64_t, InFlight> in_flight;
  std::string cached_initialize;
  std::string cached_initialized;
  bool client_initialized = false;

  uint64_t backoff_ms = 50;
  uint64_t next_reconnect_ms = sock.fd < 0 ? now_ms() + backoff_ms : 0;
  uint64_t next_peer_refresh_ms = 0;
  bool peer_refresh_in_flight = false;
  constexpr uint64_t kPeerRefreshIntervalMs = 30000;

  auto has_client_in_flight = [&]() {
    for (const auto &[_, r] : in_flight)
      if (!r.internal)
        return true;
    return false;
  };

  auto handle_disconnect = [&](const char *reason) -> bool {
    if (sock.fd >= 0)
      sock = Fd{};
    peer_refresh_in_flight = false;
    for (const auto &[wire_id, req] : in_flight) {
      if (req.internal || !req.has_id)
        continue;
      std::string label = req.method.empty() ? "request" : req.method;
      emit_json_error(
          req.rpc_id, -32001,
          "side2d disconnected while '" + label + "' was in flight (" + reason +
              "); outcome unknown — not replayed");
    }
    in_flight.clear();
    if (eof)
      return true;
    backoff_ms = 50;
    next_reconnect_ms = now_ms() + backoff_ms;
    return false;
  };

  auto apply_directory_snapshot = [&](const std::string &json_wire) {
    try {
      auto parsed = nlohmann::json::parse(json_wire);
      if (!parsed.is_object() || !parsed.contains("result") ||
          !parsed["result"].is_object())
        return;
      const auto &res = parsed["result"];
      if (res.value("isError", false))
        return;
      if (!res.contains("structuredContent") ||
          !res["structuredContent"].is_object())
        return;
      const auto &sc = res["structuredContent"];
      PeerDirectoryCache next;
      next.profile = profile;
      next.local_host = sc.value("local_host", std::string());
      next.daemon_id = sc.value("daemon_id", std::string());
      next.updated_ms = wall_now_ms();
      if (sc.contains("peers") && sc["peers"].is_array()) {
        for (const auto &item : sc["peers"]) {
          if (!item.is_object())
            continue;
          CachedPeer p;
          p.id = item.value("id", std::string());
          p.label = item.value("label", std::string());
          p.state = item.value("state", std::string());
          p.transport = item.value("transport", std::string());
          p.active_target = item.value("active_target", std::string());
          p.rtt_ms = item.value("rtt_ms", uint32_t(0));
          p.terminal_count = item.value("terminal_count", uint64_t(0));
          p.capabilities = item.value("capabilities", uint64_t(0));
          if (!p.id.empty() || !p.label.empty())
            next.peers.push_back(std::move(p));
        }
      }
      // Preserve an explicitly pre-seeded SIDE2_MCP_PEERS_FILE if the live
      // daemon reports zero peers.
      if (peers_env_override && next.peers.empty() &&
          std::filesystem::exists(peers_path)) {
        peer_cache = load_peer_cache(peers_path);
        return;
      }
      peer_cache = std::move(next);
      save_peer_cache_atomic(peers_path, peer_cache);
    } catch (const std::exception &) {
    }
  };

  auto schedule_peer_refresh = [&]() {
    if (sock.fd < 0 || eof || peer_refresh_in_flight)
      return;
    uint64_t rid = ++seq;
    nlohmann::json req = {
        {"jsonrpc", "2.0"},
        {"id", rid},
        {"method", "tools/call"},
        {"params",
         {{"name", "side2_fleet_status"},
          {"arguments", nlohmann::json::object()}}}};
    in_flight.emplace(rid, InFlight{nullptr, false, "side2_fleet_status", true});
    peer_refresh_in_flight = true;
    next_peer_refresh_ms = now_ms() + kPeerRefreshIntervalMs;
    try {
      send_packet(sock.fd, {{rid}, McpRequest{req.dump()}});
    } catch (const std::exception &e) {
      (void)handle_disconnect(e.what());
    }
  };

  auto try_reconnect = [&]() -> bool {
    if (socket_path.empty())
      return false;
    try {
      Fd next = connect_local(socket_path);
      timeval tv{2, 0};
      setsockopt(next.fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
      setsockopt(next.fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof tv);

      uint64_t local_seq = 0;
      auto sync_call = [&](Message msg) -> Message {
        uint64_t rid = ++local_seq;
        send_packet(next.fd, {{rid}, std::move(msg)});
        for (;;) {
          auto p = receive_packet(next.fd);
          if (p.request_id.value != rid)
            continue;
          if (auto *e = std::get_if<ErrorResponse>(&p.message))
            throw std::runtime_error(e->message);
          return p.message;
        }
      };

      std::get<Welcome>(sync_call(Hello{hello_version, client_name}));
      if (!token_file.empty()) {
        std::string secret = read_token_file_secret(token_file);
        auto auth_reply = sync_call(AuthenticateToken{std::move(secret)});
        if (!std::holds_alternative<Ack>(auth_reply))
          throw std::runtime_error("unexpected reply to AuthenticateToken");
      }
      last_auth_error.clear();
      if (!cached_initialize.empty()) {
        auto resp = sync_call(McpRequest{cached_initialize});
        if (!std::holds_alternative<McpResponse>(resp))
          throw std::runtime_error("unexpected reply to MCP initialize");
      }
      if (!cached_initialized.empty()) {
        (void)sync_call(McpRequest{cached_initialized});
      }

      timeval zero{0, 0};
      setsockopt(next.fd, SOL_SOCKET, SO_RCVTIMEO, &zero, sizeof zero);
      setsockopt(next.fd, SOL_SOCKET, SO_SNDTIMEO, &zero, sizeof zero);

      sock = std::move(next);
      seq = local_seq;
      backoff_ms = 50;
      next_reconnect_ms = 0;
      next_peer_refresh_ms = 0;
      peer_refresh_in_flight = false;

      if (client_initialized) {
        std::cout
            << R"({"jsonrpc":"2.0","method":"notifications/tools/list_changed"})"
            << '\n'
            << std::flush;
      }
      schedule_peer_refresh();
      return true;
    } catch (const std::exception &e) {
      if (!token_file.empty()) {
        std::string msg = e.what();
        if (msg.find("token") != std::string::npos ||
            msg.find("revoked") != std::string::npos ||
            msg.find("AuthenticateToken") != std::string::npos) {
          last_auth_error = msg;
        }
      }
      backoff_ms = std::min<uint64_t>(backoff_ms * 2, 500);
      next_reconnect_ms = now_ms() + backoff_ms;
      return false;
    }
  };

  if (sock.fd >= 0)
    next_peer_refresh_ms = now_ms();

  for (;;) {
    int timeout_ms = -1;
    uint64_t now = now_ms();
    if (sock.fd < 0) {
      if (eof)
        return 0;
      if (now >= next_reconnect_ms) {
        if (!try_reconnect()) {
          now = now_ms();
          uint64_t rem = next_reconnect_ms > now ? next_reconnect_ms - now : 50;
          timeout_ms = int(std::min<uint64_t>(rem, 500));
        }
      } else {
        timeout_ms = int(std::min<uint64_t>(next_reconnect_ms - now, 500));
      }
    } else if (!eof) {
      if (!peer_refresh_in_flight && now >= next_peer_refresh_ms) {
        schedule_peer_refresh();
      }
      if (sock.fd >= 0 && next_peer_refresh_ms > now) {
        timeout_ms =
            int(std::min<uint64_t>(next_peer_refresh_ms - now, 5000));
      }
    }

    pollfd fds[] = {
        {eof ? -1 : STDIN_FILENO, POLLIN, 0},
        {sock.fd, POLLIN, 0},
    };
    int ready = poll(fds, 2, timeout_ms);
    if (ready < 0 && errno == EINTR)
      continue;
    sys_check(ready >= 0, "MCP bridge poll");

    if (sock.fd >= 0) {
      if (fds[1].revents & POLLIN) {
        char next{};
        ssize_t peek = recv(sock.fd, &next, 1, MSG_PEEK);
        if (peek == 0 || (peek < 0 && errno != EINTR && errno != EAGAIN)) {
          if (handle_disconnect("daemon closed socket"))
            return 0;
        } else if (peek > 0) {
          try {
            auto p = receive_packet(sock.fd);
            std::optional<InFlight> req;
            if (p.request_id.value) {
              if (auto it = in_flight.find(p.request_id.value);
                  it != in_flight.end()) {
                req = std::move(it->second);
                in_flight.erase(it);
              }
            }
            if (req && req->internal) {
              peer_refresh_in_flight = false;
              if (auto r = std::get_if<McpResponse>(&p.message))
                apply_directory_snapshot(r->json);
            } else if (auto r = std::get_if<McpResponse>(&p.message)) {
              if (req && req->method == "initialize")
                client_initialized = true;
              std::cout << r->json << '\n' << std::flush;
            } else if (auto n = std::get_if<McpNotification>(&p.message)) {
              std::cout << n->json << '\n' << std::flush;
            } else if (auto e = std::get_if<ErrorResponse>(&p.message)) {
              if (req && req->has_id)
                emit_json_error(req->rpc_id, -32000, e->message);
            }
            if (eof && !has_client_in_flight())
              return 0;
          } catch (const std::exception &e) {
            if (handle_disconnect(e.what()))
              return 0;
          }
        }
      } else if (fds[1].revents & (POLLHUP | POLLERR)) {
        if (handle_disconnect("daemon socket hangup"))
          return 0;
      }
    }

    if (!eof && (fds[0].revents & (POLLIN | POLLHUP))) {
      char bytes[32768];
      auto n = read(STDIN_FILENO, bytes, sizeof bytes);
      if (n < 0 && errno == EINTR)
        continue;
      sys_check(n >= 0, "read MCP stdin");
      if (n == 0) {
        eof = true;
        if (sock.fd >= 0)
          shutdown(sock.fd, SHUT_WR);
        if (sock.fd < 0 || !has_client_in_flight())
          return 0;
        continue;
      }
      input.append(bytes, size_t(n));
      size_t at = 0, end;
      while ((end = input.find('\n', at)) != input.npos) {
        if (end > at) {
          std::string line = input.substr(at, end - at);
          if (!line.empty() && line.back() == '\r')
            line.pop_back();
          if (!line.empty()) {
            ParsedLine meta = inspect_jsonrpc(line);
            if (meta.method == "initialize")
              cached_initialize = line;
            else if (meta.method == "notifications/initialized") {
              cached_initialized = line;
              client_initialized = true;
            }

            // Always prefer local side2d again as soon as it recovers.
            if (sock.fd < 0)
              try_reconnect();

            if (sock.fd < 0) {
              if (meta.method == "initialize" && meta.has_id) {
                client_initialized = true;
                emit_json({{"jsonrpc", "2.0"},
                           {"id", meta.rpc_id},
                           {"result", build_local_initialize_result(meta.params)}});
              } else if (meta.method == "notifications/initialized" &&
                         !meta.has_id) {
                client_initialized = true;
              } else if (meta.method == "ping" && meta.has_id) {
                emit_json({{"jsonrpc", "2.0"},
                           {"id", meta.rpc_id},
                           {"result", nlohmann::json::object()}});
              } else if (!meta.valid_json) {
                emit_json_error(nullptr, -32700, "Parse error");
              } else if (meta.has_id && !last_auth_error.empty()) {
                emit_json_error(
                    meta.rpc_id, -32001,
                    "permission_denied: token authentication failed (" +
                        last_auth_error + ")");
              } else if (meta.has_id) {
                // Safe Read-Only Failover: ONLY for new, explicitly
                // host-targeted, side-effect-free read tools.
                // A cached peer connection cannot enforce the local token.
                if (token_file.empty() && meta.method == "tools/call" && !meta.host.empty() &&
                    is_safe_readonly_failover_tool(meta.tool_name)) {
                  auto disk_cache = load_peer_cache(peers_path);
                  auto target_peer = find_cached_peer(disk_cache, meta.host);
                  if (!target_peer)
                    target_peer = find_cached_peer(peer_cache, meta.host);
                  if (target_peer) {
                    try {
                      execute_readonly_peer_failover(
                          meta, *target_peer, hello_version, client_name,
                          cached_initialize, cached_initialized);
                    } catch (const std::exception &e) {
                      emit_json_error(
                          meta.rpc_id, -32001,
                          "local side2d unavailable and read-only failover to "
                          "peer '" +
                              meta.host + "' failed (not retried): " +
                              e.what());
                    }
                  } else {
                    emit_json_error(
                        meta.rpc_id, -32001,
                        "local side2d unavailable and peer '" + meta.host +
                            "' not found in cached MCP peer directory");
                  }
                } else if (meta.method == "tools/call" &&
                           !meta.tool_name.empty()) {
                  std::string reason =
                      meta.host.empty()
                          ? "local/untargeted calls cannot fail over"
                          : "mutating or non-allowlisted tool '" +
                                meta.tool_name + "' cannot fail over";
                  emit_json_error(
                      meta.rpc_id, -32001,
                      "local side2d is unavailable (" + reason +
                          "); request was not sent");
                } else {
                  std::string label =
                      meta.method.empty() ? "request" : meta.method;
                  emit_json_error(
                      meta.rpc_id, -32001,
                      "local side2d is unavailable (reconnecting); '" + label +
                          "' cannot fail over and was not sent");
                }
              }
            } else {
              uint64_t rid = ++seq;
              in_flight.emplace(rid, InFlight{meta.rpc_id, meta.has_id,
                                              meta.method, false});
              try {
                send_packet(sock.fd, {{rid}, McpRequest{std::move(line)}});
              } catch (const std::exception &e) {
                if (handle_disconnect(e.what()))
                  return 0;
              }
            }
          }
        }
        at = end + 1;
      }
      input.erase(0, at);
      if (input.size() > max_frame - 64)
        throw std::runtime_error("MCP input exceeds frame limit");
    }
  }
}
