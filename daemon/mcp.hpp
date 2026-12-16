#pragma once
#include "daemon/lua_daemon.hpp"
#include "daemon/ops.hpp"
#include "shared/io.hpp"
#include <functional>
#include <map>
#include <string>
#include <vector>
namespace side2 {
struct McpConstraints {
  std::vector<uint64_t> allowed_space_ids;
  std::vector<uint64_t> allowed_session_ids;
  std::vector<std::string> allowed_hosts;
};
struct McpHostOps {
  std::function<SpaceState(const SpaceCreate &, bool focus)> create_space;
  std::function<TabState(const TabCreate &, bool focus)> create_tab;
  std::function<FleetPeersListing()> list_fleet_peers;
  std::function<std::string()> local_host_label;
  std::function<bool(const std::string &)> is_local_host;
  std::function<std::string(const std::string &host, Message msg,
                            std::function<void(Message)> reply)>
      call_fleet_peer;
};
class Mcp {
  using Call = std::function<Message(Message)>;
  using Emit = std::function<void(Message)>;
  using Send = std::function<void(SessionId, std::string, bool, uint64_t)>;
  using Reply = std::function<void(Message)>;
  struct Pending {
    PromptOpened prompt;
    uint64_t owner;
    Json rpc_id;
    Reply reply;
  };
  struct Answered {
    PromptResult result;
    std::string request;
  };
  DaemonId daemon;
  Call call;
  Emit emit;
  Send send_input;
  McpHostOps host_ops;
  bool allow_terminal;
  EditorContext context;
  DaemonLua lua;
  uint64_t next_prompt{}, epoch{};
  std::map<uint64_t, Pending> pending;
  std::map<uint64_t, Answered> answered;
  std::map<BufferId, std::vector<Annotation>> notes;
  Json access(std::string_view, const Json &);
  Json tool(const std::string &, const Json &, SessionId caller_sid,
            const CallerContext &caller, const McpConstraints &constraints);
  Json fleet_directory_json(const CallerContext &caller,
                            const McpConstraints &constraints) const;
  Json tools() const;
  Json resources() const;
  void finish(uint64_t, std::string, int, const std::string &);

public:
  Mcp(DaemonId, Call, Emit, bool, std::string, Send = {}, McpHostOps = {});
  void reload();
  void rpc(uint64_t owner, const std::string &wire, Reply reply) {
    rpc(owner, {}, wire, std::move(reply));
  }
  void rpc(uint64_t owner, SessionId caller_sid, const std::string &wire,
           Reply reply);
  void rpc(uint64_t owner, SessionId caller_sid, const CallerContext &caller,
           const std::string &wire, Reply reply,
           const McpConstraints &constraints = {});
  PromptResult answer(const PromptAnswer &);
  PromptListing prompts() const;
  AnnotationsUpdated annotations(BufferId) const;
  void set_context(EditorContext c) { context = std::move(c); }
  void event(const Message &);
  void disconnected(uint64_t);
  void closed(BufferId id) {
    notes.erase(id);
    if (context.buffer_id == id)
      context = {};
  }
};
} // namespace side2
