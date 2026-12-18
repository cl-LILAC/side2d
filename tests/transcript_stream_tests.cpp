#include "daemon/transcript_parser.hpp"
#include "daemon/transcript_watch.hpp"
#include <cassert>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <sstream>
#include <string>
#include <unistd.h>
#include <vector>

namespace {
namespace fs = std::filesystem;
using namespace side2;

int failures = 0;

void check(bool cond, const std::string &msg, int line) {
  if (!cond) {
    std::cerr << "FAIL [line " << line << "]: " << msg << "\n";
    ++failures;
  }
}

#define CHECK(cond, msg) check((cond), (msg), __LINE__)

std::string read_file_all(const fs::path &p) {
  std::ifstream in(p, std::ios::binary);
  if (!in) {
    std::cerr << "cannot open fixture: " << p << "\n";
    std::exit(2);
  }
  std::ostringstream ss;
  ss << in.rdbuf();
  return ss.str();
}

std::string to_crlf(const std::string &s) {
  std::string out;
  out.reserve(s.size() + 64);
  for (size_t i = 0; i < s.size(); ++i) {
    if (s[i] == '\n' && (i == 0 || s[i - 1] != '\r'))
      out.push_back('\r');
    out.push_back(s[i]);
  }
  return out;
}

struct TempHome {
  fs::path dir;
  std::string prev_home;
  bool had_home{false};

  TempHome() {
    if (const char *h = std::getenv("HOME")) {
      had_home = true;
      prev_home = h;
    }
    std::string tmpl = "/tmp/side2_transcript_test_XXXXXX";
    std::vector<char> buf(tmpl.begin(), tmpl.end());
    buf.push_back('\0');
    char *created = mkdtemp(buf.data());
    assert(created != nullptr);
    dir = fs::canonical(created);
    setenv("HOME", dir.c_str(), 1);
  }

