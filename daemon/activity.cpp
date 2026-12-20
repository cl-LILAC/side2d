#include "daemon/activity.hpp"
#include "daemon/agent_status.hpp"
#include "daemon/log.hpp"
#include <algorithm>
#include <array>
#include <cstdlib>
#include <fcntl.h>
#include <map>
#include <nlohmann/json.hpp>
#include <set>
#include <spawn.h>
#include <sys/mman.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/wait.h>

namespace side2 {
using Json = nlohmann::json;
namespace {

// Reject paths, addresses, control characters and automatically generated
// long titles. Only these display labels cross the process boundary.
std::string label(const std::string &raw, const std::string &fallback) {
  if (raw.empty() || raw.size() > 64 || raw.front() == ' ' ||
      raw.back() == ' ' ||
      raw.find_first_not_of("abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWX"
                            "YZ0123456789 ._+-()") != std::string::npos)
    return fallback;
  return raw;
}

const char *stateName(AgentState s) {
  switch (s) {
  case AgentState::Working:
    return "working";
  case AgentState::Idle:
    return "idle";
  case AgentState::Blocked:
    return "blocked";
  default:
    return "unknown";
  }
}

void append(Json &out, const std::string &host, const WorkspaceState &ws,
            const std::vector<TerminalSummary> &terminals,
            const std::vector<AgentStatusUpdate> &agents,
            const std::vector<PromptOpened> &prompts) {
  out["hosts"].push_back(host);
  std::set<SessionId> alive, waiting;
  for (const auto &t : terminals)
    if (t.alive)
      alive.insert(t.session_id);
  for (const auto &p : prompts)
    waiting.insert(p.session_id);
  std::map<SessionId, const AgentStatusUpdate *> reports;
  for (const auto &a : agents)
    reports[a.session_id] = &a;
  std::map<SpaceId, std::string> spaces;
  for (const auto &space : ws.spaces)
    spaces[space.space_id] = label(space.name, "Project");
  for (const auto &tab : ws.tabs) {
    for (const auto &node : tab.nodes) {
      auto id = node.session_id;
      if (node.is_split || node.kind != PaneKind::Terminal || !alive.erase(id))
        continue;
      auto a = reports[id];
      auto state = a ? a->state : AgentState::Unknown;
      bool prompt = waiting.contains(id) || (a && question_pending(*a));
      if (!prompt &&
          (state == AgentState::Exited ||
           (state == AgentState::Unknown && (!a || a->harness.empty()) &&
            node.keep.harness.empty())))
        continue;
      auto project =
          spaces.contains(tab.space_id) ? spaces.at(tab.space_id) : "Project";
      auto task = label(node.pane_name, label(tab.title, project));
      out["agents"].push_back(
          {{"host", host},
           {"project", project},
           {"task", task},
           {"state", stateName(state)},
           {"needs_input", prompt || state == AgentState::Blocked}});
    }
  }
}
} // namespace

std::string activity_json(uint64_t now, const std::string &local,
                          const WorkspaceState &workspace,
                          const std::vector<TerminalSummary> &terminals,
                          const std::vector<AgentStatusUpdate> &reports,
                          const PromptListing &prompts,
                          const FleetPeersListing &fleet) {
  Json out = {{"hosts", Json::array()}, {"agents", Json::array()}};
  append(out, label(local, "local"), workspace, terminals, reports,
         prompts.prompts);
  unsigned offline = 0, n = 0;
  for (const auto &p : fleet.peers) {
    ++n;
    if (p.state != FleetPeerState::Connected || !p.last_seen_ms ||
        now - p.last_seen_ms > 30000) {
      ++offline;
      continue;
    }
    append(out, label(p.id, "peer-" + std::to_string(n)), p.workspace,
           p.terminals, p.agent_statuses, p.prompts);
  }
  out["offline"] = offline;
  // Never present a truncated view as a complete, all-clear snapshot.
  if (out["hosts"].size() > 64 || out["agents"].size() > 256)
    return {};
  return out.dump() + "\n";
}

void Activity::open(const std::string &daemon_path) {
  auto env = [](const char *key) {
    auto value = std::getenv(key);
    return value ? std::string(value) : std::string();
  };
  if (env("SIDE2_ACTIVITY") != "1")
    return;
  url = env("SIDE2_ACTIVITY_URL");
  ca = env("SIDE2_ACTIVITY_CA_FILE");
  token_file = env("SIDE2_ACTIVITY_TOKEN_FILE");
  if (!url.empty() &&
      (!url.starts_with("https://") || ca.empty() || token_file.empty())) {
    SIDE2_LOG_WARN(
        "activity",
        "side2d: invalid HTTPS activity configuration, push disabled");
    url.clear();
  }
  // The parent directory is already private and the daemon holds its lock.
  std::string name = daemon_path + ".activity";
  auto addr = address(name);
  struct stat st{};
  if (lstat(name.c_str(), &st) == 0) {
    if (!S_ISSOCK(st.st_mode) || st.st_uid != geteuid())
      throw std::runtime_error("unsafe activity socket path");
    sys_check(unlink(name.c_str()) == 0, "remove stale activity socket");
  }
  listener = Fd(socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0));
  sys_check(listener.fd >= 0 &&
                bind(listener.fd, (sockaddr *)&addr, sizeof addr) == 0,
            "bind activity socket");
  path = name;
  sys_check(chmod(path.c_str(), 0600) == 0 && listen(listener.fd, 8) == 0,
            "listen for activity");
}

