#pragma once
#include "daemon/agent_directory.hpp"
#include "shared/io.hpp"

namespace side2 {

struct AgentProfile {
  std::string id, label, harness, executable, cwd;
  std::set<uint64_t> spaces;
};

// Only the operator's private state directory supplies launch policy. It is
// never part of workspace metadata, remotely editable config, or an RPC.
std::map<std::string, AgentProfile>
load_agent_profiles(const std::string &state);

// A reservation is durable before either the target effect or hub forwarding.
// Never free or reuse an ID automatically, including after a crash. A pending
// receipt is deliberately indistinguishable from uncertain delivery on replay.
class AgentLedger {
  using Json = nlohmann::json;
  Fd dir;
  size_t count{};

public:
  explicit AgentLedger(const std::string &state);
  static std::string key(const AgentActor &actor,
                         const std::string &request_id);
  std::optional<Json> lookup(const std::string &key) const;
  void reserve(const std::string &key, const Json &receipt);
  void finish(const std::string &key, const Json &receipt) const;
};

} // namespace side2