  ~TempHome() {
    if (had_home)
      setenv("HOME", prev_home.c_str(), 1);
    else
      unsetenv("HOME");
    std::error_code ec;
    fs::remove_all(dir, ec);
  }
};

// ---------------------------------------------------------------------------
// 1. Golden fixture tests (Claude, Codex, Antigravity)
// ---------------------------------------------------------------------------

void test_claude_fixture(const fs::path &fixtures_dir) {
  std::string raw = read_file_all(fixtures_dir / "claude_sample.jsonl");
  TranscriptStream stream("claude", "/home/u/.claude/projects/demo/S1.jsonl");
  auto delta = stream.ingest_bytes(raw);
  CHECK(!delta.reset, "claude initial ingest should not be reset");
  CHECK(stream.meta().bad_lines == 0, "claude bad_lines == 0");
  CHECK(stream.meta().model == "claude-opus-5-5", "claude model");
  CHECK(stream.meta().session_id == "S1", "claude session_id");
  CHECK(stream.meta().cwd == "/work/proj", "claude cwd");
  CHECK(stream.meta().status_hint == "working", "claude final status_hint");

  const auto &e = stream.entries();
  CHECK(e.size() == 8, "claude produces 8 entries");
  if (e.size() != 8)
    return;

  CHECK(e[0].role == "user" && e[0].timestamp == "04:12" &&
            e[0].markdown == "Fix the build please",
        "claude entry 0 user");
  CHECK(e[1].role == "thinking" && e[1].timestamp == "04:12" &&
            e[1].markdown == "Look at the Makefile first." &&
            e[1].thinking_duration_ms == 1500,
        "claude entry 1 thinking + thinkingDurationMs");
  CHECK(e[2].role == "assistant" && e[2].timestamp == "04:12" &&
            e[2].markdown ==
                "I'll run the build:\n```sh\nmake -j8\n```\nDone — ok 👋",
        "claude entry 2 assistant utf-8");
  CHECK(e[3].role == "tool" && e[3].tool_name == "Bash" &&
            e[3].tool_category == "bash" && e[3].tool_call_id == "toolu_1" &&
            e[3].tool_summary == "make -j8" && e[3].status == "failed" &&
            e[3].rev == 2 &&
            e[3].tool_result == "main.c:3: error: expected ';'",
        "claude entry 3 Bash tool failed");
  CHECK(e[4].role == "tool" && e[4].tool_name == "Read" &&
            e[4].tool_category == "read" && e[4].tool_call_id == "toolu_2" &&
            e[4].tool_summary == "/work/proj/main.c" &&
            e[4].tool_target == "/work/proj/main.c" &&
            e[4].status == "complete" && e[4].rev == 2 &&
            e[4].tool_result == "1\tint main(void) {",
        "claude entry 4 Read list-form tool_result");
  CHECK(e[5].role == "tool" && e[5].tool_name == "Edit" &&
            e[5].tool_category == "edit" && e[5].tool_call_id == "toolu_3" &&
            e[5].tool_summary == "/work/proj/main.c" &&
            e[5].tool_target == "/work/proj/main.c" &&
            e[5].tool_diff == "@@\n-return 0\n+return 0;" &&
            e[5].status == "complete" && e[5].rev == 2 &&
            e[5].tool_result == "Updated /work/proj/main.c",
        "claude entry 5 Edit structured diff");
  CHECK(e[6].role == "assistant" && e[6].timestamp == "04:12" &&
            e[6].markdown == "Fixed the missing semicolon.",
        "claude entry 6 assistant");
  CHECK(e[7].role == "system" && e[7].subtype == "meta" &&
            e[7].timestamp == "04:12" && e[7].markdown == "/clear",
        "claude entry 7 slash command meta");

  // Verify JSON serialization round-trip shape.
  auto j = to_json(e[5]);
  CHECK(j["tool_name"] == "Edit" && j["tool_category"] == "edit" &&
            j["tool_diff"] == "@@\n-return 0\n+return 0;" && j["rev"] == 2 &&
            j["truncated_line"] == false,
        "claude to_json(ChatEntry) fields");
}

void test_codex_fixture(const fs::path &fixtures_dir) {
  std::string raw = read_file_all(fixtures_dir / "codex_sample.jsonl");
  TranscriptStream stream("codex", "/home/u/.codex/sessions/rollout.jsonl");
  stream.ingest_bytes(raw);
  CHECK(stream.meta().bad_lines == 0, "codex bad_lines == 0");
  CHECK(stream.meta().model == "gpt-6.2-sol", "codex model");
  CHECK(stream.meta().session_id == "019a-c0de", "codex session_id");
  CHECK(stream.meta().cwd == "/work/proj", "codex cwd");
  CHECK(stream.meta().status_hint == "idle", "codex final status_hint");

  // Empty encrypted-only reasoning (rs_1) is skipped -> 7 entries total.
  const auto &e = stream.entries();
  CHECK(e.size() == 7, "codex produces 7 entries (empty reasoning skipped)");
  if (e.size() != 7)
    return;

  CHECK(e[0].role == "user" && e[0].timestamp == "04:33" &&
            e[0].markdown == "Add a test",
        "codex entry 0 user");
  CHECK(e[1].role == "assistant" && e[1].timestamp == "04:33" &&
            e[1].markdown == "Looking at the tests.",
        "codex entry 1 assistant");
  CHECK(e[2].role == "tool" && e[2].tool_name == "exec_command" &&
            e[2].tool_category == "bash" && e[2].tool_call_id == "call_A" &&
            e[2].tool_summary == "ls tests" && e[2].status == "complete" &&
            e[2].exit_code == 0 && e[2].rev == 2 &&
            e[2].tool_result.find("a_test.lua") != std::string::npos,
        "codex entry 2 exec_command exit 0");
  CHECK(e[3].role == "tool" && e[3].tool_name == "apply_patch" &&
            e[3].tool_category == "edit" && e[3].tool_call_id == "call_B" &&
            e[3].tool_summary == "*** Begin Patch" &&
            e[3].tool_target == "tests/b_test.lua" &&
            e[3].status == "complete" && e[3].rev == 2 &&
            e[3].tool_result.find("Success. Updated the following files:") !=
                std::string::npos,
        "codex entry 3 apply_patch");
  CHECK(e[4].role == "tool" && e[4].tool_name == "exec_command" &&
            e[4].tool_category == "bash" && e[4].tool_call_id == "call_C" &&
            e[4].tool_summary == "luajit tests/b_test.lua" &&
            e[4].status == "failed" && e[4].exit_code == 1 && e[4].rev == 2 &&
            e[4].tool_result.find("assertion failed") != std::string::npos,
        "codex entry 4 exec_command exit 1 failed");
  CHECK(e[5].role == "thinking" && e[5].timestamp == "04:33" &&
            e[5].markdown == "**Checking** the failure",
        "codex entry 5 reasoning summary surfaced");
  CHECK(e[6].role == "assistant" && e[6].timestamp == "04:33" &&
            e[6].markdown == "Added tests/b_test.lua.",
        "codex entry 6 final assistant");
}

void test_agy_fixture(const fs::path &fixtures_dir) {
  std::string raw =
      read_file_all(fixtures_dir / "agy_generic_step_index.jsonl");
  TranscriptStream stream(
      "antigravity",
      "/home/u/.gemini/antigravity-cli/brain/id/.system_generated/logs/"
      "transcript.jsonl");
  CHECK(stream.harness() == "agy", "canonical harness alias");
  stream.ingest_bytes(raw);
  CHECK(stream.meta().bad_lines == 0, "agy bad_lines == 0");
  CHECK(stream.meta().model == "gemini-4-neon-high", "agy model");
  CHECK(stream.meta().status_hint == "idle", "agy final status_hint");

  const auto &e = stream.entries();
  CHECK(e.size() == 13, "agy produces 13 entries");
  if (e.size() != 13)
    return;

  CHECK(e[0].role == "user" && e[0].timestamp == "04:06" &&
            e[0].markdown == "Please list the files",
        "agy entry 0 USER_INPUT unwrapped");
  CHECK(e[1].role == "thinking" && e[1].timestamp == "04:06" &&
            e[1].markdown == "Listing the directory first.",
        "agy entry 1 thinking");
  CHECK(e[2].role == "tool" && e[2].tool_name == "run_command" &&
            e[2].tool_category == "bash" && e[2].tool_summary == "ls -la" &&
            e[2].status == "complete" && e[2].exit_code == 0 && e[2].rev == 3 &&
            e[2].tool_result.starts_with("Command exited with code 0.") &&
            e[2].tool_result.find("main.c") != std::string::npos,
        "agy entry 2 run_command RUNNING->DONE rev=3");
  CHECK(e[3].role == "tool" && e[3].tool_name == "read_file" &&
            e[3].tool_category == "read" &&
            e[3].tool_summary == "/work/proj/README.md" &&
            e[3].tool_target == "/work/proj/README.md" &&
            e[3].status == "complete" && e[3].rev == 2 &&
            e[3].tool_result == "Showing lines 1-1 of 1\n1: # Readme",
        "agy entry 3 read_file out-of-order step_index=5");
  CHECK(e[4].role == "tool" && e[4].tool_name == "schedule" &&
            e[4].tool_category == "generic" && e[4].tool_summary == "180" &&
            e[4].status == "complete" && e[4].rev == 2 &&
            e[4].tool_result == "Tool is running as a background task",
        "agy entry 4 schedule background task heuristic");
  CHECK(e[5].role == "tool" && e[5].tool_name == "silent_tool" &&
            e[5].tool_summary == "/work/proj/pending.txt" &&
            e[5].tool_target == "/work/proj/pending.txt" &&
            e[5].status == "complete" && e[5].rev == 2 &&
            e[5].tool_result.empty(),
        "agy entry 5 silent_tool closed by planner boundary");
  CHECK(e[6].role == "system" && e[6].timestamp == "04:08" &&
            e[6].markdown == "[Notice] Subagents were stopped.",
        "agy entry 6 SYSTEM_MESSAGE");
  CHECK(e[7].role == "tool" && e[7].tool_name == "call_mcp_tool" &&
            e[7].tool_category == "mcp" && e[7].tool_summary == "side2" &&
            e[7].status == "failed" && e[7].rev == 2 &&
            e[7].tool_result ==
                "Encountered error in step execution: permission_denied",
        "agy entry 7 ERROR step");
  CHECK(e[8].role == "tool" && e[8].tool_name == "grep_search" &&
            e[8].tool_category == "search" && e[8].tool_summary == "main" &&
            e[8].status == "complete" && e[8].rev == 2 &&
            e[8].tool_result == "main.c:1: int main(void) {}",
        "agy entry 8 unlabelled GENERIC FIFO 1");
  CHECK(e[9].role == "tool" && e[9].tool_name == "read_file" &&
            e[9].tool_category == "read" &&
            e[9].tool_summary == "/work/proj/main.c" &&
            e[9].tool_target == "/work/proj/main.c" &&
            e[9].status == "complete" && e[9].rev == 2 &&
            e[9].tool_result == "1: int main(void) { return 0; }",
        "agy entry 9 unlabelled GENERIC FIFO 2");
  CHECK(e[10].role == "thinking" && e[10].timestamp == "04:09" &&
            e[10].markdown == "Summarize.",
        "agy entry 10 thinking");
  CHECK(e[11].role == "assistant" && e[11].timestamp == "04:09" &&
            e[11].markdown == "There are two files: `README.md` and `main.c`.",
        "agy entry 11 assistant");
  CHECK(e[12].role == "system" && e[12].subtype == "meta" &&
            e[12].timestamp == "03:40" && e[12].markdown == "Context compacted",
        "agy entry 12 CHECKPOINT");
}

// ---------------------------------------------------------------------------
// 2. Chunk splitting (byte-by-byte, prime chunks, CRLF, unterminated final)
// ---------------------------------------------------------------------------

void test_chunk_splitting_and_crlf(const fs::path &fixtures_dir) {
  std::string raw = read_file_all(fixtures_dir / "claude_sample.jsonl");
  TranscriptStream whole("claude", "/p/whole.jsonl");
  whole.ingest_bytes(raw);

  // Byte-by-byte with CRLF (splits inside multi-byte UTF-8 emoji 👋 & em-dash).
  std::string crlf = to_crlf(raw);
  TranscriptStream bytewise("claude", "/p/bytewise.jsonl");
  for (size_t i = 0; i < crlf.size(); ++i)
    bytewise.ingest_bytes(std::string_view(crlf).substr(i, 1));
  CHECK(bytewise.entries().size() == whole.entries().size(),
        "byte-by-byte CRLF count matches whole");
  for (size_t i = 0; i < whole.entries().size() && i < bytewise.entries().size();
       ++i) {
    CHECK(bytewise.entries()[i] == whole.entries()[i],
          "byte-by-byte CRLF entry " + std::to_string(i) + " identical");
  }

  // Prime 13-byte chunks + unterminated final line.
  std::string trimmed = raw;
  while (!trimmed.empty() && trimmed.back() == '\n')
    trimmed.pop_back();
  // Append one more user line WITHOUT trailing newline.
  std::string trailing_line =
      R"({"parentUuid":"u6","isSidechain":false,"type":"user","message":{"role":"user","content":"Final unterminated line"},"timestamp":"2026-12-10T04:13:00Z"})";
  std::string combined = trimmed + "\n" + trailing_line;

  TranscriptStream chunked("claude", "/p/chunked.jsonl");
  for (size_t pos = 0; pos < combined.size(); pos += 13) {
    chunked.ingest_bytes(
        std::string_view(combined).substr(pos, std::min<size_t>(13, combined.size() - pos)));
  }
  CHECK(chunked.has_partial_line(), "unterminated final line retained in buffer");
  CHECK(chunked.entries().size() == 8,
        "unterminated final line not prematurely parsed");
  auto flushed = chunked.flush_partial();
  CHECK(!chunked.has_partial_line(), "partial cleared after flush_partial");
  CHECK(flushed.entries.size() == 1 &&
            flushed.entries[0].markdown == "Final unterminated line",
        "flush_partial parses final line");
}

// ---------------------------------------------------------------------------
// 3. Mid-tool reconnect & resume (in-place update at earlier display_pos)
// ---------------------------------------------------------------------------

void test_mid_tool_reconnect_resume() {
  TranscriptStreamManager mgr;
  const std::string path = "/home/u/.gemini/antigravity-cli/brain/s1/transcript.jsonl";

  auto snap0 = mgr.subscribe(101, "agy", path, 0, 0, 50, /*client_id=*/1);
  CHECK(!snap0.resync_required && snap0.epoch == 1 &&
            snap0.watermark_cursor == 0 && snap0.entries.empty(),
        "initial subscribe on empty stream");

  // Turn 1: planner emits thinking + tool U (step 4) + tool V (step 5).
  std::string line_planner =
      R"({"step_index":3,"source":"MODEL","type":"PLANNER_RESPONSE","status":"DONE","created_at":"2026-12-10T04:06:01Z","thinking":"Check files.","tool_calls":[{"name":"run_command","args":{"CommandLine":"\"make\""}},{"name":"read_file","args":{"Path":"\"/work/a.c\""}}]})"
      "\n";
  auto deltas1 = mgr.ingest_bytes(path, line_planner);
  CHECK(deltas1.size() == 1 && deltas1[0].sub_id == 101 &&
            deltas1[0].delta.entries.size() == 3,
        "planner emits 3 entries (thinking, U, V)");

  const ChatEntry tool_u_v1 = deltas1[0].delta.entries[1];
  const ChatEntry tool_v_v1 = deltas1[0].delta.entries[2];
  CHECK(tool_u_v1.tool_name == "run_command" && tool_u_v1.rev == 1 &&
            tool_u_v1.status == "running" && tool_u_v1.display_pos == 1,
        "tool U at display_pos=1 rev=1");
  CHECK(tool_v_v1.tool_name == "read_file" && tool_v_v1.rev == 1 &&
            tool_v_v1.display_pos == 2,
        "tool V at display_pos=2 rev=1");

  // Client saw up to cursor C (right after tool U was created, or after planner).
  // Let's save cursor C = tool_u_v1.change_cursor (so client saw U at rev=1,
  // before V was even seen, OR cursor after V — let's test BOTH!).
  uint64_t saved_epoch = deltas1[0].delta.epoch;
  uint64_t cursor_after_u = tool_u_v1.change_cursor;
  uint64_t cursor_after_v = tool_v_v1.change_cursor;

  // Client disconnects; meanwhile V finishes first (cursor C+2), then U gets
  // RUNNING (C+3) and DONE (C+4)!
  std::string line_v_done =
      R"({"step_index":5,"source":"MODEL","type":"GENERIC","status":"DONE","created_at":"2026-12-10T04:06:02Z","content":"int x = 1;"})"
      "\n";
  std::string line_u_run =
      R"({"step_index":4,"source":"MODEL","type":"GENERIC","status":"RUNNING","created_at":"2026-12-10T04:06:03Z","content":"Building..."})"
      "\n";
  std::string line_u_done =
      R"({"step_index":4,"source":"MODEL","type":"GENERIC","status":"DONE","created_at":"2026-12-10T04:06:04Z","content":"Command exited with code 0.\nOK"})"
      "\n";
  mgr.ingest_bytes(path, line_v_done);
  mgr.ingest_bytes(path, line_u_run);
  mgr.ingest_bytes(path, line_u_done);

  // Resume from cursor_after_v: must return BOTH V (rev=2) and U (rev=3), with
  // U preserving its original uid and earlier display_pos=1!
  auto res1 = mgr.resume(101, saved_epoch, cursor_after_v);
  CHECK(!res1.resync_required && res1.epoch == saved_epoch,
        "resume from cursor_after_v succeeds without resync");
  CHECK(res1.entries.size() == 2, "resume returns 2 updated entries (V and U)");
  if (res1.entries.size() == 2) {
    CHECK(res1.entries[0].uid == tool_v_v1.uid &&
              res1.entries[0].display_pos == 2 && res1.entries[0].rev == 2 &&
              res1.entries[0].status == "complete",
          "resume entry 0 is V at rev=2");
    CHECK(res1.entries[1].uid == tool_u_v1.uid &&
              res1.entries[1].display_pos == 1 && res1.entries[1].rev == 3 &&
              res1.entries[1].status == "complete" &&
              res1.entries[1].exit_code == 0,
          "resume entry 1 is U at earlier display_pos=1 with rev=3");
  }

  // Independent second subscriber resumes from cursor_after_u.
  auto snap2 = mgr.subscribe(202, "agy", path, saved_epoch, cursor_after_u, 0,
                             /*client_id=*/2);
  CHECK(!snap2.resync_required && snap2.entries.size() == 2,
        "second subscriber resumes independently from cursor_after_u");

  // Reset/truncation increments epoch and forces resync on stale epoch.
  auto reset_deltas = mgr.ingest_bytes(path, "", /*truncated_or_reset=*/true);
  CHECK(reset_deltas.size() == 2 && reset_deltas[0].delta.reset &&
            reset_deltas[0].delta.epoch == saved_epoch + 1,
        "reset fans out to both subscribers with incremented epoch");
  auto stale_res = mgr.resume(101, saved_epoch, cursor_after_v);
  CHECK(stale_res.resync_required && stale_res.epoch == saved_epoch + 1,
        "resume with old epoch requires resync");

  // Ring expiration forces resync.
  TranscriptStreamOptions tiny_opts;
  tiny_opts.max_change_ring = 3;
  TranscriptStreamManager tiny_mgr(tiny_opts);
  const std::string p2 = "/home/u/.claude/projects/p/ring.jsonl";
  auto s0 = tiny_mgr.subscribe(1, "claude", p2, 0, 0, 0, 10);
  for (int i = 0; i < 6; ++i) {
    std::string line =
        R"({"type":"user","message":{"role":"user","content":"msg )" +
        std::to_string(i) + R"("}})" + "\n";
    tiny_mgr.ingest_bytes(p2, line);
  }
  auto expired = tiny_mgr.resume(1, s0.epoch, 1);
  CHECK(expired.resync_required && expired.entries.size() == 6,
        "expired change ring sets resync_required=true and returns snapshot");

  // Client cleanup.
  mgr.remove_client(1);
  CHECK(!mgr.empty(), "removing client 1 leaves client 2 active");
  mgr.remove_client(2);
  CHECK(mgr.empty(), "removing client 2 empties manager");
}

