#pragma once
#include "daemon/agent_status.hpp"
#include "daemon/terminal_timestamps.hpp"
#include "shared/io.hpp"
#include <deque>
#include <ghostty/vt.h>
#include <memory>

namespace side2 {
class Terminal {
  GhosttyTerminal vt{};
  GhosttyRenderState render{};
  GhosttyRenderStateRowIterator iter{};
  GhosttyRenderStateRowCells row_cells{};
  GhosttyKeyEncoder encoder{};
  GhosttyKeyEvent event{};
  TerminalFrame screen;
  std::deque<TerminalFrame> ring;
  Osc7501Scanner osc7501;
  AgentStatusTracker agent_status;
  struct CommandBlock {
    Generation start, end;
    std::optional<Generation> input_start, output_start;
    std::optional<int32_t> status;
    bool complete{};
    GhosttyTerminalScreen screen{};
    std::unique_ptr<GhosttyTrackedGridRefImpl,
                    decltype(&ghostty_tracked_grid_ref_free)>
        anchor{nullptr, ghostty_tracked_grid_ref_free};
  };
  std::deque<CommandBlock> commands;
  std::string input;
  Generation last_input;
  bool submitted_agent_message{};
  std::vector<AgentStatusUpdate> osc_updates;
  std::vector<TerminalSignal> signals;
  bool render_held_{};
  uint64_t render_hold_started_ms_{};
  Row read_row(uint32_t y, GhosttyPointTag tag) const;
  Row read_render_row(uint32_t y);
  void add_signal(SignalKind kind, std::optional<int32_t> status = {},
                  std::string title = {}, std::string body = {});

public:
  static constexpr uint64_t kSyncHoldTimeoutMs = 350;
  TerminalSummary summary;
  int64_t created_at_ms{0};
  int64_t last_activity_ms{0};
  bool attention{}, unread{};
  Fd master;
  pid_t pid{-1};
  void touch_activity(int64_t now_ms = wall_clock_epoch_ms()) {
    if (now_ms <= 0)
      return;
    if (created_at_ms <= 0)
      created_at_ms = now_ms;
    if (now_ms > last_activity_ms)
      last_activity_ms = now_ms;
  }
  TerminalTimestamps timestamps() const {
    return {created_at_ms, last_activity_ms};
  }
  Terminal(SessionId id, const TerminalCreate &, DaemonId,
           const std::string &socket);
  ~Terminal();
  Terminal(const Terminal &) = delete;
  void feed(std::span<const uint8_t>);
  std::optional<TerminalFrame> capture(bool force = false);
  bool is_render_held(uint64_t now_ms);
  uint64_t render_hold_deadline_ms() const {
    return render_held_ ? render_hold_started_ms_ + kSyncHoldTimeoutMs : 0;
  }
  void release_render_hold();
  TerminalFrame attach(Generation seen) const;
  std::vector<TerminalSignal> take_signals();
  TerminalBlocks blocks(uint32_t limit) const;
  ScrollbackRows history(const TerminalScrollbackRead &) const;
  void resize(const TerminalResize &);
  void queue(std::string_view bytes);
  void submit_agent(const AgentSubmit &request);
  auto take_osc_updates() { return std::exchange(osc_updates, {}); }
  void paste(std::string text);
  void key(const TerminalKeyEvent &);
  const TerminalFrame &current_screen() const { return screen; }
  bool wants_write() const { return !input.empty(); }
  void flush();
  void send_signal(int sig);
  void apply_agent_report(const AgentReport &r) {
    agent_status.apply_report(r);
    if (agent_status.status().state == AgentState::Working)
      submitted_agent_message = false;
    touch_activity();
  }
  void set_agent_identity(std::string harness, std::string ext_id) {
    agent_status.set_identity(std::move(harness), std::move(ext_id));
  }
  void mark_exited() {
    agent_status.set_alive(false);
    touch_activity();
  }
  const AgentStatusUpdate &current_agent_status() const {
    return agent_status.status();
  }
  bool take_agent_status_changed() { return agent_status.take_changed(); }
};
} // namespace side2
