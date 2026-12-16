#include "shared/io.hpp"
#include <algorithm>
#include <cerrno>
#include <chrono>
#include <iostream>
#include <map>
#include <nlohmann/json.hpp>
#include <optional>
#include <poll.h>
#include <string>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>

namespace {
uint64_t now_ms() {
  return uint64_t(std::chrono::duration_cast<std::chrono::milliseconds>(
                      std::chrono::steady_clock::now().time_since_epoch())
                      .count());
}

void emit_json_error(const nlohmann::json &rpc_id, int code,
                     const std::string &message) {
  nlohmann::json err = {
      {"jsonrpc", "2.0"},
      {"id", rpc_id},
      {"error", {{"code", code}, {"message", message}}},
  };
  std::cout << err.dump() << '\n' << std::flush;
}

struct InFlight {
  nlohmann::json rpc_id;
  bool has_id{};
  std::string method;
};

struct ParsedLine {
  bool valid_json{};
  bool has_id{};
  nlohmann::json rpc_id;
  std::string method;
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
    }
  } catch (const std::exception &) {
  }
  return out;
}
} // namespace

// Stdio is newline-delimited JSON. Daemon framing stays on its private socket.
// The independent read sides let cancellations and tool-list notifications pass
// while an earlier tools/call is waiting for the user.
//
// When side2d restarts, the bridge stays alive on stdio, explicitly fails any
// in-flight requests (never replaying writes), reconnects with backoff, and
// silently re-runs Hello + MCP initialize / notifications/initialized so live
// Codex / Agy / Claude MCP clients recover without "Transport closed".
int mcp_bridge(side2::Fd sock, std::string socket_path, uint16_t hello_version,
               std::string client_name) {
  using namespace side2;
  uint64_t seq = 1;
  std::string input;
  bool eof = false;

  std::map<uint64_t, InFlight> in_flight;
  std::string cached_initialize;
  std::string cached_initialized;
  bool client_initialized = false;

  uint64_t backoff_ms = 50;
  uint64_t next_reconnect_ms = 0;

  auto handle_disconnect = [&](const char *reason) -> bool {
    if (sock.fd >= 0)
      sock = Fd{};
    for (const auto &[wire_id, req] : in_flight) {
      if (!req.has_id)
        continue;
      std::string label = req.method.empty() ? "request" : req.method;
      emit_json_error(
          req.rpc_id, -32001,
          "side2d disconnected while '" + label + "' was in flight (" +
              reason +
              "); not replayed — verify state before retrying writes");
    }
    in_flight.clear();
    if (eof)
      return true; // Caller closed stdin; exit cleanly instead of reconnecting.
    backoff_ms = 50;
    next_reconnect_ms = now_ms() + backoff_ms;
    return false;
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

      if (client_initialized) {
        std::cout
            << R"({"jsonrpc":"2.0","method":"notifications/tools/list_changed"})"
            << '\n'
            << std::flush;
      }
      return true;
    } catch (const std::exception &) {
      backoff_ms = std::min<uint64_t>(backoff_ms * 2, 500);
      next_reconnect_ms = now_ms() + backoff_ms;
      return false;
    }
  };

  for (;;) {
    int timeout_ms = -1;
    if (sock.fd < 0) {
      if (eof)
        return 0;
      uint64_t now = now_ms();
      if (now >= next_reconnect_ms) {
        if (!try_reconnect()) {
          now = now_ms();
          uint64_t rem = next_reconnect_ms > now ? next_reconnect_ms - now : 50;
          timeout_ms = int(std::min<uint64_t>(rem, 500));
        }
      } else {
        timeout_ms = int(std::min<uint64_t>(next_reconnect_ms - now, 500));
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
            if (auto r = std::get_if<McpResponse>(&p.message)) {
              if (req && req->method == "initialize")
                client_initialized = true;
              std::cout << r->json << '\n' << std::flush;
            } else if (auto n = std::get_if<McpNotification>(&p.message)) {
              std::cout << n->json << '\n' << std::flush;
            } else if (auto e = std::get_if<ErrorResponse>(&p.message)) {
              if (req && req->has_id)
                emit_json_error(req->rpc_id, -32000, e->message);
            }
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
        if (sock.fd < 0 || in_flight.empty())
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

            if (sock.fd < 0)
              try_reconnect();

            if (sock.fd < 0) {
              if (meta.has_id) {
                std::string label =
                    meta.method.empty() ? "request" : meta.method;
                emit_json_error(
                    meta.rpc_id, -32001,
                    "side2d temporarily disconnected (reconnecting); '" +
                        label + "' was not sent");
              } else if (!meta.valid_json) {
                emit_json_error(nullptr, -32700, "Parse error");
              }
            } else {
              uint64_t rid = ++seq;
              in_flight.emplace(rid,
                                InFlight{meta.rpc_id, meta.has_id, meta.method});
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