// ---------------------------------------------------------------------------
// 4. Hardened TranscriptWatcher tests
// ---------------------------------------------------------------------------

void test_transcript_watcher_hardening() {
  TempHome tmp;
  fs::path proj_dir = tmp.dir / ".claude/projects/testproj";
  fs::create_directories(proj_dir);
  fs::path f1 = proj_dir / "session1.jsonl";
  fs::path f2 = proj_dir / "session2.jsonl";

  // 4a. Inode replacement with a LARGER file triggers truncated=true + epoch++.
  {
    std::ofstream out(f1, std::ios::binary);
    out << "{\"type\":\"user\",\"message\":{\"role\":\"user\",\"content\":\"old\"}}\n";
  }
  uint64_t orig_size = fs::file_size(f1);

  TranscriptWatcher watcher;
  TranscriptStreamManager stream_mgr;
  auto init = watcher.watch(/*client_cookie=*/1, f1.string(), 0, 65536);
  CHECK(init.next_offset == orig_size && !init.truncated,
        "initial watch reads full small file");
  stream_mgr.subscribe(1, "claude", f1.string(), 0, 0, 0, 1);
  auto d0 = stream_mgr.ingest_bytes(f1.string(), init.data, init.truncated);
  CHECK(d0.size() == 1 && d0[0].delta.epoch == 1 &&
            d0[0].delta.entries.size() == 1 &&
            d0[0].delta.entries[0].markdown == "old",
        "stream_mgr ingested initial file under epoch 1");

  // Create a replacement file on a DIFFERENT inode that is STRICTLY LARGER!
  fs::path f1_tmp = proj_dir / "session1.jsonl.new";
  std::string replacement_body =
      "{\"type\":\"user\",\"message\":{\"role\":\"user\",\"content\":\"brand new much longer content than original file\"}}\n"
      "{\"type\":\"assistant\",\"message\":{\"role\":\"assistant\",\"content\":[{\"type\":\"text\",\"text\":\"replied\"}]}}\n";
  CHECK(replacement_body.size() > orig_size,
        "replacement file is strictly larger than original");
  {
    std::ofstream out(f1_tmp, std::ios::binary);
    out << replacement_body;
  }
  fs::rename(f1_tmp, f1);

  auto updates = watcher.drain();
  CHECK(updates.size() == 1, "inode replacement produces 1 update");
  if (updates.size() == 1) {
    CHECK(updates[0].first == 1 && updates[0].second.truncated,
          "inode replacement with larger file sets truncated=true");
    CHECK(updates[0].second.data == replacement_body &&
              updates[0].second.next_offset == replacement_body.size(),
          "inode replacement resets offset to 0 and reads new file");
    auto d1 = stream_mgr.ingest_bytes(f1.string(), updates[0].second.data,
                                      updates[0].second.truncated);
    CHECK(d1.size() == 1 && d1[0].delta.reset && d1[0].delta.epoch == 2 &&
              d1[0].delta.entries.size() == 2 &&
              d1[0].delta.entries[0].markdown.find("brand new") !=
                  std::string::npos,
          "stream_mgr increments epoch to 2 on inode replacement");
  }

  // 4b. In-place truncation (st_size < offset) also sets truncated=true.
  {
    std::ofstream out(f1, std::ios::binary | std::ios::trunc);
    out << "{\"type\":\"user\",\"message\":{\"role\":\"user\",\"content\":\"tiny\"}}\n";
  }
  auto trunc_upds = watcher.drain();
  CHECK(trunc_upds.size() == 1 && trunc_upds[0].second.truncated &&
            trunc_upds[0].second.next_offset == fs::file_size(f1),
        "in-place truncation sets truncated=true and resets offset");

  // 4c. Large multi-chunk append drains completely without stranding tail.
  watcher.remove_client(1);
  fs::path burst_file = proj_dir / "burst.jsonl";
  {
    std::ofstream out(burst_file, std::ios::binary);
    out << "HDR\n";
  }
  auto b_init = watcher.watch(2, burst_file.string(), 0, 16 * 1024);
  CHECK(b_init.data == "HDR\n" && !watcher.has_pending_work(),
        "burst_file initial read");

  std::string burst_payload;
  for (int i = 0; i < 1500; ++i)
    burst_payload += "0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef\n";
  CHECK(burst_payload.size() > 100 * 1024, "burst payload > 100 KiB");
  {
    std::ofstream out(burst_file, std::ios::binary | std::ios::app);
    out << burst_payload;
  }
  auto burst_upds = watcher.drain();
  std::string reassembled;
  for (const auto &[cookie, upd] : burst_upds) {
    CHECK(cookie == 2, "burst update belongs to client 2");
    CHECK(upd.data.size() <= 16 * 1024, "each burst chunk respects max_bytes");
    reassembled += upd.data;
  }
  CHECK(burst_upds.size() >= 7, "burst drained in multiple bounded chunks");
  CHECK(reassembled == burst_payload,
        "large burst append drains completely with zero stranded tail");
  CHECK(!watcher.has_pending_work(), "no pending work left after full drain");

  // 4d. Fair budgeted multi-file drain across two files.
  watcher.remove_client(2);
  {
    std::ofstream o1(f1, std::ios::binary | std::ios::trunc);
    std::ofstream o2(f2, std::ios::binary | std::ios::trunc);
  }
  watcher.watch(10, f1.string(), 0, 16 * 1024);
  watcher.watch(10, f2.string(), 0, 16 * 1024);
  std::string blob1(48 * 1024, 'A');
  std::string blob2(48 * 1024, 'B');
  {
    std::ofstream o1(f1, std::ios::binary | std::ios::app);
    o1 << blob1;
    std::ofstream o2(f2, std::ios::binary | std::ios::app);
    o2 << blob2;
  }
  // Tick 1: 32 KiB total budget should give 16 KiB to f1 and 16 KiB to f2!
  auto tick1 = watcher.drain_budgeted(32 * 1024);
  size_t got1 = 0, got2 = 0;
  for (const auto &[_, u] : tick1) {
    if (u.path == f1.string())
      got1 += u.data.size();
    else if (u.path == f2.string())
      got2 += u.data.size();
  }
  CHECK(got1 == 16 * 1024 && got2 == 16 * 1024,
        "fair budgeted tick splits 32 KiB evenly between f1 and f2");
  CHECK(watcher.has_pending_work(),
        "remaining bytes stay pending after budgeted tick");
  while (watcher.has_pending_work()) {
    for (const auto &[_, u] : watcher.drain_pending(32 * 1024)) {
      if (u.path == f1.string())
        got1 += u.data.size();
      else if (u.path == f2.string())
        got2 += u.data.size();
    }
  }
  CHECK(got1 == blob1.size() && got2 == blob2.size(),
        "drain_pending converges both files completely");

  // 4e. Two subscribers on the SAME file at different offsets & max_bytes stay
  // completely isolated.
  watcher.remove_client(10);
  fs::path shared_file = proj_dir / "shared.jsonl";
  std::string initial_shared = "0123456789ABCDEFGHIJKLMNOPQRSTUVWXYZ"; // 36 B
  {
    std::ofstream out(shared_file, std::ios::binary);
    out << initial_shared;
  }
  auto subA_init = watcher.watch(/*client=*/100, shared_file.string(), 0, 10);
  auto subB_init = watcher.watch(/*client=*/200, shared_file.string(), 20, 64);
  CHECK(subA_init.data == "0123456789" && subA_init.next_offset == 10,
        "subA starts at offset 0 with max_bytes=10");
  CHECK(subB_init.data == "KLMNOPQRSTUVWXYZ" && subB_init.next_offset == 36,
        "subB starts at offset 20 with max_bytes=64 without clobbering subA");
  CHECK(watcher.has_pending_work(),
        "subA unread tail marked pending during watch reconcile");

  {
    std::ofstream out(shared_file, std::ios::binary | std::ios::app);
    out << "tail1234";
  }
  auto iso_upds = watcher.drain();
  std::string accA = subA_init.data;
  std::string accB = subB_init.data;
  for (const auto &[cookie, upd] : iso_upds) {
    if (cookie == 100) {
      CHECK(upd.data.size() <= 10, "subA keeps its own max_bytes=10");
      accA += upd.data;
    } else if (cookie == 200) {
      accB += upd.data;
    }
  }
  CHECK(accA == initial_shared + "tail1234",
        "subA receives complete file from offset 0");
  CHECK(accB == initial_shared.substr(20) + "tail1234",
        "subB receives only bytes from its offset 20 onward");

  // 4f. IN_IGNORED directory replacement recovery.
  watcher.remove_client(100);
  watcher.remove_client(200);
  fs::path volatile_dir = proj_dir / "ephemeral";
  fs::create_directories(volatile_dir);
  fs::path vf = volatile_dir / "live.jsonl";
  {
    std::ofstream out(vf, std::ios::binary);
    out << "v1\n";
  }
  auto vinit = watcher.watch(300, vf.string(), 0, 4096);
  CHECK(vinit.data == "v1\n", "volatile dir initial watch");

  // Delete and recreate directory -> triggers IN_IGNORED on old watch.
  fs::remove_all(volatile_dir);
  fs::create_directories(volatile_dir);
  {
    std::ofstream out(vf, std::ios::binary);
    out << "v2_recreated\n";
  }
  auto vrec = watcher.drain();
  CHECK(!vrec.empty() && vrec.back().second.truncated &&
            vrec.back().second.data == "v2_recreated\n",
        "IN_IGNORED re-acquires dir watch and reads recreated file");

  // Verify subsequent appends on the re-acquired dir watch still deliver!
  {
    std::ofstream out(vf, std::ios::binary | std::ios::app);
    out << "v3_appended\n";
  }
  auto v3 = watcher.drain();
  CHECK(v3.size() == 1 && v3[0].second.data == "v3_appended\n" &&
            !v3[0].second.truncated,
        "re-acquired dir watch continues delivering appends");
}

