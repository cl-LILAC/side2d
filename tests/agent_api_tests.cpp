#include "daemon/agent_directory.hpp"
#include <iostream>
#include <stdexcept>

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
        "fleet.status"})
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
  d.report(signal(AgentState::Working), "SECRET turn", "");
  CHECK(d.find(7)->round == round.get<std::string>());
  d.status(signal(AgentState::Idle), true);
  CHECK(d.find(7)->outcome.empty());
  d.report(signal(AgentState::Idle), "wrong", "completed");
  CHECK(d.find(7)->outcome.empty());
  d.report(signal(AgentState::Idle), "SECRET turn", "failed");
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

} // namespace

int main() {
  try {
    metadata_is_read_only();
    agent_scope_matrix();
    observations();
    std::cout << "agent_api_tests passed\n";
  } catch (const std::exception &e) {
    std::cerr << e.what() << '\n';
    return 1;
  }
}
