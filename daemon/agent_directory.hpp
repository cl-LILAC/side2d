#pragma once
#include "daemon/ops.hpp"
#include <deque>
#include <map>
#include <nlohmann/json.hpp>
#include <set>

namespace side2 {

// Constructed by the authenticated ingress. subject is an opaque, stable
// per-issuer credential identity, never a display name or connection ID.
struct AgentActor {
  CallerContext grants;
  std::string subject;
};

struct AgentLocation {
  uint64_t space{}, tab{};
  std::string name;
  bool ambiguous{};
  bool operator==(const AgentLocation &) const = default;
};

struct AgentSession {
  uint64_t id{};
  AgentLocation location;
  std::string ref, harness, external, owner;
  AgentState state{AgentState::Unknown};
  bool alive{true}, prompt{}, question_pending{}, ready{};
  std::optional<int32_t> exit_status;
  // Local round identity survives enrichment by an explicit hook. External
  // identifiers are only used for matching, never returned to observers.
  std::string round, reported_round, outcome;
  bool active{};
  bool operator==(const AgentSession &) const = default;
  bool visible(const AgentActor &actor) const;
  bool may_message(const AgentActor &actor) const;
  bool can_message(const AgentActor &actor) const;
};

// A projection of the daemon's event stream. Reads never attach, spawn,
// recover a terminal, clear attention, or inspect a transcript.
class AgentDirectory {
  using Json = nlohmann::json;
  struct Event {
    uint64_t cursor{};
    std::string kind;
    AgentSession session;
  };
  struct Space {
    std::string name;
    uint64_t active_tab{};
    bool operator==(const Space &) const = default;
  };
  struct Tab {
    std::string title;
    uint64_t space{}, active_session{};
    bool operator==(const Tab &) const = default;
  };
  const uint64_t epoch;
  uint64_t cursor{}, next_ref{}, next_round{}, active_space{};
  std::map<uint64_t, Space> spaces;
  std::map<uint64_t, Tab> tabs;
  std::map<uint64_t, AgentLocation> locations;
  std::map<uint64_t, AgentSession> sessions;
  std::map<std::pair<uint64_t, uint64_t>, uint64_t> prompts;
  std::deque<Event> history;

  void publish(std::string kind, const AgentSession &s);
  AgentSession &ensure(uint64_t id);
  void exit(uint64_t id, int32_t status);
  void prompt(uint64_t id);
  void begin(AgentSession &s);
  void replace(AgentSession &s);

public:
  static constexpr size_t capacity = 1024;
  explicit AgentDirectory(uint64_t epoch) : epoch(epoch) {}
  uint64_t generation() const { return epoch; }
  void workspace(const WorkspaceState &ws);
  void event(const Message &msg);
  void status(const AgentStatusUpdate &a, bool ready,
              const std::string &round_id = {},
              const std::string &outcome = {});
  void owned(uint64_t id, const std::string &subject,
             const std::string &harness);
  const AgentSession *find(uint64_t id) const;
  bool target(uint64_t space, uint64_t tab) const;
  Json snapshot(const AgentActor &actor) const;
  Json watch(const AgentActor &actor, uint64_t expected_epoch,
             uint64_t after) const;
};

} // namespace side2