// ---------------------------------------------------------------------------
// 5. Malformed JSON, oversized lines, nesting depth, and safe image path policy
// ---------------------------------------------------------------------------

void test_malformed_oversized_and_images() {
  // 5a. Malformed JSON & deep nesting emit bounded markers without breaking
  // subsequent tool call pairing.
  {
    TranscriptStream stream("claude", "/p/malformed.jsonl");
    std::string payload;
    payload += R"({"type":"assistant","message":{"role":"assistant","content":[{"type":"tool_use","id":"call_ok_1","name":"Bash","input":{"command":"echo hi"}}]}})" "\n";
    payload += "{not valid json at all\n";
    payload += "{bad_key: 123}\n";
    // Deeply nested JSON (> 64 depth).
    std::string deep = "{\"a\":";
    for (int i = 0; i < 100; ++i)
      deep += "[";
    deep += "1";
    for (int i = 0; i < 100; ++i)
      deep += "]";
    deep += "}\n";
    payload += deep;
    payload += R"({"type":"user","message":{"role":"user","content":[{"type":"tool_result","tool_use_id":"call_ok_1","content":"hi"}]}})" "\n";

    stream.ingest_bytes(payload);
    CHECK(stream.meta().bad_lines == 3, "3 malformed/deep lines counted");
    const auto &e = stream.entries();
    CHECK(e.size() == 4, "1 tool entry + 3 truncated_line markers");
    if (e.size() == 4) {
      CHECK(e[0].role == "tool" && e[0].tool_call_id == "call_ok_1" &&
                e[0].status == "complete" && e[0].tool_result == "hi" &&
                e[0].rev == 2,
            "subsequent valid tool_result still pairs cleanly after malformed lines");
      CHECK(e[1].truncated_line && e[1].role == "system",
            "malformed line 1 emitted truncated_line marker");
      CHECK(e[2].truncated_line && e[2].role == "system",
            "malformed line 2 emitted truncated_line marker");
      CHECK(e[3].truncated_line && e[3].role == "system",
            "deeply nested line emitted truncated_line marker");
    }
  }

  // 5b. Oversized line (> 2 MiB default AND split across chunks) emits bounded
  // marker without OOM or mis-pairing subsequent calls.
  {
    TranscriptStream stream("codex", "/p/oversized.jsonl");
    std::string huge_prefix =
        "{\"type\":\"response_item\",\"payload\":{\"type\":\"message\",\"role\":\"user\",\"content\":\"";
    std::string chunk(256 * 1024, 'x');
    stream.ingest_bytes(huge_prefix);
    for (int i = 0; i < 9; ++i) // > 2.25 MiB total
      stream.ingest_bytes(chunk);
    stream.ingest_bytes("\"}}\n");

    std::string valid_after =
        R"({"type":"response_item","payload":{"type":"function_call","name":"exec_command","call_id":"c_after","arguments":"{\"cmd\":\"true\"}"}})" "\n"
        R"({"type":"response_item","payload":{"type":"function_call_output","call_id":"c_after","output":"Process exited with code 0\n"}})" "\n";
    stream.ingest_bytes(valid_after);

    CHECK(stream.meta().bad_lines == 1, "oversized >2MiB line counted as bad_line");
    const auto &e = stream.entries();
    CHECK(e.size() == 2, "oversized marker + subsequent valid tool call");
    if (e.size() == 2) {
      CHECK(e[0].truncated_line && e[0].role == "system" &&
                e[0].markdown.find("exceeded max record size") !=
                    std::string::npos,
            "oversized line emitted bounded marker");
      CHECK(e[1].role == "tool" && e[1].tool_call_id == "c_after" &&
                e[1].status == "complete" && e[1].exit_code == 0,
            "valid tool call after oversized line pairs cleanly");
    }
  }

  // 5c. Safe image path policy & prose isolation.
  {
    TempHome tmp;
    fs::path safe_img = tmp.dir / "shot.png";
    {
      std::ofstream out(safe_img, std::ios::binary);
      out << "\x89PNG\r\n\x1a\n";
    }
    fs::path ssh_dir = tmp.dir / ".ssh";
    fs::create_directories(ssh_dir);
    fs::path secret_img = ssh_dir / "key.png";
    {
      std::ofstream out(secret_img, std::ios::binary);
      out << "\x89PNG\r\n\x1a\n";
    }
    fs::path escape_link = tmp.dir / "escape.png";
    std::error_code ec;
    fs::create_symlink("/etc/hosts", escape_link, ec);

    TranscriptStream stream("claude", "/p/images.jsonl");
    nlohmann::json msg = {
        {"type", "user"},
        {"cwd", tmp.dir.string()},
        {"message",
         {{"role", "user"},
          {"content",
           nlohmann::json::array({
               {{"type", "text"},
                {"text", "Check prose ![leak](/etc/passwd) and ![home](" +
                             safe_img.string() + ")"}},
               {{"type", "image"},
                {"alt", "good"},
                {"path", safe_img.string()}},
               {{"type", "image"}, {"alt", "bad_etc"}, {"path", "/etc/passwd"}},
               {{"type", "image"},
                {"alt", "bad_ssh"},
                {"path", secret_img.string()}},
               {{"type", "image"},
                {"alt", "bad_symlink"},
                {"path", escape_link.string()}},
           })}}}};
    stream.ingest_bytes(msg.dump() + "\n");

    const auto &e = stream.entries();
    CHECK(!e.empty(), "image test produced user entry");
    if (!e.empty()) {
      CHECK(e[0].images.size() == 1,
            "only the 1 safe structured image is accepted (forbidden/symlink/prose rejected)");
      if (e[0].images.size() == 1) {
        const auto &ref = e[0].images[0];
        CHECK(!ref.ref_id.empty() && ref.mime == "image/png" &&
                  ref.label == "good" && ref.resolved_path == safe_img.string(),
              "safe image ref populated with canonical path");
        auto looked = stream.resolve_image_ref(ref.ref_id);
        CHECK(looked.has_value() && looked->resolved_path == safe_img.string(),
              "resolve_image_ref returns validated image");
        auto jref = to_json(ref);
        CHECK(jref.contains("ref_id") && !jref.contains("resolved_path"),
              "wire JSON omits raw resolved_path and exposes opaque ref_id");
      }
    }
  }
}

