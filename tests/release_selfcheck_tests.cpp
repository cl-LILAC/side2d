#include "daemon/crypto.hpp"
#include "daemon/release.hpp"
#include "daemon/self_check.hpp"
#include "shared/io.hpp"
#include "shared/protocol.hpp"
#include <algorithm>
#include <cerrno>
#include <cstring>
#include <fcntl.h>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <map>
#include <nlohmann/json.hpp>
#include <set>
#include <sstream>
#include <string>
#include <sys/file.h>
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
    std::string tmpl = "/tmp/side2_release_selfcheck_test_XXXXXX";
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

void write_bytes_file(const fs::path &p, std::span<const uint8_t> data) {
  std::ofstream out(p, std::ios::binary | std::ios::trunc);
  REQUIRE(out.good(), "open write_bytes_file");
  out.write(reinterpret_cast<const char *>(data.data()),
            static_cast<std::streamsize>(data.size()));
  REQUIRE(out.good(), "write write_bytes_file");
}

void write_text_file(const fs::path &p, std::string_view text) {
  write_bytes_file(p, std::span<const uint8_t>(
                          reinterpret_cast<const uint8_t *>(text.data()),
                          text.size()));
}

std::string slurp_file(const fs::path &p) {
  std::ifstream in(p, std::ios::binary);
  std::ostringstream ss;
  ss << in.rdbuf();
  return ss.str();
}

std::vector<uint8_t> make_dummy_binary(size_t size, uint8_t seed) {
  std::vector<uint8_t> data(size);
  for (size_t i = 0; i < size; ++i)
    data[i] = static_cast<uint8_t>((i * 131 + seed * 17) & 0xFF);
  return data;
}

ReleaseSignParams make_sign_params(uint64_t seq, uint64_t now_ms,
                                   std::string channel = "stable",
                                   std::string arch = "x86_64") {
  ReleaseSignParams p;
  p.channel = std::move(channel);
  p.release_seq = seq;
  p.version = "0.4." + std::to_string(seq);
  p.git_sha = "abcdef0123456789";
  p.target_os = "linux";
  p.target_arch = std::move(arch);
  p.abi_floor = "glibc-2.38";
  p.min_state_schema = 1;
  p.max_state_schema = 2;
  p.min_holder_rev = 1;
  p.issued_at_ms = now_ms - 10'000;
  p.expires_at_ms = now_ms + 3'600'000;
  return p;
}

HostReleaseCaps make_host_caps(std::string arch = "x86_64") {
  HostReleaseCaps c;
  c.target_os = "linux";
  c.target_arch = std::move(arch);
  c.state_schema = 1;
  c.oldest_holder_rev = 1;
  c.abi_floor = "glibc-2.38";
  return c;
}

struct FileStatSnapshot {
  dev_t dev{};
  ino_t ino{};
  off_t size{};
  time_t mtime_sec{};
  long mtime_nsec{};
  bool operator==(const FileStatSnapshot &) const = default;
};

std::map<std::string, FileStatSnapshot> snapshot_dir(const fs::path &dir) {
  std::map<std::string, FileStatSnapshot> out;
  for (const auto &entry : fs::directory_iterator(dir)) {
    struct stat st {};
    REQUIRE(::lstat(entry.path().c_str(), &st) == 0, "lstat snapshot");
    out[entry.path().filename().string()] = FileStatSnapshot{
        st.st_dev, st.st_ino, st.st_size, st.st_mtim.tv_sec, st.st_mtim.tv_nsec};
  }
  return out;
}

