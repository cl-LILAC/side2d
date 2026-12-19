#include "daemon/agent_api.hpp"
#include "daemon/agent_text.hpp"
#include "daemon/config_store.hpp"
#include "daemon/log.hpp"
#include <charconv>

namespace side2 {
namespace {
using Json = nlohmann::json;
using std::string;
using std::to_string;

void check(bool ok) {
  if (!ok)
    throw Problem(ErrorCode::Invalid, "invalid agent request");
}

string field(const Json &req, const char *key, size_t max = 128) {
  const auto &s = req.at(key).get_ref<const string &>();
  check(!s.empty() && s.size() <= max);
  for (unsigned char c : s)
    check((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
          (c >= '0' && c <= '9') || c == '-' || c == '.' || c == '_' ||
          c == ':');
  return s;
}

uint64_t number(const Json &req, const char *name, bool zero = false) {
  const auto &v = req.at(name);
  uint64_t id = 0;
  if (v.is_number_unsigned())
    id = v.get<uint64_t>();
  else {
    const auto &s = v.get_ref<const string &>();
    auto [end, ec] = std::from_chars(s.data(), s.data() + s.size(), id);
    check(ec == std::errc{} && end == s.data() + s.size() &&
          s == to_string(id));
  }
  check(id || zero);
  return id;
}

// Rebuild the exact wire allowlist, normalizing numbers and excluding the
// transport correlation ID from the confirmation fingerprint.
Json parse(const Json &in, const string &local) {
  string op = field(in, "type", 32);
  check(is_agent_method(op));
  Json out = {{"type", op},
              {"host", in.contains("host") ? field(in, "host") : local}};
  if (op == "agent.watch") {
    out["epoch"] = to_string(number(in, "epoch"));
    out["after"] = to_string(number(in, "after", true));
  } else if (op != "agent.snapshot") {
    out["request_id"] = field(in, "request_id");
    if (op != "agent.request.get") {
      out["epoch"] = to_string(number(in, "epoch"));
      if (op == "agent.launch") {
        out["space_id"] = to_string(number(in, "space_id"));
        out["tab_id"] = to_string(number(in, "tab_id"));
        out["profile_id"] = field(in, "profile_id", 64);
      } else {
        out["session_id"] = to_string(number(in, "session_id"));
        out["session_ref"] = field(in, "session_ref");
        const auto &text = in.at("text").get_ref<const string &>();
        check(valid_agent_text(text));
        out["text"] = text;
      }
    }
  }
  for (const auto &[k, v] : in.items())
    check(k == "id" || out.contains(k));
  return out;
}

AgentReply once(AgentReply reply) {
  auto p = std::make_shared<AgentReply>(std::move(reply));
  return [p](AgentResult r) {
    if (*p)
      std::exchange(*p, {})(std::move(r));
  };
}

Json receipt(const Json &req) {
  Json r = {{"request_id", req.at("request_id")},
            {"host", req.at("host")},
            {"method", req.at("type")},
            {"epoch", req.at("epoch")},
            {"status", "uncertain"}};
  for (auto key :
       {"space_id", "tab_id", "profile_id", "session_id", "session_ref"})
    if (req.contains(key))
      r[key] = req.at(key);
  return r;
}

// Only an acknowledgement for this exact reservation can settle it. Store
// a projection, never an arbitrary peer response or a message body.
Json reconcile(const Json &saved, const Json &payload) {
  try {
    for (const auto &[k, v] : saved.items())
      if (k != "status" && (!payload.contains(k) || payload.at(k) != v))
        return saved;
    auto result = saved;
    const auto &status = payload.at("status");
    if (status == "launched" && saved.at("method") == "agent.launch") {
      result["session_id"] = to_string(number(payload, "session_id"));
      result["session_ref"] = field(payload, "session_ref");
    } else if (status == "rejected") {
      result["error"] = field(payload, "error", 64);
    } else if (status != "submitted" || saved.at("method") != "agent.message") {
      return saved;
    }
    result["status"] = status;
    return result;
  } catch (const std::exception &) {
    return saved;
  }
}

AgentResult replay(const Json &r, bool lookup) {
  if (!lookup && r.contains("error"))
    return {r.at("error").get<string>()};
  return {{}, r};
}

bool action(const Json &req) {
  return req.at("type") == "agent.launch" || req.at("type") == "agent.message";
}
} // namespace

AgentApi::AgentApi(string local, string issuer, uint64_t daemon_id,
                   uint64_t epoch, const string &state, AgentBackend backend)
    : local(std::move(local)), issuer(std::move(issuer)), daemon_id(daemon_id),
      backend(std::move(backend)), directory(epoch) {
  try {
    profiles = load_agent_profiles(state);
  } catch (const std::exception &) {
    SIDE2_LOG_WARN("agent", "invalid agent-profiles.json, launches disabled");
  }
  try {
    ledger = std::make_unique<AgentLedger>(state);
  } catch (const std::exception &) {
    SIDE2_LOG_WARN("agent",
                   "request ledger unavailable, agent actions disabled");
  }
}

void AgentApi::call(const CallerContext &caller, const Json &request,
                    AgentReply reply) {
  auto send = once(std::move(reply));
  try {
    check(request.contains("id") && (request.at("id").is_string() ||
                                     request.at("id").is_number_unsigned()));
    auto req = parse(request, local);
    auto host = req.at("host").get<string>();
    bool remote = host != local;
    authorize_ws_v2_method(caller, req.at("type").get<string>(), remote);
    if (!allows_host(caller, host) || issuer.empty())
      return send({"permission_denied"});
    // Labels can be shared and edited. The authenticated credential ID cannot.
    string identity = caller.token_id;
    if (caller.auth_kind == "uds_peercred" && identity.empty())
      identity = caller.principal;
    if (identity.empty())
      return send({"permission_denied"});
    AgentActor actor{
        caller,
        sha256_hex(Json::array({issuer, caller.auth_kind, identity}).dump())};
    dispatch(actor, req, remote, send);
  } catch (const PermissionDenied &) {
    send({"permission_denied"});
  } catch (const std::exception &) {
    send({"invalid"});
  }
}

void AgentApi::accept(const AgentRpc &rpc, std::function<void(Message)> reply) {
  auto send = once([reply = std::move(reply)](AgentResult r) {
    reply(AgentRpcResult{r.error, r.payload.dump()});
  });
  try {
    check(rpc.subject.size() == 64 && rpc.request.size() <= 16384 &&
          !(rpc.scopes & ~Scope::AgentScopes));
    auto req = parse(Json::parse(rpc.request), local);
    check(req.at("host") == rpc.host);
    AgentActor actor;
    actor.subject = rpc.subject;
    actor.grants.scopes = rpc.scopes;
    actor.grants.expires_at_ms = rpc.expires_at_ms;
    actor.grants.allowed_space_ids = rpc.spaces;
    actor.grants.allowed_session_ids = rpc.sessions;
    authorize_ws_v2_method(actor.grants, req.at("type").get<string>());
    // Host is the hub's exact routing ID, possibly different from our label.
    // A forwarded request always terminates here.
    dispatch(actor, req, false, send);
  } catch (const PermissionDenied &) {
    send({"permission_denied"});
  } catch (const std::exception &) {
    send({"invalid"});
  }
}

void AgentApi::dispatch(const AgentActor &actor, const Json &req, bool remote,
                        AgentReply reply) {
  const auto &g = actor.grants;
  if (g.expires_at_ms &&
      (!backend.wall_now_ms || backend.wall_now_ms() >= g.expires_at_ms))
    return reply({"permission_denied"});
  bool lookup = req.at("type") == "agent.request.get";
  AgentReply complete = reply;
  if (lookup || action(req)) {
    if (!ledger)
      return reply({"ledger_unavailable"});
    const auto key =
        AgentLedger::key(actor, req.at("request_id").get<string>());
    const auto fingerprint = sha256_hex(req.dump());
    try {
      auto old = ledger->lookup(key);
      if (old) {
        const auto &r = old->at("receipt");
        if (req.at("host") != r.at("host") ||
            (!lookup && old->at("digest") != fingerprint))
          return reply({"request_conflict"});
        authorize_ws_v2_method(g, r.at("method").get<string>(), remote);
        // A transport failure can leave only the hub's reservation. Reconcile
        // with a read, never by forwarding a second launch or message.
        if (!lookup || !remote || r.at("status") != "uncertain")
          return reply(replay(r, lookup));
        auto digest = old->at("digest").get<string>();
        return forward(
            actor, req, [this, key, digest, reply, saved = r](AgentResult res) {
              auto final =
                  res.error.empty() ? reconcile(saved, res.payload) : saved;
              if (final != saved) {
                try {
                  // Concurrent reads and a late action reply can race. Never
                  // replace an already settled receipt.
                  auto latest = ledger->lookup(key);
                  if (!latest || latest->at("digest") != digest)
                    return reply({{}, saved});
                  if (latest->at("receipt").at("status") != "uncertain")
                    return reply(replay(latest->at("receipt"), true));
                  ledger->finish(key, {{"digest", digest}, {"receipt", final}});
                } catch (const std::exception &) {
                  return reply({{}, saved});
                }
              }
              reply({{}, final});
            });
      }
      if (lookup)
        return reply({"request_unknown"});
      auto initial = receipt(req);
      ledger->reserve(key, {{"digest", fingerprint}, {"receipt", initial}});
      complete = once([this, key, fingerprint, initial,
                       reply](AgentResult result) {
        auto final = initial;
        if (!result.error.empty()) {
          final["status"] = "rejected";
          final["error"] = result.error;
        } else {
          final = reconcile(initial, result.payload);
        }
        try {
          auto latest = ledger->lookup(key);
          if (!latest || latest->at("digest") != fingerprint)
            return reply({{}, initial});
          if (latest->at("receipt").at("status") != "uncertain")
            return reply(replay(latest->at("receipt"), false));
          if (final != initial)
            ledger->finish(key, {{"digest", fingerprint}, {"receipt", final}});
        } catch (const std::exception &) {
          return reply({{}, initial});
        }
        reply(replay(final, false));
      });
    } catch (const PermissionDenied &) {
      return reply({"permission_denied"});
    } catch (const std::exception &) {
      return reply({"ledger_unavailable"});
    }
  }
  try {
    if (remote)
      forward(actor, req, complete);
    else
      target(actor, req, complete);
  } catch (const AgentBackend::UnavailableProfile &) {
    complete({"profile_unavailable"});
  } catch (const std::exception &) {
    // Any exception after dispatch may have followed a side effect.
    if (action(req))
      complete({{}, receipt(req)});
    else
      complete({"unavailable"});
  }
}

void AgentApi::forward(const AgentActor &actor, const Json &req,
                       AgentReply reply) {
  if (!backend.route)
    return reply({"peer_unavailable"});
  const auto &g = actor.grants;
  AgentRpc rpc{actor.subject,
               req.at("host").get<string>(),
               g.scopes & Scope::AgentScopes,
               g.expires_at_ms,
               g.allowed_space_ids,
               g.allowed_session_ids,
               req.dump()};
  backend.route(std::move(rpc), [req, reply](Message msg) {
    if (auto *result = std::get_if<AgentRpcResult>(&msg)) {
      if (!result->error.empty())
        return reply({result->error});
      auto payload = Json::parse(result->payload, nullptr, false);
      if (payload.is_object() && payload.contains("host") &&
          payload.at("host") == req.at("host") &&
          (!action(req) || (payload.contains("request_id") &&
                            payload.at("request_id") == req.at("request_id"))))
        return reply({{}, std::move(payload)});
    }
    if (action(req))
      return reply({{}, receipt(req)});
    reply({"peer_unavailable"});
  });
}

void AgentApi::target(const AgentActor &actor, const Json &req,
                      AgentReply reply) {
  const auto &op = req.at("type");
  const auto &g = actor.grants;
  if (op == "agent.snapshot" || op == "agent.watch") {
    auto out = op == "agent.snapshot"
                   ? directory.snapshot(actor)
                   : directory.watch(actor, number(req, "epoch"),
                                     number(req, "after", true));
    out["host"] = req.at("host");
    out["daemon_id"] = to_string(daemon_id);
    if (op == "agent.snapshot") {
      out["profiles"] = Json::array();
      if (ledger && backend.launch && has_scopes(g, Scope::AgentLaunch) &&
          g.allowed_session_ids.empty()) {
        for (const auto &[id, p] : profiles) {
          Json spaces = Json::array();
          for (const auto &sp : out.at("spaces"))
            if (p.spaces.contains(number(sp, "space_id")))
              spaces.push_back(sp.at("space_id"));
          if (!spaces.empty())
            out["profiles"].push_back({{"profile_id", id},
                                       {"label", p.label},
                                       {"harness", p.harness},
                                       {"space_ids", spaces}});
        }
      }
    }
    return reply({{}, std::move(out)});
  }
  if (number(req, "epoch") != directory.generation())
    return reply({"stale_target"});
  auto r = receipt(req);
  if (op == "agent.launch") {
    auto space = number(req, "space_id");
    auto tab = number(req, "tab_id");
    auto it = profiles.find(req.at("profile_id").get<string>());
    if (!g.allowed_session_ids.empty() || !allows_space(g, space) ||
        it == profiles.end() || !it->second.spaces.contains(space))
      return reply({"permission_denied"});
    if (!directory.target(space, tab))
      return reply({"stale_target"});
    if (!backend.launch)
      return reply({"unavailable"});
    backend.launch(it->second, space, tab,
                   [this, space, tab, subject = actor.subject,
                    harness = it->second.harness, r,
                    reply](uint64_t sid) mutable {
                     auto *s = directory.find(sid);
                     if (sid && s && s->location.space == space &&
                         s->location.tab == tab) {
                       directory.owned(sid, subject, harness);
                       r["session_id"] = to_string(sid);
                       r["session_ref"] = s->ref;
                       if (s->owner == subject && s->alive)
                         r["status"] = "launched";
                     }
                     reply({{}, std::move(r)});
                   });
    return;
  }
  auto sid = number(req, "session_id");
  auto *s = directory.find(sid);
  if (!s || !s->may_message(actor))
    return reply({"permission_denied"});
  if (req.at("session_ref") != s->ref)
    return reply({"stale_target"});
  if (!backend.message || !s->can_message(actor))
    return reply({"not_ready"});
  backend.message(*s, req.at("text").get_ref<const string &>(),
                  [r, reply](AgentBackend::Submission result) mutable {
                    if (result == AgentBackend::Submission::Refused)
                      return reply({"not_ready"});
                    if (result == AgentBackend::Submission::Submitted)
                      r["status"] = "submitted";
                    reply({{}, std::move(r)});
                  });
}
} // namespace side2
