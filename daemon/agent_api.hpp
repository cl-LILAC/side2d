#pragma once
#include "daemon/agent_store.hpp"
#include <functional>
#include <memory>

namespace side2 {

struct AgentResult {
  std::string error;
  nlohmann::json payload = nlohmann::json::object();
};

using AgentReply = std::function<void(AgentResult)>;

// No generic dispatch capability is exposed to the action controller. These
// operations are only installed by the owning daemon, or by test doubles.
struct AgentBackend {
  // May only be raised before forwarding a create request to a PTY owner.
  struct UnavailableProfile {};
  // A nonzero ID means the process and pane were both registered. Zero is
  // indeterminate (e.g. a holder started but its handshake was lost).
  std::function<void(const AgentProfile &, uint64_t space, uint64_t tab,
                     std::function<void(uint64_t)>)>
      launch;
  enum class Submission { Refused, Submitted, Uncertain };
  std::function<void(const AgentSession &, const std::string &,
                     std::function<void(Submission)>)>
      message;
  std::function<void(AgentRpc, std::function<void(Message)>)> route;
  std::function<uint64_t()> wall_now_ms;
};

class AgentApi {
  using Json = nlohmann::json;
  std::string local, issuer;
  uint64_t daemon_id;
  AgentBackend backend;
  std::map<std::string, AgentProfile> profiles;
  std::unique_ptr<AgentLedger> ledger;

  void dispatch(const AgentActor &actor, const Json &request, bool remote,
                AgentReply reply);
  void target(const AgentActor &actor, const Json &request, AgentReply reply);
  void forward(const AgentActor &actor, const Json &request, AgentReply reply);

public:
  AgentDirectory directory;
  AgentApi(std::string local, std::string issuer, uint64_t daemon_id,
           uint64_t epoch, const std::string &state, AgentBackend backend);
  void call(const CallerContext &caller, const Json &request, AgentReply reply);
  void accept(const AgentRpc &rpc, std::function<void(Message)> reply);
};
} // namespace side2