// ---------------------------------------------------------------------------
// Test 1: Keygen (0600 perms) + Multi-Key Rotation & Revocation
// ---------------------------------------------------------------------------
void test_keygen_and_rotation() {
  TempDir tmp;
  fs::path op_dir = tmp.dir / "operator_keys";
  fs::path cfg_dir = tmp.dir / "config";

  auto kp_a = generate_release_keypair((op_dir / "rel-a.key").string(),
                                       (op_dir / "rel-a.pub").string(),
                                       "op-2026-a");
  auto kp_b = generate_release_keypair((op_dir / "rel-b.key").string(),
                                       (op_dir / "rel-b.pub").string(),
                                       "op-2026-b");

  CHECK(kp_a.fingerprint_hex.size() == 64, "key A fingerprint is 64 hex chars");
  CHECK(kp_b.fingerprint_hex.size() == 64, "key B fingerprint is 64 hex chars");
  CHECK(kp_a.fingerprint_hex != kp_b.fingerprint_hex,
        "distinct keypairs have distinct fingerprints");

  struct stat st_a {};
  CHECK(::stat(kp_a.private_key_path.c_str(), &st_a) == 0, "stat priv key A");
  CHECK((st_a.st_mode & 0777) == 0600,
        "private release key A has strict mode 0600");

  struct stat st_b {};
  CHECK(::stat(kp_b.private_key_path.c_str(), &st_b) == 0, "stat priv key B");
  CHECK((st_b.st_mode & 0777) == 0600,
        "private release key B has strict mode 0600");

  // Combine both public keys into <config_dir>/trusted_release_keys.pub
  fs::create_directories(cfg_dir);
  fs::path trusted_path = cfg_dir / "trusted_release_keys.pub";
  write_text_file(trusted_path,
                  slurp_file(kp_a.public_key_path) + "\n" +
                      slurp_file(kp_b.public_key_path));

  auto trusted = TrustedReleaseKeys::load_file(trusted_path.string());
  CHECK(trusted.size() == 2, "loaded 2 pinned operator keys");
  CHECK(trusted.contains("op-2026-a"), "contains key A");
  CHECK(trusted.contains("op-2026-b"), "contains key B");

  // Duplicate key_id in trusted file must fail closed.
  fs::path dup_path = cfg_dir / "dup_keys.pub";
  write_text_file(dup_path,
                  slurp_file(kp_a.public_key_path) + "\n" +
                      slurp_file(kp_a.public_key_path));
  bool dup_key_rejected = false;
  try {
    (void)TrustedReleaseKeys::load_file(dup_path.string());
  } catch (const Problem &p) {
    dup_key_rejected = (p.code == ErrorCode::Invalid);
  }
  CHECK(dup_key_rejected, "duplicate key_id in trusted_release_keys.pub fails");

  // Sign binaries with Key A and Key B -> both verify while both are pinned.
  fs::path bin_path = tmp.dir / "side2d_bin";
  write_bytes_file(bin_path, make_dummy_binary(4096, 1));
  const uint64_t now_ms = 1'750'000'000'000ULL;
  auto caps = make_host_caps();

  auto rel_a = sign_release_binary(bin_path.string(), kp_a.private_key_pem,
                                   kp_a.key_id, make_sign_params(1, now_ms));
  auto rel_b = sign_release_binary(bin_path.string(), kp_b.private_key_pem,
                                   kp_b.key_id, make_sign_params(2, now_ms));

  auto trust = ReleaseTrustStore::open((tmp.dir / "state").string());
  CHECK(trust.verify_manifest(rel_a.canonical_json, trusted, caps, now_ms).ok,
        "key A manifest verifies before rotation");
  CHECK(trust.verify_manifest(rel_b.canonical_json, trusted, caps, now_ms).ok,
        "key B manifest verifies before rotation");

  // Revoke key A, save, reload -> key A rejected, key B still passes!
  CHECK(trusted.remove_key("op-2026-a"), "remove key A succeeds");
  trusted.save_file(trusted_path.string());
  auto reloaded_keys = TrustedReleaseKeys::load_file(trusted_path.string());
  CHECK(reloaded_keys.size() == 1 && !reloaded_keys.contains("op-2026-a") &&
            reloaded_keys.contains("op-2026-b"),
        "reloaded trusted keys reflect key A revocation");

  auto vr_a =
      trust.verify_manifest(rel_a.canonical_json, reloaded_keys, caps, now_ms);
  CHECK(!vr_a.ok, "revoked key A manifest is rejected");
  auto vr_b =
      trust.verify_manifest(rel_b.canonical_json, reloaded_keys, caps, now_ms);
  CHECK(vr_b.ok, "remaining key B manifest still verifies");
}