Activity::~Activity() {
  if (!path.empty())
    unlink(path.c_str());
}

void Activity::serve(const std::string &json) {
  Fd client(
      accept4(listener.fd, nullptr, nullptr, SOCK_NONBLOCK | SOCK_CLOEXEC));
  if (client.fd < 0 || !peer_is(client.fd, geteuid()))
    return;
  // A slow reader gets EOF without a final newline. Never wait on the IDE loop.
  if (!json.empty())
    (void)send(client.fd, json.data(), json.size(),
               MSG_NOSIGNAL | MSG_DONTWAIT);
}

int Activity::timeout(uint64_t now) const {
  if (url.empty() || child > 0)
    return -1;
  return next_push > now ? int(next_push - now) : 0;
}

namespace {
// Use anonymous descriptors for both the body and authorization header.
// Keep credentials out of argv, the environment, disk scratch and logs.
Fd payload(std::string_view bytes) {
  Fd mem(memfd_create("activity", MFD_CLOEXEC));
  if (mem.fd < 0 ||
      write(mem.fd, bytes.data(), bytes.size()) != ssize_t(bytes.size()) ||
      lseek(mem.fd, 0, SEEK_SET) != 0)
    return {};
  return Fd(fcntl(mem.fd, F_DUPFD_CLOEXEC, 4));
}

pid_t push(const std::string &url, const std::string &ca,
           const std::string &file, const std::string &data) {
  Fd key(::open(file.c_str(), O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC));
  struct stat st{};
  if (key.fd < 0 || fstat(key.fd, &st) != 0 || !S_ISREG(st.st_mode) ||
      st.st_uid != geteuid() || (st.st_mode & 077) || st.st_size < 32 ||
      st.st_size > 258)
    return -1;
  std::string token(st.st_size, '\0');
  if (read(key.fd, token.data(), token.size()) != st.st_size)
    return -1;
  if (token.ends_with('\n'))
    token.pop_back();
  if (token.ends_with('\r'))
    token.pop_back();
  if (token.size() < 32 || token.size() > 256 ||
      !std::all_of(token.begin(), token.end(),
                   [](unsigned char c) { return c > 32 && c < 127; }))
    return -1;
  Fd auth = payload("Authorization: Bearer " + token + "\n");
  Fd body = payload(data);
  if (auth.fd < 0 || body.fd < 0)
    return -1;

  // No shell, user curl config, proxy, redirects, command input or retained
  // helper. The existing SIGCHLD loop reaps at most one bounded transfer.
  std::vector<std::string> args = {"/usr/bin/curl",
                                   "-q",
                                   "--silent",
                                   "--fail",
                                   "--globoff",
                                   "--proto",
                                   "=https",
                                   "--disallow-username-in-url",
                                   "--noproxy",
                                   "*",
                                   "--connect-timeout",
                                   "2",
                                   "--max-time",
                                   "5",
                                   "--output",
                                   "/dev/null",
                                   "--cacert",
                                   ca,
                                   "--header",
                                   "@/proc/self/fd/3",
                                   "--header",
                                   "Content-Type: application/json",
                                   "--request",
                                   "PUT",
                                   "--data-binary",
                                   "@-",
                                   "--url",
                                   url};
  std::vector<char *> argv;
  for (auto &s : args)
    argv.push_back(s.data());
  argv.push_back(nullptr);
  char *env[] = {nullptr};
  posix_spawn_file_actions_t files;
  if (posix_spawn_file_actions_init(&files) != 0)
    return -1;
  pid_t pid = -1;
  if (posix_spawn_file_actions_adddup2(&files, body.fd, 0) != 0 ||
      posix_spawn_file_actions_adddup2(&files, auth.fd, 3) != 0 ||
      posix_spawn_file_actions_addclosefrom_np(&files, 4) != 0 ||
      posix_spawn(&pid, argv.front(), &files, nullptr, argv.data(), env) != 0)
    pid = -1;
  posix_spawn_file_actions_destroy(&files);
  return pid;
}
} // namespace

void Activity::report(bool success) {
  if (failed == success) {
    if (success)
      SIDE2_LOG_INFO("activity", "side2d: activity delivery restored");
    else
      SIDE2_LOG_WARN("activity", "side2d: activity delivery failed");
  }
  failed = !success;
}
void Activity::publish(const std::string &json, uint64_t now) {
  next_push = now + 10000;
  child = json.empty() ? -1 : push(url, ca, token_file, json);
  if (child < 0)
    report(false);
}
void Activity::reaped(pid_t pid, int status) {
  if (pid != child)
    return;
  child = -1;
  report(WIFEXITED(status) && WEXITSTATUS(status) == 0);
}
} // namespace side2
