#include "daemon/auth.hpp"
#include "daemon/config_store.hpp"
#include "daemon/log.hpp"
#include "shared/io.hpp"
#include <array>
#include <cerrno>
#include <cstring>
#include <fcntl.h>
#include <filesystem>
#include <nlohmann/json.hpp>
#include <sys/random.h>
#include <sys/stat.h>
#include <unistd.h>

namespace side2 {
namespace {
namespace fs = std::filesystem;
using Json = nlohmann::json;

constexpr uint32_t kTokensSchemaVersion = 1;
constexpr size_t kMaxTokensFileBytes = 4 * 1024 * 1024;
constexpr size_t kMaxLegacyTokenBytes = 4096;

void fill_random_bytes(uint8_t *buf, size_t len) {
  size_t got = 0;
  while (got < len) {
    ssize_t n = ::getrandom(buf + got, len - got, 0);
    if (n < 0 && errno == EINTR)
      continue;
    if (n <= 0)
      throw Problem(ErrorCode::Io,
                    std::string("getrandom failed: ") + std::strerror(errno));
    got += static_cast<size_t>(n);
  }
}

std::string random_hex(size_t num_bytes) {
  std::vector<uint8_t> raw(num_bytes);
  fill_random_bytes(raw.data(), raw.size());
  static constexpr char kHex[] = "0123456789abcdef";
  std::string out;
  out.reserve(num_bytes * 2);
  for (uint8_t b : raw) {
    out.push_back(kHex[b >> 4]);
    out.push_back(kHex[b & 0x0f]);
  }
  return out;
}

std::string trim_ascii(std::string_view sv) {
  size_t b = sv.find_first_not_of(" \t\r\n");
  if (b == std::string_view::npos)
    return {};
  size_t e = sv.find_last_not_of(" \t\r\n");
  return std::string(sv.substr(b, e - b + 1));
}

void write_all_fd(int fd, std::string_view data) {
  size_t pos = 0;
  while (pos < data.size()) {
    ssize_t n = ::write(fd, data.data() + pos, data.size() - pos);
    if (n < 0 && errno == EINTR)
      continue;
    if (n <= 0)
      throw Problem(ErrorCode::Io,
                    std::string("write failed: ") + std::strerror(errno));
    pos += static_cast<size_t>(n);
  }
}

void ensure_dir_exists(const std::string &dir) {
  if (dir.empty())
    throw Problem(ErrorCode::Invalid, "empty state_dir");
  std::error_code ec;
  if (!fs::exists(dir, ec)) {
    fs::create_directories(dir, ec);
    if (ec)
      throw Problem(ErrorCode::Io, "create state_dir: " + ec.message());
    ::chmod(dir.c_str(), 0700);
  }
}

void atomic_write_0600(const std::string &dir, const std::string &target_path,
                       std::string_view content) {
  ensure_dir_exists(dir);
  std::string tmp_path;
  Fd tmp_fd;
  for (int attempt = 0; attempt < 8; ++attempt) {
    tmp_path = (fs::path(dir) /
                (".tokens.json.tmp." + std::to_string(::getpid()) + "." +
                 random_hex(6)))
                   .string();
    tmp_fd = Fd(::open(tmp_path.c_str(),
                       O_CREAT | O_EXCL | O_NOFOLLOW | O_WRONLY | O_CLOEXEC,
                       0600));
    if (tmp_fd.fd >= 0)
      break;
    if (errno != EEXIST)
      throw Problem(ErrorCode::Io,
                    std::string("open temp tokens.json: ") +
                        std::strerror(errno));
  }
  if (tmp_fd.fd < 0)
    throw Problem(ErrorCode::Io, "failed to create temp tokens.json");

  try {
    if (::fchmod(tmp_fd.fd, 0600) < 0)
      throw Problem(ErrorCode::Io,
                    std::string("fchmod temp tokens.json: ") +
                        std::strerror(errno));
    write_all_fd(tmp_fd.fd, content);
    if (::fsync(tmp_fd.fd) < 0)
      throw Problem(ErrorCode::Io,
                    std::string("fsync temp tokens.json: ") +
                        std::strerror(errno));
    tmp_fd = Fd(); // close before rename
    if (::rename(tmp_path.c_str(), target_path.c_str()) < 0)
      throw Problem(ErrorCode::Io,
                    std::string("rename tokens.json: ") + std::strerror(errno));
    Fd dir_fd(::open(dir.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC));
    if (dir_fd.fd >= 0)
      (void)::fsync(dir_fd.fd);
  } catch (...) {
    ::unlink(tmp_path.c_str());
    throw;
  }
}

std::optional<std::string> read_regular_file_bounded(const std::string &path,
                                                     size_t max_bytes) {
  Fd fd(::open(path.c_str(), O_RDONLY | O_CLOEXEC | O_NOFOLLOW));
  if (fd.fd < 0) {
    if (errno == ENOENT)
      return std::nullopt;
    throw Problem(ErrorCode::Io,
                  "open " + path + ": " + std::strerror(errno));
  }
  struct stat st {};
  if (::fstat(fd.fd, &st) < 0)
    throw Problem(ErrorCode::Io,
                  "fstat " + path + ": " + std::strerror(errno));
  if (!S_ISREG(st.st_mode))
    throw Problem(ErrorCode::Invalid, "expected regular file: " + path);
  if (st.st_size < 0 || static_cast<size_t>(st.st_size) > max_bytes)
    throw Problem(ErrorCode::Limit, "file exceeds size limit: " + path);

  std::string out;
  out.reserve(static_cast<size_t>(st.st_size));
  char buf[8192];
  for (;;) {
    ssize_t n = ::read(fd.fd, buf, sizeof(buf));
    if (n < 0 && errno == EINTR)
      continue;
    if (n < 0)
      throw Problem(ErrorCode::Io,
                    "read " + path + ": " + std::strerror(errno));
    if (n == 0)
      break;
    if (out.size() + static_cast<size_t>(n) > max_bytes)
      throw Problem(ErrorCode::Limit, "file exceeds size limit: " + path);
    out.append(buf, static_cast<size_t>(n));
  }
  return out;
}

bool is_record_active(const TokenRecord &rec, uint64_t now_ms) {
  if (rec.revoked_at_ms > 0)
    return false;
  if (rec.expires_at_ms > 0 && now_ms >= rec.expires_at_ms)
    return false;
  return true;
}

} // namespace

bool ct_equal(std::string_view a, std::string_view b) {
  if (a.size() != b.size())
    return false;
  volatile uint8_t diff = 0;
  for (size_t i = 0; i < a.size(); ++i) {
    diff = static_cast<uint8_t>(
        diff |
        (static_cast<uint8_t>(a[i]) ^ static_cast<uint8_t>(b[i])));
  }
  return diff == 0;
}

AuthStore::AuthStore(std::string state_dir,
                     uint64_t last_used_flush_interval_ms)
    : state_dir_(std::move(state_dir)),
      path_((fs::path(state_dir_) / "tokens.json").string()),
      last_used_flush_interval_ms_(last_used_flush_interval_ms) {
  std::lock_guard<std::mutex> lock(mu_);
  load_locked();
}

AuthStore::~AuthStore() {
  try {
    flush_if_dirty();
  } catch (const std::exception &e) {
    SIDE2_LOG_WARN("auth", "failed to flush tokens.json on shutdown: "
                               << e.what());
  } catch (...) {
  }
}

void AuthStore::load_locked() {
  tokens_.clear();
  legacy_phone_imported_ = false;
  dirty_ = false;

  auto raw = read_regular_file_bounded(path_, kMaxTokensFileBytes);
  if (!raw.has_value())
    return;

  Json doc;
  try {
    doc = Json::parse(*raw);
  } catch (const std::exception &e) {
    throw Problem(ErrorCode::Invalid,
                  std::string("corrupt tokens.json: ") + e.what());
  }
  if (!doc.is_object())
    throw Problem(ErrorCode::Invalid, "tokens.json root must be an object");

  legacy_phone_imported_ = doc.value("legacy_phone_imported", false);

  if (doc.contains("tokens")) {
    if (!doc["tokens"].is_array())
      throw Problem(ErrorCode::Invalid, "tokens.json 'tokens' must be array");
    for (const auto &item : doc["tokens"]) {
      if (!item.is_object())
        throw Problem(ErrorCode::Invalid, "token entry must be object");
      StoredToken st;
      st.meta.token_id = item.at("token_id").get<std::string>();
      st.meta.label = item.value("label", st.meta.token_id);
      st.sha256_hash = item.at("sha256_hash").get<std::string>();
      if (item.contains("scopes") && item["scopes"].is_number_unsigned()) {
        st.meta.scopes = item["scopes"].get<uint64_t>();
      } else if (item.contains("scopes_text") &&
                 item["scopes_text"].is_string()) {
        st.meta.scopes = parse_scopes(item["scopes_text"].get<std::string>());
      } else {
        st.meta.scopes = Scope::None;
      }
      st.meta.v1_only = item.value("v1_only", false);
      if (item.contains("allowed_hosts") && item["allowed_hosts"].is_array()) {
        for (const auto &h : item["allowed_hosts"])
          st.meta.allowed_hosts.push_back(h.get<std::string>());
      }
      if (item.contains("allowed_space_ids") &&
          item["allowed_space_ids"].is_array()) {
        for (const auto &s : item["allowed_space_ids"])
          st.meta.allowed_space_ids.push_back(s.get<uint64_t>());
      }
      if (item.contains("allowed_session_ids") &&
          item["allowed_session_ids"].is_array()) {
        for (const auto &s : item["allowed_session_ids"])
          st.meta.allowed_session_ids.push_back(s.get<uint64_t>());
      }
      st.meta.created_at_ms = item.value("created_at_ms", uint64_t{0});
      st.meta.expires_at_ms = item.value("expires_at_ms", uint64_t{0});
      st.meta.revoked_at_ms = item.value("revoked_at_ms", uint64_t{0});
      st.meta.last_used_at_ms = item.value("last_used_at_ms", uint64_t{0});
      tokens_.push_back(std::move(st));
    }
  }
}

void AuthStore::save_locked() {
  Json arr = Json::array();
  for (const auto &st : tokens_) {
    Json entry;
    entry["token_id"] = st.meta.token_id;
    entry["label"] = st.meta.label;
    entry["sha256_hash"] = st.sha256_hash;
    entry["scopes"] = st.meta.scopes;
    entry["scopes_text"] = format_scopes(st.meta.scopes);
    entry["v1_only"] = st.meta.v1_only;
    entry["allowed_hosts"] = st.meta.allowed_hosts;
    entry["allowed_space_ids"] = st.meta.allowed_space_ids;
    entry["allowed_session_ids"] = st.meta.allowed_session_ids;
    entry["created_at_ms"] = st.meta.created_at_ms;
    entry["expires_at_ms"] = st.meta.expires_at_ms;
    entry["revoked_at_ms"] = st.meta.revoked_at_ms;
    entry["last_used_at_ms"] = st.meta.last_used_at_ms;
    arr.push_back(std::move(entry));
  }
  Json doc;
  doc["schema_version"] = kTokensSchemaVersion;
  doc["legacy_phone_imported"] = legacy_phone_imported_;
  doc["tokens"] = std::move(arr);

  std::string serialized = doc.dump(2);
  serialized.push_back('\n');
  atomic_write_0600(state_dir_, path_, serialized);
  dirty_ = false;
}

std::string AuthStore::generate_unique_token_id_locked() const {
  for (int attempt = 0; attempt < 32; ++attempt) {
    std::string candidate = random_hex(6); // 12 hex chars
    bool exists = false;
    for (const auto &t : tokens_) {
      if (t.meta.token_id == candidate) {
        exists = true;
        break;
      }
    }
    if (!exists)
      return candidate;
  }
  throw Problem(ErrorCode::Io, "failed to allocate unique token_id");
}

TokenIssueResult AuthStore::issue_token(const TokenIssueRequest &req,
                                        uint64_t now_ms) {
  std::lock_guard<std::mutex> lock(mu_);

  std::string token_id = generate_unique_token_id_locked();
  std::string rand_secret = random_hex(32); // 64 hex chars = 256 bits entropy
  std::string plaintext = "s2t_" + token_id + "_" + rand_secret;

  StoredToken st;
  st.meta.token_id = token_id;
  st.meta.label = req.label.empty() ? token_id : req.label;
  st.meta.scopes = req.scopes;
  st.meta.v1_only = req.v1_only;
  st.meta.allowed_hosts = req.allowed_hosts;
  st.meta.allowed_space_ids = req.allowed_space_ids;
  st.meta.allowed_session_ids = req.allowed_session_ids;
  st.meta.created_at_ms = now_ms;
  if (req.expires_at_ms > 0) {
    st.meta.expires_at_ms = req.expires_at_ms;
  } else if (req.ttl_ms > 0) {
    st.meta.expires_at_ms = now_ms + req.ttl_ms;
  } else {
    st.meta.expires_at_ms = 0;
  }
  st.meta.revoked_at_ms = 0;
  st.meta.last_used_at_ms = 0;
  st.sha256_hash = sha256_hex(plaintext);

  TokenRecord record = st.meta;
  tokens_.push_back(std::move(st));
  save_locked();
  last_flush_ms_ = now_ms;

  return TokenIssueResult{std::move(record), std::move(plaintext)};
}

std::optional<CallerContext> AuthStore::verify_token(std::string_view secret,
                                                     uint64_t now_ms,
                                                     bool for_v2_or_mesh) {
  if (secret.empty())
    return std::nullopt;

  const std::string presented_hash = sha256_hex(secret);

  std::lock_guard<std::mutex> lock(mu_);

  // Scan every stored token without early-out to avoid slot-index timing leaks.
  StoredToken *matched = nullptr;
  for (auto &t : tokens_) {
    if (ct_equal(t.sha256_hash, presented_hash)) {
      matched = &t;
    }
  }
  if (!matched)
    return std::nullopt;

  if (!is_record_active(matched->meta, now_ms))
    return std::nullopt;

  if (for_v2_or_mesh && matched->meta.v1_only)
    return std::nullopt;

  const uint64_t prev_used = matched->meta.last_used_at_ms;
  if (now_ms > prev_used) {
    matched->meta.last_used_at_ms = now_ms;
    dirty_ = true;
    const bool should_flush =
        (prev_used == 0) ||
        (last_used_flush_interval_ms_ == 0) ||
        (now_ms >= last_flush_ms_ &&
         now_ms - last_flush_ms_ >= last_used_flush_interval_ms_);
    if (should_flush) {
      save_locked();
      last_flush_ms_ = now_ms;
    }
  }

  CallerContext ctx;
  ctx.principal = "token:" + matched->meta.label;
  ctx.auth_kind =
      matched->meta.v1_only ? "legacy-v1-token" : "bearer-token";
  ctx.scopes = matched->meta.scopes;
  ctx.token_id = matched->meta.token_id;
  ctx.expires_at_ms = matched->meta.expires_at_ms;
  ctx.v1_only = matched->meta.v1_only;
  ctx.allowed_hosts = matched->meta.allowed_hosts;
  ctx.allowed_space_ids = matched->meta.allowed_space_ids;
  ctx.allowed_session_ids = matched->meta.allowed_session_ids;
  return ctx;
}

bool AuthStore::revoke_token(std::string_view token_id, uint64_t now_ms) {
  std::lock_guard<std::mutex> lock(mu_);
  for (auto &t : tokens_) {
    if (t.meta.token_id == token_id) {
      if (t.meta.revoked_at_ms > 0)
        return false;
      t.meta.revoked_at_ms = now_ms > 0 ? now_ms : 1;
      save_locked();
      last_flush_ms_ = now_ms;
      return true;
    }
  }
  return false;
}

std::vector<TokenRecord> AuthStore::list_tokens() const {
  std::lock_guard<std::mutex> lock(mu_);
  std::vector<TokenRecord> out;
  out.reserve(tokens_.size());
  for (const auto &t : tokens_)
    out.push_back(t.meta);
  return out;
}

std::optional<TokenRecord>
AuthStore::get_token(std::string_view token_id) const {
  std::lock_guard<std::mutex> lock(mu_);
  for (const auto &t : tokens_) {
    if (t.meta.token_id == token_id)
      return t.meta;
  }
  return std::nullopt;
}

bool AuthStore::is_token_active(std::string_view token_id,
                                uint64_t now_ms) const {
  std::lock_guard<std::mutex> lock(mu_);
  for (const auto &t : tokens_) {
    if (t.meta.token_id == token_id)
      return is_record_active(t.meta, now_ms);
  }
  return false;
}

bool AuthStore::import_legacy_phone_token(const std::string &phone_token_path,
                                          uint64_t now_ms) {
  std::lock_guard<std::mutex> lock(mu_);
  if (legacy_phone_imported_)
    return false;

  for (const auto &t : tokens_) {
    if (t.meta.token_id == "legacy-phone") {
      legacy_phone_imported_ = true;
      save_locked();
      last_flush_ms_ = now_ms;
      return false;
    }
  }

  auto raw = read_regular_file_bounded(phone_token_path, kMaxLegacyTokenBytes);
  if (!raw.has_value())
    return false;

  std::string trimmed = trim_ascii(*raw);
  if (trimmed.empty())
    return false;

  StoredToken st;
  st.meta.token_id = "legacy-phone";
  st.meta.label = "legacy-phone-token";
  st.meta.scopes = Scope::V1LegacyAllowlist;
  st.meta.v1_only = true;
  st.meta.created_at_ms = now_ms;
  st.meta.expires_at_ms = 0;
  st.meta.revoked_at_ms = 0;
  st.meta.last_used_at_ms = 0;
  st.sha256_hash = sha256_hex(trimmed);

  tokens_.push_back(std::move(st));
  legacy_phone_imported_ = true;
  save_locked();
  last_flush_ms_ = now_ms;
  return true;
}

bool AuthStore::legacy_phone_imported() const {
  std::lock_guard<std::mutex> lock(mu_);
  return legacy_phone_imported_;
}

void AuthStore::flush_if_dirty() {
  std::lock_guard<std::mutex> lock(mu_);
  if (!dirty_)
    return;
  save_locked();
}

} // namespace side2
