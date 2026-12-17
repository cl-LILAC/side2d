#include "daemon/crypto.hpp"
#include "daemon/mesh_config.hpp"
#include "shared/protocol.hpp"
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <sstream>
#include <string>
#include <sys/stat.h>
#include <unistd.h>
#include <vector>

namespace {
namespace fs = std::filesystem;
using json = nlohmann::json;
using namespace side2;

int g_failures = 0;

void check(bool cond, const std::string &msg, int line) {
  if (!cond) {
    std::cerr << "FAIL [line " << line << "]: " << msg << "\n";
    ++g_failures;
  }
}

#define CHECK(cond, msg) check((cond), (msg), __LINE__)

void require(bool cond, const char *what, int line) {
  if (!cond) {
    std::cerr << "FATAL [line " << line << "]: " << what << "\n";
    std::exit(2);
  }
}

#define REQUIRE(cond, what) require((cond), (what), __LINE__)

struct TempDir {
  fs::path dir;
  TempDir() {
    std::string tmpl = "/tmp/side2_mesh_config_test_XXXXXX";
    std::vector<char> buf(tmpl.begin(), tmpl.end());
    buf.push_back('\0');
    char *created = mkdtemp(buf.data());
    REQUIRE(created != nullptr, "mkdtemp");
    dir = fs::canonical(created);
  }
  ~TempDir() {
    std::error_code ec;
    fs::remove_all(dir, ec);
  }
};

void write_text_file(const fs::path &p, const std::string &content) {
  fs::create_directories(p.parent_path());
  std::ofstream out(p, std::ios::binary | std::ios::trunc);
  REQUIRE(out.good(), "open output file");
  out.write(content.data(), static_cast<std::streamsize>(content.size()));
  REQUIRE(out.good(), "write output file");
}

struct EnvGuard {
  std::string name;
  bool had_prev{false};
  std::string prev;