void test_encoded_window() {
  TranscriptStreamOptions opts;
  opts.max_window_bytes = 2048;
  TranscriptStream s("claude", "test", opts);
  auto line = [](size_t n) {
    return nlohmann::json{{"type", "user"},
                          {"message", {{"role", "user"}, {"content", std::string(n, '"')}}}}.dump() + "\n";
  };
  auto d = s.ingest_bytes(line(400) + line(400) + line(400));
  CHECK(d.entries.size() == 1 && d.meta.dropped_entries == 2,
        "window charges escaped bytes and omits older entries");
  auto resume = s.snapshot(1, 1);
  CHECK(resume.entries.size() == 1 && resume.entries.front().display_pos == 2,
        "a resume cannot resurrect entries outside the byte window");
  auto huge = s.ingest_bytes(line(2000));
  CHECK(huge.entries.size() == 1 && huge.entries.front().truncated_line,
        "a single oversized entry is replaced with a marker");
  auto reset = s.ingest_bytes(line(10), true);
  CHECK(reset.reset && reset.meta.dropped_entries == 0 && reset.entries.size() == 1,
        "a reset also clears the byte window and resume horizon");
}

} // namespace

int main(int argc, char **argv) {
  fs::path fixtures_dir =
      argc > 1 ? fs::path(argv[1])
               : fs::path("tests/fixtures/transcripts");

  test_claude_fixture(fixtures_dir);
  test_codex_fixture(fixtures_dir);
  test_agy_fixture(fixtures_dir);
  test_chunk_splitting_and_crlf(fixtures_dir);
  test_mid_tool_reconnect_resume();
  test_encoded_window();
  test_transcript_watcher_hardening();
  test_malformed_oversized_and_images();

  if (failures != 0) {
    std::cerr << "transcript_stream_tests: " << failures << " failure(s)\n";
    return 1;
  }
  std::cout << "transcript_stream_tests: ALL PASSED\n";
  return 0;
}