// ---------------------------------------------------------------------------
// Test 2: Comprehensive Manifest Verification & Rejection Matrix
// ---------------------------------------------------------------------------
void test_manifest_verification_matrix() {
  TempDir tmp;
  auto kp = generate_release_keypair((tmp.dir / "op.key").string(),
                                     (tmp.dir / "op.pub").string(), "op-main");
  auto rogue = generate_release_keypair(
      (tmp.dir / "rogue.key").string(), (tmp.dir / "rogue.pub").string(),
      "op-rogue");

  TrustedReleaseKeys trusted;
  trusted.add_key(kp.key_id, kp.public_key_pem);

  fs::path bin_path = tmp.dir / "side2d_v10";
  auto bin_bytes = make_dummy_binary(16384, 7);
  write_bytes_file(bin_path, bin_bytes);

  const uint64_t now_ms = 1'750'000'000'000ULL;
  auto caps = make_host_caps("x86_64");
  auto signed_rel = sign_release_binary(
      bin_path.string(), kp.private_key_pem, kp.key_id,
      make_sign_params(10, now_ms, "stable", "x86_64"));

  CHECK(signed_rel.manifest.size == bin_bytes.size(), "signed size exact");
  CHECK(signed_rel.manifest.sha256 == crypto::sha256_hex(bin_bytes),
        "streaming sha256 matches in-memory sha256");
  CHECK(signed_rel.manifest.ed25519_sig.size() == 128,
        "ed25519_sig is 128 hex chars");

  fs::path state_dir = tmp.dir / "state";
  auto trust = ReleaseTrustStore::open(state_dir.string());

  // 2a. Happy path
  auto ok_res =
      trust.verify_manifest(signed_rel.canonical_json, trusted, caps, now_ms);
  CHECK(ok_res.ok && ok_res.manifest.has_value(), "valid manifest verifies");

  // 2b. Tampered manifest field (version)
  {
    Json j = Json::parse(signed_rel.canonical_json);
    j["version"] = "0.4.999";
    auto r = trust.verify_manifest(j.dump(), trusted, caps, now_ms);
    CHECK(!r.ok, "tampered version field rejected");
  }

  // 2c. Tampered signature byte
  {
    Json j = Json::parse(signed_rel.canonical_json);
    std::string sig = j["ed25519_sig"].get<std::string>();
    sig[0] = (sig[0] == 'a') ? 'b' : 'a';
    j["ed25519_sig"] = sig;
    auto r = trust.verify_manifest(j.dump(), trusted, caps, now_ms);
    CHECK(!r.ok, "tampered signature rejected");
  }

  // 2d. Unknown key_id / rogue signer
  {
    auto rogue_rel = sign_release_binary(
        bin_path.string(), rogue.private_key_pem, rogue.key_id,
        make_sign_params(11, now_ms));
    auto r = trust.verify_manifest(rogue_rel.canonical_json, trusted, caps,
                                   now_ms);
    CHECK(!r.ok, "unknown key_id rejected");
  }

  // 2e. Duplicate JSON keys (plain & unicode-escaped!)
  {
    std::string raw = signed_rel.canonical_json;
    // Inject duplicate "release_seq" before closing brace.
    REQUIRE(!raw.empty() && raw.back() == '}', "canonical json ends with }");
    std::string dup_plain =
        raw.substr(0, raw.size() - 1) + R"(,"release_seq":10})";
    auto r1 = trust.verify_manifest(dup_plain, trusted, caps, now_ms);
    CHECK(!r1.ok, "plain duplicate JSON key rejected");
    CHECK(r1.error.find("duplicate") != std::string::npos,
          "duplicate key error mentions duplicate");

    std::string dup_escaped =
        raw.substr(0, raw.size() - 1) + R"(,"release_\u0073eq":10})";
    auto r2 = trust.verify_manifest(dup_escaped, trusted, caps, now_ms);
    CHECK(!r2.ok, "unicode-escaped duplicate JSON key rejected");
  }

  // 2f. Unknown extra smuggled field rejected
  {
    Json j = Json::parse(signed_rel.canonical_json);
    j["evil_extra"] = "smuggled";
    auto r = trust.verify_manifest(j.dump(), trusted, caps, now_ms);
    CHECK(!r.ok, "unknown extra manifest field rejected");
  }

  // 2g. Expired manifest
  {
    auto r = trust.verify_manifest(signed_rel.canonical_json, trusted, caps,
                                   signed_rel.manifest.expires_at_ms);
    CHECK(!r.ok, "expired manifest rejected at expires_at_ms");
  }

  // 2h. Far-future issued_at_ms (> 300s clock skew)
  {
    auto p = make_sign_params(12, now_ms);
    p.issued_at_ms = now_ms + 300'001;
    p.expires_at_ms = p.issued_at_ms + 3'600'000;
    auto future_rel =
        sign_release_binary(bin_path.string(), kp.private_key_pem, kp.key_id, p);
    auto r = trust.verify_manifest(future_rel.canonical_json, trusted, caps,
                                   now_ms);
    CHECK(!r.ok, "far-future issued_at_ms rejected");
  }

  // 2i. Wrong target_arch
  {
    auto arm_caps = make_host_caps("aarch64");
    auto r = trust.verify_manifest(signed_rel.canonical_json, trusted, arm_caps,
                                   now_ms);
    CHECK(!r.ok, "target_arch mismatch rejected");
  }

  // 2j. Incompatible min_state_schema / max_state_schema
  {
    auto high_schema_caps = make_host_caps();
    high_schema_caps.state_schema = 3; // manifest supports 1..2
    auto r = trust.verify_manifest(signed_rel.canonical_json, trusted,
                                   high_schema_caps, now_ms);
    CHECK(!r.ok, "host state_schema above max_state_schema rejected");

    auto p = make_sign_params(13, now_ms);
    p.min_state_schema = 2;
    p.max_state_schema = 3;
    auto rel_s2 =
        sign_release_binary(bin_path.string(), kp.private_key_pem, kp.key_id, p);
    auto r2 =
        trust.verify_manifest(rel_s2.canonical_json, trusted, caps, now_ms);
    CHECK(!r2.ok, "host state_schema below min_state_schema rejected");
  }

  // 2k. Incompatible min_holder_rev
  {
    auto p = make_sign_params(14, now_ms);
    p.min_holder_rev = 3;
    auto rel_h3 =
        sign_release_binary(bin_path.string(), kp.private_key_pem, kp.key_id, p);
    auto r =
        trust.verify_manifest(rel_h3.canonical_json, trusted, caps, now_ms);
    CHECK(!r.ok, "min_holder_rev > host oldest_holder_rev rejected");
  }

  // 2l. Monotonic release_seq downgrade protection (persisted in 0600 file!)
  trust.record_accepted(signed_rel.manifest, now_ms, "canary-ok");
  struct stat tst {};
  CHECK(::stat(trust.path().c_str(), &tst) == 0, "update_trust.json created");
  CHECK((tst.st_mode & 0777) == 0600, "update_trust.json has strict mode 0600");

  auto rel_seq9 = sign_release_binary(
      bin_path.string(), kp.private_key_pem, kp.key_id,
      make_sign_params(9, now_ms, "stable"));
  CHECK(!trust.verify_manifest(rel_seq9.canonical_json, trusted, caps, now_ms)
             .ok,
        "downgraded release_seq=9 rejected after accepting seq=10");
  CHECK(!trust.verify_manifest(signed_rel.canonical_json, trusted, caps, now_ms,
                               /*allow_same_seq=*/false)
             .ok,
        "same release_seq=10 rejected when allow_same_seq=false");
  CHECK(trust.verify_manifest(signed_rel.canonical_json, trusted, caps, now_ms,
                              /*allow_same_seq=*/true)
            .ok,
        "same release_seq=10 allowed when allow_same_seq=true");

  // Canary channel tracks sequence independently from stable.
  auto rel_canary1 = sign_release_binary(
      bin_path.string(), kp.private_key_pem, kp.key_id,
      make_sign_params(1, now_ms, "canary"));
  CHECK(trust.verify_manifest(rel_canary1.canonical_json, trusted, caps, now_ms)
            .ok,
        "canary seq=1 accepted independently of stable seq=10");

  // 2m. Quarantine persists across ReleaseTrustStore reload!
  auto rel_seq11 = sign_release_binary(
      bin_path.string(), kp.private_key_pem, kp.key_id,
      make_sign_params(11, now_ms, "stable"));
  CHECK(trust.verify_manifest(rel_seq11.canonical_json, trusted, caps, now_ms)
            .ok,
        "seq=11 verifies before quarantine");
  trust.quarantine_sha256(rel_seq11.manifest.sha256,
                          "crashed within 2s after restart", now_ms + 1000, 11,
                          rel_seq11.manifest.version);
  CHECK(trust.is_quarantined(rel_seq11.manifest.sha256),
        "sha256 marked quarantined");

  // Reload from disk and verify quarantine + highest_accepted_seq survived!
  auto trust_reloaded = ReleaseTrustStore::open(state_dir.string());
  CHECK(trust_reloaded.highest_accepted_seq("stable") == 10,
        "highest_accepted_seq persists across reload");
  CHECK(trust_reloaded.is_quarantined(rel_seq11.manifest.sha256),
        "quarantine persists across reload");
  auto qvr = trust_reloaded.verify_manifest(rel_seq11.canonical_json, trusted,
                                            caps, now_ms + 2000);
  CHECK(!qvr.ok, "quarantined sha256 rejected after reload");

  // History bounding check (cap at 50 entries)
  for (uint64_t i = 0; i < 65; ++i) {
    auto p = make_sign_params(20 + i, now_ms + i * 10);
    auto r =
        sign_release_binary(bin_path.string(), kp.private_key_pem, kp.key_id, p);
    trust_reloaded.record_accepted(r.manifest, now_ms + i * 10, "bulk");
  }
  CHECK(trust_reloaded.history().size() == kReleaseTrustHistoryLimit,
        "trust store history bounded to last 50 events");
  Json st_json = Json::parse(trust_reloaded.status_json());
  CHECK(st_json["schema_version"] == 1 && st_json["history"].size() == 50,
        "status_json returns valid structured report");
}

