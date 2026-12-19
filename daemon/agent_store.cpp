#include "daemon/agent_store.hpp"
#include "daemon/config_store.hpp"
#include <charconv>
#include <fcntl.h>
#include <filesystem>
#include <sys/stat.h>
#include <unistd.h>

namespace side2 {
namespace {
using Json = nlohmann::json;
namespace fs = std::filesystem;

void require(bool ok) {
  if (!ok)
    throw Problem(ErrorCode::Invalid, "invalid agent policy or receipt");
}

std::optional<Json> read_private(int parent, const std::string &name,
                                 size_t limit) {
  Fd file(openat(parent, name.c_str(),
                 O_RDONLY | O_NOFOLLOW | O_CLOEXEC | O_NONBLOCK));
  if (file.fd < 0 && errno == ENOENT)
    return {};
  struct stat st{};
  require(file.fd >= 0 && fstat(file.fd, &st) == 0 && S_ISREG(st.st_mode) &&
          st.st_uid == geteuid() && !(st.st_mode & 0077) && st.st_size > 0 &&
          uint64_t(st.st_size) <= limit);
  std::string data(size_t(st.st_size), '\0');
  for (size_t offset = 0; offset < data.size();) {
    auto n = read(file.fd, data.data() + offset, data.size() - offset);
    if (n < 0 && errno == EINTR)
      continue;
    require(n > 0);
    offset += size_t(n);
  }
  auto value = Json::parse(
      data,
      [](int depth, Json::parse_event_t, Json &) {
        require(depth <= 8);
        return true;
      },
      false);
  require(value.is_object());
  return value;
}

void write_synced(int parent, const std::string &name, const Json &receipt) {
  auto data = receipt.dump();
  require(data.size() <= 4096);
  Fd file(openat(parent, name.c_str(),
                 O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600));
  sys_check(file.fd >= 0, "reserve agent request");
  for (size_t offset = 0; offset < data.size();) {
    auto n = write(file.fd, data.data() + offset, data.size() - offset);
    if (n < 0 && errno == EINTR)
      continue;
    sys_check(n > 0, "store agent request");
    offset += size_t(n);
  }
  sys_check(fsync(file.fd) == 0, "sync agent request");
}

void verify_path(const std::string &path) {
  require(path.size() <= 4096 && path.find('\0') == path.npos &&
          fs::path(path).is_absolute());
}
} // namespace

std::map<std::string, AgentProfile>
load_agent_profiles(const std::string &state) {
  std::map<std::string, AgentProfile> result;
  auto file = read_private(AT_FDCWD, state + "/agent-profiles.json", 65536);
  if (!file)
    return result; // No implicit launch profiles.
  const auto &profiles = file->at("profiles");
  require(file->size() == 1 && profiles.is_array() && profiles.size() <= 64);
  for (const auto &v : profiles) {
    require(v.is_object() && v.size() == 6);
    AgentProfile p;
    p.id = v.at("profile_id").get<std::string>();
    p.label = v.at("label").get<std::string>();
    p.harness = v.at("harness").get<std::string>();
    p.executable = v.at("executable").get<std::string>();
    p.cwd = v.at("cwd").get<std::string>();
    require(!p.id.empty() && p.id.size() <= 64 && !p.label.empty() &&
            p.label.size() <= 128 && !result.contains(p.id));
    for (unsigned char c : p.id)
      require(std::isalnum(c) || c == '-' || c == '_' || c == '.');
    for (unsigned char c : p.label)
      require(c >= 32 && c != 127);
    require(p.harness == "codex" || p.harness == "claude" ||
            p.harness == "agy");
    verify_path(p.cwd);
    verify_path(p.executable);
    require(fs::path(p.executable).filename() == p.harness);
    const auto &allowed = v.at("space_ids");
    require(allowed.is_array() && !allowed.empty() && allowed.size() <= 128);
    for (const auto &item : allowed) {
      auto id = item.get<std::string>();
      uint64_t space{};
      auto [end, ec] = std::from_chars(id.data(), id.data() + id.size(), space);
      require(ec == std::errc{} && end == id.data() + id.size() && space &&
              std::to_string(space) == id);
      p.spaces.insert(space);
    }
    result.emplace(p.id, p);
  }
  return result;
}

AgentLedger::AgentLedger(const std::string &state) {
  Fd parent(open(state.c_str(), O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW));
  sys_check(parent.fd >= 0, "open agent state");
  if (mkdirat(parent.fd, "agent-requests", 0700) == 0)
    sys_check(fsync(parent.fd) == 0, "sync agent state");
  else
    sys_check(errno == EEXIST, "create agent request directory");
  dir = Fd(openat(parent.fd, "agent-requests",
                  O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW));
  struct stat st{};
  require(dir.fd >= 0 && fstat(dir.fd, &st) == 0 && st.st_uid == geteuid() &&
          !(st.st_mode & 0077));
  for ([[maybe_unused]] const auto &item :
       fs::directory_iterator(state + "/agent-requests"))
    if (++count >= 16384)
      break;
}

std::string AgentLedger::key(const AgentActor &actor,
                             const std::string &request_id) {
  return sha256_hex(Json::array({actor.subject, request_id}).dump());
}

std::optional<Json> AgentLedger::lookup(const std::string &key) const {
  return read_private(dir.fd, key, 4096);
}

void AgentLedger::reserve(const std::string &key, const Json &receipt) {
  if (count >= 16384)
    throw Problem(ErrorCode::Limit, "agent request ledger full");
  ++count;
  write_synced(dir.fd, key, receipt);
  sys_check(fsync(dir.fd) == 0, "sync agent reservation");
}

void AgentLedger::finish(const std::string &key, const Json &receipt) const {
  auto tmp = key + ".new";
  write_synced(dir.fd, tmp, receipt);
  sys_check(renameat(dir.fd, tmp.c_str(), dir.fd, key.c_str()) == 0 &&
                fsync(dir.fd) == 0,
            "commit agent receipt");
}
} // namespace side2
