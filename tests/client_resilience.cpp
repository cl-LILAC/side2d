// Standalone headless gate. Link against the desktop client objects in place
// of client/main.cpp, plus side2_shared and the usual desktop libraries.
// Run from the source root with a 20-second outer timeout.
#include "client/lua/ui.hpp"
#include <chrono>
#include <csignal>
#include <iostream>
#include <poll.h>
#include <sys/socket.h>
#include <sys/wait.h>

using namespace side2;
using namespace side2::ui;
using namespace std::chrono_literals;
using Clock = std::chrono::steady_clock;

static void check(bool ok, const char *what) {
  if (!ok)
    throw std::runtime_error(what);
}

template <typename Request> static RequestId expect(int fd) {
  auto p = receive_packet(fd);
  check(std::holds_alternative<Request>(p.message), "unexpected request");
  return p.request_id;
}

static void greet(int fd) {
  Welcome welcome;
  welcome.version = config_server_revision;
  send_packet(fd, {expect<Hello>(fd), welcome});
}

static void hydrate(int fd) {
  greet(fd);
  send_packet(fd, {expect<WorkspaceGet>(fd), WorkspaceState{}});
  send_packet(fd, {expect<AgentStatusList>(fd), AgentStatusListing{}});
}

static void removal(Workspace &local, const std::string &stage) {
  int fds[2];
  sys_check(pipe(fds) == 0, "pipe");
  Fd ready(fds[0]), marker(fds[1]);
  Clock::time_point start;
  {
    Workspace *displayed = &local;
    HostManager hosts(local, [] {}, [&](Workspace &ws) { displayed = &ws; });
    HostSpec spec;
    spec.id = "stalled";
    spec.cmd = {"/proc/self/exe", stage, std::to_string(marker.fd)};
    hosts.add(spec);
    pollfd pfd{ready.fd, POLLIN, 0};
    check(poll(&pfd, 1, 2000) == 1, "bridge never reached stall");
    if (stage == "connected") {
      auto deadline = Clock::now() + 2s;
      while (!hosts.workspace_for(spec.id) && Clock::now() < deadline) {
        hosts.tick();
        std::this_thread::sleep_for(1ms);
      }
      check(hosts.select(spec.id) && displayed != &local, "remote not selected");
      displayed->interrupt();
      hosts.reconnect(spec.id); // before tick has noticed the failure
      check(displayed == &local, "manual reconnect left the UI on a dead workspace");
    }
    start = Clock::now();
    hosts.remove("stalled");
    auto ms = std::chrono::duration<double, std::milli>(Clock::now() - start);
    std::cout << stage << " removal took " << ms.count() << " ms\n";
    check(ms < 250ms, "host removal blocked the UI");
    check(hosts.list().size() == 1, "removed host still listed");
  }
  check(Clock::now() - start < 1s, "shutdown did not cancel the connector");
  check(waitpid(-1, nullptr, WNOHANG) == -1 && errno == ECHILD, "bridge not reaped");
}

static void cancel_blocked_write() {
  int sv[2];
  sys_check(socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, sv) == 0, "socketpair");
  Fd peer(sv[1]);
  int bytes = 4096;
  sys_check(setsockopt(sv[0], SOL_SOCKET, SO_SNDBUF, &bytes, sizeof bytes) == 0,
            "small send buffer");
  std::jthread server([&] { hydrate(peer.fd); });
  Workspace ws{Fd(sv[0]), [] {}};
  server.join();
  bool failed = false;
  std::jthread sender([&] {
    try {
      ws.request(TerminalInputBytes{{1}, std::string(1024 * 1024, 'a')});
    } catch (const std::runtime_error &) {
      failed = true;
    }
  });
  // Leave the peer unread so the request cannot fit into the socket buffer.
  pollfd pfd{peer.fd, POLLIN, 0};
  check(poll(&pfd, 1, 2000) == 1, "request never started");
  auto start = Clock::now();
  ws.interrupt();
  sender.join();
  check(failed && Clock::now() - start < 250ms, "send cancellation blocked");
}

static void timer_budget(Workspace &ws) {
  Windows windows(ws);
  Panes panes(ws);
  Ui ui(panes, windows, "tests/client_timer.lua");
  check(ui.error.empty() && ui.timers.size() == 2, "timer fixture did not load");
  std::this_thread::sleep_for(10ms);
  ui.tick_timers();
  check(ui.error.find("instruction budget exceeded") != std::string::npos,
        "runaway timer did not trip the hook");
  ui.error.clear();
  ui.notify("check");
  std::this_thread::sleep_for(10ms);
  ui.tick_timers();
  ui.notify("check_disabled");
  check(ui.error.empty() && ui.timers.empty(), "timer recovery failed");
}

int main(int argc, char **argv) {
  if (argc == 3) {
    // Serve the real wire handshake, then stop responding at the chosen RPC.
    // Ignore TERM so the test also exercises bounded subprocess cleanup.
    signal(SIGTERM, SIG_IGN);
    const std::string stage = argv[1];
    if (stage == "workspace") {
      greet(0);
      expect<WorkspaceGet>(0);
    } else if (stage == "connected") {
      hydrate(0);
      send_packet(0, {expect<PromptsRead>(0), PromptListing{}});
    } else if (stage == "prompts") {
      hydrate(0);
      expect<PromptsRead>(0);
    } else {
      expect<Hello>(0);
    }
    sys_check(write(std::stoi(argv[2]), "x", 1) == 1, "signal stall");
    std::this_thread::sleep_for(4s);
    return 0;
  }
  alarm(18); // Keep a broken timer hook from hanging the test process.
  int sv[2];
  sys_check(socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, sv) == 0, "socketpair");
  Fd peer(sv[1]);
  std::jthread server([&] { hydrate(peer.fd); });
  Workspace ws{Fd(sv[0]), [] {}};
  server.join();
  removal(ws, "workspace");
  removal(ws, "hello");
  removal(ws, "prompts");
  removal(ws, "connected");
  cancel_blocked_write();
  timer_budget(ws);

  // Even a partial frame must not keep a synchronous read alive forever.
  sys_check(write(peer.fd, "x", 1) == 1, "partial header");
  auto start = Clock::now();
  try {
    ws.request(WorkspaceGet{});
  } catch (const std::runtime_error &) {
    check(!ws.healthy() && ws.error_text().find("timed out") != std::string::npos,
          "timeout did not invalidate the connection");
    check(Clock::now() - start < 8s, "request deadline missed");
    std::cout << "client cancellation, deadline, reaping and timer budget verified\n";
    return 0;
  }
  throw std::runtime_error("missing request timeout");
}