// ---------------------------------------------------------------------------
// Test 3: Chunked ReleaseCache (publish, chunk transfer, corrupt/truncation,
//         disk cap eviction & active-release pinning)
// ---------------------------------------------------------------------------
void test_release_cache_and_eviction() {
  TempDir tmp;
  auto kp = generate_release_keypair((tmp.dir / "op.key").string(),
                                     (tmp.dir / "op.pub").string(), "op-cache");
  TrustedReleaseKeys trusted;
  trusted.add_key(kp.key_id, kp.public_key_pem);
  const uint64_t now_ms = 1'750'000'000'000ULL;
  auto caps = make_host_caps("x86_64");

  // Build a > 256 KiB binary so read_chunk clamping & multi-chunk transfer run.
  const size_t big_size = 600 * 1024 + 137;
  auto big_bytes = make_dummy_binary(big_size, 42);
  fs::path big_bin = tmp.dir / "side2d_big";
  write_bytes_file(big_bin, big_bytes);

  auto signed_big = sign_release_binary(
      big_bin.string(), kp.private_key_pem, kp.key_id,
      make_sign_params(1, now_ms, "stable", "x86_64"));

  ReleaseCache publisher((tmp.dir / "pub_state").string());
  ReleaseCache peer((tmp.dir / "peer_state").string());

  // 3a. Tampered binary rejected on publish_local
  {
    fs::path tampered_bin = tmp.dir / "side2d_tampered";
    auto bad = big_bytes;
    bad[12345] ^= 0xFF;
    write_bytes_file(tampered_bin, bad);
    bool rejected = false;
    try {
      (void)publisher.publish_local(tampered_bin.string(),
                                    signed_big.canonical_json, trusted, caps,
                                    now_ms);
    } catch (const Problem &p) {
      rejected = (p.code == ErrorCode::Invalid);
    }
    CHECK(rejected, "publish_local rejects tampered binary");
  }

  // 3b. Valid publish_local stages binary with mode 0755
  auto published = publisher.publish_local(
      big_bin.string(), signed_big.canonical_json, trusted, caps, now_ms);
  CHECK(published.sha256 == signed_big.manifest.sha256,
        "publish_local returns verified manifest");
  auto cached_pub = publisher.get(published.sha256);
  CHECK(cached_pub.has_value(), "published release retrievable via get()");
  struct stat bst {};
  CHECK(::stat(cached_pub->binary_path.c_str(), &bst) == 0,
        "stat cached binary");
  CHECK((bst.st_mode & 0777) == 0755, "cached binary has mode 0755");

  // An unpublished candidate must be invisible even when the daemon restarts.
  auto deferred_dir = (tmp.dir / "deferred").string();
  ReleaseCache(deferred_dir)
      .publish_local(big_bin.string(), signed_big.canonical_json, trusted, caps,
                     now_ms, nullptr, true, /*defer_publication=*/true);
  ReleaseCache deferred(deferred_dir);
  auto latest = [&] {
    return deferred.latest_for(published.channel, published.target_os,
                               published.target_arch);
  };
  CHECK(!latest(), "candidate hidden until accepted");
  bool hidden = false;
  try {
    (void)deferred.read_chunk(published.sha256, 0, 32);
  } catch (const Problem &e) {
    hidden = e.code == ErrorCode::Missing;
  }
  CHECK(hidden, "candidate cannot be pulled before acceptance");
  deferred.make_available(published);
  CHECK(latest() &&
            deferred.read_chunk(published.sha256, 0, 32).data.size() == 32,
        "accepted candidate is available");

  // 3c. Chunked transfer publisher -> peer (verifying 256 KiB clamp!)
  peer.begin_download(published.sha256, published.size);
  uint64_t offset = 0;
  size_t chunks_transferred = 0;
  while (offset < published.size) {
    // Deliberately ask for 1 MiB to prove read_chunk clamps to 256 KiB.
    auto chunk = publisher.read_chunk(published.sha256, offset, 1024 * 1024);
    CHECK(chunk.data.size() <= kMaxReleaseChunkBytes,
          "read_chunk clamps to 256 KiB max");
    CHECK(chunk.offset == offset && chunk.total_size == published.size,
          "read_chunk metadata matches");
    peer.write_chunk(published.sha256, chunk.offset, chunk.data);
    offset += chunk.data.size();
    ++chunks_transferred;
    if (chunk.eof)
      break;
  }
  CHECK(chunks_transferred == 3, "600 KiB transferred in 3 clamped chunks");
  auto finalized = peer.finalize_download(
      published.sha256, published.size, signed_big.canonical_json, trusted,
      caps, now_ms);
  CHECK(finalized.sha256 == published.sha256,
        "peer finalized chunked release matches sha256");

  auto cached_peer = peer.get(published.sha256);
  REQUIRE(cached_peer.has_value(), "peer cached release exists");
  CHECK(slurp_file(cached_peer->binary_path) == slurp_file(big_bin),
        "peer staged binary is byte-identical to original");

  // 3d. Truncated download rejected & cleaned up
  {
    auto small_bytes = make_dummy_binary(8192, 9);
    fs::path small_bin = tmp.dir / "side2d_small";
    write_bytes_file(small_bin, small_bytes);
    auto signed_small = sign_release_binary(
        small_bin.string(), kp.private_key_pem, kp.key_id,
        make_sign_params(2, now_ms));

    peer.begin_download(signed_small.manifest.sha256,
                        signed_small.manifest.size);
    // Write only half the bytes
    peer.write_chunk(signed_small.manifest.sha256, 0,
                     std::span<const uint8_t>(small_bytes.data(), 4096));
    bool trunc_rejected = false;
    try {
      (void)peer.finalize_download(
          signed_small.manifest.sha256, signed_small.manifest.size,
          signed_small.canonical_json, trusted, caps, now_ms);
    } catch (const Problem &p) {
      trunc_rejected = (p.code == ErrorCode::Invalid);
    }
    CHECK(trunc_rejected, "truncated download rejected on finalize_download");
    CHECK(!peer.get(signed_small.manifest.sha256).has_value(),
          "truncated download not promoted to cache");
  }

  // 3e. Corrupt download (1 flipped byte) rejected
  {
    auto small_bytes = make_dummy_binary(8192, 11);
    fs::path small_bin = tmp.dir / "side2d_small2";
    write_bytes_file(small_bin, small_bytes);
    auto signed_small = sign_release_binary(
        small_bin.string(), kp.private_key_pem, kp.key_id,
        make_sign_params(3, now_ms));

    auto corrupt_bytes = small_bytes;
    corrupt_bytes[4000] ^= 0x01;
    peer.begin_download(signed_small.manifest.sha256,
                        signed_small.manifest.size);
    peer.write_chunk(signed_small.manifest.sha256, 0, corrupt_bytes);
    bool corrupt_rejected = false;
    try {
      (void)peer.finalize_download(
          signed_small.manifest.sha256, signed_small.manifest.size,
          signed_small.canonical_json, trusted, caps, now_ms);
    } catch (const Problem &p) {
      corrupt_rejected = (p.code == ErrorCode::Invalid);
    }
    CHECK(corrupt_rejected, "corrupt download rejected on finalize_download");
    CHECK(!peer.get(signed_small.manifest.sha256).has_value(),
          "corrupt download not promoted to cache");
  }

  // 3f. Out-of-bounds offset write rejected
  {
    auto small_bytes = make_dummy_binary(1024, 15);
    std::string sha = crypto::sha256_hex(small_bytes);
    peer.begin_download(sha, 1024);
    bool oob_rejected = false;
    try {
      peer.write_chunk(sha, 900,
                       std::span<const uint8_t>(small_bytes.data(), 200));
    } catch (const Problem &p) {
      oob_rejected = (p.code == ErrorCode::Invalid);
    }
    CHECK(oob_rejected, "out-of-bounds write_chunk rejected");
    peer.abort_download(sha);
  }

  // 3g. Disk cap eviction + active release pinning + latest_for
  {
    // Cap allows 2 releases (~20 KiB each + ~500 B manifest), NOT 3 (~61.5 KiB).
    ReleaseCache capped((tmp.dir / "capped_state").string(), 48 * 1024);

    auto make_and_publish = [&](uint64_t seq, uint8_t seed) -> SignedRelease {
      fs::path p = tmp.dir / ("bin_seq_" + std::to_string(seq));
      write_bytes_file(p, make_dummy_binary(20 * 1024, seed));
      auto rel = sign_release_binary(
          p.string(), kp.private_key_pem, kp.key_id,
          make_sign_params(seq, now_ms + seq * 1000));
      (void)capped.publish_local(p.string(), rel.canonical_json, trusted, caps,
                                 now_ms + seq * 1000);
      return rel;
    };

    auto r1 = make_and_publish(1, 1);
    auto r2 = make_and_publish(2, 2);
    CHECK(capped.get(r1.manifest.sha256).has_value() &&
              capped.get(r2.manifest.sha256).has_value(),
          "both r1 and r2 fit under disk cap");

    // Publishing r3 must evict oldest (r1) to stay under 48 KiB.
    auto r3 = make_and_publish(3, 3);
    CHECK(!capped.get(r1.manifest.sha256).has_value(),
          "oldest release r1 evicted by disk cap");
    CHECK(capped.get(r2.manifest.sha256).has_value() &&
              capped.get(r3.manifest.sha256).has_value(),
          "r2 and r3 remain cached");
    CHECK(capped.total_cached_bytes() <= capped.max_bytes(),
          "total_cached_bytes respects disk cap");

    // Pin r2 as active, then publish r4 -> r2 MUST survive, r3 gets evicted!
    capped.set_active_sha256(r2.manifest.sha256);
    auto r4 = make_and_publish(4, 4);
    CHECK(capped.get(r2.manifest.sha256).has_value(),
          "pinned active release r2 is protected from eviction");
    CHECK(!capped.get(r3.manifest.sha256).has_value(),
          "non-active release r3 evicted instead of pinned r2");
    CHECK(capped.get(r4.manifest.sha256).has_value(), "new release r4 cached");

    auto latest = capped.latest_for("stable", "linux", "x86_64");
    CHECK(latest.has_value() && latest->manifest.release_seq == 4,
          "latest_for returns highest release_seq (4)");

    // If r4 is quarantined in trust store, latest_for falls back to r2!
    auto ts = ReleaseTrustStore::open((tmp.dir / "capped_trust").string());
    ts.quarantine_sha256(r4.manifest.sha256, "bad probe", now_ms + 9000);
    auto latest_non_q = capped.latest_for("stable", "linux", "x86_64", &ts);
    CHECK(latest_non_q.has_value() && latest_non_q->manifest.release_seq == 2,
          "latest_for skips quarantined release and returns seq 2");
  }
}

