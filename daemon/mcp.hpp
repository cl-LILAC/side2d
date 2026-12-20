#pragma once
#include "daemon/ops.hpp"
#include "shared/io.hpp"
#include <functional>
#include <map>
#include <nlohmann/json.hpp>
#include <stop_token>
#include <string>
#include <vector>
namespace side2 {
using Json = nlohmann::json;
struct McpConstraints {
  std::vector<uint64_t> allowed_space_ids;
  std::vector<uint64_t> allowed_session_ids;
  std::vector<std::string> allowed_hosts;
};
struct McpHostOps {
  using FileTask = std::function<Message(std::stop_token)>;
  std::function<void(uint64_t, FileTask, std::function<void(Message)>)>
      run_file_task;
  // Return false for an in-process terminal. The supplied deadline covers
  // all reads for a single tool invocation.
  std::function<bool(Message &, uint64_t, std::function<void(Message)>)>
      async_terminal_read;
  std::function<bool(uint64_t, const CallerContext &)> active_caller;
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
  struct TerminalRead {
    uint64_t owner, deadline;
    Json rpc_id;
    CallerContext caller;
    McpConstraints constraints;
    Reply reply;
    SessionId sid;
    uint32_t rows;
    enum Step { Start, Count, History, Blocks } step{Start};
    std::vector<Row> scrollback;
  };
  uint64_t next_read{};
  std::map<uint64_t, TerminalRead> reads;
  void read_step(uint64_t key, Message);
  void check_session_access(SessionId sid, std::string_view action,
                            const CallerContext &, const McpConstraints &);
  struct Pending {
    PromptV2Opened prompt;
    uint64_t owner;
    Json rpc_id;
    Reply reply;
  };
  struct Answered {
    PromptV2Result result;
    std::string request;
    SessionId session_id;
  };
  DaemonId daemon;
  Call call;
  Emit emit;
  Send send_input;
  McpHostOps host_ops;
  bool allow_terminal;
  EditorContext context;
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
  void finish(uint64_t, std::string, int32_t, std::vector<PromptQuestionResult>,
              const std::string &);

public:
  Mcp(DaemonId, Call, Emit, bool, Send = {}, McpHostOps = {});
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
  PromptV2Result answer_v2(const PromptV2Answer &);
  PromptListing prompts() const;
  PromptV2Listing prompts_v2() const;
  SessionId prompt_session(uint64_t id, uint64_t epoch) const;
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
