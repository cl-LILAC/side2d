#include "daemon/audit.hpp"
#include "daemon/auth.hpp"
#include "daemon/ops.hpp"
#include <cassert>
#include <cctype>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <nlohmann/json.hpp>
#include <sstream>
#include <string>
#include <sys/stat.h>
#include <unistd.h>
#include <vector>

namespace {
namespace fs = std::filesystem;
using Json = nlohmann::json;
using namespace side2;

int g_failures = 0;

void check(bool cond, const std::string &msg, int line) {
  if (!cond) {
    std::cerr << "FAIL [line " << line << "]: " << msg << "\n";
    ++g_failures;
  }
}

#define CHECK(cond, msg) check((cond), (msg), __LINE__)

struct TempDir {
  fs::path path;
  TempDir() {
    std::string tmpl = "/tmp/side2_auth_audit_test_XXXXXX";
    std::vector<char> buf(tmpl.begin(), tmpl.end());
    buf.push_back('\0');
    char *created = ::mkdtemp(buf.data());
    assert(created != nullptr);
    path = fs::canonical(created);
  }
  ~TempDir() {
    std::error_code ec;
    fs::remove_all(path, ec);
  }
};

std::string read_all(const fs::path &p) {
  std::ifstream in(p, std::ios::binary);
  assert(in.good());
  std::ostringstream ss;
  ss << in.rdbuf();
  return ss.str();
}

mode_t file_mode(const fs::path &p) {
  struct stat st {};
  int rc = ::lstat(p.c_str(), &st);
  assert(rc == 0);
  return st.st_mode & 0777;
}

bool is_lower_hex(std::string_view sv) {
  for (char c : sv) {
    if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f')))
      return false;
  }
  return !sv.empty();
}

template <class Fn> bool throws_permission_denied(Fn &&fn,
                                                  std::string *out_msg = nullptr) {
  try {
    fn();
    return false;
  } catch (const PermissionDenied &e) {
    if (out_msg)
      *out_msg = e.what();
    return true;
  }
}

// ---------------------------------------------------------------------------
// 1. Scopes, wildcards, granular admin ops, and v1_only gating
// ---------------------------------------------------------------------------
void test_ops_scopes_and_v2_methods() {
  // V1LegacyAllowlist inclusions & explicit exclusions
  constexpr uint64_t v1 = Scope::V1LegacyAllowlist;
  CHECK((v1 & Scope::WorkspaceRead) != 0, "v1 includes WorkspaceRead");
  CHECK((v1 & Scope::WorkspaceWrite) != 0, "v1 includes WorkspaceWrite");
  CHECK((v1 & Scope::TermMeta) != 0, "v1 includes TermMeta");
  CHECK((v1 & Scope::TermRead) != 0, "v1 includes TermRead");
  CHECK((v1 & Scope::TermWrite) != 0, "v1 includes TermWrite");
  CHECK((v1 & Scope::TermSignal) != 0, "v1 includes TermSignal");
  CHECK((v1 & Scope::TermLifecycle) != 0, "v1 includes TermLifecycle");
  CHECK((v1 & Scope::TranscriptRead) != 0, "v1 includes TranscriptRead");
  CHECK((v1 & Scope::PromptRead) != 0, "v1 includes PromptRead");
  CHECK((v1 & Scope::PromptAnswer) != 0, "v1 includes PromptAnswer");
  CHECK((v1 & Scope::FleetRead) != 0, "v1 includes FleetRead");
  CHECK((v1 & Scope::FleetRoute) != 0, "v1 includes FleetRoute");

  CHECK((v1 & Scope::Admin) == 0, "v1 excludes Admin");
  CHECK((v1 & Scope::AdminTokens) == 0, "v1 excludes AdminTokens");
  CHECK((v1 & Scope::AdminMesh) == 0, "v1 excludes AdminMesh");
  CHECK((v1 & Scope::AdminUpdate) == 0, "v1 excludes AdminUpdate");
  CHECK((v1 & Scope::ConfigRead) == 0, "v1 excludes ConfigRead");
  CHECK((v1 & Scope::ConfigWrite) == 0, "v1 excludes ConfigWrite");
  CHECK((v1 & Scope::BufferRead) == 0, "v1 excludes BufferRead");
  CHECK((v1 & Scope::BufferPropose) == 0, "v1 excludes BufferPropose");
  CHECK((v1 & Scope::BufferWrite) == 0, "v1 excludes BufferWrite");

  // Scope::Admin implies AdminTokens, AdminMesh, AdminUpdate
  uint64_t eff_admin = effective_scopes(Scope::Admin);
  CHECK((eff_admin & Scope::AdminTokens) != 0, "Admin implies AdminTokens");
  CHECK((eff_admin & Scope::AdminMesh) != 0, "Admin implies AdminMesh");
  CHECK((eff_admin & Scope::AdminUpdate) != 0, "Admin implies AdminUpdate");

  // parse_scopes granular & wildcard forms
  CHECK(parse_scopes("admin:tokens") == Scope::AdminTokens, "parse admin:tokens");
  CHECK(parse_scopes("admin:mesh") == Scope::AdminMesh, "parse admin:mesh");
  CHECK(parse_scopes("admin:update") == Scope::AdminUpdate, "parse admin:update");
  CHECK(parse_scopes("admin:*") ==
            (Scope::Admin | Scope::AdminTokens | Scope::AdminMesh |
             Scope::AdminUpdate),
        "parse admin:*");
  CHECK(parse_scopes("workspace:*") ==
            (Scope::WorkspaceRead | Scope::WorkspaceWrite),
        "parse workspace:*");
  CHECK(parse_scopes("term:*") ==
            (Scope::TermMeta | Scope::TermRead | Scope::TermWrite |
             Scope::TermSignal | Scope::TermLifecycle),
        "parse term:*");
  CHECK(parse_scopes("buffer:*") ==
            (Scope::BufferRead | Scope::BufferPropose | Scope::BufferWrite),
        "parse buffer:*");
  CHECK(parse_scopes("prompt:*") == (Scope::PromptRead | Scope::PromptAnswer),
        "parse prompt:*");
  CHECK(parse_scopes("fleet:*") == (Scope::FleetRead | Scope::FleetRoute),
        "parse fleet:*");
  CHECK(parse_scopes("config:*") == (Scope::ConfigRead | Scope::ConfigWrite),
        "parse config:*");
  CHECK(parse_scopes("*") == Scope::All, "parse *");
  CHECK(parse_scopes("bogus:scope") == Scope::None, "unknown scope fail-closed");

  // ws_v2 admin method classifications
  CallerContext tok_admin;
  tok_admin.scopes = Scope::AdminTokens;
  CHECK(authorize_ws_v2_method(tok_admin, "token.issue").name == "token.issue",
        "AdminTokens allows token.issue");
  CHECK(authorize_ws_v2_method(tok_admin, "token.list").name == "token.list",
        "AdminTokens allows token.list");
  CHECK(authorize_ws_v2_method(tok_admin, "token.revoke").name == "token.revoke",
        "AdminTokens allows token.revoke");
  CHECK(throws_permission_denied(
            [&] { (void)authorize_ws_v2_method(tok_admin, "mesh.invite"); }),
        "AdminTokens denied mesh.invite");

  CallerContext mesh_admin;
  mesh_admin.scopes = Scope::AdminMesh;
  CHECK(authorize_ws_v2_method(mesh_admin, "mesh.invite").name == "mesh.invite",
        "AdminMesh allows mesh.invite");
  CHECK(authorize_ws_v2_method(mesh_admin, "mesh.join").name == "mesh.join",
        "AdminMesh allows mesh.join");
  CHECK(authorize_ws_v2_method(mesh_admin, "mesh.list").name == "mesh.list",
        "AdminMesh allows mesh.list");
  CHECK(authorize_ws_v2_method(mesh_admin, "mesh.revoke").name == "mesh.revoke",
        "AdminMesh allows mesh.revoke");
  CHECK(throws_permission_denied(
            [&] { (void)authorize_ws_v2_method(mesh_admin, "token.issue"); }),
        "AdminMesh denied token.issue");

  // Full Admin implies both
  CallerContext full_admin;
  full_admin.scopes = Scope::Admin;
  CHECK(authorize_ws_v2_method(full_admin, "token.issue").name == "token.issue",
        "Admin allows token.issue");
  CHECK(authorize_ws_v2_method(full_admin, "mesh.revoke").name == "mesh.revoke",
        "Admin allows mesh.revoke");

  // v1_only always denied on side2.v2, even for ping or with wide scopes
  CallerContext v1_ctx;
  v1_ctx.scopes = Scope::All;
  v1_ctx.v1_only = true;
  std::string err;
  CHECK(throws_permission_denied(
            [&] { (void)authorize_ws_v2_method(v1_ctx, "ping"); }, &err),
        "v1_only rejected on ws_v2 ping");
  CHECK(err.find("legacy v1 token is not permitted on side2.v2") !=
            std::string::npos,
        "v1_only error message matches");
}

// ---------------------------------------------------------------------------
// 2. Resource constraints (host, space, session) with AND + fail-closed
// ---------------------------------------------------------------------------
void test_resource_constraints() {
  // Unconstrained allows everything
  CallerContext open_ctx;
  CHECK(allows_host(open_ctx, "host-a"), "unconstrained allows host");
  CHECK(allows_space(open_ctx, 42), "unconstrained allows space");
  CHECK(allows_session(open_ctx, 7, std::nullopt),
        "unconstrained allows session with unknown space");
  enforce_resource(open_ctx, "host-a", 42, 7);

  // Space-constrained token: fail-closed when session owning space is unknown
  CallerContext space_ctx;
  space_ctx.allowed_space_ids = {10, 20};
  CHECK(allows_space(space_ctx, 10), "space 10 allowed");
  CHECK(!allows_space(space_ctx, 30), "space 30 denied");
  CHECK(!allows_session(space_ctx, 99, std::nullopt),
        "session with unknown owning space denied fail-closed");
  CHECK(!allows_session(space_ctx, 99, 30),
        "session in foreign space 30 denied");
  CHECK(allows_session(space_ctx, 99, 10), "session in allowed space 10 ok");
  CHECK(throws_permission_denied(
            [&] { enforce_resource(space_ctx, "local", std::nullopt, 99); }),
        "enforce_resource fails closed on unknown owning space");
  CHECK(throws_permission_denied(
            [&] { enforce_resource(space_ctx, "local", 30, 99); }),
        "enforce_resource denies foreign space");
  enforce_resource(space_ctx, "local", 10, 99);

  // AND across host + space + session
  CallerContext multi_ctx;
  multi_ctx.allowed_hosts = {"chungus2", "steam-machine1"};
  multi_ctx.allowed_space_ids = {100};
  multi_ctx.allowed_session_ids = {500, 501};

  enforce_resource(multi_ctx, "chungus2", 100, 500);
  enforce_resource(multi_ctx, "steam-machine1", 100, 501);

  CHECK(throws_permission_denied(
            [&] { enforce_resource(multi_ctx, "pop-os", 100, 500); }),
        "wrong host denied even if space+session match");
  CHECK(throws_permission_denied(
            [&] { enforce_resource(multi_ctx, "", 100, 500); }),
        "empty host denied when allowed_hosts is non-empty");
  CHECK(throws_permission_denied(
            [&] { enforce_resource(multi_ctx, "chungus2", 200, 500); }),
        "wrong space denied even if host+session match");
  CHECK(throws_permission_denied(
            [&] { enforce_resource(multi_ctx, "chungus2", std::nullopt, 500); }),
        "unknown space denied even if host+session match");
  CHECK(throws_permission_denied(
            [&] { enforce_resource(multi_ctx, "chungus2", 100, 999); }),
        "wrong session denied even if host+space match");
}

// ---------------------------------------------------------------------------
// 3. AuthStore issuance, hash-only persistence, reload, expiry, revocation
// ---------------------------------------------------------------------------
void test_auth_store_lifecycle() {
  CHECK(ct_equal("abcdef", "abcdef"), "ct_equal equal");
  CHECK(!ct_equal("abcdef", "abcdeg"), "ct_equal diff last");
  CHECK(!ct_equal("abcdef", "abcde"), "ct_equal diff len");
  CHECK(ct_equal("", ""), "ct_equal empty");

  TempDir tmp;
  const uint64_t t0 = 1'700'000'000'000ULL;

  std::string secret1;
  std::string id1;
  std::string secret_exp;
  std::string id_exp;

  {
    AuthStore store(tmp.path.string());

    TokenIssueRequest req1;
    req1.label = "agent-reader";
    req1.scopes = Scope::WorkspaceRead | Scope::TermRead;
    req1.allowed_hosts = {"steam-machine1"};
    req1.allowed_space_ids = {7};
    req1.allowed_session_ids = {42};
    auto res1 = store.issue_token(req1, t0);
    secret1 = res1.secret;
    id1 = res1.record.token_id;

    // Token format: s2t_<12-hex-token-id>_<64-hex-random>
    CHECK(secret1.starts_with("s2t_"), "token starts with s2t_");
    CHECK(id1.size() == 12 && is_lower_hex(id1), "token_id is 12 lowercase hex");
    CHECK(secret1.size() == 4 + 12 + 1 + 64, "token length is 81");
    CHECK(secret1.substr(4, 12) == id1, "embedded token_id matches");
    CHECK(secret1[16] == '_', "separator underscore at index 16");
    std::string rand_part = secret1.substr(17);
    CHECK(rand_part.size() == 64 && is_lower_hex(rand_part),
          "random suffix is 64 lowercase hex");

    // File permissions & hash-only persistence
    fs::path tok_file = tmp.path / "tokens.json";
    CHECK(fs::exists(tok_file), "tokens.json created");
    CHECK(file_mode(tok_file) == 0600, "tokens.json mode is 0600");
    std::string raw_json = read_all(tok_file);
    CHECK(raw_json.find(secret1) == std::string::npos,
          "plaintext secret MUST NOT appear in tokens.json");
    CHECK(raw_json.find(rand_part) == std::string::npos,
          "random secret suffix MUST NOT appear in tokens.json");
    CHECK(raw_json.find("sha256_hash") != std::string::npos,
          "sha256_hash stored in tokens.json");

    // Expiring token (TTL = 5000ms)
    TokenIssueRequest req_exp;
    req_exp.label = "short-lived";
    req_exp.scopes = Scope::TermMeta;
    req_exp.ttl_ms = 5000;
    auto res_exp = store.issue_token(req_exp, t0);
    secret_exp = res_exp.secret;
    id_exp = res_exp.record.token_id;
    CHECK(res_exp.record.expires_at_ms == t0 + 5000, "ttl_ms sets expires_at_ms");

    auto listed = store.list_tokens();
    CHECK(listed.size() == 2, "list_tokens returns 2 records");
  }

  // Reload across new AuthStore instance
  {
    AuthStore reloaded(tmp.path.string());
    CHECK(reloaded.is_token_active(id1, t0 + 100), "id1 active after reload");

    auto ctx = reloaded.verify_token(secret1, t0 + 100, true);
    CHECK(ctx.has_value(), "secret1 verifies after reload");
    if (ctx) {
      CHECK(ctx->principal == "token:agent-reader", "principal populated");
      CHECK(ctx->auth_kind == "bearer-token", "auth_kind bearer-token");
      CHECK(ctx->token_id == id1, "token_id populated");
      CHECK(ctx->scopes == (Scope::WorkspaceRead | Scope::TermRead),
            "scopes populated");
      CHECK(!ctx->v1_only, "v1_only false");
      CHECK(ctx->allowed_hosts == std::vector<std::string>{"steam-machine1"},
            "allowed_hosts restored");
      CHECK(ctx->allowed_space_ids == std::vector<uint64_t>{7},
            "allowed_space_ids restored");
      CHECK(ctx->allowed_session_ids == std::vector<uint64_t>{42},
            "allowed_session_ids restored");
    }

    // Wrong secret rejected
    std::string bad = secret1;
    bad.back() = (bad.back() == '0') ? '1' : '0';
    CHECK(!reloaded.verify_token(bad, t0 + 100, true).has_value(),
          "corrupted secret rejected");

    // Expiry enforcement
    CHECK(reloaded.is_token_active(id_exp, t0 + 4999),
          "expiring token active before deadline");
    CHECK(reloaded.verify_token(secret_exp, t0 + 4999, true).has_value(),
          "expiring token verifies before deadline");
    CHECK(!reloaded.is_token_active(id_exp, t0 + 5000),
          "expiring token inactive at exact deadline");
    CHECK(!reloaded.verify_token(secret_exp, t0 + 5000, true).has_value(),
          "expiring token rejected at deadline");
    CHECK(!reloaded.verify_token(secret_exp, t0 + 9000, true).has_value(),
          "expiring token rejected after deadline");

    // Revocation
    CHECK(reloaded.revoke_token(id1, t0 + 200), "revoke_token returns true");
    CHECK(!reloaded.revoke_token(id1, t0 + 201),
          "double revoke_token returns false");
    CHECK(!reloaded.revoke_token("nonexistent", t0 + 202),
          "revoke unknown returns false");
    CHECK(!reloaded.is_token_active(id1, t0 + 200),
          "revoked token inactive immediately");
    CHECK(!reloaded.verify_token(secret1, t0 + 200, true).has_value(),
          "revoked token rejected immediately");
  }

  // Reload again: revocation & last_used_at_ms persisted
  {
    AuthStore reloaded2(tmp.path.string());
    CHECK(!reloaded2.is_token_active(id1, t0 + 300),
          "revocation survives reload");
    CHECK(!reloaded2.verify_token(secret1, t0 + 300, true).has_value(),
          "revoked secret still rejected after reload");
    auto rec = reloaded2.get_token(id1);
    CHECK(rec.has_value() && rec->revoked_at_ms == t0 + 200,
          "revoked_at_ms persisted");
    CHECK(rec.has_value() && rec->last_used_at_ms == t0 + 100,
          "last_used_at_ms persisted");
  }
}

// ---------------------------------------------------------------------------
// 4. Legacy phone_token one-time import & permanent revocation
// ---------------------------------------------------------------------------
void test_legacy_phone_token_migration() {
  TempDir tmp;
  const uint64_t t0 = 1'700'000'500'000ULL;
  fs::path phone_file = tmp.path / "phone_token";
  const std::string legacy_secret =
      "0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef";

  {
    AuthStore store(tmp.path.string());
    // Missing file -> returns false, marker stays false
    CHECK(!store.import_legacy_phone_token(phone_file.string(), t0),
          "missing phone_token returns false");
    CHECK(!store.legacy_phone_imported(), "marker still false when missing");

    // Write legacy phone_token with whitespace padding
    {
      std::ofstream out(phone_file, std::ios::binary);
      out << "  " << legacy_secret << " \n";
    }
    ::chmod(phone_file.c_str(), 0600);

    CHECK(store.import_legacy_phone_token(phone_file.string(), t0 + 10),
          "first import succeeds");
    CHECK(store.legacy_phone_imported(), "marker set true after import");
    CHECK(!store.import_legacy_phone_token(phone_file.string(), t0 + 20),
          "second import is a no-op");

    // Plaintext legacy secret must never appear in tokens.json
    std::string raw_json = read_all(tmp.path / "tokens.json");
    CHECK(raw_json.find(legacy_secret) == std::string::npos,
          "legacy secret not stored plaintext in tokens.json");

    // Rejected for v2/mesh (default for_v2_or_mesh=true)
    CHECK(!store.verify_token(legacy_secret, t0 + 30, true).has_value(),
          "legacy token rejected for v2/mesh");

    // Accepted for v1 (for_v2_or_mesh=false)
    auto v1_ctx = store.verify_token(legacy_secret, t0 + 30, false);
    CHECK(v1_ctx.has_value(), "legacy token accepted for v1");
    if (v1_ctx) {
      CHECK(v1_ctx->token_id == "legacy-phone", "token_id is legacy-phone");
      CHECK(v1_ctx->principal == "token:legacy-phone-token",
            "principal is token:legacy-phone-token");
      CHECK(v1_ctx->auth_kind == "legacy-v1-token",
            "auth_kind is legacy-v1-token");
      CHECK(v1_ctx->v1_only, "v1_only is true");
      CHECK(v1_ctx->scopes == Scope::V1LegacyAllowlist,
            "scopes == V1LegacyAllowlist");

      // Allowed v1 operations
      CHECK(has_scopes(*v1_ctx, Scope::WorkspaceRead), "v1 has workspace:read");
      CHECK(has_scopes(*v1_ctx, Scope::TermWrite), "v1 has term:write");
      CHECK(has_scopes(*v1_ctx, Scope::TranscriptRead), "v1 has transcript:read");
      CHECK(has_scopes(*v1_ctx, Scope::FleetRoute), "v1 has fleet:route");

      // Denied admin / config / buffer operations
      CHECK(!has_scopes(*v1_ctx, Scope::Admin), "v1 denied Admin");
      CHECK(!has_scopes(*v1_ctx, Scope::AdminTokens), "v1 denied AdminTokens");
      CHECK(!has_scopes(*v1_ctx, Scope::ConfigWrite), "v1 denied ConfigWrite");
      CHECK(!has_scopes(*v1_ctx, Scope::ConfigRead), "v1 denied ConfigRead");
      CHECK(!has_scopes(*v1_ctx, Scope::BufferRead), "v1 denied BufferRead");
      CHECK(!has_scopes(*v1_ctx, Scope::BufferWrite), "v1 denied BufferWrite");

      CHECK(throws_permission_denied([&] {
              (void)authorize_message(*v1_ctx, DaemonReload{});
            }),
            "v1 denied DaemonReload");
      CHECK(throws_permission_denied([&] {
              (void)authorize_message(*v1_ctx, ConfigFilePut{});
            }),
            "v1 denied ConfigFilePut");
      CHECK(throws_permission_denied([&] {
              (void)authorize_ws_v2_method(*v1_ctx, "workspace.get");
            }),
            "v1 denied ws_v2 workspace.get");
    }

    // Revoke legacy-phone
    CHECK(store.revoke_token("legacy-phone", t0 + 100),
          "revoke legacy-phone succeeds");
  }

  // Reload new AuthStore & re-call import_legacy_phone_token: MUST stay revoked!
  {
    AuthStore reloaded(tmp.path.string());
    CHECK(reloaded.legacy_phone_imported(),
          "legacy_phone_imported persisted across reload");
    CHECK(!reloaded.import_legacy_phone_token(phone_file.string(), t0 + 200),
          "re-import after revocation returns false");
    CHECK(!reloaded.is_token_active("legacy-phone", t0 + 200),
          "legacy-phone remains inactive after restart + re-import");
    CHECK(!reloaded.verify_token(legacy_secret, t0 + 200, false).has_value(),
          "legacy secret remains rejected on v1 after restart + re-import");
  }
}

// ---------------------------------------------------------------------------
// 5. AuditLog: JSONL schema, secret redaction, truncation, 0600, rotation
// ---------------------------------------------------------------------------
void test_audit_log() {
  TempDir tmp;
  const uint64_t t0 = 1'700'001'000'000ULL;

  // Test redaction + truncation + schema + mode 0600
  {
    AuditLog log(tmp.path.string());
    const std::string bearer_secret = "supersecretbearertoken9876543210";
    const std::string bare_s2t =
        "s2t_0123456789ab_fedcba9876543210fedcba9876543210fedcba9876543210fedcba9876543210";

    AuditEntry e1;
    e1.ts_ms = t0;
    e1.principal = "token:ci-bot";
    e1.token_id = "0123456789ab";
    e1.host = "steam-machine1";
    e1.op = "terminal.input";
    e1.scope = "term:write";
    e1.target = "Bearer " + bearer_secret + " phone_token=my-legacy-secret";
    e1.decision = "deny";
    e1.outcome = "permission_denied token=" + bare_s2t + " bare=" + bare_s2t;
    CHECK(log.record(e1), "audit record e1 succeeds");

    // Long string with multi-byte UTF-8 near 160-byte cut
    std::string long_str(150, 'x');
    long_str += "éééééééééééééééé"; // 2-byte UTF-8 chars pushing past 160
    AuditEntry e2;
    e2.ts_ms = t0 + 1;
    e2.principal = "uid:1000";
    e2.token_id = "";
    e2.host = "local";
    e2.op = "token.issue";
    e2.scope = "admin:tokens";
    e2.target = long_str;
    e2.decision = "allow";
    e2.outcome = "ok " + long_str;
    CHECK(log.record(e2), "audit record e2 succeeds");

    fs::path audit_file = tmp.path / "audit.jsonl";
    CHECK(fs::exists(audit_file), "audit.jsonl created");
    CHECK(file_mode(audit_file) == 0600, "audit.jsonl mode is 0600");

    std::string raw = read_all(audit_file);
    CHECK(raw.find(bearer_secret) == std::string::npos,
          "bearer secret redacted from audit.jsonl");
    CHECK(raw.find("my-legacy-secret") == std::string::npos,
          "phone_token value redacted from audit.jsonl");
    CHECK(raw.find("fedcba9876543210") == std::string::npos,
          "bare s2t token redacted from audit.jsonl");

    std::istringstream lines(raw);
    std::string line;
    std::vector<Json> parsed;
    while (std::getline(lines, line)) {
      if (line.empty())
        continue;
      parsed.push_back(Json::parse(line));
    }
    CHECK(parsed.size() == 2, "2 JSONL lines recorded");
    if (parsed.size() == 2) {
      const auto &j1 = parsed[0];
      CHECK(j1.at("ts_ms").get<uint64_t>() == t0, "e1 ts_ms");
      CHECK(j1.at("principal").get<std::string>() == "token:ci-bot",
            "e1 principal");
      CHECK(j1.at("token_id").get<std::string>() == "0123456789ab",
            "e1 token_id");
      CHECK(j1.at("host").get<std::string>() == "steam-machine1", "e1 host");
      CHECK(j1.at("op").get<std::string>() == "terminal.input", "e1 op");
      CHECK(j1.at("scope").get<std::string>() == "term:write", "e1 scope");
      CHECK(j1.at("decision").get<std::string>() == "deny", "e1 decision");
      CHECK(j1.at("target").get<std::string>().find("[REDACTED]") !=
                std::string::npos,
            "e1 target contains [REDACTED]");
      CHECK(j1.at("outcome").get<std::string>().find("[REDACTED]") !=
                std::string::npos,
            "e1 outcome contains [REDACTED]");

      const auto &j2 = parsed[1];
      std::string t2 = j2.at("target").get<std::string>();
      std::string o2 = j2.at("outcome").get<std::string>();
      CHECK(t2.size() <= AuditLog::kMaxFieldLength, "e2 target truncated <= 160");
      CHECK(t2.ends_with("..."), "e2 target ends with ...");
      CHECK(o2.size() <= AuditLog::kMaxFieldLength,
            "e2 outcome truncated <= 160");
      CHECK(o2.ends_with("..."), "e2 outcome ends with ...");
    }
  }

  // Test rotation to audit.jsonl.1 with small max_bytes
  {
    TempDir rot_tmp;
    AuditLog log(rot_tmp.path.string(), 400);
    for (int i = 0; i < 6; ++i) {
      AuditEntry e;
      e.ts_ms = t0 + static_cast<uint64_t>(i);
      e.principal = "token:rotator";
      e.token_id = "abcdef012345";
      e.host = "local";
      e.op = "terminal.list";
      e.scope = "term:meta";
      e.target = "entry-" + std::to_string(i);
      e.decision = "allow";
      e.outcome = "ok";
      CHECK(log.record(e), "rotation record succeeds");
    }

    fs::path cur = rot_tmp.path / "audit.jsonl";
    fs::path rot = rot_tmp.path / "audit.jsonl.1";
    CHECK(fs::exists(cur), "audit.jsonl exists after rotation");
    CHECK(fs::exists(rot), "audit.jsonl.1 created by rotation");
    CHECK(file_mode(cur) == 0600, "rotated active audit.jsonl is 0600");
    CHECK(file_mode(rot) == 0600, "audit.jsonl.1 is 0600");

    auto parse_lines = [](const fs::path &p) {
      std::istringstream iss(read_all(p));
      std::string l;
      std::vector<Json> out;
      while (std::getline(iss, l)) {
        if (!l.empty())
          out.push_back(Json::parse(l));
      }
      return out;
    };
    auto cur_entries = parse_lines(cur);
    auto rot_entries = parse_lines(rot);
    CHECK(!cur_entries.empty(), "current audit.jsonl has valid JSONL entries");
    CHECK(!rot_entries.empty(), "audit.jsonl.1 has valid JSONL entries");
    CHECK(cur_entries.back().at("target").get<std::string>() == "entry-5",
          "newest entry is in audit.jsonl");
  }
}

} // namespace

int main() {
  test_ops_scopes_and_v2_methods();
  test_resource_constraints();
  test_auth_store_lifecycle();
  test_legacy_phone_token_migration();
  test_audit_log();

  if (g_failures > 0) {
    std::cerr << "auth_audit_tests: " << g_failures << " failure(s)\n";
    return 1;
  }
  std::cout << "auth_audit_tests: all checks passed\n";
  return 0;
}