// ---------------------------------------------------------------------------
// Test 4: Pure Read-Only Inert --self-check (locked state.lock + corruption)
// ---------------------------------------------------------------------------
void populate_valid_state_dir(const fs::path &dir) {
  private_directory(dir.string());

  // 1. Binary workspace + workspace.json + workspace.json.bak
  WorkspaceState ws;
  ws.workspace_rev = 7;
  ws.active_space_id = {1};
  SpaceState sp;
  sp.space_id = {1};
  sp.name = "main";
  sp.cwd = "/tmp";
  sp.active_tab_id = {1};
  sp.tab_order = {TabId{1}};
  ws.spaces.push_back(sp);

  TabState tab;
  tab.tab_id = {1};
  tab.space_id = {1};
  tab.title = "shell";
  SplitNode leaf;
  leaf.is_split = false;
  leaf.kind = PaneKind::Terminal;
  leaf.session_id = {1};
  leaf.pane_name = "term-1";
  tab.nodes.push_back(leaf);
  ws.tabs.push_back(tab);

  write_bytes_file(dir / "workspace", encode({{}, ws}));
  Json ws_json = {
      {"version", 1},
      {"workspace_rev", 7},
      {"active_space_id", 1},
      {"spaces",
       Json::array({{{"space_id", 1}, {"name", "main"}, {"cwd", "/tmp"}}})},
      {"tabs",
       Json::array({{{"tab_id", 1}, {"space_id", 1}, {"title", "shell"}}})},
  };
  write_text_file(dir / "workspace.json", ws_json.dump(2) + "\n");
  write_text_file(dir / "workspace.json.bak", ws_json.dump(2) + "\n");

  // 2. Binary layout
  LayoutSnapshot lay{3, R"({"split":"vertical"})"};
  write_bytes_file(dir / "layout", encode({{}, lay}));

  // 3. Binary buffers.journal (3 valid frames)
  Bytes journal;
  auto append_msg = [&](const Message &m) {
    auto b = encode({{}, m});
    journal.insert(journal.end(), b.begin(), b.end());
  };
  append_msg(BufferSnapshot{{1}, "/tmp/demo.txt", "hello world\n", {1}, false, 0});
  append_msg(BufferEdit{{1}, {1}, 5, 11, " side2", 11});
  append_msg(HistoryCheckpoint{{1}, {2}, {1}});
  write_bytes_file(dir / "buffers.journal", journal);

  // 4. Binary buffers.disk (S2DF v2, 1 entry)
  Bytes disk;
  disk.insert(disk.end(), {'S', '2', 'D', 'F'});
  auto put32 = [&](uint32_t v) {
    for (int i = 0; i < 4; ++i)
      disk.push_back(static_cast<uint8_t>((v >> (8 * i)) & 0xFF));
  };
  auto put64 = [&](uint64_t v) {
    for (int i = 0; i < 8; ++i)
      disk.push_back(static_cast<uint8_t>((v >> (8 * i)) & 0xFF));
  };
  put32(2); // version
  put32(1); // count
  put64(1); // buffer_id
  disk.push_back(1); // exists
  put64(12); // size
  for (int i = 0; i < 32; ++i)
    disk.push_back(static_cast<uint8_t>(i));
  write_bytes_file(dir / "buffers.disk", disk);

  // 5. session_seq & dead_terminals
  write_text_file(dir / "session_seq", "42\n");
  write_text_file(dir / "dead_terminals", "7 1750000000123\n9 1750000005000\n");

  // 6. tokens.json
  Json tokens_doc = {
      {"schema_version", 1},
      {"legacy_phone_imported", false},
      {"tokens", Json::array({{
                     {"token_id", "tok001"},
                     {"label", "phone"},
                     {"sha256_hash", crypto::sha256_hex("secret-value")},
                     {"scopes", 7},
                     {"v1_only", false},
                 }})},
  };
  write_text_file(dir / "tokens.json", tokens_doc.dump(2) + "\n");

  // 7. known_peers.json (real KnownPeersStore + real Ed25519 key)
  TempDir peer_tmp;
  auto peer_id =
      HostIdentity::load_or_create((peer_tmp.dir / "peer").string(), "peer-b");
  auto peers = KnownPeersStore::open(dir.string(), peer_id.fingerprint_hex);
  peers.pin_peer("peer-b", peer_id.public_key_pem, {"100.64.0.2:7443"}, 0xFF,
                 1'750'000'000'000ULL);

  // 8. update_trust.json (real ReleaseTrustStore)
  auto trust = ReleaseTrustStore::open(dir.string());
  trust.quarantine_sha256(crypto::sha256_hex("bad-candidate"), "probe timeout",
                          1'750'000'000'000ULL);
}

