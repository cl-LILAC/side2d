#include "daemon/audit.hpp"
#include "daemon/log.hpp"
#include "shared/io.hpp"
#include <cctype>
#include <cerrno>
#include <chrono>
#include <cstring>
#include <fcntl.h>
#include <filesystem>
#include <nlohmann/json.hpp>
#include <sys/stat.h>
#include <unistd.h>

namespace side2 {
namespace {
namespace fs = std::filesystem;
using Json = nlohmann::json;

uint64_t now_utc_ms() {
  return static_cast<uint64_t>(
      std::chrono::duration_cast<std::chrono::milliseconds>(
          std::chrono::system_clock::now().time_since_epoch())
          .count());
}

bool is_hex_char(char ch) {
  auto u = static_cast<unsigned char>(ch);
  return (u >= '0' && u <= '9') || (u >= 'a' && u <= 'f') ||
         (u >= 'A' && u <= 'F');
}

// Scrub bare side2 capability tokens (s2t_<12-hex>_<16+ hex>) that might appear
// without a "Bearer " or "token=" prefix.
std::string redact_bare_s2t_tokens(std::string_view input) {
  std::string out;
  out.reserve(input.size());
  size_t i = 0;
  while (i < input.size()) {
    if (i + 4 < input.size() && input.substr(i, 4) == "s2t_") {
      size_t id_start = i + 4;
      size_t p = id_start;
      while (p < input.size() && is_hex_char(input[p]))
        ++p;
      size_t id_len = p - id_start;
      if (id_len >= 8 && p < input.size() && input[p] == '_') {
        size_t sec_start = p + 1;
        size_t q = sec_start;
        while (q < input.size() && is_hex_char(input[q]))
          ++q;
        if (q - sec_start >= 16) {
          out += "[REDACTED]";
          i = q;
          continue;
        }
      }
    }
    out.push_back(input[i++]);
  }
  return out;
}

std::string truncate_utf8(std::string_view sv, size_t max_bytes) {
  if (sv.size() <= max_bytes)
    return std::string(sv);
  if (max_bytes <= 3)
    return std::string(sv.substr(0, max_bytes));
  size_t cut = max_bytes - 3;
  // Walk back past any UTF-8 continuation bytes (10xxxxxx) so we never split a
  // multi-byte code point.
  while (cut > 0 && (static_cast<unsigned char>(sv[cut]) & 0xC0) == 0x80)
    --cut;
  std::string out(sv.substr(0, cut));
  out += "...";
  return out;
}

bool write_all_fd(int fd, std::string_view data) {
  size_t pos = 0;
  while (pos < data.size()) {
    ssize_t n = ::write(fd, data.data() + pos, data.size() - pos);
    if (n < 0 && errno == EINTR)
      continue;
    if (n <= 0)
      return false;
    pos += static_cast<size_t>(n);
  }
  return true;
}

} // namespace

AuditLog::AuditLog(std::string state_dir, size_t max_bytes)
    : state_dir_(std::move(state_dir)),
      path_((fs::path(state_dir_) / "audit.jsonl").string()),
      rotated_path_((fs::path(state_dir_) / "audit.jsonl.1").string()),
      max_bytes_(max_bytes > 0 ? max_bytes : kDefaultMaxBytes) {}

std::string AuditLog::sanitize_field(std::string_view raw, size_t max_len) {
  std::string redacted = side2::log::redact(raw);
  redacted = redact_bare_s2t_tokens(redacted);
  return truncate_utf8(redacted, max_len);
}

bool AuditLog::record(const AuditEntry &entry) {
  auto clean_meta = [](std::string_view sv) {
    return truncate_utf8(redact_bare_s2t_tokens(sv), kMaxFieldLength);
  };

  Json doc;
  doc["ts_ms"] = entry.ts_ms > 0 ? entry.ts_ms : now_utc_ms();
  doc["principal"] = clean_meta(entry.principal);
  doc["token_id"] = clean_meta(entry.token_id);
  doc["host"] = clean_meta(entry.host);
  doc["op"] = clean_meta(entry.op);
  doc["scope"] = clean_meta(entry.scope);
  doc["target"] = sanitize_field(entry.target);
  doc["decision"] = entry.decision.empty() ? "deny" : entry.decision;
  doc["outcome"] = sanitize_field(entry.outcome);

  std::string line = doc.dump(-1, ' ', false, Json::error_handler_t::replace);
  line.push_back('\n');

  std::lock_guard<std::mutex> lock(mu_);

  std::error_code ec;
  if (!state_dir_.empty() && !fs::exists(state_dir_, ec)) {
    fs::create_directories(state_dir_, ec);
    if (ec) {
      SIDE2_LOG_WARN("audit", "failed to create state_dir "
                                  << state_dir_ << ": " << ec.message());
      return false;
    }
    ::chmod(state_dir_.c_str(), 0700);
  }

  struct stat st {};
  if (::lstat(path_.c_str(), &st) == 0 && S_ISREG(st.st_mode) &&
      st.st_size > 0) {
    const size_t cur_size = static_cast<size_t>(st.st_size);
    if (cur_size >= max_bytes_ || cur_size + line.size() > max_bytes_) {
      if (::rename(path_.c_str(), rotated_path_.c_str()) < 0 &&
          errno != ENOENT) {
        SIDE2_LOG_WARN("audit", "failed to rotate audit log: "
                                    << std::strerror(errno));
      }
    }
  }

  Fd fd(::open(path_.c_str(),
               O_CREAT | O_APPEND | O_WRONLY | O_CLOEXEC | O_NOFOLLOW, 0600));
  if (fd.fd < 0) {
    SIDE2_LOG_WARN("audit", "failed to open audit.jsonl: "
                                << std::strerror(errno));
    return false;
  }
  (void)::fchmod(fd.fd, 0600);

  if (!write_all_fd(fd.fd, line)) {
    SIDE2_LOG_WARN("audit", "failed to write audit.jsonl: "
                                << std::strerror(errno));
    return false;
  }
  return true;
}

} // namespace side2
