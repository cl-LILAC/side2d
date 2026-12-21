#pragma once
#include "daemon/terminal.hpp"
#include "shared/io.hpp"
#include "shared/protocol.hpp"
#include <deque>
#include <functional>
#include <map>
#include <memory>
#include <string>
#include <utility>
#include <vector>

namespace side2 {

// Entrypoint for `side2d hold ...` detached terminal holder process.
int side2_hold_main(int argc, char **argv);

// Daemon-side proxy representing either an in-process Terminal (--no-holders)
// or a detached `side2d hold` process (default, survives SIGTERM & SIGKILL).
class HeldTerminal {
public:
  struct AgentTransition {
    AgentStatusUpdate status;
    std::string round_id, outcome;
  };
  using RpcReply = std::function<void(Message)>;

private:
  struct PendingRpc {
    uint64_t due_ms{};
    RpcReply reply;
    bool retry_on_io{true};
    Message req;
  };

  std::unique_ptr<Terminal> local_; // non-null when running in-process
  std::string sock_path_;
  Bytes incoming_;
  std::deque<Bytes> outgoing_;
  size_t out_offset_{};
  size_t out_bytes_{};
  uint64_t next_req_{1};
  std::deque<Message> pushes_;
  std::deque<Packet> deferred_replies_;
  std::map<uint64_t, PendingRpc> pending_rpcs_;

  TerminalFrame screen_;
  std::deque<TerminalFrame> ring_;
  AgentStatusUpdate agent_status_;
  uint64_t holder_capabilities_{};

  void init_connected_holder(Fd conn, uint64_t handshake_timeout_ms = 2000);
  Message sync_rpc(const Message &req, uint64_t deadline_ms = 0);
  void enqueue_frame(Bytes encoded);
  void enqueue_async(const Message &m);
  void ingest_push(Message m, std::vector<TerminalSignal> &sigs,
                   std::optional<TerminalExited> &exited,
                   bool &frame_updated, bool &agent_updated,
                   std::vector<AgentTransition> &transitions);

public:
  TerminalSummary summary;
  int64_t created_at_ms{0};
  int64_t last_activity_ms{0};
  bool attention{}, unread{};
  Fd fd; // master PTY fd (local) or holder UNIX socket fd (held)

  void touch_activity(int64_t now_ms = wall_clock_epoch_ms()) {
    if (now_ms <= 0)
      return;
    if (created_at_ms <= 0)
      created_at_ms = now_ms;
    if (now_ms > last_activity_ms)
      last_activity_ms = now_ms;
    if (local_)
      local_->touch_activity(now_ms);
  }
  TerminalTimestamps timestamps() const {
    return {created_at_ms, last_activity_ms};
  }

  explicit HeldTerminal(std::unique_ptr<Terminal> local);
  HeldTerminal(SessionId id, Fd conn, std::string sock_path,
               uint64_t handshake_timeout_ms = 2000);
  ~HeldTerminal();
  HeldTerminal(const HeldTerminal &) = delete;

  static std::string launch_holder(SessionId id, const TerminalCreate &args,
                                   DaemonId did, const std::string &daemon_sock,
                                   const std::string &holders_dir);
  static std::unique_ptr<HeldTerminal>
  await_holder(SessionId id, const std::string &socket_path);
  static std::unique_ptr<HeldTerminal>
  spawn_held(SessionId id, const TerminalCreate &args, DaemonId did,
             const std::string &daemon_sock, const std::string &holders_dir);
  static std::unique_ptr<HeldTerminal>
  reconnect_held(SessionId id, const std::string &sock_path,
                 std::string *reason = nullptr, bool *gone = nullptr);

  const std::string &socket_path() const { return sock_path_; }
  void resume_from(HeldTerminal &old);
  bool is_held() const { return !local_; }
  pid_t local_pid() const { return local_ ? local_->pid : -1; }
  void clear_local_pid() {
    if (local_)
      local_->pid = -1;
  }
  bool wants_write() const {
    return local_ ? local_->wants_write() : !outgoing_.empty();
  }

  // Unified API used by daemon/server.cpp
  TerminalFrame attach(Generation seen) const;
  TerminalBlocks blocks(uint32_t limit);
  ScrollbackRows history(const TerminalScrollbackRead &req);
  void start_rpc(Message req, uint64_t due_ms, RpcReply reply);
  void fail_pending_rpcs(ErrorCode code, const std::string &msg);
  void expire_rpcs(uint64_t now_ms);
  void replay_pending_rpcs(uint64_t now_ms);
  uint64_t next_rpc_deadline_ms() const;
  bool has_pending_rpcs() const { return !pending_rpcs_.empty(); }
  bool resize(const TerminalResize &req);
  void queue(std::string_view bytes);
  bool supports_submit() const {
    return local_ || (holder_capabilities_ & WireCapAgentSubmit);
  }
  bool supports_prompt_v2() const {
    return local_ || (holder_capabilities_ & WireCapAgentPromptV2);
  }
  void submit_local_agent(const AgentSubmit &req) { local_->submit_agent(req); }
  void paste(std::string utf8);
  void key(const TerminalKeyEvent &ev);
  void send_signal(int sig);
  void close_holder();
  void apply_agent_report(const AgentReport &r);
  void set_agent_identity(std::string harness, std::string ext_id);
  const AgentStatusUpdate &current_agent_status() const;
  const TerminalFrame &current_screen() const;

  // Event loop hooks
  struct PumpResult {
    bool frame_updated{};
    bool agent_updated{};
    std::vector<AgentTransition> transitions;
    bool eof{};
    std::vector<TerminalSignal> signals;
    std::optional<TerminalExited> exited;
    std::vector<std::pair<RpcReply, Message>> rpc_replies;
  };
  PumpResult pump_read();
  uint64_t next_local_hold_deadline_ms() const {
    return local_ ? local_->render_hold_deadline_ms() : 0;
  }
  PumpResult flush_local_hold_if_expired(uint64_t now_ms);
  bool has_pending_pushes() const {
    return !pushes_.empty() || !deferred_replies_.empty() || !incoming_.empty();
  }
  PumpResult drain_pushes();
  bool pump_write();
  void mark_local_exited(int32_t exit_status);
};

} // namespace side2