void test_self_check_inert_and_readonly() {
  TempDir tmp;

  // 4a. Runtime-only check (empty checkpoint_dir)
  {
    auto r = run_self_check(SelfCheckOptions{});
    CHECK(r.ok, "runtime-only self-check passes");
    CHECK(!r.checkpoint_inspected, "checkpoint not inspected when empty");
    CHECK(!r.version.empty() && r.target_os == "linux",
          "runtime metadata populated");
    std::string j = to_json(r);
    CHECK(j.find('\n') == std::string::npos,
          "to_json produces clean single-line JSON");
    Json parsed = Json::parse(j);
    CHECK(parsed["ok"] == true, "to_json round-trips cleanly");
  }

  // 4b. Fresh empty state directory passes (optional files may be absent)
  {
    fs::path empty_dir = tmp.dir / "fresh_state";
    fs::create_directories(empty_dir);
    auto r = run_self_check(SelfCheckOptions{empty_dir.string(), true});
    CHECK(r.ok, "fresh empty state dir passes self-check");
    CHECK(r.checkpoint_inspected, "empty dir was inspected");
    CHECK(fs::is_empty(empty_dir),
          "self-check created zero files in empty state dir");
  }

  // 4c. Populated valid state dir while exclusive flock is held on state.lock!
  fs::path state_dir = tmp.dir / "populated_state";
  populate_valid_state_dir(state_dir);

  // Hold an exclusive flock on state.lock (simulating live running side2d!)
  fs::path lock_path = state_dir / "state.lock";
  Fd exclusive_lock(
      ::open(lock_path.c_str(), O_CREAT | O_RDWR | O_CLOEXEC, 0600));
  REQUIRE(exclusive_lock.fd >= 0, "open state.lock");
  REQUIRE(::flock(exclusive_lock.fd, LOCK_EX | LOCK_NB) == 0,
          "acquire exclusive flock on state.lock");

  auto before_snap = snapshot_dir(state_dir);

  auto valid_res = run_self_check(SelfCheckOptions{state_dir.string(), true});
  CHECK(valid_res.ok,
        "self-check passes populated state dir while state.lock is held");
  CHECK(valid_res.errors.empty(), "zero errors on valid populated state dir");
  CHECK(valid_res.checkpoint_inspected, "checkpoint_inspected is true");

  // Confirm every expected state file was actually present & checked
  auto find_file = [&](std::string_view name) -> const SelfCheckFileStatus * {
    for (const auto &f : valid_res.files)
      if (f.name == name)
        return &f;
    return nullptr;
  };
  for (const char *name : {"workspace", "workspace.json", "workspace.json.bak",
                           "layout", "buffers.journal", "buffers.disk",
                           "session_seq", "dead_terminals", "tokens.json",
                           "known_peers.json", "update_trust.json"}) {
    auto *f = find_file(name);
    CHECK(f != nullptr && f->present && f->ok,
          std::string("self-check validated ") + name);
  }
  CHECK(find_file("buffers.journal")->records == 3,
        "buffers.journal reported 3 decoded frames");

  auto after_snap = snapshot_dir(state_dir);
  CHECK(before_snap == after_snap,
        "self-check left every file inode/mtime/size and dir listing 100% "
        "untouched");

  // 4d. Corrupt workspace -> ok=false AND zero quarantine / zero modification!
  {
    fs::path corrupt_dir = tmp.dir / "corrupt_ws_state";
    populate_valid_state_dir(corrupt_dir);
    std::string garbage = "\x00\x00\x00\x20truncated-corrupt-workspace";
    write_text_file(corrupt_dir / "workspace", garbage);

    auto snap_before = snapshot_dir(corrupt_dir);
    std::string raw_before = slurp_file(corrupt_dir / "workspace");

    auto r = run_self_check(SelfCheckOptions{corrupt_dir.string(), true});
    CHECK(!r.ok, "corrupt workspace fails self-check");
    bool mentions_ws = false;
    for (const auto &e : r.errors)
      if (e.find("workspace") != std::string::npos)
        mentions_ws = true;
    CHECK(mentions_ws, "error diagnostic explicitly names workspace");

    auto snap_after = snapshot_dir(corrupt_dir);
    CHECK(snap_before == snap_after,
          "corrupt workspace was NOT quarantined, renamed, or modified");
    CHECK(slurp_file(corrupt_dir / "workspace") == raw_before,
          "corrupt workspace bytes remain 100% identical");
  }

  // 4e. Corrupt buffers.journal -> ok=false AND zero trimming/quarantine!
  {
    fs::path corrupt_dir = tmp.dir / "corrupt_journal_state";
    populate_valid_state_dir(corrupt_dir);
    // Append a truncated frame to valid buffers.journal
    std::string jbytes = slurp_file(corrupt_dir / "buffers.journal");
    jbytes.append("\x00\x00\x00\x40short_tail", 14);
    write_text_file(corrupt_dir / "buffers.journal", jbytes);

    auto snap_before = snapshot_dir(corrupt_dir);
    auto r = run_self_check(SelfCheckOptions{corrupt_dir.string(), true});
    CHECK(!r.ok, "corrupt buffers.journal fails self-check");
    bool mentions_journal = false;
    for (const auto &e : r.errors)
      if (e.find("buffers.journal") != std::string::npos)
        mentions_journal = true;
    CHECK(mentions_journal, "error diagnostic explicitly names buffers.journal");

    auto snap_after = snapshot_dir(corrupt_dir);
    CHECK(snap_before == snap_after,
          "corrupt buffers.journal was NOT trimmed, quarantined, or modified");
    CHECK(slurp_file(corrupt_dir / "buffers.journal") == jbytes,
          "corrupt buffers.journal bytes remain 100% identical");
  }

  // 4f. Corrupt JSON / schema files (tokens.json duplicate key, bad
  // known_peers.json fingerprint, bad dead_terminals, bad buffers.disk)
  {
    fs::path bad_dir = tmp.dir / "corrupt_aux_state";
    populate_valid_state_dir(bad_dir);
    write_text_file(bad_dir / "tokens.json",
                    R"({"schema_version":1,"schema_version":1,"tokens":[]})");
    write_text_file(bad_dir / "dead_terminals", "not_a_number oops\n");
    write_text_file(bad_dir / "buffers.disk", "BAD_MAGIC_HEADER");

    auto snap_before = snapshot_dir(bad_dir);
    auto r = run_self_check(SelfCheckOptions{bad_dir.string(), true});
    CHECK(!r.ok, "corrupt aux files fail self-check");
    CHECK(r.errors.size() >= 3,
          "self-check reports diagnostics for all corrupt aux files");
    CHECK(snapshot_dir(bad_dir) == snap_before,
          "self-check left all corrupt aux files 100% untouched");
  }
}

} // namespace

int main() {
  test_keygen_and_rotation();
  test_manifest_verification_matrix();
  test_release_cache_and_eviction();
  test_self_check_inert_and_readonly();

  if (g_failures > 0) {
    std::cerr << "\nrelease_selfcheck_tests FAILED (" << g_failures
              << " failure(s))\n";
    return 1;
  }
  std::cout << "release_selfcheck_tests PASSED (all checks green)\n";
  return 0;
}
