#include "daemon/agent_directory.hpp"
#include "daemon/agent_status.hpp"
#include <algorithm>

namespace side2 {
namespace {
using Json = nlohmann::json;
using std::to_string;

Json id_or_null(uint64_t id) {
  return id ? Json(to_string(id)) : Json(nullptr);
}
Json optional_text(const std::string &s) {
  return s.empty() ? Json(nullptr) : Json(s);
}

// Only explicitly named display fields enter the directory. In particular,
// no working directories, keep specs, command lines, detail or prompt text.
std::string label(const std::string &s) {
  if (s.size() > 256 || !valid_utf8(s))
    return {};
  std::string out = s;
  for (char &c : out)
    if (static_cast<unsigned char>(c) < 32 || c == 127)
      c = ' ';
  return out;
}

Json metadata(const AgentSession &s, const AgentActor &actor) {
  return {{"space_id", id_or_null(s.location.space)},
          {"tab_id", id_or_null(s.location.tab)},
          {"session_id", to_string(s.id)},
          {"session_ref", s.ref},
          {"name", s.location.name},
          {"alive", s.alive},
          {"exit_status", s.exit_status ? Json(*s.exit_status) : Json(nullptr)},
          {"harness", optional_text(s.harness)},
          {"state", agent_state_name(s.state)},
          {"question_pending", s.question_pending},
          {"needs_input", s.prompt || s.question_pending ||
                              s.state == AgentState::Blocked},
          {"round_id", optional_text(s.round)},
          {"round_state", s.round.empty()
                              ? Json(nullptr)
                              : Json(s.active ? "active" : "ended")},
          {"round_source",
           s.round.empty()
               ? Json(nullptr)
               : Json(s.reported_round.empty() ? "observed" : "reported")},
          {"outcome", optional_text(s.outcome)},
          {"owned", !s.owner.empty() && s.owner == actor.subject},
          {"can_message", s.can_message(actor)}};
}
} // namespace

bool AgentSession::visible(const AgentActor &actor) const {
  return allows_session(actor.grants, id,
                        location.space ? std::optional(location.space)
                                       : std::nullopt);
}

bool AgentSession::may_message(const AgentActor &actor) const {
  if (!visible(actor) || location.ambiguous || !location.tab)
    return false;
  const auto &g = actor.grants;
  if (!owner.empty() && actor.subject == owner &&
      has_scopes(g, Scope::AgentOwned))
    return true;
  // A broad grant, including '*', is never an opt-in for an existing session.
  return has_scopes(g, Scope::AgentGranted) && !g.allowed_session_ids.empty();
}

bool AgentSession::can_message(const AgentActor &actor) const {
  return may_message(actor) && alive && !prompt && !question_pending &&
         !active && ready && state == AgentState::Idle && !harness.empty();
}

void AgentDirectory::publish(std::string kind, const AgentSession &s) {
  history.push_back({++cursor, std::move(kind), s});
  if (history.size() > capacity)
    history.pop_front();
}

void AgentDirectory::workspace(const WorkspaceState &ws) {
  decltype(spaces) next_spaces;
  decltype(tabs) next_tabs;
  decltype(locations) next_locations;
  for (const auto &sp : ws.spaces)
    next_spaces[sp.space_id.value] = {label(sp.name), sp.active_tab_id.value};
  for (const auto &tab : ws.tabs) {
    auto &t = next_tabs[tab.tab_id.value];
    t = {label(tab.title), tab.space_id.value};
    for (size_t i = 0; i < tab.nodes.size(); ++i) {
      const auto &n = tab.nodes[i];
      if (n.is_split || n.kind != PaneKind::Terminal || !n.session_id.value)
        continue;
      auto [it, inserted] = next_locations.try_emplace(
          n.session_id.value,
          AgentLocation{t.space, tab.tab_id.value, label(n.pane_name)});
      // Do not guess the owning space when the same terminal is mirrored.
      if (!inserted)
        it->second = {0, 0, {}, true};
      if (i == tab.active_leaf)
        t.active_session = n.session_id.value;
    }
  }
  if (spaces == next_spaces && tabs == next_tabs &&
      locations == next_locations && active_space == ws.active_space_id.value)
    return;
  active_space = ws.active_space_id.value;
  spaces.swap(next_spaces);
  tabs.swap(next_tabs);
  locations.swap(next_locations);
  // An invalidation has no resource data. Consumers can refresh layout after
  // draining all the session transitions, without jumping over rapid rounds.
  publish("workspace", {});
  for (auto &[id, s] : sessions) {
    auto it = locations.find(id);
    auto location = it == locations.end() ? AgentLocation{} : it->second;
    if (location == s.location)
      continue;
    if (s.location.tab &&
        (s.location.tab != location.tab || s.location.space != location.space))
      publish("detached", s);
    s.location = std::move(location);
    publish("updated", s);
  }
}

AgentSession &AgentDirectory::ensure(uint64_t id) {
  auto [it, inserted] = sessions.try_emplace(id);
  auto &s = it->second;
  if (inserted) {
    s.id = id;
    s.ref = to_string(epoch) + "." + to_string(++next_ref);
    if (auto loc = locations.find(id); loc != locations.end())
      s.location = loc->second;
    publish("created", s);
  }
  return s;
}

void AgentDirectory::replace(AgentSession &s) {
  publish("replaced", s);
  auto loc = std::move(s.location);
  auto id = s.id;
  s = {};
  s.id = id;
  s.ref = to_string(epoch) + "." + to_string(++next_ref);
  s.location = std::move(loc);
  s.prompt = std::any_of(prompts.begin(), prompts.end(),
                         [id](const auto &p) { return p.second == id; });
}

void AgentDirectory::begin(AgentSession &s) {
  s.round = to_string(++next_round);
  s.active = true;
  s.outcome.clear();
  s.reported_round.clear();
}

void AgentDirectory::exit(uint64_t id, int32_t status) {
  auto &s = ensure(id);
  if (!s.alive && (s.exit_status || status < 0))
    return;
  s.state = AgentState::Exited;
  s.alive = s.active = s.ready = s.prompt = s.question_pending = false;
  if (status >= 0)
    s.exit_status = status;
  publish("exited", s);
}

void AgentDirectory::prompt(uint64_t id) {
  if (!id)
    return;
  auto &s = ensure(id);
  bool waiting =
      s.alive && std::any_of(prompts.begin(), prompts.end(),
                             [id](const auto &p) { return p.second == id; });
  if (s.prompt != waiting) {
    s.prompt = waiting;
    publish("updated", s);
  }
}

void AgentDirectory::event(const Message &msg) {
  if (auto *w = std::get_if<WorkspaceStateUpdated>(&msg)) {
    workspace(w->state);
  } else if (auto *e = std::get_if<TerminalLifecycleEvent>(&msg)) {
    auto id = e->session_id.value;
    if (e->kind == TerminalLifecycleKind::Created) {
      ensure(id);
    } else if (e->kind == TerminalLifecycleKind::Exited) {
      exit(id, e->exit_status);
    } else if (e->kind == TerminalLifecycleKind::Removed) {
      if (auto it = sessions.find(id); it != sessions.end()) {
        publish("removed", it->second);
        sessions.erase(it);
      }
      std::erase_if(prompts, [&](const auto &p) { return p.second == id; });
    }
    // WorkspaceStateUpdated carries the old and new attachment boundary.
  } else if (auto *t = std::get_if<TerminalStatusUpdate>(&msg)) {
    if (t->alive)
      ensure(t->session_id.value);
    else
      exit(t->session_id.value, t->exit_status);
  } else if (auto *p = std::get_if<PromptOpened>(&msg)) {
    prompts[{p->prompt_id, p->prompt_epoch}] = p->session_id.value;
    prompt(p->session_id.value);
  } else if (auto *p2 = std::get_if<PromptV2Opened>(&msg)) {
    prompts[{p2->prompt_id, p2->prompt_epoch}] = p2->session_id.value;
    prompt(p2->session_id.value);
  } else if (auto *r = std::get_if<PromptResult>(&msg)) {
    if (auto p = prompts.extract({r->prompt_id, r->prompt_epoch}))
      prompt(p.mapped());
  } else if (auto *r2 = std::get_if<PromptV2Result>(&msg)) {
    if (auto p = prompts.extract({r2->prompt_id, r2->prompt_epoch}))
      prompt(p.mapped());
  }
}

void AgentDirectory::status(const AgentStatusUpdate &a, bool ready,
                            const std::string &round_id,
                            const std::string &outcome) {
  auto &s = ensure(a.session_id.value);
  if (!s.alive)
    return;
  auto before = s;
  auto harness = label(a.harness);
  if ((!s.harness.empty() && !harness.empty() && s.harness != harness) ||
      (!s.external.empty() && !a.external_session_id.empty() &&
       s.external != a.external_session_id))
    replace(s);
  if (!harness.empty())
    s.harness = std::move(harness);
  if (!a.external_session_id.empty())
    s.external = a.external_session_id;
  s.ready = ready;
  s.question_pending = question_pending(a);
  s.state = a.state;
  if (a.state == AgentState::Working && !s.active)
    begin(s);
  // Unknown and permission prompts are interruptions, never evidence of
  // completion. Idle ends an observed round without inventing an outcome.
  if (a.state == AgentState::Idle || a.state == AgentState::Exited)
    s.active = false;
  // Publish a single coherent transition when the hook supplies its round
  // and outcome. A delayed end for a different round cannot complete this one.
  if (!round_id.empty() && round_id.size() <= 128 && a.harness == s.harness &&
      a.external_session_id == s.external) {
    if (s.reported_round != round_id) {
      if (!s.reported_round.empty() && a.state == AgentState::Working)
        begin(s);
      if (s.round.empty()) {
        begin(s);
        s.active = a.state != AgentState::Idle && a.state != AgentState::Exited;
      }
      if (s.reported_round.empty())
        s.reported_round = round_id;
    }
    if (s.reported_round == round_id && !s.active && s.outcome.empty() &&
        (outcome == "completed" || outcome == "failed" ||
         outcome == "cancelled"))
      s.outcome = outcome;
  }
  if (s != before)
    publish("updated", s);
}

void AgentDirectory::owned(uint64_t id, const std::string &subject,
                           const std::string &harness) {
  auto &s = ensure(id);
  if (!s.harness.empty() && s.harness != harness)
    return;
  s.owner = subject;
  s.harness = harness;
  publish("updated", s);
}

const AgentSession *AgentDirectory::find(uint64_t id) const {
  auto it = sessions.find(id);
  return it == sessions.end() ? nullptr : &it->second;
}

bool AgentDirectory::target(uint64_t space, uint64_t tab) const {
  auto it = tabs.find(tab);
  return spaces.contains(space) && it != tabs.end() &&
         it->second.space == space;
}

Json AgentDirectory::snapshot(const AgentActor &actor) const {
  Json res = {{"epoch", to_string(epoch)}, {"cursor", to_string(cursor)},
              {"sessions", Json::array()}, {"tabs", Json::array()},
              {"spaces", Json::array()},   {"active_space_id", nullptr}};
  bool restricted = !actor.grants.allowed_session_ids.empty();
  std::set<uint64_t> visible_tabs, visible_spaces, visible_sessions;
  for (const auto &[id, s] : sessions) {
    if (!s.visible(actor))
      continue;
    res["sessions"].push_back(metadata(s, actor));
    visible_sessions.insert(id);
    visible_tabs.insert(s.location.tab);
    visible_spaces.insert(s.location.space);
  }
  for (const auto &[id, t] : tabs) {
    if (!allows_space(actor.grants, t.space) ||
        (restricted && !visible_tabs.contains(id)))
      continue;
    visible_tabs.insert(id);
    res["tabs"].push_back(
        {{"space_id", to_string(t.space)},
         {"tab_id", to_string(id)},
         {"title", t.title},
         {"active_session_id",
          id_or_null(visible_sessions.contains(t.active_session)
                         ? t.active_session
                         : 0)}});
  }
  for (const auto &[id, sp] : spaces) {
    if (!allows_space(actor.grants, id) ||
        (restricted && !visible_spaces.contains(id)))
      continue;
    res["spaces"].push_back(
        {{"space_id", to_string(id)},
         {"name", sp.name},
         {"active_tab_id",
          id_or_null(visible_tabs.contains(sp.active_tab) ? sp.active_tab
                                                          : 0)}});
    if (id == active_space)
      res["active_space_id"] = to_string(id);
  }
  return res;
}

Json AgentDirectory::watch(const AgentActor &actor, uint64_t expected_epoch,
                           uint64_t after) const {
  bool reset = expected_epoch != epoch || after > cursor ||
               (!history.empty() && after < history.front().cursor - 1);
  Json out = {{"epoch", to_string(epoch)},
              {"cursor", to_string(cursor)},
              {"reset", reset},
              {"events", Json::array()},
              {"more", false}};
  if (reset)
    return out;
  for (const auto &e : history) {
    if (e.cursor <= after || (e.session.id && !e.session.visible(actor)))
      continue;
    Json item = {{"kind", e.kind}, {"cursor", to_string(e.cursor)}};
    if (e.session.id)
      item["session"] = metadata(e.session, actor);
    out["events"].push_back(std::move(item));
    if (out["events"].size() >= 128) {
      out["cursor"] = to_string(e.cursor);
      out["more"] = e.cursor < cursor;
      break;
    }
  }
  return out;
}
} // namespace side2
