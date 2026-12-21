#include "daemon/terminal.hpp"
#include "daemon/terminal_timestamps.hpp"
#include <chrono>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <span>
#include <stdexcept>
#include <string>
#include <thread>
#include <unistd.h>

namespace fs = std::filesystem;
using namespace side2;
using namespace std::chrono_literals;

namespace {

void check(bool cond, const char *msg) {
  if (!cond)
    throw std::runtime_error(msg);
}

struct TempDir {
  std::string path;
  TempDir() {
    std::string tmpl = (fs::temp_directory_path() / "side2-ts-test-XXXXXX").string();
    check(mkdtemp(tmpl.data()) != nullptr, "mkdtemp failed");
    path = tmpl;
  }
  ~TempDir() {
    std::error_code ec;
    fs::remove_all(path, ec);
  }
};

void test_touch_helpers() {
  TerminalTimestamps ts;
  check(ts.created_at_ms == 0 && ts.last_activity_ms == 0,
        "default timestamps must be zero");

  // Non-positive timestamps are ignored.
  touch_terminal_timestamps(ts, 0);
  touch_terminal_timestamps(ts, -42);
  check(ts.created_at_ms == 0 && ts.last_activity_ms == 0,
        "non-positive timestamps must be ignored");

  // First touch initializes both created_at_ms and last_activity_ms.
  touch_terminal_timestamps(ts, 1700000001000LL);
  check(ts.created_at_ms == 1700000001000LL, "created_at_ms initialized");
  check(ts.last_activity_ms == 1700000001000LL, "last_activity_ms initialized");

  // Later touch advances last_activity_ms without changing created_at_ms.
  touch_terminal_timestamps(ts, 1700000005000LL);
  check(ts.created_at_ms == 1700000001000LL, "created_at_ms immutable");
  check(ts.last_activity_ms == 1700000005000LL, "last_activity_ms advanced");

  // Earlier timestamp never regresses last_activity_ms.
  touch_terminal_timestamps(ts, 1700000002000LL);
  check(ts.last_activity_ms == 1700000005000LL,
        "last_activity_ms must be monotonic");
}

void test_persistence_and_reconcile() {
  TempDir dir;

  // Missing file loads cleanly as empty (backward compatibility).
  auto empty = load_terminal_timestamps(dir.path);
  check(empty.empty(), "missing timestamps file must yield empty map");

  // Round-trip save and load.
  std::map<SessionId, TerminalTimestamps> saved{
      {SessionId{1}, {1700000001000LL, 1700000002500LL}},
      {SessionId{2}, {1700000003000LL, 1700000003000LL}},
  };
  save_terminal_timestamps(dir.path, saved);
  auto loaded = load_terminal_timestamps(dir.path);
  check(loaded.size() == 2, "loaded two timestamp entries");
  check(loaded.at(SessionId{1}) == saved.at(SessionId{1}),
        "session 1 timestamps preserved");
  check(loaded.at(SessionId{2}) == saved.at(SessionId{2}),
        "session 2 timestamps preserved");

  // Malformed/clamped lines are handled safely on load.
  {
    std::ofstream out(terminal_timestamps_path(dir.path), std::ios::app);
    out << "not-a-line\n";
    out << "0 1700000001000 1700000001000\n";
    out << "3 1700000009000 1700000004000\n"; // last < created -> clamped
  }
  auto loaded2 = load_terminal_timestamps(dir.path);
  check(loaded2.size() == 3, "valid lines loaded, invalid skipped");
  check(loaded2.at(SessionId{3}).created_at_ms == 1700000009000LL,
        "session 3 created preserved");
  check(loaded2.at(SessionId{3}).last_activity_ms == 1700000009000LL,
        "session 3 last_activity clamped to created_at_ms");

  // Reconcile prunes stale sessions.
  bool dirty = reconcile_terminal_timestamps(loaded2, {SessionId{2}});
  check(dirty, "reconcile should report dirty when pruning");
  check(loaded2.size() == 1 && loaded2.contains(SessionId{2}),
        "only session 2 retained after reconcile");

  // Saving an empty map removes the file cleanly.
  save_terminal_timestamps(dir.path, {});
  check(!fs::exists(terminal_timestamps_path(dir.path)),
        "empty save should remove timestamps file");
}

void test_terminal_activity_updates() {
  TempDir dir;
  int64_t before = wall_clock_epoch_ms();
  TerminalCreate args{80, 24, dir.path, {"/bin/sh", "-c", "sleep 10"}};
  Terminal term(SessionId{42}, args, DaemonId{7}, dir.path + "/side2.sock");
  int64_t after = wall_clock_epoch_ms();

  check(term.created_at_ms >= before && term.created_at_ms <= after,
        "created_at_ms initialized from wall clock");
  check(term.last_activity_ms >= term.created_at_ms &&
            term.last_activity_ms <= after,
        "last_activity_ms initialized at creation");
  const int64_t created = term.created_at_ms;
  int64_t prev = term.last_activity_ms;

  // PTY output advances last_activity_ms without changing created_at_ms.
  std::this_thread::sleep_for(15ms);
  const std::string out_bytes = "hello output\r\n";
  term.feed(std::span<const uint8_t>(
      reinterpret_cast<const uint8_t *>(out_bytes.data()), out_bytes.size()));
  check(term.created_at_ms == created, "created_at_ms unchanged after feed");
  check(term.last_activity_ms > prev, "last_activity_ms advanced after feed");
  prev = term.last_activity_ms;

  // Empty feed does not regress or alter timestamps.
  term.feed({});
  check(term.last_activity_ms == prev, "empty feed leaves timestamp unchanged");

  // User input advances last_activity_ms.
  std::this_thread::sleep_for(15ms);
  term.queue("echo hi\n");
  check(term.created_at_ms == created, "created_at_ms unchanged after queue");
  check(term.last_activity_ms > prev, "last_activity_ms advanced after queue");
  prev = term.last_activity_ms;

  // Agent state report advances last_activity_ms.
  std::this_thread::sleep_for(15ms);
  AgentReport rep{};
  rep.session_id = SessionId{42};
  rep.state = AgentState::Working;
  rep.source = "hook";
  rep.harness = "codex";
  rep.seq = 1;
  term.apply_agent_report(rep);
  check(term.created_at_ms == created,
        "created_at_ms unchanged after agent report");
  check(term.last_activity_ms > prev,
        "last_activity_ms advanced after agent report");
  prev = term.last_activity_ms;

  // Exit updates last_activity_ms.
  std::this_thread::sleep_for(15ms);
  term.mark_exited();
  check(term.created_at_ms == created, "created_at_ms unchanged after exit");
  check(term.last_activity_ms > prev, "last_activity_ms advanced after exit");
}

} // namespace

int main() {
  test_touch_helpers();
  test_persistence_and_reconcile();
  test_terminal_activity_updates();
  std::cout << "terminal_timestamps_tests: ALL CHECKS PASSED\n";
  return 0;
}