  EnvGuard(std::string key, const char *val) : name(std::move(key)) {
    const char *old = std::getenv(name.c_str());
    if (old) {
      had_prev = true;
      prev = old;
    }
    if (val)
      setenv(name.c_str(), val, 1);
    else
      unsetenv(name.c_str());
  }
  ~EnvGuard() {
    if (had_prev)
      setenv(name.c_str(), prev.c_str(), 1);
    else
      unsetenv(name.c_str());
  }
};

MeshConfigBundle make_signed_bundle(const HostIdentity &signer,
                                    const std::string &key_id,
                                    const std::string &ns, uint64_t revision,
                                    const std::string &parent_sha256,
                                    const json &data, uint64_t issued_at_ms,
                                    uint64_t expires_at_ms,
                                    const std::string &publisher = "steam1") {
  MeshConfigBundle b;
  b.schema_version = kMeshConfigSchemaVersion;
  b.ns = ns;
  b.revision = revision;
  b.parent_sha256 = parent_sha256;
  b.issued_at_ms = issued_at_ms;
  b.expires_at_ms = expires_at_ms;
  b.publisher = publisher;
  b.data = data;
  sign_config_bundle(b, signer.private_key_pem, key_id);
  return b;
}

// ---------------------------------------------------------------------------
// Test 1: Valid signed bundles, persistence across reload, 0600 perms,
//         multi-key rotation & trusted_release_keys.pub fallback
// ---------------------------------------------------------------------------
void test_valid_apply_and_persistence() {
  EnvGuard env_sync("SIDE2_MESH_CONFIG_SYNC", nullptr);
  TempDir tmp;
  fs::path state_dir = tmp.dir / "state";
  fs::path config_dir = tmp.dir / "config";

  auto key1 = HostIdentity::load_or_create((tmp.dir / "k1").string(), "op1");
  auto key2 = HostIdentity::load_or_create((tmp.dir / "k2").string(), "op2");

  // Tagged PEM format with multiple keys for rotation.
  std::string keys_file = "# Trusted mesh config signing keys\n"
                          "key_id: cfg-2026-a\n" +
                          key1.public_key_pem + "\nkey_id: cfg-2026-b\n" +
                          key2.public_key_pem;
  write_text_file(config_dir / "trusted_config_keys.pub", keys_file);

  auto store = MeshConfigStore::open(state_dir.string(), config_dir.string());
  const uint64_t t0 = 1760000000000ULL;

  // Apply ui_defaults rev 1 signed with key1.
  json ui_v1 = {
      {"theme", "chroma-dark"},
      {"font_family", "JetBrains Mono"},
      {"font_size", 13},
      {"compact_tabs", true},
      {"show_badges", true},
      {"chat_density", "comfortable"},
  };
  auto b_ui_1 = make_signed_bundle(key1, "cfg-2026-a", "ui_defaults", 1, "",
                                   ui_v1, t0, t0 + 3600'000ULL, "steam-main");
  auto r1 = store.verify_and_apply(bundle_to_json_string(b_ui_1), t0 + 1000);
  CHECK(r1.ok(), "ui_defaults rev 1 applied");
  CHECK(r1.status == ConfigApplyStatus::Applied, "status is Applied");
  CHECK(r1.applied && r1.applied->sha256 == b_ui_1.sha256,
        "applied bundle digest matches");

  // Apply keybinds rev 1 signed with rotated key2 (strings and flat arrays).
  json kb_v1 = {
      {"ctrl+t", "tab.new"},
      {"ctrl+w", "tab.close"},
      {"ctrl+shift+r", json::array({"pane.split_right", "pane.focus_next"})},
  };
  auto b_kb_1 = make_signed_bundle(key2, "cfg-2026-b", "keybinds", 1, "", kb_v1,
                                   t0, t0 + 3600'000ULL, "steam-main");
  auto r2 = store.verify_and_apply(bundle_to_json_string(b_kb_1), t0 + 1000);
  CHECK(r2.ok(), "keybinds rev 1 applied with rotated key2");

  // Apply harness_metadata rev 1 (display metadata only).
  json hm_v1 = {
      {"claude",
       {{"label", "Claude Code"},
        {"icon", "spark"},
        {"color", "#d97757"},
        {"badge", "CC"}}},
      {"codex",
       {{"label", "Codex"}, {"icon", "cube"}, {"color", "#10a37f"}}},
  };
  auto b_hm_1 = make_signed_bundle(key1, "cfg-2026-a", "harness_metadata", 1,
                                   "", hm_v1, t0, t0 + 3600'000ULL, "steam-main");
  auto r3 = store.verify_and_apply(bundle_to_json_string(b_hm_1), t0 + 1000);
  CHECK(r3.ok(), "harness_metadata rev 1 applied");

  // Verify 0600 permissions on persisted files.
  struct stat st {};
  fs::path ui_path = state_dir / "mesh_config" / "ui_defaults.json";
  CHECK(stat(ui_path.c_str(), &st) == 0, "persisted ui_defaults.json exists");
  CHECK((st.st_mode & 0777) == 0600,
        "persisted ui_defaults.json has strict mode 0600");

  // Reload into a brand-new MeshConfigStore instance.
  auto reloaded = MeshConfigStore::open(state_dir.string(), config_dir.string());
  auto act_ui = reloaded.active_bundle("ui_defaults");
  auto act_kb = reloaded.active_bundle("keybinds");
  auto act_hm = reloaded.active_bundle("harness_metadata");
  CHECK(act_ui.has_value() && act_ui->revision == 1 &&
            act_ui->sha256 == b_ui_1.sha256 &&
            act_ui->data["theme"] == "chroma-dark",
        "reloaded ui_defaults bundle matches exactly");
  CHECK(act_kb.has_value() && act_kb->key_id == "cfg-2026-b" &&
            act_kb->data["ctrl+t"] == "tab.new",
        "reloaded keybinds bundle matches exactly");
  CHECK(act_hm.has_value() &&
            act_hm->data["claude"]["label"] == "Claude Code",
        "reloaded harness_metadata bundle matches exactly");

  // Verify fallback to trusted_release_keys.pub (JSON format) when
  // trusted_config_keys.pub is absent.
  fs::path config_fb = tmp.dir / "config_fb";
  json fb_keys = {{"keys", {{"rel-2026", key1.public_key_pem}}}};
  write_text_file(config_fb / "trusted_release_keys.pub", fb_keys.dump(2));
  auto store_fb =
      MeshConfigStore::open((tmp.dir / "state_fb").string(), config_fb.string());
  auto b_fb = make_signed_bundle(key1, "rel-2026", "ui_defaults", 1, "", ui_v1,
                                 t0, t0 + 60'000ULL, "release-op");
  auto r_fb = store_fb.verify_and_apply(bundle_to_json_string(b_fb), t0 + 100);
  CHECK(r_fb.ok(), "fallback to trusted_release_keys.pub works");
}

// ---------------------------------------------------------------------------
// Test 2: Tampered data, tampered sig, wrong key, unknown key_id, duplicate
//         JSON keys, expired bundle, downgraded revision, depth/size limits
// ---------------------------------------------------------------------------
void test_crypto_and_protocol_rejections() {
  EnvGuard env_sync("SIDE2_MESH_CONFIG_SYNC", nullptr);
  TempDir tmp;
  fs::path state_dir = tmp.dir / "state";
  fs::path config_dir = tmp.dir / "config";

  auto good_key = HostIdentity::load_or_create((tmp.dir / "good").string(), "g");
  auto rogue_key =
      HostIdentity::load_or_create((tmp.dir / "rogue").string(), "r");

  json keys_json = {{"op-1", good_key.public_key_pem}};
  write_text_file(config_dir / "trusted_config_keys.pub", keys_json.dump(2));

  auto store = MeshConfigStore::open(state_dir.string(), config_dir.string());
  const uint64_t t0 = 1760000000000ULL;

  json ui_v1 = {{"theme", "dark"}, {"font_size", 14}};
  auto b1 = make_signed_bundle(good_key, "op-1", "ui_defaults", 1, "", ui_v1,
                               t0, t0 + 10'000ULL, "op");

  // 2a. Tampered data without re-signing -> digest mismatch.
  {
    json j = bundle_to_json(b1);
    j["data"]["font_size"] = 99;
    auto r = store.verify_and_apply(j.dump(), t0 + 100);
    CHECK(r.status == ConfigApplyStatus::InvalidSignature,
          "tampered data rejected (digest mismatch)");
  }

  // 2b. Tampered data with updated sha256 but old signature -> sig failure.
  {
    MeshConfigBundle tampered = b1;
    tampered.data["font_size"] = 99;
    tampered.sha256 = crypto::sha256_hex(canonical_unsigned_bundle_json(tampered));
    auto r = store.verify_and_apply(bundle_to_json_string(tampered), t0 + 100);
    CHECK(r.status == ConfigApplyStatus::InvalidSignature,
          "tampered data with recomputed sha256 rejected (sig mismatch)");
  }

  // 2c. Tampered signature byte rejected.
  {
    MeshConfigBundle bad_sig = b1;
    bad_sig.ed25519_sig[0] = (bad_sig.ed25519_sig[0] == 'a') ? 'b' : 'a';
    auto r = store.verify_and_apply(bundle_to_json_string(bad_sig), t0 + 100);
    CHECK(r.status == ConfigApplyStatus::InvalidSignature,
          "tampered signature byte rejected");
  }

  // 2d. Wrong signing key claiming trusted key_id -> InvalidSignature.
  {
    auto rogue_b = make_signed_bundle(rogue_key, "op-1", "ui_defaults", 1, "",
                                      ui_v1, t0, t0 + 10'000ULL, "op");
    auto r = store.verify_and_apply(bundle_to_json_string(rogue_b), t0 + 100);
    CHECK(r.status == ConfigApplyStatus::InvalidSignature,
          "wrong private key claiming trusted key_id rejected");
  }

  // 2e. Unknown key_id -> UntrustedKey.
  {
    auto unk_b = make_signed_bundle(good_key, "unknown-kid", "ui_defaults", 1,
                                    "", ui_v1, t0, t0 + 10'000ULL, "op");
    auto r = store.verify_and_apply(bundle_to_json_string(unk_b), t0 + 100);
    CHECK(r.status == ConfigApplyStatus::UntrustedKey,
          "unknown key_id rejected");
  }

  // 2f. Duplicate JSON key at envelope level rejected.
  {
    std::string raw = bundle_to_json_string(b1);
    // Inject duplicate "revision" key before closing brace.
    REQUIRE(!raw.empty() && raw.back() == '}', "bundle ends with }");
    std::string dup_env = raw.substr(0, raw.size() - 1) + R"(,"revision":1})";
    auto r = store.verify_and_apply(dup_env, t0 + 100);
    CHECK(r.status == ConfigApplyStatus::InvalidFormat,
          "duplicate envelope JSON key rejected");
  }

  // 2g. Duplicate JSON key nested inside data rejected.
  {
    std::string dup_data =
        R"({"theme":"dark","theme":"light","font_size":14})";
    auto p = parse_json_strict(dup_data);
    CHECK(!p.ok && p.duplicate_key,
          "parse_json_strict catches duplicate key in nested object");

    std::string raw = bundle_to_json_string(b1);
    size_t pos = raw.find(R"("font_size":14)");
    REQUIRE(pos != std::string::npos, "locate font_size in bundle JSON");
    std::string injected = raw;
    injected.replace(pos, std::string(R"("font_size":14)").size(),
                     R"("font_size":14,"font_size":18)");
    auto r = store.verify_and_apply(injected, t0 + 100);
    CHECK(r.status == ConfigApplyStatus::InvalidFormat,
          "duplicate key inside bundle data rejected");
  }

  // 2h. Expired bundle rejected at exact boundary and after.
  {
    auto r_at = store.verify_and_apply(bundle_to_json_string(b1), t0 + 10'000ULL);
    CHECK(r_at.status == ConfigApplyStatus::Expired,
          "bundle rejected as expired at expires_at_ms");
    auto r_after =
        store.verify_and_apply(bundle_to_json_string(b1), t0 + 20'000ULL);
    CHECK(r_after.status == ConfigApplyStatus::Expired,
          "bundle rejected as expired after expires_at_ms");
  }

  // 2i. Apply valid rev 1, then rev 2; reject rev 2 replay and rev 1 downgrade.
  {
    auto r1 = store.verify_and_apply(bundle_to_json_string(b1), t0 + 100);
    CHECK(r1.ok(), "valid rev 1 applied");

    auto b2 = make_signed_bundle(good_key, "op-1", "ui_defaults", 2, b1.sha256,
                                 {{"theme", "light"}, {"font_size", 15}}, t0,
                                 t0 + 10'000ULL, "op");
    auto r2 = store.verify_and_apply(bundle_to_json_string(b2), t0 + 200);
    CHECK(r2.ok(), "valid rev 2 applied");

    auto r_same = store.verify_and_apply(bundle_to_json_string(b2), t0 + 300);
    CHECK(r_same.status == ConfigApplyStatus::StaleRevision,
          "replayed same revision rejected");

    auto r_down = store.verify_and_apply(bundle_to_json_string(b1), t0 + 300);
    CHECK(r_down.status == ConfigApplyStatus::StaleRevision,
          "downgraded revision rejected");
  }

  // 2j. Oversized bundle (> 256 KiB) rejected before parsing.
  {
    std::string huge(kMaxConfigBundleBytes + 64, ' ');
    auto r = store.verify_and_apply(huge, t0 + 100);
    CHECK(r.status == ConfigApplyStatus::SchemaRejected,
          "oversized bundle (>256 KiB) rejected");
  }

  // 2k. Nesting depth: 12 allowed, 13 rejected.
  {
    auto make_nested = [](int depth) {
      json cur = "leaf";
      for (int i = depth; i >= 1; --i) {
        json next = json::object();
        next["lvl" + std::to_string(i)] = std::move(cur);
        cur = std::move(next);
      }
      return cur;
    };
    auto ok12 = validate_config_bundle_data("ui_defaults", make_nested(12));
    CHECK(ok12.ok, "JSON nesting depth 12 allowed");
    auto bad13 = validate_config_bundle_data("ui_defaults", make_nested(13));
    CHECK(!bad13.ok, "JSON nesting depth 13 rejected");

    // Also verify SAX rejects depth > 12 inside bundle envelope.
    json deep_env = {
        {"schema_version", 1},
        {"ns", "ui_defaults"},
        {"revision", 99},
        {"parent_sha256", b1.sha256},
        {"issued_at_ms", t0},
        {"expires_at_ms", t0 + 10'000ULL},
        {"key_id", "op-1"},
        {"publisher", "op"},
        {"data", make_nested(13)},
        {"sha256", std::string(64, '0')},
        {"ed25519_sig", std::string(128, '0')},
    };
    auto r_deep = store.verify_and_apply(deep_env.dump(), t0 + 100);
    CHECK(r_deep.status == ConfigApplyStatus::SchemaRejected,
          "deeply nested bundle (>12) rejected by SAX");
  }
}

// ---------------------------------------------------------------------------
// Test 3: Hard denylist (Lua, secrets, trust, reap/update policy, harness)
// ---------------------------------------------------------------------------
void test_hard_denylist_and_schema() {
  // Unknown namespace rejected.
  CHECK(!is_allowed_config_namespace("daemon_lua"), "daemon_lua disallowed");
  CHECK(!validate_config_bundle_data("daemon_lua", {{"a", 1}}).ok,
        "unknown namespace rejected by validate_config_bundle_data");
  CHECK(!validate_config_bundle_data("secrets", {{"a", 1}}).ok,
        "secrets namespace rejected");

  // Forbidden keys across secrets, trust, update, reap, hooks, code.
  const std::vector<std::string> denied_keys = {
      "host.key",
      "tokens",
      "phone_token",
      "known_peers",
      "trusted_release_keys",
      "trusted_config_keys",
      "release.key",
      "auto_update",
      "reap",
      "auto_close_exited",
      "dead_orphan_ttl",
      "dead_kept_ttl",
      "hook",
      "pre_hook",
      "command",
      "exec",
      "shell",
      "script",
      "lua",
      "init.lua",
      "fleet.lua",
      "autoUpdate",
      "reapPolicy",
  };
  for (const auto &k : denied_keys) {
    json d = json::object();
    d[k] = "innocent";
    auto res = validate_config_bundle_data("ui_defaults", d);
    CHECK(!res.ok, "top-level denied key rejected: " + k);

    // Also test nested inside a benign wrapper object.
    json nested = {{"panel", d}};
    auto nres = validate_config_bundle_data("ui_defaults", nested);
    CHECK(!nres.ok, "nested denied key rejected: " + k);
  }

  // Forbidden string values: .lua files and executable Lua snippets.
  const std::vector<std::string> denied_values = {
      "init.lua",
      "fleet.lua",
      "themes/custom.lua",
      "function() return 1 end",
      "local f = function (x) return x end",
      "os.execute('rm -rf /')",
      "io.popen('id')",
      "loadstring('return 1')()",
      "dofile('/tmp/x')",
      "-----BEGIN PRIVATE KEY-----\nabc",
      "read host.key",
  };
  for (const auto &v : denied_values) {
    json d = {{"theme", v}};
    auto res = validate_config_bundle_data("ui_defaults", d);
    CHECK(!res.ok, "denied string value rejected: " + v);
  }

  // Keybinds strict value types: only string or flat array of strings.
  CHECK(validate_config_bundle_data(
            "keybinds",
            {{"ctrl+t", "tab.new"},
             {"ctrl+k", json::array({"pane.clear", "pane.focus"})}})
            .ok,
        "valid keybinds accepted");
  CHECK(!validate_config_bundle_data("keybinds", {{"ctrl+t", 42}}).ok,
        "numeric keybind value rejected");
  CHECK(!validate_config_bundle_data("keybinds", {{"ctrl+t", {{"a", "b"}}}}).ok,
        "object keybind value rejected");
  CHECK(!validate_config_bundle_data(
             "keybinds", {{"ctrl+t", json::array({json::array({"nested"})})}})
             .ok,
        "nested array keybind value rejected");
  CHECK(!validate_config_bundle_data("keybinds", {{"ctrl+t", "init.lua"}}).ok,
        ".lua keybind value rejected");

  // Harness metadata: display-only; reject commands, paths, shell syntax.
  CHECK(validate_config_bundle_data(
            "harness_metadata",
            {{"agy",
              {{"label", "Antigravity"},
               {"icon", "orbit"},
               {"color", "#4285f4"},
               {"tags", json::array({"agent", "ide"})}}}})
            .ok,
        "valid declarative harness_metadata accepted");
  CHECK(!validate_config_bundle_data(
             "harness_metadata",
             {{"claude", {{"label", "Claude"}, {"path", "/usr/bin/claude"}}}})
             .ok,
        "harness_metadata forbids path key");
  CHECK(!validate_config_bundle_data(
             "harness_metadata",
             {{"claude", {{"label", "Claude"}, {"binary", "claude"}}}})
             .ok,
        "harness_metadata forbids binary key");
  CHECK(!validate_config_bundle_data(
             "harness_metadata",
             {{"claude", {{"label", "/usr/local/bin/claude"}}}})
             .ok,
        "harness_metadata forbids executable path value");
  CHECK(!validate_config_bundle_data(
             "harness_metadata",
             {{"claude", {{"label", "Claude $(id)"}}}})
             .ok,
        "harness_metadata forbids shell substitution in value");
  CHECK(!validate_config_bundle_data(
             "harness_metadata",
             {{"claude", {{"label", "Claude && sh"}}}})
             .ok,
        "harness_metadata forbids shell chaining in value");
}

// ---------------------------------------------------------------------------
// Test 4: Divergent parent_sha256 conflict detection + exact diff_keys +
//         force_resolve
// ---------------------------------------------------------------------------
void test_divergent_parent_conflict() {
  EnvGuard env_sync("SIDE2_MESH_CONFIG_SYNC", nullptr);
  TempDir tmp;
  fs::path state_dir = tmp.dir / "state";
  fs::path config_dir = tmp.dir / "config";

  auto key = HostIdentity::load_or_create((tmp.dir / "k").string(), "op");
  write_text_file(config_dir / "trusted_config_keys.pub",
                  json{{"op-1", key.public_key_pem}}.dump(2));

  auto store = MeshConfigStore::open(state_dir.string(), config_dir.string());
  const uint64_t t0 = 1760000000000ULL;

  // Rev 1 (common ancestor)
  auto b1 = make_signed_bundle(
      key, "op-1", "ui_defaults", 1, "",
      {{"theme", "dark"}, {"font_size", 13}, {"compact_tabs", false}}, t0,
      t0 + 60'000ULL, "host-a");
  CHECK(store.verify_and_apply(bundle_to_json_string(b1), t0 + 100).ok(),
        "rev 1 applied");

  // Rev 2 on branch A (parent = b1.sha256)
  auto b2a = make_signed_bundle(
      key, "op-1", "ui_defaults", 2, b1.sha256,
      {{"theme", "nord"}, {"font_size", 13}, {"compact_tabs", true}}, t0,
      t0 + 60'000ULL, "host-a");
  CHECK(store.verify_and_apply(bundle_to_json_string(b2a), t0 + 200).ok(),
        "rev 2a applied");

  // Divergent rev 3 from branch B (parent = b1.sha256 != b2a.sha256!)
  auto b3b = make_signed_bundle(
      key, "op-1", "ui_defaults", 3, b1.sha256,
      {{"theme", "gruvbox"},
       {"font_size", 13},
       {"compact_tabs", false},
       {"show_badges", true}},
      t0, t0 + 60'000ULL, "host-b");

  auto r_conf = store.verify_and_apply(bundle_to_json_string(b3b), t0 + 300);
  CHECK(r_conf.status == ConfigApplyStatus::Conflict,
        "divergent parent_sha256 triggers Conflict");
  CHECK(r_conf.conflict.has_value(), "conflict details populated");
  if (r_conf.conflict) {
    CHECK(r_conf.conflict->ns == "ui_defaults", "conflict ns matches");
    CHECK(r_conf.conflict->current_revision == 2,
          "conflict current_revision is 2");
    CHECK(r_conf.conflict->current_sha256 == b2a.sha256,
          "conflict current_sha256 matches b2a");
    CHECK(r_conf.conflict->incoming_revision == 3,
          "conflict incoming_revision is 3");
    CHECK(r_conf.conflict->incoming_sha256 == b3b.sha256,
          "conflict incoming_sha256 matches b3b");
    // font_size is identical (13); differing keys sorted: compact_tabs,
    // show_badges, theme.
    std::vector<std::string> expected_diff = {"compact_tabs", "show_badges",
                                              "theme"};
    CHECK(r_conf.conflict->diff_keys == expected_diff,
          "conflict diff_keys reports exact differing keys");
  }

  // Active bundle MUST remain intact at rev 2a!
  auto act = store.active_bundle("ui_defaults");
  CHECK(act.has_value() && act->revision == 2 && act->sha256 == b2a.sha256,
        "active bundle untouched after conflict");

  // Status JSON reports the pending conflict, and it persists across reload.
  auto st_json = store.status_json();
  CHECK(st_json["conflicts"].is_array() && st_json["conflicts"].size() == 1,
        "status_json includes pending conflict");
  auto reloaded = MeshConfigStore::open(state_dir.string(), config_dir.string());
  CHECK(reloaded.pending_conflict("ui_defaults").has_value(),
        "pending conflict survives reload");

  // Explicit operator force_resolve applies rev 3b and clears conflict.
  auto r_force = reloaded.verify_and_apply(bundle_to_json_string(b3b), t0 + 400,
                                           /*force_resolve=*/true);
  CHECK(r_force.ok(), "force_resolve applies divergent bundle");
  CHECK(!reloaded.pending_conflict("ui_defaults").has_value(),
        "pending conflict cleared after force_resolve");
  auto act2 = reloaded.active_bundle("ui_defaults");
  CHECK(act2.has_value() && act2->revision == 3 && act2->sha256 == b3b.sha256,
        "active bundle updated to rev 3 after force_resolve");
}

// ---------------------------------------------------------------------------
// Test 5: Local overrides always win + effective_config origins + rollback
// ---------------------------------------------------------------------------
void test_local_overrides_and_rollback() {
  EnvGuard env_sync("SIDE2_MESH_CONFIG_SYNC", nullptr);
  TempDir tmp;
  fs::path state_dir = tmp.dir / "state";
  fs::path config_dir = tmp.dir / "config";

  auto key = HostIdentity::load_or_create((tmp.dir / "k").string(), "op");
  write_text_file(config_dir / "trusted_config_keys.pub",
                  json{{"op-1", key.public_key_pem}}.dump(2));

  // Local override pins font_size and adds a local-only key.
  json local_ov = {
      {"ui_defaults", {{"font_size", 18}, {"local_dpi_scale", 1.25}}},
  };
  write_text_file(config_dir / "local_overrides.json", local_ov.dump(2));

  auto store = MeshConfigStore::open(state_dir.string(), config_dir.string());
  const uint64_t t0 = 1760000000000ULL;

  // Apply rev 1, then rev 2.
  auto b1 = make_signed_bundle(
      key, "op-1", "ui_defaults", 1, "",
      {{"theme", "solarized"}, {"font_size", 12}, {"show_badges", true}}, t0,
      t0 + 60'000ULL, "steam1");
  CHECK(store.verify_and_apply(bundle_to_json_string(b1), t0 + 100).ok(),
        "rev 1 applied");

  auto b2 = make_signed_bundle(
      key, "op-1", "ui_defaults", 2, b1.sha256,
      {{"theme", "tokyo-night"}, {"font_size", 14}, {"show_badges", false}}, t0,
      t0 + 60'000ULL, "chungus2");
  CHECK(store.verify_and_apply(bundle_to_json_string(b2), t0 + 200).ok(),
        "rev 2 applied");

  // Check effective_config: local overrides win and origins match.
  auto eff = store.effective_config("ui_defaults");
  CHECK(eff.data["theme"] == "tokyo-night", "mesh theme active");
  CHECK(eff.data["font_size"] == 18, "local override font_size wins over mesh");
  CHECK(eff.data["local_dpi_scale"] == 1.25, "local-only key present");
  CHECK(eff.data["show_badges"] == false, "mesh show_badges active");
  CHECK(eff.origins["theme"] == "mesh:chungus2:rev2",
        "theme origin is mesh:chungus2:rev2");
  CHECK(eff.origins["show_badges"] == "mesh:chungus2:rev2",
        "show_badges origin is mesh:chungus2:rev2");
  CHECK(eff.origins["font_size"] == "local_override",
        "font_size origin is local_override");
  CHECK(eff.origins["local_dpi_scale"] == "local_override",
        "local_dpi_scale origin is local_override");

  // Check status_json carries effective_origins and has_last_good.
  auto st = store.status_json();
  CHECK(st["namespaces"]["ui_defaults"]["revision"] == 2,
        "status_json reports active rev 2");
  CHECK(st["namespaces"]["ui_defaults"]["has_last_good"] == true,
        "status_json reports has_last_good=true");
  CHECK(st["namespaces"]["ui_defaults"]["effective_origins"]["font_size"] ==
            "local_override",
        "status_json reports local_override origin");
  CHECK(st["namespaces"]["ui_defaults"]["effective_origins"]["theme"] ==
            "mesh:chungus2:rev2",
        "status_json reports mesh origin");

  // Rollback restores last_good (rev 1) atomically.
  std::string rb_err;
  CHECK(store.rollback("ui_defaults", &rb_err), "rollback succeeds");
  auto eff_after = store.effective_config("ui_defaults");
  CHECK(eff_after.data["theme"] == "solarized", "rollback restored rev 1 theme");
  CHECK(eff_after.data["font_size"] == 18,
        "local override still wins after rollback");
  CHECK(eff_after.origins["theme"] == "mesh:steam1:rev1",
        "origin reverted to mesh:steam1:rev1");
  CHECK(eff_after.origins["font_size"] == "local_override",
        "font_size origin remains local_override");

  // Reload confirms rollback persisted atomically on disk.
  auto reloaded = MeshConfigStore::open(state_dir.string(), config_dir.string());
  auto act = reloaded.active_bundle("ui_defaults");
  CHECK(act.has_value() && act->revision == 1 && act->sha256 == b1.sha256,
        "rollback persisted across store reload");
  CHECK(!reloaded.rollback("ui_defaults", &rb_err),
        "second rollback with no last_good returns false");
}

// ---------------------------------------------------------------------------
// Test 6: SIDE2_MESH_CONFIG_SYNC=0 disables remote apply cleanly
// ---------------------------------------------------------------------------
void test_sync_opt_out() {
  TempDir tmp;
  fs::path state_dir = tmp.dir / "state";
  fs::path config_dir = tmp.dir / "config";

  auto key = HostIdentity::load_or_create((tmp.dir / "k").string(), "op");
  write_text_file(config_dir / "trusted_config_keys.pub",
                  json{{"op-1", key.public_key_pem}}.dump(2));

  auto store = MeshConfigStore::open(state_dir.string(), config_dir.string());
  const uint64_t t0 = 1760000000000ULL;
  auto b1 = make_signed_bundle(key, "op-1", "ui_defaults", 1, "",
                               {{"theme", "dark"}}, t0, t0 + 60'000ULL, "op");

  {
    EnvGuard disabled("SIDE2_MESH_CONFIG_SYNC", "0");
    CHECK(!MeshConfigStore::sync_enabled(),
          "SIDE2_MESH_CONFIG_SYNC=0 disables sync");
    auto r = store.verify_and_apply(bundle_to_json_string(b1), t0 + 100);
    CHECK(r.status == ConfigApplyStatus::SyncDisabled,
          "verify_and_apply returns SyncDisabled");
    CHECK(config_apply_status_name(r.status) == "sync_disabled",
          "status name is sync_disabled");
    CHECK(r.message == "sync_disabled", "message is sync_disabled");
    CHECK(!store.active_bundle("ui_defaults").has_value(),
          "no bundle applied while sync disabled");
    CHECK(store.status_json()["sync_enabled"] == false,
          "status_json reflects sync_enabled=false");
  }

  // Re-enabled once env var is cleared.
  {
    EnvGuard enabled("SIDE2_MESH_CONFIG_SYNC", nullptr);
    CHECK(MeshConfigStore::sync_enabled(),
          "unsetting SIDE2_MESH_CONFIG_SYNC re-enables sync");
    auto r = store.verify_and_apply(bundle_to_json_string(b1), t0 + 100);
    CHECK(r.ok(), "apply succeeds once sync re-enabled");
  }
}

} // namespace

int main() {
  test_valid_apply_and_persistence();
  test_crypto_and_protocol_rejections();
  test_hard_denylist_and_schema();
  test_divergent_parent_conflict();
  test_local_overrides_and_rollback();
  test_sync_opt_out();

  if (g_failures > 0) {
    std::cerr << "\nmesh_config_tests FAILED (" << g_failures
              << " failure(s))\n";
    return 1;
  }
  std::cout << "mesh_config_tests PASSED (all checks green)\n";
  return 0;
}
