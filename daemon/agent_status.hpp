#pragma once
#include "shared/protocol.hpp"
#include <optional>
#include <string>
#include <string_view>
#include <vector>
#include <sys/types.h>

namespace side2 {

const char *agent_state_name(AgentState s);
std::optional<AgentState> parse_agent_state(std::string_view s);

// The binary holder/fleet record is frozen. Qualify its source instead of
// adding a field to each vector element. v2 exposes the flag separately.
inline constexpr std::string_view kQuestionSuffix = "+question";
inline bool question_pending(const AgentStatusUpdate &a) {
  return a.source.ends_with(kQuestionSuffix);
}
inline std::string_view activity_source(const AgentStatusUpdate &a) {
  auto source = std::string_view(a.source);
  if (question_pending(a))
    source.remove_suffix(kQuestionSuffix.size());
  return source;
}
inline void mark_question_pending(AgentStatusUpdate &a) {
  if (a.state == AgentState::Exited || a.state == AgentState::Blocked)
    return;
  if (!question_pending(a))
    a.source += kQuestionSuffix;
  a.detail = "Question pending";
}

// A stale hook can be acknowledged with the current status instead. Do not
// attach its metadata to a different round or agent.
inline bool matches_report(const AgentStatusUpdate &a, const AgentReport &r) {
  return a.session_id == r.session_id && a.state == r.state && a.seq == r.seq &&
         (r.harness.empty() || a.harness == r.harness) &&
         (r.external_session_id.empty() || a.external_session_id == r.external_session_id) &&
         (r.source.empty() || r.source == activity_source(a));
}

// Pure OSC 7501 streaming scanner (\x1b]7501;...(\x07|\x1b\\)).
class Osc7501Scanner {
  enum class Phase : uint8_t { Ground, Esc, OscNum, Payload, PayloadEsc };
  Phase phase{Phase::Ground};
  std::string num_buf;
  std::string payload;

public:
  std::vector<AgentReport> feed(SessionId sid, std::span<const uint8_t> bytes);
};

// Parse an OSC 7501 payload (JSON object or semicolon-separated key=value pairs).
std::optional<AgentReport> parse_osc7501_payload(SessionId sid,
                                                 std::string_view raw);

// Extract visible plain text lines from a TerminalFrame for screen classification.
std::vector<std::string> frame_plain_lines(const TerminalFrame &frame);

struct ForegroundAgent {
  std::string harness, external_session_id, cwd;
  pid_t pid{};
  uint64_t start_time_ms{};
};

// root is the forkpty session leader. For detached terminals, the holder
// socket identifies the owner of that child across daemon restarts.
pid_t holder_pty_child(int holder_socket);
ForegroundAgent inspect_pty_foreground(pid_t root);
// Stronger than status discovery. Submission only allows a directly launched
// native agent as the PTY session leader, never a descendant of a shell.
bool direct_agent(pid_t root, std::string_view harness);
bool native_agent_path(std::string_view path, std::string_view harness);
// A surviving older holder still enforces its own set of layouts.
bool empty_agent_prompt(const TerminalFrame &frame, std::string_view harness,
                        bool prompt_v2 = true);
std::string session_id_from_fd_path(std::string_view harness,
                                    std::string_view target_path);
std::string visible_agent_harness(const std::vector<std::string> &lines);
AgentStatusUpdate with_detected_identity(AgentStatusUpdate authoritative,
                                         const ForegroundAgent &process,
                                         const std::string &screen_harness);

// Unified per-session agent status tracker implementing strict precedence:
//   exited > explicit OSC 7501 / AgentReport (monotonic seq)
//          > visible approval/blocked prompt
//          > hook state
//          > screen classifier (known harnesses)
//          > explicit unknown (never collapsed into idle)
class AgentStatusTracker {
  SessionId sid;
  bool alive{true};
  std::string harness;
  std::string external_session_id;

  bool has_explicit{};
  AgentReport explicit_report;

  bool has_hook{};
  AgentReport hook_report;

  AgentState screen_state{AgentState::Unknown};
  std::string screen_source;
  std::string screen_detail;
  bool screen_is_approval{};
  bool screen_question_pending{};

  AgentStatusUpdate resolved;
  bool dirty{};

  void recompute();

public:
  explicit AgentStatusTracker(SessionId id = {});
  void set_identity(std::string h, std::string ext_id);
  void set_alive(bool is_alive);
  void apply_report(const AgentReport &r);
  void observe_screen(const std::vector<std::string> &lines);
  void observe_frame(const TerminalFrame &frame);
  const AgentStatusUpdate &status() const { return resolved; }
  bool take_changed();
};

} // namespace side2
