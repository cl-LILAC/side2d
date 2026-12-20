#include "daemon/agent_api.hpp"
#include "daemon/agent_text.hpp"
#include "daemon/agent_status.hpp"
#include <filesystem>
#include <fstream>
#include <iostream>
#include <stdexcept>
#include <sys/stat.h>

namespace {
using namespace side2;

#define CHECK(expr)                                                            \
  do {                                                                         \
    if (!(expr))                                                               \
      throw std::runtime_error(std::string(__FILE__) + ":" +                   \
                               std::to_string(__LINE__) + " " #expr);          \
  } while (false)

template <class Fn> bool denied(Fn fn) {
  try {
    fn();
  } catch (const PermissionDenied &) {
    return true;
  }
  return false;
}

void metadata_is_read_only() {
  CallerContext caller;
  for (auto scope : {Scope::TermMeta, Scope::TermRead}) {
    caller.scopes = scope | Scope::FleetRoute;
    CHECK(authorize_message(caller, TerminalList{}).kind == OpKind::Read);
    CHECK(authorize_message(caller, AgentStatusList{}).kind == OpKind::Read);
    CHECK(denied([&] { authorize_message(caller, TerminalClearFlags{}); }));
    CHECK(denied([&] { authorize_message(caller, AgentReport{}); }));
    for (bool remote : {false, true}) {
      CHECK(authorize_ws_v2_method(caller, "terminal.list", remote).kind ==
            OpKind::Read);
      CHECK(denied([&] {
        authorize_ws_v2_method(caller, "terminal.clear_flags", remote);
      }));
    }
  }
  caller.scopes = Scope::TermWrite;
  CHECK(
      authorize_ws_v2_method(caller, "terminal.clear_flags").required_scopes ==
      Scope::TermWrite);
  CHECK(authorize_message(caller, TerminalClearFlags{}).required_scopes ==
        Scope::TermWrite);
  CHECK(authorize_message(caller, AgentReport{}).required_scopes ==
        Scope::TermWrite);
}

using Json = nlohmann::json;

void agent_scope_matrix() {
  CallerContext c;
  c.scopes = parse_scopes("agent:observe");
  CHECK(c.scopes == Scope::AgentObserve);
  for (auto m : {"agent.snapshot", "agent.watch"}) {
    CHECK(authorize_ws_v2_method(c, m).kind == OpKind::Read);
    CHECK(denied([&] { authorize_ws_v2_method(c, m, true); }));
  }
  for (auto m : {"agent.launch", "agent.message", "agent.request.get"})
    CHECK(denied([&] { authorize_ws_v2_method(c, m); }));
  c.scopes = parse_scopes("agent:observe,agent:launch,agent:message:owned,"
                          "agent:message:granted,fleet:route");
  CHECK(c.scopes == (Scope::AgentScopes | Scope::FleetRoute));
  CHECK(parse_scopes(format_scopes(c.scopes)) == c.scopes);
  for (auto m : {"agent.snapshot", "agent.watch", "agent.launch",
                 "agent.message", "agent.request.get"})
    CHECK(authorize_ws_v2_method(c, m, true).allowed_from_client);
  for (auto m :
       {"agent.list",          "terminal.clear_flags", "terminal.list",
        "terminal.input",      "terminal.paste",       "terminal.key",
        "terminal.signal",     "terminal.attach",      "terminal.create",
        "terminal.scrollback", "terminal.close",       "workspace.get",
        "tab.add_shell",       "tab.create",           "prompt.list",
        "prompt.answer",       "buffer.get",           "transcript.subscribe",
        "image.fetch",         "token.issue",          "mesh.join",
        "fleet.status",        "image.upload"})
    CHECK(denied([&] { authorize_ws_v2_method(c, m); }));
  c.allowed_session_ids = {7};
  CHECK(denied([&] { authorize_ws_v2_method(c, "agent.message", true); }));
  c.allowed_hosts = {"remote"};
  CHECK(authorize_ws_v2_method(c, "agent.message", true).allowed_from_client);
  for (uint64_t bit : {Scope::AgentGranted, Scope::AgentOwned}) {
    c.scopes = bit;
    CHECK(authorize_ws_v2_method(c, "agent.message").required_scopes == bit);
    CHECK(denied([&] { authorize_ws_v2_method(c, "agent.launch"); }));
  }
}

WorkspaceState fixture_workspace() {
  WorkspaceState w;
  w.active_space_id = SpaceId{1};
  for (uint64_t i : {1, 2}) {
    auto &space = w.spaces.emplace_back();
    space.space_id = SpaceId{i};
    space.name = "space-" + std::to_string(i);
    space.cwd = "SECRET path";
    space.active_tab_id = TabId{i + 2};
    auto &tab = w.tabs.emplace_back();
    tab.space_id = space.space_id;
    tab.tab_id = space.active_tab_id;
    tab.title = "tab-" + std::to_string(i);
    tab.meta_json = "SECRET metadata";
    auto &n = tab.nodes.emplace_back();
    n.session_id = SessionId{i + 6};
    n.pane_name = "agent-" + std::to_string(i);
    n.keep.argv = {"SECRET"};
    n.keep.external_session_id = "SECRET";
  }
  return w;
}

AgentStatusUpdate signal(AgentState state, uint64_t id = 7) {
  return {SessionId{id},   state,   "hook",
          "SECRET detail", "codex", "SECRET uuid"};
}

void empty_prompts() {
  // Reproduce the 80x24 layouts with a visible cursor at column 2. Empty
  // trailing cells in a full snapshot are actual blanks, not omitted rows.
  auto line = [](TerminalFrame &f, size_t y, std::u32string text) {
    auto &row = f.changed.at(y);
    row.y = y;
    row.cells.assign(f.cols, Cell{});
    for (size_t i = 0; i < text.size(); ++i)
      row.cells.at(i).grapheme = {text[i]};
  };
  auto prompt = [&](uint16_t y, std::u32string text) {
    TerminalFrame f;
    f.is_full_snapshot = true;
    f.cols = 80;
    f.rows = 24;
    f.cursor = {2, y, true, 0};
    f.changed.resize(f.rows);
    for (size_t i = 0; i < f.rows; ++i)
      line(f, i, U"");
    line(f, y - 1, std::u32string(f.cols, U'─'));
    line(f, y, text);
    line(f, y + 1, std::u32string(f.cols, U'─'));
    line(f, y + 2, U"? for shortcuts                         model");
    return f;
  };
  auto claude = prompt(21, U"❯\u00a0");
  auto agy = prompt(13, U"> ");
  CHECK(empty_agent_prompt(claude, "claude"));
  CHECK(empty_agent_prompt(agy, "agy"));
  CHECK(!empty_agent_prompt(claude, "claude", false));
  CHECK(!empty_agent_prompt(agy, "agy", false));
  CHECK(empty_agent_prompt(prompt(21, U"› "), "codex", false));
  CHECK(empty_agent_prompt(prompt(21, U"❯ "), "claude"));
  CHECK(empty_agent_prompt(prompt(21, U"> "), "agy"));
  CHECK(empty_agent_prompt(prompt(21, U"› "), "codex"));
  CHECK(!empty_agent_prompt(claude, "agy"));
  CHECK(!empty_agent_prompt(agy, "claude"));
  CHECK(!empty_agent_prompt(prompt(13, U"› "), "codex"));
  CHECK(!empty_agent_prompt(prompt(13, U"❯\u00a0"), "claude"));
  CHECK(!empty_agent_prompt(prompt(21, U"❯\u00a0draft"), "claude"));
  CHECK(!empty_agent_prompt(prompt(21, U"❯\u00a0\u00a0"), "claude"));
  CHECK(!empty_agent_prompt(prompt(21, U"❯\u200b"), "claude"));
  CHECK(!empty_agent_prompt(prompt(13, U"> draft"), "agy"));
  for (auto harness : {"claude", "agy"}) {
    auto good = harness == std::string_view("claude") ? claude : agy;
    auto y = good.cursor.y;
    auto bad = good;
    bad.cursor.visible = false;
    CHECK(!empty_agent_prompt(bad, harness));
    bad = good;
    bad.cursor.x = 0;
    CHECK(!empty_agent_prompt(bad, harness));
    bad = good;
    bad.is_full_snapshot = false;
    CHECK(!empty_agent_prompt(bad, harness));
    bad = good;
    bad.changed.pop_back();
    CHECK(!empty_agent_prompt(bad, harness));
    bad = good;
    line(bad, y - 1, U"");
    CHECK(!empty_agent_prompt(bad, harness));
    bad = good;
    line(bad, y + 1, U"draft continuation");
    CHECK(!empty_agent_prompt(bad, harness));
    for (auto marker : {U"• Working (1s • esc to interrupt)", U"esc to cancel",
                        U"Do you want to proceed?", U"Waiting for approval",
                        U"tab to queue", U"Pasted content", U"Queued follow-up"}) {
      bad = good;
      line(bad, y - 2, marker);
      CHECK(!empty_agent_prompt(bad, harness));
    }
  }
  auto bad = agy;
  line(bad, 15, U"");
  CHECK(!empty_agent_prompt(bad, "agy"));
  bad = agy;
  line(bad, 23, U"unrelated text");
  CHECK(!empty_agent_prompt(bad, "agy"));
}

void async_questions() {
  AgentDirectory d(123);
  AgentActor a;
  a.grants.scopes = Scope::AgentObserve;
  d.workspace(fixture_workspace());
  AgentStatusTracker tr(SessionId{7});
  tr.set_identity("codex", "");
  auto sample = [&](std::vector<std::string> lines) {
    tr.observe_screen(lines);
    d.status(tr.status(), true);
    return d.snapshot(a)["sessions"].at(0);
  };
  const std::string working = "• Working (1s • esc to interrupt)";
  const std::string queue = "• Queued follow-up inputs";
  auto before = sample({working, "› Ask Codex to do anything"});
  auto compact = sample({working, queue, "? 2 questions · 15s",
                         "⇧← to answer", "› Ask Codex to do anything"});
  CHECK(compact.at("needs_input") == true);
  CHECK(compact.at("question_pending") == true);
  CHECK(compact.at("state") == "working");
  CHECK(compact.at("round_id") == before.at("round_id"));
  CHECK(compact.at("round_state") == "active");
  auto cursor = d.snapshot(a).at("cursor");
  auto expanded = sample({working, queue, "1 of 2", "Do you want to proceed?",
                          "› 1. SECRET", "  2. Other",
                          "enter submit   ⌃] skip   ⇧→ main prompt",
                          "⇧← next question"});
  CHECK(expanded == compact && d.snapshot(a).at("cursor") == cursor);
  CHECK(tr.status().detail.find("SECRET") == std::string::npos);
  CHECK(sample({working, queue, "A draft", "enter submit   ⌃] skip",
                "⌥↓ prev question   ⌥↑ queued messages"}) == compact);
  auto clear = sample({working, "› Ask Codex to do anything"});
  CHECK(clear == before && d.snapshot(a).at("cursor") != cursor);
  CHECK(sample({working, "What is a question?", "? 2 questions", "› draft",
                "? for shortcuts"}) == before);
  CHECK(sample({working, queue, "↳ unrelated follow-up", "› draft"}) == before);
  CHECK(sample({"I can submit this, skip the main prompt and keep working.",
                working, "› Ask Codex to do anything"}) == before);
  CHECK(sample({"? 1 question", "How do I decide what to answer",
                working, "› Ask Codex to do anything"}) == before);
  CHECK(sample({working, queue, "? 0 questions", "⇧← to answer"}) == before);
  CHECK(sample({"? 2 questions · 15s", "⇧← to answer"}).at("question_pending") == true);
  CHECK(sample({"enter submit   ⌃] skip   ⇧→ main prompt"}).at("question_pending") == true);
  CHECK(sample({"How should we submit or skip the main prompt?", "› Type a message"})
            .at("question_pending") == false);
  auto idle = sample({queue, "? 1 question", "⇧← to answer", "› Type a message"});
  CHECK(idle.at("question_pending") == true && idle.at("state") == "idle");
  CHECK(idle.at("can_message") == false);
  CHECK(sample({"Do you want to proceed?", "yes, allow"}).at("state") ==
        "blocked");
  tr.apply_report({SessionId{7}, AgentState::Working, "hook", "Work",
                   "codex", "", 2});
  auto live = sample({queue, "Free text", "enter submit   ⌃] skip   ⇧→ main prompt"});
  CHECK(live.at("question_pending") == true && live.at("state") == "working");
  CHECK(sample({"› draft"}).at("question_pending") == false);
  tr.set_identity("agy", "");
  CHECK(sample({working, queue, "? 1 question", "⇧← to answer"})
            .at("question_pending") == false);
}

void observations() {
  AgentDirectory d(123);
  AgentActor a;
  a.grants.scopes = Scope::AgentObserve;
  a.grants.allowed_space_ids = {1};
  a.subject = "account";
  auto ws = fixture_workspace();
  d.workspace(ws);
  d.status(signal(AgentState::Working), false);
  d.status(signal(AgentState::Idle, 8), true);
  d.event(PromptOpened{
      DaemonId{1}, SessionId{7}, 44, 1, "SECRET question", {"SECRET option"}});
  auto first = d.snapshot(a);
  CHECK(first["sessions"].size() == 1);
  CHECK(first["spaces"].size() == 1 && first["tabs"].size() == 1);
  CHECK(first["tabs"][0]["active_session_id"] == "7");
  CHECK(first["sessions"][0]["needs_input"] == true);
  CHECK(first["sessions"][0]["can_message"] == false);
  CHECK(first["sessions"][0]["outcome"] == nullptr);
  CHECK(first.dump().find("SECRET") == std::string::npos);
  CHECK(first.dump().find("agent-2") == std::string::npos);
  CHECK(first == d.snapshot(a));
  CHECK(d.target(1, 3) && !d.target(2, 3));
  auto after = std::stoull(first["cursor"].get<std::string>());
  auto round = first["sessions"][0]["round_id"];
  d.event(PromptResult{44, 1, "answered", 0});
  d.status(signal(AgentState::Blocked), false);
  d.status(signal(AgentState::Unknown), false);
  d.status(signal(AgentState::Working), false);
  d.status(signal(AgentState::Working), false, "SECRET turn", "");
  CHECK(d.find(7)->round == round.get<std::string>());
  d.status(signal(AgentState::Idle), true);
  CHECK(d.find(7)->outcome.empty());
  d.status(signal(AgentState::Idle), true, "wrong", "completed");
  CHECK(d.find(7)->outcome.empty());
  d.status(signal(AgentState::Idle), true, "SECRET turn", "failed");
  d.status(signal(AgentState::Working), false);
  auto page = d.watch(a, 123, after);
  CHECK(page == d.watch(a, 123, after));
  CHECK(page["reset"] == false);
  CHECK(page.dump().find("SECRET") == std::string::npos);
  CHECK(page["events"].size() == 8);
  CHECK(page["events"][6]["session"]["outcome"] == "failed");
  CHECK(page["events"][6]["session"]["round_id"] == round);
  CHECK(page["events"][7]["session"]["round_id"] != round);
  CHECK(page["events"][7]["session"]["outcome"] == nullptr);
  CHECK(d.watch(a, 122, after)["reset"] == true);
  CHECK(d.watch(a, 123, UINT64_MAX)["reset"] == true);
  auto current = std::stoull(page["cursor"].get<std::string>());
  std::swap(ws.tabs[0].nodes, ws.tabs[1].nodes);
  d.workspace(ws);
  auto moved = d.watch(a, 123, current);
  CHECK(moved["events"].size() == 3);
  CHECK(moved["events"][1]["kind"] == "detached");
  CHECK(moved["events"][1]["session"]["name"] == "agent-1");
  CHECK(moved["events"][2]["session"]["session_id"] == "8");
  CHECK(d.snapshot(a)["sessions"][0]["session_id"] == "8");
  a.grants.allowed_session_ids = {7};
  CHECK(d.snapshot(a)["sessions"].empty());
  CHECK(d.snapshot(a)["spaces"].empty());
  CHECK(d.snapshot(a)["active_space_id"] == nullptr);
  a.grants.allowed_space_ids.clear();
  CHECK(d.snapshot(a)["tabs"].size() == 1);
  auto ref = d.find(7)->ref;
  auto new_agent = signal(AgentState::Idle);
  new_agent.external_session_id = "other";
  d.status(new_agent, true);
  CHECK(d.find(7)->ref != ref);
  d.event(
      TerminalLifecycleEvent{SessionId{7}, TerminalLifecycleKind::Exited, 3});
  CHECK(!d.find(7)->alive && d.find(7)->exit_status == 3);
  d.event(TerminalLifecycleEvent{SessionId{7}, TerminalLifecycleKind::Removed});
  CHECK(!d.find(7));
  for (size_t i = 0; i < AgentDirectory::capacity + 8; ++i)
    d.status(signal(i % 2 ? AgentState::Working : AgentState::Idle), false);
  CHECK(d.watch(a, 123, current)["reset"] == true);
  auto last = std::stoull(d.snapshot(a)["cursor"].get<std::string>());
  CHECK(d.watch(a, 123, last - AgentDirectory::capacity - 1)["reset"] == true);
  auto batch = d.watch(a, 123, last - AgentDirectory::capacity);
  CHECK(batch["more"] == true && batch["events"].size() == 128);
  CHECK(batch["events"].back()["cursor"] == batch["cursor"]);
  CHECK(d.watch(a, 123, last)["events"].empty());
}

namespace fs = std::filesystem;
struct Temp {
  fs::path dir;
  Temp() {
    auto pattern = (fs::temp_directory_path() / "side2-agent-XXXXXX").string();
    CHECK(mkdtemp(pattern.data()));
    dir = pattern;
  }
  ~Temp() {
    std::error_code ec;
    fs::remove_all(dir, ec);
  }
  void policy(std::string extra = "") {
    auto path = dir / "agent-profiles.json";
    std::ofstream(path)
        << R"({"profiles":[{"profile_id":"review","label":"Review","harness":"codex","executable":"/private/fixture/codex","cwd":"/private/fixture","space_ids":["1"])"
        << extra << "}]}";
    CHECK(chmod(path.c_str(), 0600) == 0);
  }
};

CallerContext caller(std::string id, uint64_t scopes = Scope::AgentScopes) {
  CallerContext c;
  c.principal = "token:same label";
  c.auth_kind = "bearer-token";
  c.token_id = id;
  c.scopes = scopes;
  return c;
}

AgentResult rpc(AgentApi &api, const CallerContext &c, const Json &req) {
  std::optional<AgentResult> result;
  api.call(c, req, [&](AgentResult r) {
    CHECK(!result);
    result = std::move(r);
  });
  CHECK(result);
  return *result;
}

Json launch() {
  return {{"type", "agent.launch"}, {"id", "rpc-1"}, {"epoch", "123"},
          {"space_id", "1"},        {"tab_id", "3"}, {"profile_id", "review"},
          {"request_id", "L-1"}};
}

Json message(const AgentDirectory &d, uint64_t sid, std::string request_id) {
  auto *s = d.find(sid);
  CHECK(s);
  return {{"type", "agent.message"},
          {"id", "rpc-2"},
          {"epoch", "123"},
          {"session_id", std::to_string(sid)},
          {"session_ref", s->ref},
          {"request_id", request_id},
          {"text", "Review SECRET content."}};
}
Json lookup(std::string id) {
  return {
      {"type", "agent.request.get"}, {"id", "rpc-lookup"}, {"request_id", id}};
}
Json snapshot() { return {{"type", "agent.snapshot"}, {"id", "rpc-snap"}}; }

void policy_and_text() {
  Temp t;
  CHECK(load_agent_profiles(t.dir).empty());
  t.policy();
  CHECK(load_agent_profiles(t.dir).at("review").spaces ==
        std::set<uint64_t>{1});
  auto invalid = [&] {
    try {
      load_agent_profiles(t.dir);
      return false;
    } catch (const std::exception &) {
      return true;
    }
  };
  CHECK(chmod((t.dir / "agent-profiles.json").c_str(), 0644) == 0);
  CHECK(invalid());
  t.policy(R"(,"argv":["sh"])");
  CHECK(invalid());
  CHECK(valid_agent_text("Review こんにちは"));
  for (auto text :
       {"", " ", " /run", "/quit", "!cmd", "\t", "hello\nworld", "hello\r",
        "x\x1b[200~", "x\x7f", "x\xc2\x9b", "x\xe2\x80\xa8", "\xff"})
    CHECK(!valid_agent_text(text));
  CHECK(!valid_agent_text(std::string("a\0b", 3)));
  CHECK(!valid_agent_text(std::string(2049, 'x')));
}

void actions() {
  Temp t;
  t.policy();
  auto c = caller("credential-1",
                  Scope::AgentLaunch | Scope::AgentOwned | Scope::AgentObserve);
  auto other = caller("credential-2");
  AgentApi *target = nullptr;
  AgentBackend b;
  int launches = 0, messages = 0;
  auto workspace = fixture_workspace();
  b.launch = [&](const AgentProfile &p, uint64_t space, uint64_t tab,
                 auto done) {
    CHECK(p.executable == "/private/fixture/codex");
    CHECK(p.cwd == "/private/fixture" && space == 1 && tab == 3);
    auto &node = workspace.tabs[0].nodes.emplace_back();
    node.session_id = SessionId{uint64_t(++launches + 10)};
    target->directory.workspace(workspace);
    target->directory.status(signal(AgentState::Idle, node.session_id.value),
                             true);
    done(node.session_id.value);
  };
  auto delivery = AgentBackend::Submission::Submitted;
  b.message = [&](const AgentSession &s, const std::string &text, auto done) {
    ++messages;
    CHECK(s.id == 11 || s.id == 7);
    CHECK(text == "Review SECRET content.");
    done(delivery);
  };
  b.wall_now_ms = [] { return 10; };
  AgentApi api("node", "issuer", 1, 123, t.dir, b);
  target = &api;
  api.directory.workspace(workspace);
  api.directory.status(signal(AgentState::Idle), true);
  CHECK(rpc(api, c, snapshot()).payload["profiles"].size() == 1);
  CHECK(rpc(api, c, snapshot()).payload.dump().find("private") ==
        std::string::npos);
  auto observer = caller("obs", Scope::AgentObserve);
  CHECK(rpc(api, observer, snapshot()).payload["profiles"].empty());
  CHECK(rpc(api, observer, launch()).error == "permission_denied");
  auto bad = launch();
  bad.erase("request_id");
  CHECK(rpc(api, c, bad).error == "invalid");
  bad = launch();
  bad["host"] = nullptr;
  CHECK(rpc(api, c, bad).error == "invalid");
  for (auto key :
       {"command", "argv", "cwd", "environment", "env", "args", "text", "name",
        "params", "session_id", "force", "subject"}) {
    bad = launch();
    bad[key] = "bad";
    CHECK(rpc(api, c, bad).error == "invalid");
  }
  bad = launch();
  bad["request_id"] = "stale";
  bad["epoch"] = "122";
  CHECK(rpc(api, c, bad).error == "stale_target");
  bad["request_id"] = "missing";
  bad["epoch"] = "123";
  bad["tab_id"] = "4";
  CHECK(rpc(api, c, bad).error == "stale_target");
  bad["request_id"] = "profile";
  bad["profile_id"] = "shell";
  CHECK(rpc(api, c, bad).error == "permission_denied");
  CHECK(!launches);
  auto first = rpc(api, c, launch());
  CHECK(first.error.empty() && first.payload["status"] == "launched" &&
        first.payload["session_id"] == "11");
  auto retry = launch();
  retry["id"] = "rpc-3";
  retry["space_id"] = uint64_t(1);
  CHECK(rpc(api, c, retry).payload == first.payload);
  CHECK(rpc(api, c, lookup("L-1")).payload == first.payload);
  CHECK(rpc(api, other, lookup("L-1")).error == "request_unknown");
  retry["tab_id"] = "4";
  CHECK(rpc(api, c, retry).error == "request_conflict");
  CHECK(launches == 1);
  auto &d = api.directory;
  CHECK(d.find(11)->owner != c.principal);
  auto req = message(d, 11, "M-1");
  CHECK(rpc(api, other, req).error == "permission_denied");
  auto stale = req;
  stale["request_id"] = "wrong-ref";
  stale["session_ref"] = "old";
  CHECK(rpc(api, c, stale).error == "stale_target");
  stale = req;
  stale["request_id"] = "L-1";
  CHECK(rpc(api, c, stale).error == "request_conflict");
  for (auto key : {"name", "input", "bytes", "submit", "key", "argv", "force",
                   "prompt_id", "params", "safe"}) {
    bad = req;
    bad[key] = true;
    CHECK(rpc(api, c, bad).error == "invalid");
  }
  CHECK(!messages);
  auto delivered = rpc(api, c, req);
  CHECK(delivered.payload["status"] == "submitted");
  CHECK(rpc(api, c, req).payload == delivered.payload && messages == 1);
  auto changed = req;
  changed["text"] = "Different message";
  CHECK(rpc(api, c, changed).error == "request_conflict");
  CHECK(rpc(api, c, message(d, 7, "existing")).error == "permission_denied");
  CHECK(rpc(api, other, message(d, 7, "wild")).error == "permission_denied");
  other.allowed_session_ids = {7};
  other.allowed_space_ids = {2};
  CHECK(rpc(api, other, message(d, 7, "space")).error == "permission_denied");
  other.allowed_space_ids = {1};
  CHECK(rpc(api, other, launch()).error == "permission_denied");
  CHECK(rpc(api, other, message(d, 7, "opt-in")).payload["status"] ==
        "submitted");
  other.expires_at_ms = 10;
  CHECK(rpc(api, other, message(d, 7, "expired")).error == "permission_denied");
  CHECK(messages == 2);
  for (auto state : {AgentState::Working, AgentState::Unknown,
                     AgentState::Blocked, AgentState::Exited}) {
    d.status(signal(state, 11), true);
    auto msg = message(d, 11, "busy-" + std::to_string(int(state)));
    CHECK(rpc(api, c, msg).error == "not_ready");
    d.status(signal(AgentState::Idle, 11), true);
    CHECK(rpc(api, c, msg).error == "not_ready");
    CHECK(rpc(api, c, lookup(msg.at("request_id").get<std::string>()))
              .payload["status"] == "rejected");
  }
  d.event(PromptOpened{DaemonId{1}, SessionId{11}, 5, 9, "secret", {}});
  CHECK(rpc(api, c, message(d, 11, "prompt")).error == "not_ready");
  d.event(PromptResult{5, 9, "cancelled", 0});
  d.event(PromptV2Opened{
      DaemonId{1},
      SessionId{11},
      6,
      10,
      "SECRET title",
      {PromptQuestionSpec{"q1", "SECRET header", "SECRET question",
                          {PromptOptionSpec{"SECRET opt", "SECRET desc", true}},
                          false, true, "SECRET placeholder"}}});
  CHECK(d.find(11)->prompt);
  CHECK(rpc(api, c, message(d, 11, "prompt-v2")).error == "not_ready");
  CHECK(rpc(api, c, {{"type", "agent.snapshot"}, {"id", "snap-v2"}})
            .payload.dump()
            .find("SECRET") == std::string::npos);
  d.event(PromptV2Result{6, 10, "answered", 0, {}});
  CHECK(!d.find(11)->prompt);
  CHECK(messages == 2);
  delivery = AgentBackend::Submission::Uncertain;
  auto lost = message(d, 11, "maybe");
  CHECK(rpc(api, c, lost).payload["status"] == "uncertain");
  CHECK(rpc(api, c, lost).payload["status"] == "uncertain" && messages == 3);
  d.status({SessionId{11}, AgentState::Idle, "hook", "", "codex", "replaced"},
           true);
  CHECK(d.find(11)->owner.empty());
  CHECK(rpc(api, c, message(d, 11, "moved")).error == "permission_denied");
  AgentApi restarted("node", "issuer", 2, 124, t.dir, b);
  CHECK(rpc(restarted, c, req).payload == delivered.payload);
  CHECK(rpc(restarted, c, launch()).payload == first.payload);
  CHECK(rpc(restarted, c, lookup("maybe")).payload["status"] == "uncertain");
  CHECK(rpc(restarted, c, changed).error == "request_conflict");
  CHECK(launches == 1 && messages == 3);
  for (auto &e : fs::directory_iterator(t.dir / "agent-requests")) {
    std::ifstream in(e.path());
    std::string data{std::istreambuf_iterator<char>(in), {}};
    CHECK(data.find("SECRET") == std::string::npos);
    CHECK(data.find("credential-") == std::string::npos);
    CHECK(data.find("same label") == std::string::npos);
  }
}

void fleet_and_disconnect() {
  Temp a, b;
  b.policy();
  auto c = caller("credential", Scope::AgentScopes | Scope::FleetRoute);
  auto local = c;
  c.allowed_hosts = {"remote"};
  int routed = 0, launched = 0, submitted = 0;
  bool drop = false, mismatch = false;
  auto target_ws = fixture_workspace();
  AgentApi *dest = nullptr;
  AgentBackend remote;
  remote.wall_now_ms = [] { return 10; };
  remote.launch = [&](const AgentProfile &, uint64_t, uint64_t, auto done) {
    ++launched;
    target_ws.tabs[0].nodes.emplace_back().session_id = SessionId{20};
    dest->directory.workspace(target_ws);
    dest->directory.status(signal(AgentState::Idle, 20), true);
    done(20);
  };
  remote.message = [&](const AgentSession &s, const std::string &, auto done) {
    CHECK(s.id == 20 || s.id == 7);
    ++submitted;
    done(AgentBackend::Submission::Submitted);
  };
  AgentApi target("different-local-label", "other-issuer", 2, 123, b.dir,
                  remote);
  dest = &target;
  target.directory.workspace(target_ws);
  target.directory.status(signal(AgentState::Idle), true);
  target.directory.status(signal(AgentState::Idle, 8), true);
  AgentBackend hub;
  hub.wall_now_ms = [] { return 5; };
  hub.route = [&](AgentRpc q, auto respond) {
    CHECK(q.host == "remote");
    CHECK(q.subject.size() == 64);
    CHECK(q.request.find("credential") == std::string::npos);
    CHECK(!(q.scopes & ~Scope::AgentScopes));
    ++routed;
    auto frame = encode({{17}, q});
    auto packet = decode(std::span(frame).subspan(4));
    target.accept(std::get<AgentRpc>(packet.message), [&](Message m) {
      if (drop)
        respond(ErrorResponse{ErrorCode::Io, "lost reply"});
      else {
        if (mismatch) {
          auto &result = std::get<AgentRpcResult>(m);
          auto wrong = Json::parse(result.payload);
          wrong["session_ref"] = "another.session";
          result.payload = wrong.dump();
        }
        auto bytes = encode({{17}, m});
        respond(decode(std::span(bytes).subspan(4)).message);
      }
    });
  };
  AgentApi api("hub", "origin", 1, 17, a.dir, hub);
  auto req = launch();
  CHECK(rpc(api, c, req).error == "permission_denied");
  req["host"] = "remote";
  auto missing = c;
  missing.scopes &= ~Scope::FleetRoute;
  CHECK(rpc(api, missing, req).error == "permission_denied");
  CHECK(!routed && !launched);
  auto snap = snapshot();
  snap["host"] = "remote";
  auto narrow = c;
  narrow.allowed_space_ids = {1};
  narrow.allowed_session_ids = {7};
  auto view = rpc(api, narrow, snap).payload;
  CHECK(view["sessions"].size() == 1 &&
        view["sessions"][0]["session_id"] == "7");
  CHECK(view["profiles"].empty() && view["spaces"].size() == 1);
  CHECK(view["daemon_id"] == "2" && view["host"] == "remote");
  auto after = view["cursor"];
  target.directory.status(signal(AgentState::Working, 8), false);
  auto page = rpc(api, narrow,
                  {{"type", "agent.watch"},
                   {"host", "remote"},
                   {"id", "w"},
                   {"epoch", "123"},
                   {"after", after}});
  CHECK(page.error.empty() && page.payload["events"].empty());
  CHECK(page.payload["cursor"] != after);
  auto launched_result = rpc(api, c, req);
  CHECK(launched_result.payload["status"] == "launched");
  CHECK(rpc(api, c, req).payload == launched_result.payload && launched == 1);
  CHECK(rpc(api, local, launch()).error == "request_conflict");
  auto existing = message(target.directory, 7, "opted");
  existing["host"] = "remote";
  CHECK(rpc(api, narrow, existing).payload["status"] == "submitted");
  auto m = message(target.directory, 20, "M-2");
  m["host"] = "remote";
  // Even the same token ID entering on the target is not the hub credential.
  auto direct = m;
  direct.erase("host");
  CHECK(rpc(target, local, direct).error == "permission_denied");
  drop = true;
  CHECK(rpc(api, c, m).payload["status"] == "uncertain");
  int before = routed;
  CHECK(rpc(api, c, m).payload["status"] == "uncertain");
  CHECK(before == routed && submitted == 2);
  auto query = lookup("M-2");
  query["host"] = "remote";
  CHECK(rpc(api, c, query).payload["status"] == "uncertain");
  drop = false;
  mismatch = true;
  CHECK(rpc(api, c, query).payload["status"] == "uncertain");
  mismatch = false;
  CHECK(rpc(api, c, query).payload["status"] == "submitted" && submitted == 2);
  before = routed;
  drop = true;
  AgentApi restarted("hub", "origin", 3, 42, a.dir, hub);
  CHECK(rpc(restarted, c, query).payload["status"] == "submitted");
  CHECK(rpc(restarted, c, m).payload["status"] == "submitted");
  CHECK(before == routed && submitted == 2);
  drop = false;
  auto expired = c;
  expired.expires_at_ms = 8;
  CHECK(rpc(api, expired, snap).error == "permission_denied");
}

void in_flight() {
  Temp t;
  t.policy();
  auto c = caller("credential");
  int actions = 0;
  AgentBackend b;
  std::function<void(uint64_t)> finish;
  b.launch = [&](const AgentProfile &, uint64_t, uint64_t, auto callback) {
    ++actions;
    finish = std::move(callback);
  };
  AgentApi api("node", "issuer", 1, 123, t.dir, b);
  auto ws = fixture_workspace();
  api.directory.workspace(ws);
  int replies = 0;
  api.call(c, launch(), [&](AgentResult r) {
    ++replies;
    CHECK(r.payload["status"] == "launched");
  });
  CHECK(actions == 1 && replies == 0 && finish);
  CHECK(rpc(api, c, launch()).payload["status"] == "uncertain");
  CHECK(rpc(api, c, lookup("L-1")).payload["status"] == "uncertain");
  AgentApi recovery("node", "issuer", 2, 124, t.dir, b);
  CHECK(rpc(recovery, c, launch()).payload["status"] == "uncertain");
  CHECK(actions == 1 && replies == 0);
  api.directory.status(signal(AgentState::Idle, 7), true);
  finish(7);
  CHECK(replies == 1);
  CHECK(rpc(api, c, launch()).payload["status"] == "launched");
}

} // namespace

int main() {
  try {
    metadata_is_read_only();
    agent_scope_matrix();
    empty_prompts();
    async_questions();
    observations();
    policy_and_text();
    actions();
    fleet_and_disconnect();
    in_flight();
    std::cout << "agent_api_tests passed\n";
  } catch (const std::exception &e) {
    std::cerr << e.what() << '\n';
    return 1;
  }
}
