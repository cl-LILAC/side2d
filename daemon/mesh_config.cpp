#include "daemon/mesh_config.hpp"
#include "daemon/crypto.hpp"
#include "shared/io.hpp"
#include "shared/protocol.hpp"
#include <algorithm>
#include <cctype>
#include <cerrno>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <filesystem>
#include <mutex>
#include <set>
#include <sstream>
#include <sys/stat.h>
#include <unistd.h>
#include <utility>

namespace side2 {
namespace {
namespace fs = std::filesystem;
using json = nlohmann::json;

std::string strip_trailing_slashes(std::string path) {
  while (path.size() > 1 && path.back() == '/')
    path.pop_back();
  return path;
}

std::string to_lower_ascii(std::string_view sv) {
  std::string out;
  out.reserve(sv.size());
  for (unsigned char c : sv)
    out.push_back(static_cast<char>(std::tolower(c)));
  return out;
}

std::string trim_ascii(std::string_view sv) {
  size_t start = 0;
  while (start < sv.size() &&
         std::isspace(static_cast<unsigned char>(sv[start])))
    ++start;
  size_t end = sv.size();
  while (end > start && std::isspace(static_cast<unsigned char>(sv[end - 1])))
    --end;
  return std::string(sv.substr(start, end - start));
}

bool is_lower_hex_of_len(std::string_view s, size_t expected_len) {
  if (s.size() != expected_len)
    return false;
  for (char c : s) {
    bool ok = (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f');
    if (!ok)
      return false;
  }
  return true;
}

bool is_safe_identifier(std::string_view s, size_t max_len = 128) {
  if (s.empty() || s.size() > max_len)
    return false;
  for (unsigned char c : s) {
    if (c < 0x20 || c == 0x7f)
      return false;
  }
  return true;
}

// Split an identifier into lowercase alphanumeric tokens across punctuation
// separators (_, -, ., /, :, whitespace) AND camelCase transitions.
std::vector<std::string> tokenize_key(std::string_view key) {
  std::vector<std::string> tokens;
  std::string cur;
  auto flush = [&]() {
    if (!cur.empty()) {
      tokens.push_back(std::move(cur));
      cur.clear();
    }
  };
  for (size_t i = 0; i < key.size(); ++i) {
    unsigned char c = static_cast<unsigned char>(key[i]);
    if (!std::isalnum(c)) {
      flush();
      continue;
    }
    if (std::isupper(c) && !cur.empty()) {
      unsigned char prev = static_cast<unsigned char>(key[i - 1]);
      if (std::islower(prev) || std::isdigit(prev)) {
        flush();
      } else if (std::isupper(prev) && i + 1 < key.size() &&
                 std::islower(static_cast<unsigned char>(key[i + 1]))) {
        flush();
      }
    }
    cur.push_back(static_cast<char>(std::tolower(c)));
  }
  flush();
  return tokens;
}

bool has_token(const std::vector<std::string> &tokens, std::string_view needle) {
  for (const auto &t : tokens) {
    if (t == needle)
      return true;
  }
  return false;
}

// Detect `function(` or `function   (` (Lua anonymous/named function syntax).
bool contains_lua_function_syntax(std::string_view lower) {
  static constexpr std::string_view kFunc = "function";
  size_t pos = 0;
  while ((pos = lower.find(kFunc, pos)) != std::string_view::npos) {
    bool left_ok =
        (pos == 0) || !std::isalnum(static_cast<unsigned char>(lower[pos - 1]));
    if (left_ok) {
      size_t i = pos + kFunc.size();
      while (i < lower.size() &&
             std::isspace(static_cast<unsigned char>(lower[i])))
        ++i;
      if (i < lower.size() && lower[i] == '(')
        return true;
      // Also catch `function name(`
      if (i < lower.size() &&
          (std::isalpha(static_cast<unsigned char>(lower[i])) ||
           lower[i] == '_')) {
        while (i < lower.size() &&
               (std::isalnum(static_cast<unsigned char>(lower[i])) ||
                lower[i] == '_' || lower[i] == '.' || lower[i] == ':'))
          ++i;
        while (i < lower.size() &&
               std::isspace(static_cast<unsigned char>(lower[i])))
          ++i;
        if (i < lower.size() && lower[i] == '(')
          return true;
      }
    }
    pos += kFunc.size();
  }
  return false;
}

bool contains_lua_extension(std::string_view lower) {
  static constexpr std::string_view kLua = ".lua";
  size_t pos = 0;
  while ((pos = lower.find(kLua, pos)) != std::string_view::npos) {
    size_t after = pos + kLua.size();
    if (after == lower.size() ||
        !std::isalnum(static_cast<unsigned char>(lower[after])))
      return true;
    pos = after;
  }
  return false;
}

std::optional<std::string> check_denied_key(std::string_view key,
                                            std::string_view ns) {
  if (key.empty() || key.size() > 256)
    return "config key must be 1..256 bytes";
  for (unsigned char c : key) {
    if (c == 0 || c < 0x20 || c == 0x7f)
      return "config key contains control or NUL byte";
  }

  std::string lower = to_lower_ascii(key);

  // Explicit forbidden substrings / filenames / policy keys.
  static constexpr std::string_view kDeniedSubstrings[] = {
      "host.key",
      "host.pub",
      "host.crt",
      "release.key",
      "phone_token",
      "known_peers",
      "trusted_release_keys",
      "trusted_config_keys",
      "auto_update",
      "auto_close_exited",
      "dead_orphan_ttl",
      "dead_kept_ttl",
      "init.lua",
      "fleet.lua",
      "hosts.lua",
      "tokens.json",
      "os.execute",
      "io.popen",
      "loadstring",
      "dofile",
      "loadfile",
  };
  for (std::string_view pat : kDeniedSubstrings) {
    if (lower.find(pat) != std::string::npos)
      return "denylisted config key matches '" + std::string(pat) + "'";
  }
  if (contains_lua_extension(lower))
    return "denylisted .lua config key '" + std::string(key) + "'";

  auto tokens = tokenize_key(key);

  static constexpr std::string_view kDeniedTokens[] = {
      "token",      "tokens",      "secret",     "secrets",
      "password",   "passwd",      "credential", "credentials",
      "privkey",    "reap",        "reaper",     "reaping",
      "hook",       "hooks",       "command",    "commands",
      "cmd",        "exec",        "execute",    "executable",
      "shell",      "script",      "scripts",    "lua",
      "spawn",      "argv",        "updater",    "autoupdate",
      "knownpeers", "truststore",
  };
  for (std::string_view tok : kDeniedTokens) {
    if (has_token(tokens, tok))
      return "denylisted config key token '" + std::string(tok) + "' in '" +
             std::string(key) + "'";
  }

  // Compound secret / trust / policy token combinations.
  if (has_token(tokens, "auto") && has_token(tokens, "update"))
    return "denylisted update policy key '" + std::string(key) + "'";
  if (has_token(tokens, "update") && has_token(tokens, "policy"))
    return "denylisted update policy key '" + std::string(key) + "'";
  if (has_token(tokens, "host") && has_token(tokens, "key"))
    return "denylisted host key pattern '" + std::string(key) + "'";
  if (has_token(tokens, "release") &&
      (has_token(tokens, "key") || has_token(tokens, "keys")))
    return "denylisted release key pattern '" + std::string(key) + "'";
  if (has_token(tokens, "private") && has_token(tokens, "key"))
    return "denylisted private key pattern '" + std::string(key) + "'";
  if (has_token(tokens, "signing") && has_token(tokens, "key"))
    return "denylisted signing key pattern '" + std::string(key) + "'";
  if (has_token(tokens, "trusted") &&
      (has_token(tokens, "key") || has_token(tokens, "keys")))
    return "denylisted trusted key pattern '" + std::string(key) + "'";
  if (has_token(tokens, "dead") && has_token(tokens, "ttl"))
    return "denylisted reap TTL key '" + std::string(key) + "'";

  // Additional strict key denylist for harness_metadata (display metadata only,
  // never launch templates, executables, or command arguments).
  if (ns == kConfigNsHarnessMetadata) {
    static constexpr std::string_view kDeniedHarnessTokens[] = {
        "bin",        "binary",  "program", "path",     "filepath",
        "args",       "template", "launch", "run",      "wrapper",
        "entrypoint", "env",     "cwd",     "workdir",
    };
    for (std::string_view tok : kDeniedHarnessTokens) {
      if (has_token(tokens, tok))
        return "harness_metadata forbids executable/command key '" +
               std::string(key) + "'";
    }
  }

  return std::nullopt;
}

std::optional<std::string> check_denied_string_value(std::string_view val,
                                                     std::string_view ns) {
  if (val.find('\0') != std::string_view::npos)
    return "string value contains NUL byte";

  std::string lower = to_lower_ascii(val);

  if (contains_lua_extension(lower))
    return "string value references .lua file";

  if (contains_lua_function_syntax(lower))
    return "string value contains executable Lua function snippet";

  static constexpr std::string_view kDeniedValueSubstrings[] = {
      "os.execute",
      "io.popen",
      "loadstring",
      "dofile",
      "loadfile",
      "package.loadlib",
      "debug.sethook",
      "debug.getinfo",
      "setfenv",
      "getfenv",
      "-----begin ",
      "private key",
      "host.key",
      "release.key",
      "tokens.json",
      "known_peers.json",
      "trusted_release_keys",
      "trusted_config_keys",
      "phone_token",
  };
  for (std::string_view pat : kDeniedValueSubstrings) {
    if (lower.find(pat) != std::string::npos)
      return "string value matches forbidden pattern '" + std::string(pat) +
             "'";
  }

  if (ns == kConfigNsHarnessMetadata) {
    std::string trimmed = trim_ascii(val);
    if (trimmed.starts_with("/") || trimmed.starts_with("~/") ||
        trimmed.starts_with("./") || trimmed.starts_with("../") ||
        trimmed.starts_with("#!/")) {
      return "harness_metadata forbids executable/filesystem path value";
    }
    static constexpr std::string_view kShellMeta[] = {
        "$(", "${", "`", "&&", "||", ";", "|", "\n", "\r",
    };
    for (std::string_view meta : kShellMeta) {
      if (val.find(meta) != std::string_view::npos)
        return "harness_metadata forbids shell/command syntax in value";
    }
  }

  return std::nullopt;
}

ConfigValidationResult validate_node_recursive(const json &node,
                                               std::string_view ns,
                                               size_t depth) {
  if (node.is_object()) {
    if (depth > kMaxConfigJsonDepth) {
      return {false, "JSON nesting depth exceeds maximum (" +
                         std::to_string(kMaxConfigJsonDepth) + ")"};
    }
    for (const auto &[k, v] : node.items()) {
      if (auto err = check_denied_key(k, ns))
        return {false, *err};

      if (ns == kConfigNsKeybinds && depth == 1) {
        if (v.is_string()) {
          const auto &act = v.get_ref<const std::string &>();
          if (act.empty())
            return {false, "keybinds action string must not be empty"};
        } else if (v.is_array()) {
          if (v.empty())
            return {false, "keybinds action array must not be empty"};
          for (const auto &elem : v) {
            if (!elem.is_string())
              return {false,
                      "keybinds values must be strings or flat arrays of strings"};
            if (elem.get_ref<const std::string &>().empty())
              return {false, "keybinds action array element must not be empty"};
          }
        } else {
          return {false,
                  "keybinds values must be strings or flat arrays of strings"};
        }
      }

      if (v.is_object() || v.is_array()) {
        auto sub = validate_node_recursive(v, ns, depth + 1);
        if (!sub.ok)
          return sub;
      } else {
        auto sub = validate_node_recursive(v, ns, depth);
        if (!sub.ok)
          return sub;
      }
    }
    return {true, {}};
  }

  if (node.is_array()) {
    if (depth > kMaxConfigJsonDepth) {
      return {false, "JSON nesting depth exceeds maximum (" +
                         std::to_string(kMaxConfigJsonDepth) + ")"};
    }
    for (const auto &elem : node) {
      if (elem.is_object() || elem.is_array()) {
        auto sub = validate_node_recursive(elem, ns, depth + 1);
        if (!sub.ok)
          return sub;
      } else {
        auto sub = validate_node_recursive(elem, ns, depth);
        if (!sub.ok)
          return sub;
      }
    }
    return {true, {}};
  }

  if (node.is_string()) {
    if (auto err =
            check_denied_string_value(node.get_ref<const std::string &>(), ns))
      return {false, *err};
    return {true, {}};
  }

  if (node.is_number_float()) {
    if (!std::isfinite(node.get<double>()))
      return {false, "non-finite floating-point value in config"};
    return {true, {}};
  }

  if (node.is_binary())
    return {false, "binary JSON values are not allowed"};

  // null, boolean, signed/unsigned integer are safe declarative primitives.
  return {true, {}};
}

// Strict SAX handler that rejects duplicate object keys and excessive nesting
// depth during parsing without constructing oversized trees.
class StrictJsonSax : public json::json_sax_t {
public:
  explicit StrictJsonSax(size_t max_depth) : max_depth_(max_depth) {}

  bool null() override { return attach(json(nullptr)); }
  bool boolean(bool val) override { return attach(json(val)); }
  bool number_integer(number_integer_t val) override {
    return attach(json(val));
  }
  bool number_unsigned(number_unsigned_t val) override {
    return attach(json(val));
  }
  bool number_float(number_float_t val, const string_t &) override {
    if (!std::isfinite(val)) {
      error = "non-finite float in JSON";
      return false;
    }
    return attach(json(val));
  }
  bool string(string_t &val) override { return attach(json(std::move(val))); }
  bool binary(binary_t &) override {
    error = "binary values not supported in strict JSON";
    return false;
  }

  bool start_object(std::size_t) override {
    if (stack_.size() + 1 > max_depth_) {
      depth_exceeded = true;
      error = "JSON nesting depth exceeds maximum (" +
              std::to_string(max_depth_) + ")";
      return false;
    }
    stack_.push_back(Frame{json::object(), true, {}, false});
    return true;
  }

  bool key(string_t &val) override {
    if (stack_.empty() || !stack_.back().is_object) {
      error = "unexpected object key outside object";
      return false;
    }
    if (stack_.back().value.contains(val)) {
      duplicate_key = true;
      error = "duplicate JSON key: '" + val + "'";
      return false;
    }
    stack_.back().pending_key = std::move(val);
    stack_.back().has_pending_key = true;
    return true;
  }

  bool end_object() override {
    if (stack_.empty() || !stack_.back().is_object) {
      error = "unexpected end_object";
      return false;
    }
    json finished = std::move(stack_.back().value);
    stack_.pop_back();
    return attach(std::move(finished));
  }

  bool start_array(std::size_t) override {
    if (stack_.size() + 1 > max_depth_) {
      depth_exceeded = true;
      error = "JSON nesting depth exceeds maximum (" +
              std::to_string(max_depth_) + ")";
      return false;
    }
    stack_.push_back(Frame{json::array(), false, {}, false});
    return true;
  }

  bool end_array() override {
    if (stack_.empty() || stack_.back().is_object) {
      error = "unexpected end_array";
      return false;
    }
    json finished = std::move(stack_.back().value);
    stack_.pop_back();
    return attach(std::move(finished));
  }

  bool parse_error(std::size_t position, const std::string &last_token,
                   const nlohmann::detail::exception &ex) override {
    if (error.empty()) {
      error = "JSON parse error at byte " + std::to_string(position) +
              " near '" + last_token + "': " + ex.what();
    }
    return false;
  }

  bool has_root{false};
  bool duplicate_key{false};
  bool depth_exceeded{false};
  std::string error;
  json root;

private:
  struct Frame {
    json value;
    bool is_object{false};
    std::string pending_key;
    bool has_pending_key{false};
  };

  bool attach(json &&v) {
    if (stack_.empty()) {
      if (has_root) {
        error = "multiple root JSON values";
        return false;
      }
      root = std::move(v);
      has_root = true;
      return true;
    }
    auto &top = stack_.back();
    if (top.is_object) {
      if (!top.has_pending_key) {
        error = "object value without key";
        return false;
      }
      top.value.emplace(std::move(top.pending_key), std::move(v));
      top.has_pending_key = false;
    } else {
      top.value.push_back(std::move(v));
    }
    return true;
  }

  size_t max_depth_;
  std::vector<Frame> stack_;
};

// Atomic file write with strict mode (0600), fsync, rename, and parent fsync.
void write_file_atomic(const fs::path &path, std::string_view content,
                       mode_t mode) {
  fs::path parent = path.parent_path();
  if (!parent.empty()) {
    std::error_code ec;
    fs::create_directories(parent, ec);
    if (ec)
      throw Problem(ErrorCode::Io, "create_directories failed for " +
                                       parent.string() + ": " + ec.message());
  }

  std::string tmp_path = path.string() + ".tmp." + std::to_string(getpid()) +
                         "." + crypto::random_hex(6);
  Fd fd(open(tmp_path.c_str(),
             O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC | O_NOFOLLOW, mode));
  if (fd.fd < 0)
    throw Problem(ErrorCode::Io,
                  "open temp file " + tmp_path + ": " + strerror(errno));

  auto cleanup_and_throw = [&](const std::string &msg) -> void {
    fd = Fd{};
    unlink(tmp_path.c_str());
    throw Problem(ErrorCode::Io, msg);
  };

  if (fchmod(fd.fd, mode) < 0)
    cleanup_and_throw("fchmod " + tmp_path + ": " + strerror(errno));

  size_t off = 0;
  while (off < content.size()) {
    ssize_t n = write(fd.fd, content.data() + off, content.size() - off);
    if (n < 0 && errno == EINTR)
      continue;
    if (n <= 0)
      cleanup_and_throw("write " + tmp_path + ": " + strerror(errno));
    off += static_cast<size_t>(n);
  }

  if (fsync(fd.fd) < 0)
    cleanup_and_throw("fsync " + tmp_path + ": " + strerror(errno));

  int raw_fd = std::exchange(fd.fd, -1);
  if (close(raw_fd) < 0) {
    unlink(tmp_path.c_str());
    throw Problem(ErrorCode::Io,
                  "close " + tmp_path + ": " + strerror(errno));
  }

  if (rename(tmp_path.c_str(), path.c_str()) < 0) {
    int e = errno;
    unlink(tmp_path.c_str());
    throw Problem(ErrorCode::Io, "rename " + tmp_path + " -> " + path.string() +
                                     ": " + strerror(e));
  }

  if (!parent.empty()) {
    Fd dir_fd(open(parent.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC));
    if (dir_fd.fd >= 0)
      (void)fsync(dir_fd.fd);
  }
}

std::optional<std::string> read_regular_file(const fs::path &path,
                                             size_t max_bytes) {
  Fd fd(open(path.c_str(), O_RDONLY | O_CLOEXEC | O_NOFOLLOW));
  if (fd.fd < 0) {
    if (errno == ENOENT)
      return std::nullopt;
    throw Problem(ErrorCode::Io,
                  "open " + path.string() + ": " + strerror(errno));
  }
  struct stat st {};
  if (fstat(fd.fd, &st) < 0)
    throw Problem(ErrorCode::Io,
                  "fstat " + path.string() + ": " + strerror(errno));
  if (!S_ISREG(st.st_mode))
    throw Problem(ErrorCode::Invalid,
                  "expected regular file at " + path.string());
  if (st.st_size < 0 || static_cast<size_t>(st.st_size) > max_bytes)
    throw Problem(ErrorCode::Limit, "file exceeds size limit: " + path.string());

  std::string out;
  out.reserve(static_cast<size_t>(st.st_size));
  char buf[8192];
  for (;;) {
    ssize_t n = read(fd.fd, buf, sizeof(buf));
    if (n < 0 && errno == EINTR)
      continue;
    if (n < 0)
      throw Problem(ErrorCode::Io,
                    "read " + path.string() + ": " + strerror(errno));
    if (n == 0)
      break;
    if (out.size() + static_cast<size_t>(n) > max_bytes)
      throw Problem(ErrorCode::Limit,
                    "file grew beyond size limit: " + path.string());
    out.append(buf, static_cast<size_t>(n));
  }
  return out;
}

void remove_file_if_exists(const fs::path &path) {
  if (unlink(path.c_str()) < 0 && errno != ENOENT) {
    throw Problem(ErrorCode::Io,
                  "unlink " + path.string() + ": " + strerror(errno));
  }
  fs::path parent = path.parent_path();
  if (!parent.empty()) {
    Fd dir_fd(open(parent.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC));
    if (dir_fd.fd >= 0)
      (void)fsync(dir_fd.fd);
  }
}

void collect_diff_keys(const json &a, const json &b, const std::string &prefix,
                       std::vector<std::string> &out) {
  if (a == b)
    return;
  if (a.is_object() && b.is_object()) {
    std::set<std::string> keys;
    for (const auto &[k, _] : a.items())
      keys.insert(k);
    for (const auto &[k, _] : b.items())
      keys.insert(k);
    for (const auto &k : keys) {
      std::string path = prefix.empty() ? k : (prefix + "." + k);
      bool in_a = a.contains(k);
      bool in_b = b.contains(k);
      if (!in_a || !in_b) {
        out.push_back(std::move(path));
      } else {
        collect_diff_keys(a.at(k), b.at(k), path, out);
      }
    }
    return;
  }
  if (!prefix.empty())
    out.push_back(prefix);
}

bool extract_uint64_strict(const json &obj, const char *field, uint64_t &out,
                           std::string &err) {
  if (!obj.contains(field)) {
    err = std::string("missing required field '") + field + "'";
    return false;
  }
  const auto &v = obj.at(field);
  if (v.is_number_unsigned()) {
    out = v.get<uint64_t>();
    return true;
  }
  if (v.is_number_integer()) {
    int64_t signed_val = v.get<int64_t>();
    if (signed_val >= 0) {
      out = static_cast<uint64_t>(signed_val);
      return true;
    }
  }
  err = std::string("field '") + field + "' must be a non-negative integer";
  return false;
}

bool extract_string_strict(const json &obj, const char *field, std::string &out,
                           std::string &err) {
  if (!obj.contains(field) || !obj.at(field).is_string()) {
    err = std::string("field '") + field + "' must be a string";
    return false;
  }
  out = obj.at(field).get<std::string>();
  return true;
}

// Parse a MeshConfigBundle from an already strictly-parsed JSON object.
struct BundleExtractResult {
  bool ok{false};
  ConfigApplyStatus fail_status{ConfigApplyStatus::InvalidFormat};
  std::string error;
  MeshConfigBundle bundle;
};

BundleExtractResult extract_bundle_from_json(const json &root) {
  BundleExtractResult res;
  if (!root.is_object()) {
    res.error = "config bundle root must be a JSON object";
    return res;
  }

  static const std::set<std::string_view> kAllowedEnvelopeKeys = {
      "schema_version", "ns",         "revision",  "parent_sha256",
      "issued_at_ms",   "expires_at_ms", "key_id", "publisher",
      "data",           "sha256",     "ed25519_sig",
  };
  for (const auto &[k, _] : root.items()) {
    if (kAllowedEnvelopeKeys.find(k) == kAllowedEnvelopeKeys.end()) {
      res.error = "unexpected bundle envelope field '" + k + "'";
      return res;
    }
  }

  uint64_t schema_ver = 0;
  if (!extract_uint64_strict(root, "schema_version", schema_ver, res.error))
    return res;
  if (schema_ver != kMeshConfigSchemaVersion) {
    res.error = "unsupported schema_version: " + std::to_string(schema_ver);
    return res;
  }
  res.bundle.schema_version = static_cast<uint32_t>(schema_ver);

  if (!extract_string_strict(root, "ns", res.bundle.ns, res.error))
    return res;
  if (!is_allowed_config_namespace(res.bundle.ns)) {
    res.fail_status = ConfigApplyStatus::SchemaRejected;
    res.error = "unknown config namespace '" + res.bundle.ns + "'";
    return res;
  }

  if (!extract_uint64_strict(root, "revision", res.bundle.revision, res.error))
    return res;
  if (res.bundle.revision == 0) {
    res.error = "bundle revision must be >= 1";
    return res;
  }

  if (!extract_string_strict(root, "parent_sha256", res.bundle.parent_sha256,
                             res.error))
    return res;
  if (res.bundle.revision == 1) {
    if (!res.bundle.parent_sha256.empty()) {
      res.error = "revision 1 bundle must have empty parent_sha256";
      return res;
    }
  } else {
    if (!is_lower_hex_of_len(res.bundle.parent_sha256, 64)) {
      res.error =
          "revision > 1 bundle must have 64-char lowercase hex parent_sha256";
      return res;
    }
  }

  if (!extract_uint64_strict(root, "issued_at_ms", res.bundle.issued_at_ms,
                             res.error))
    return res;
  if (!extract_uint64_strict(root, "expires_at_ms", res.bundle.expires_at_ms,
                             res.error))
    return res;
  if (res.bundle.issued_at_ms == 0 ||
      res.bundle.expires_at_ms <= res.bundle.issued_at_ms) {
    res.error = "bundle expires_at_ms must be greater than issued_at_ms (> 0)";
    return res;
  }

  if (!extract_string_strict(root, "key_id", res.bundle.key_id, res.error))
    return res;
  if (!is_safe_identifier(res.bundle.key_id)) {
    res.error = "invalid bundle key_id";
    return res;
  }

  if (!extract_string_strict(root, "publisher", res.bundle.publisher, res.error))
    return res;
  if (!is_safe_identifier(res.bundle.publisher)) {
    res.error = "invalid bundle publisher";
    return res;
  }

  if (!root.contains("data") || !root.at("data").is_object()) {
    res.fail_status = ConfigApplyStatus::SchemaRejected;
    res.error = "bundle 'data' field must be a JSON object";
    return res;
  }
  res.bundle.data = root.at("data");

  if (!extract_string_strict(root, "sha256", res.bundle.sha256, res.error))
    return res;
  if (!is_lower_hex_of_len(res.bundle.sha256, 64)) {
    res.fail_status = ConfigApplyStatus::InvalidSignature;
    res.error = "bundle sha256 must be 64 lowercase hex characters";
    return res;
  }

  if (!extract_string_strict(root, "ed25519_sig", res.bundle.ed25519_sig,
                             res.error))
    return res;
  if (!is_lower_hex_of_len(res.bundle.ed25519_sig, 128)) {
    res.fail_status = ConfigApplyStatus::InvalidSignature;
    res.error = "bundle ed25519_sig must be 128 lowercase hex characters";
    return res;
  }

  res.ok = true;
  return res;
}

json conflict_to_json(const ConfigConflict &c) {
  return json{
      {"ns", c.ns},
      {"current_revision", c.current_revision},
      {"current_sha256", c.current_sha256},
      {"incoming_revision", c.incoming_revision},
      {"incoming_sha256", c.incoming_sha256},
      {"incoming_parent_sha256", c.incoming_parent_sha256},
      {"incoming_publisher", c.incoming_publisher},
      {"incoming_key_id", c.incoming_key_id},
      {"diff_keys", c.diff_keys},
  };
}

std::optional<ConfigConflict> conflict_from_json(const json &j) {
  if (!j.is_object())
    return std::nullopt;
  try {
    ConfigConflict c;
    c.ns = j.at("ns").get<std::string>();
    if (!is_allowed_config_namespace(c.ns))
      return std::nullopt;
    c.current_revision = j.at("current_revision").get<uint64_t>();
    c.current_sha256 = j.at("current_sha256").get<std::string>();
    c.incoming_revision = j.at("incoming_revision").get<uint64_t>();
    c.incoming_sha256 = j.at("incoming_sha256").get<std::string>();
    c.incoming_parent_sha256 = j.value("incoming_parent_sha256", std::string{});
    c.incoming_publisher = j.value("incoming_publisher", std::string{});
    c.incoming_key_id = j.value("incoming_key_id", std::string{});
    if (j.contains("diff_keys") && j.at("diff_keys").is_array())
      c.diff_keys = j.at("diff_keys").get<std::vector<std::string>>();
    return c;
  } catch (...) {
    return std::nullopt;
  }
}

std::string unescape_inline_newlines(std::string_view raw) {
  std::string out;
  out.reserve(raw.size());
  for (size_t i = 0; i < raw.size(); ++i) {
    if (raw[i] == '\\' && i + 1 < raw.size() && raw[i + 1] == 'n') {
      out.push_back('\n');
      ++i;
    } else {
      out.push_back(raw[i]);
    }
  }
  return out;
}

std::string normalize_pubkey_pem(std::string_view raw) {
  std::string s = trim_ascii(raw);
  if (s.empty())
    throw Problem(ErrorCode::Invalid, "empty public key");
  if (s.find("-----BEGIN ") == std::string::npos) {
    // Allow raw base64 SPKI single-line entry; wrap into PEM.
    std::string pem = "-----BEGIN PUBLIC KEY-----\n";
    for (size_t i = 0; i < s.size(); i += 64) {
      pem.append(s.substr(i, std::min<size_t>(64, s.size() - i)));
      pem.push_back('\n');
    }
    pem += "-----END PUBLIC KEY-----\n";
    s = std::move(pem);
  } else if (s.back() != '\n') {
    s.push_back('\n');
  }
  // Strictly verify it parses as an Ed25519 SPKI public key.
  (void)spki_fingerprint_from_pubkey_pem(s);
  return s;
}

} // namespace

// ---------------------------------------------------------------------------
// Public validation, strict JSON parsing, signing, and key-loading helpers
// ---------------------------------------------------------------------------

StrictJsonParseResult parse_json_strict(std::string_view input,
                                        size_t max_bytes, size_t max_depth) {
  StrictJsonParseResult res;
  if (input.size() > max_bytes) {
    res.size_exceeded = true;
    res.error = "JSON payload exceeds maximum size (" +
                std::to_string(max_bytes) + " bytes)";
    return res;
  }
  if (input.empty()) {
    res.error = "empty JSON payload";
    return res;
  }

  StrictJsonSax sax(max_depth);
  bool parsed = json::sax_parse(input.begin(), input.end(), &sax,
                                json::input_format_t::json, /*strict=*/true);
  if (!parsed || !sax.has_root) {
    res.duplicate_key = sax.duplicate_key;
    res.depth_exceeded = sax.depth_exceeded;
    res.error = sax.error.empty() ? "invalid JSON syntax" : sax.error;
    return res;
  }

  res.ok = true;
  res.value = std::move(sax.root);
  return res;
}

bool is_allowed_config_namespace(std::string_view ns) {
  return ns == kConfigNsUiDefaults || ns == kConfigNsKeybinds ||
         ns == kConfigNsHarnessMetadata;
}

const std::vector<std::string> &allowed_config_namespaces() {
  static const std::vector<std::string> kNamespaces = {
      std::string(kConfigNsUiDefaults),
      std::string(kConfigNsKeybinds),
      std::string(kConfigNsHarnessMetadata),
  };
  return kNamespaces;
}

ConfigValidationResult validate_config_bundle_data(std::string_view ns,
                                                   const json &data) {
  if (!is_allowed_config_namespace(ns))
    return {false, "unknown config namespace '" + std::string(ns) + "'"};

  if (!data.is_object())
    return {false, "config bundle data must be a JSON object"};

  std::string serialized;
  try {
    serialized = data.dump(-1, ' ', false, json::error_handler_t::strict);
  } catch (const std::exception &e) {
    return {false, std::string("config bundle data serialization failed: ") +
                       e.what()};
  }
  if (serialized.size() > kMaxConfigBundleBytes) {
    return {false, "config bundle data exceeds maximum size (" +
                       std::to_string(kMaxConfigBundleBytes) + " bytes)"};
  }

  return validate_node_recursive(data, ns, /*depth=*/1);
}

std::string canonical_unsigned_bundle_json(const MeshConfigBundle &bundle) {
  json unsigned_obj = {
      {"schema_version", bundle.schema_version},
      {"ns", bundle.ns},
      {"revision", bundle.revision},
      {"parent_sha256", bundle.parent_sha256},
      {"issued_at_ms", bundle.issued_at_ms},
      {"expires_at_ms", bundle.expires_at_ms},
      {"key_id", bundle.key_id},
      {"publisher", bundle.publisher},
      {"data", bundle.data},
  };
  return unsigned_obj.dump(-1, ' ', false, json::error_handler_t::strict);
}

json bundle_to_json(const MeshConfigBundle &bundle) {
  return json{
      {"schema_version", bundle.schema_version},
      {"ns", bundle.ns},
      {"revision", bundle.revision},
      {"parent_sha256", bundle.parent_sha256},
      {"issued_at_ms", bundle.issued_at_ms},
      {"expires_at_ms", bundle.expires_at_ms},
      {"key_id", bundle.key_id},
      {"publisher", bundle.publisher},
      {"data", bundle.data},
      {"sha256", bundle.sha256},
      {"ed25519_sig", bundle.ed25519_sig},
  };
}

std::string bundle_to_json_string(const MeshConfigBundle &bundle) {
  return bundle_to_json(bundle).dump(-1, ' ', false,
                                     json::error_handler_t::strict);
}

void sign_config_bundle(MeshConfigBundle &bundle, std::string_view priv_key_pem,
                        std::string_view key_id) {
  if (bundle.schema_version != kMeshConfigSchemaVersion)
    throw Problem(ErrorCode::Invalid, "unsupported config schema_version");
  if (!is_safe_identifier(key_id))
    throw Problem(ErrorCode::Invalid, "invalid signing key_id");
  if (!is_safe_identifier(bundle.publisher))
    throw Problem(ErrorCode::Invalid, "invalid bundle publisher");
  if (bundle.revision == 0)
    throw Problem(ErrorCode::Invalid, "bundle revision must be >= 1");
  if (bundle.revision == 1 && !bundle.parent_sha256.empty())
    throw Problem(ErrorCode::Invalid,
                  "revision 1 bundle must have empty parent_sha256");
  if (bundle.revision > 1 && !is_lower_hex_of_len(bundle.parent_sha256, 64))
    throw Problem(ErrorCode::Invalid,
                  "revision > 1 bundle must have 64-char hex parent_sha256");
  if (bundle.issued_at_ms == 0 || bundle.expires_at_ms <= bundle.issued_at_ms)
    throw Problem(ErrorCode::Invalid,
                  "bundle expires_at_ms must exceed issued_at_ms (> 0)");

  auto valid = validate_config_bundle_data(bundle.ns, bundle.data);
  if (!valid.ok)
    throw Problem(ErrorCode::Invalid,
                  "bundle data failed validation: " + valid.reason);

  bundle.key_id = std::string(key_id);
  std::string canonical = canonical_unsigned_bundle_json(bundle);
  if (canonical.size() > kMaxConfigBundleBytes)
    throw Problem(ErrorCode::Limit,
                  "canonical unsigned bundle exceeds 256 KiB limit");

  bundle.sha256 = crypto::sha256_hex(canonical);

  HostIdentity signer;
  signer.private_key_pem = std::string(priv_key_pem);
  auto sig = signer.ed25519_sign(kConfigBundleSignDomain, canonical);
  bundle.ed25519_sig = crypto::hex_encode(std::span<const uint8_t>(sig));

  if (bundle_to_json_string(bundle).size() > kMaxConfigBundleBytes)
    throw Problem(ErrorCode::Limit, "signed config bundle exceeds 256 KiB limit");
}

std::map<std::string, std::string>
parse_trusted_config_keys(std::string_view content) {
  std::map<std::string, std::string> keys;
  std::string trimmed = trim_ascii(content);
  if (trimmed.empty())
    return keys;

  auto insert_key = [&](const std::string &kid, std::string_view pem_raw) {
    if (!is_safe_identifier(kid))
      throw Problem(ErrorCode::Invalid, "invalid trusted key_id '" + kid + "'");
    std::string pem = normalize_pubkey_pem(pem_raw);
    auto [it, inserted] = keys.emplace(kid, std::move(pem));
    if (!inserted)
      throw Problem(ErrorCode::Invalid,
                    "duplicate trusted key_id '" + kid + "'");
  };

  if (trimmed.front() == '{' || trimmed.front() == '[') {
    auto parsed = parse_json_strict(trimmed, kMaxConfigBundleBytes, 4);
    if (!parsed.ok)
      throw Problem(ErrorCode::Invalid,
                    "invalid trusted keys JSON: " + parsed.error);

    const json &root = parsed.value;
    auto parse_array = [&](const json &arr) {
      for (const auto &entry : arr) {
        if (!entry.is_object() || !entry.contains("key_id") ||
            !entry.at("key_id").is_string() || !entry.contains("pubkey_pem") ||
            !entry.at("pubkey_pem").is_string()) {
          throw Problem(ErrorCode::Invalid,
                        "trusted keys JSON array entry requires string key_id "
                        "and pubkey_pem");
        }
        insert_key(entry.at("key_id").get<std::string>(),
                   entry.at("pubkey_pem").get<std::string>());
      }
    };

    if (root.is_array()) {
      parse_array(root);
      return keys;
    }

    if (root.contains("keys")) {
      const json &knode = root.at("keys");
      if (knode.is_object()) {
        for (const auto &[kid, val] : knode.items()) {
          if (!val.is_string())
            throw Problem(ErrorCode::Invalid,
                          "trusted key value for '" + kid + "' must be string");
          insert_key(kid, val.get<std::string>());
        }
        return keys;
      }
      if (knode.is_array()) {
        parse_array(knode);
        return keys;
      }
      throw Problem(ErrorCode::Invalid,
                    "trusted keys JSON 'keys' field must be object or array");
    }

    for (const auto &[kid, val] : root.items()) {
      if (!val.is_string())
        throw Problem(ErrorCode::Invalid,
                      "trusted key value for '" + kid + "' must be string");
      insert_key(kid, val.get<std::string>());
    }
    return keys;
  }

  // Line / tagged-PEM format.
  std::istringstream in(trimmed);
  std::string line;
  std::string pending_key_id;
  bool in_pem = false;
  std::string pem_buf;

  auto parse_key_id_directive = [](std::string_view sv) -> std::optional<std::string> {
    std::string t = trim_ascii(sv);
    if (t.starts_with("#"))
      t = trim_ascii(std::string_view(t).substr(1));
    if (t.size() >= 2 && t.front() == '[' && t.back() == ']') {
      std::string id = trim_ascii(std::string_view(t).substr(1, t.size() - 2));
      if (!id.empty())
        return id;
    }
    std::string lower = to_lower_ascii(t);
    if (lower.starts_with("key_id:") || lower.starts_with("key_id=")) {
      std::string id = trim_ascii(std::string_view(t).substr(7));
      if (!id.empty())
        return id;
    }
    return std::nullopt;
  };

  while (std::getline(in, line)) {
    if (!line.empty() && line.back() == '\r')
      line.pop_back();
    std::string t = trim_ascii(line);

    if (in_pem) {
      pem_buf += line;
      pem_buf.push_back('\n');
      if (t == "-----END PUBLIC KEY-----") {
        std::string pem = normalize_pubkey_pem(pem_buf);
        std::string kid = pending_key_id.empty()
                              ? short_fingerprint(
                                    spki_fingerprint_from_pubkey_pem(pem))
                              : pending_key_id;
        insert_key(kid, pem);
        pending_key_id.clear();
        pem_buf.clear();
        in_pem = false;
      }
      continue;
    }

    if (t.empty())
      continue;

    if (auto dir_id = parse_key_id_directive(t)) {
      pending_key_id = *dir_id;
      continue;
    }

    if (t.front() == '#')
      continue;

    if (t == "-----BEGIN PUBLIC KEY-----") {
      in_pem = true;
      pem_buf = "-----BEGIN PUBLIC KEY-----\n";
      continue;
    }

    // Single-line `<key_id> <base64-spki-or-escaped-pem>` or `<key_id>=<val>`.
    size_t sep = t.find_first_of(" \t=");
    if (sep == std::string::npos)
      throw Problem(ErrorCode::Invalid,
                    "malformed trusted_config_keys line: '" + t + "'");
    std::string kid = trim_ascii(std::string_view(t).substr(0, sep));
    std::string val = trim_ascii(std::string_view(t).substr(sep + 1));
    if (val.empty())
      throw Problem(ErrorCode::Invalid,
                    "missing key material for key_id '" + kid + "'");
    val = unescape_inline_newlines(val);
    insert_key(kid, val);
    pending_key_id.clear();
  }

  if (in_pem)
    throw Problem(ErrorCode::Invalid,
                  "unterminated PEM block in trusted config keys");

  return keys;
}

std::string_view config_apply_status_name(ConfigApplyStatus status) {
  switch (status) {
  case ConfigApplyStatus::Applied:
    return "applied";
  case ConfigApplyStatus::SyncDisabled:
    return "sync_disabled";
  case ConfigApplyStatus::InvalidFormat:
    return "invalid_format";
  case ConfigApplyStatus::SchemaRejected:
    return "schema_rejected";
  case ConfigApplyStatus::Expired:
    return "expired";
  case ConfigApplyStatus::UntrustedKey:
    return "untrusted_key";
  case ConfigApplyStatus::InvalidSignature:
    return "invalid_signature";
  case ConfigApplyStatus::StaleRevision:
    return "stale_revision";
  case ConfigApplyStatus::Conflict:
    return "conflict";
  case ConfigApplyStatus::IoError:
    return "io_error";
  }
  return "invalid_format";
}

// ---------------------------------------------------------------------------
// MeshConfigStore
// ---------------------------------------------------------------------------

struct MeshConfigStore::Impl {
  std::string state_dir;
  std::string config_dir;
  mutable std::mutex mu;

  std::map<std::string, std::string> trusted_keys;
  std::string trusted_keys_source;

  std::map<std::string, json> local_overrides;
  std::map<std::string, MeshConfigBundle> active;
  std::map<std::string, MeshConfigBundle> last_good;
  std::map<std::string, ConfigConflict> conflicts;

  fs::path mesh_config_dir() const {
    return fs::path(state_dir) / "mesh_config";
  }

  fs::path active_path(std::string_view ns) const {
    return mesh_config_dir() / (std::string(ns) + ".json");
  }

  fs::path last_good_path(std::string_view ns) const {
    return mesh_config_dir() / (std::string(ns) + ".last_good.json");
  }

  fs::path conflict_path(std::string_view ns) const {
    return mesh_config_dir() / (std::string(ns) + ".conflict.json");
  }

  fs::path trusted_config_keys_path() const {
    return fs::path(config_dir) / "trusted_config_keys.pub";
  }

  fs::path trusted_release_keys_path() const {
    return fs::path(config_dir) / "trusted_release_keys.pub";
  }

  fs::path local_overrides_path() const {
    return fs::path(config_dir) / "local_overrides.json";
  }

  void ensure_storage_dirs_locked() const {
    private_directory(state_dir);
    private_directory(mesh_config_dir().string());
  }

  void load_trusted_keys_locked() {
    trusted_keys.clear();
    trusted_keys_source.clear();

    if (const char *env_cfg = std::getenv("SIDE2_TRUSTED_CONFIG_KEYS");
        env_cfg && env_cfg[0] != '\0') {
      fs::path ep(env_cfg);
      auto raw = read_regular_file(ep, kMaxConfigBundleBytes);
      if (raw) {
        trusted_keys = parse_trusted_config_keys(*raw);
        trusted_keys_source = ep.string();
        return;
      }
    }

    if (!config_dir.empty()) {
      fs::path primary = trusted_config_keys_path();
      auto raw = read_regular_file(primary, kMaxConfigBundleBytes);
      if (raw) {
        trusted_keys = parse_trusted_config_keys(*raw);
        trusted_keys_source = primary.string();
        return;
      }

      fs::path fallback = trusted_release_keys_path();
      auto fb_raw = read_regular_file(fallback, kMaxConfigBundleBytes);
      if (fb_raw) {
        trusted_keys = parse_trusted_config_keys(*fb_raw);
        trusted_keys_source = fallback.string();
        return;
      }
    }

    if (const char *env_rel = std::getenv("SIDE2_TRUSTED_RELEASE_KEYS");
        env_rel && env_rel[0] != '\0') {
      fs::path ep(env_rel);
      auto raw = read_regular_file(ep, kMaxConfigBundleBytes);
      if (raw) {
        trusted_keys = parse_trusted_config_keys(*raw);
        trusted_keys_source = ep.string();
      }
    }
  }

  void load_local_overrides_locked() {
    local_overrides.clear();
    if (config_dir.empty())
      return;

    fs::path p = local_overrides_path();
    auto raw = read_regular_file(p, kMaxConfigBundleBytes);
    if (!raw)
      return;

    auto parsed =
        parse_json_strict(*raw, kMaxConfigBundleBytes, kMaxConfigJsonDepth + 1);
    if (!parsed.ok) {
      throw Problem(ErrorCode::Invalid,
                    "failed to parse local_overrides.json: " + parsed.error);
    }
    if (!parsed.value.is_object()) {
      throw Problem(ErrorCode::Invalid,
                    "local_overrides.json root must be a JSON object");
    }

    for (const auto &[ns, obj] : parsed.value.items()) {
      if (!is_allowed_config_namespace(ns)) {
        throw Problem(ErrorCode::Invalid,
                      "unknown namespace in local_overrides.json: '" + ns + "'");
      }
      if (!obj.is_object()) {
        throw Problem(ErrorCode::Invalid,
                      "local_overrides.json entry for '" + ns +
                          "' must be a JSON object");
      }
      local_overrides[ns] = obj;
    }
  }

  std::optional<MeshConfigBundle>
  load_persisted_bundle(const fs::path &path, std::string_view expected_ns) {
    auto raw = read_regular_file(path, kMaxConfigBundleBytes);
    if (!raw)
      return std::nullopt;

    auto parsed =
        parse_json_strict(*raw, kMaxConfigBundleBytes, kMaxConfigJsonDepth + 1);
    if (!parsed.ok)
      throw Problem(ErrorCode::Invalid,
                    "corrupt persisted bundle " + path.string() + ": " +
                        parsed.error);

    auto extracted = extract_bundle_from_json(parsed.value);
    if (!extracted.ok)
      throw Problem(ErrorCode::Invalid,
                    "invalid persisted bundle " + path.string() + ": " +
                        extracted.error);
    if (extracted.bundle.ns != expected_ns)
      throw Problem(ErrorCode::Invalid,
                    "persisted bundle namespace mismatch in " + path.string());

    auto valid =
        validate_config_bundle_data(extracted.bundle.ns, extracted.bundle.data);
    if (!valid.ok)
      throw Problem(ErrorCode::Invalid,
                    "persisted bundle failed schema validation in " +
                        path.string() + ": " + valid.reason);

    std::string canonical = canonical_unsigned_bundle_json(extracted.bundle);
    std::string computed_sha = crypto::sha256_hex(canonical);
    if (!crypto::constant_time_equal(computed_sha, extracted.bundle.sha256))
      throw Problem(ErrorCode::Invalid,
                    "persisted bundle sha256 mismatch in " + path.string());

    return std::move(extracted.bundle);
  }

  EffectiveConfig effective_config_locked(std::string_view ns) const {
    EffectiveConfig out;
    out.ns = std::string(ns);
    out.data = json::object();

    auto it_active = active.find(out.ns);
    if (it_active != active.end()) {
      const auto &b = it_active->second;
      std::string mesh_origin =
          "mesh:" + b.publisher + ":rev" + std::to_string(b.revision);
      for (const auto &[k, v] : b.data.items()) {
        out.data[k] = v;
        out.origins[k] = mesh_origin;
      }
    }

    auto it_ov = local_overrides.find(out.ns);
    if (it_ov != local_overrides.end()) {
      for (const auto &[k, v] : it_ov->second.items()) {
        out.data[k] = v;
        out.origins[k] = "local_override";
      }
    }
    return out;
  }
};

MeshConfigStore::MeshConfigStore(std::string state_dir, std::string config_dir)
    : impl_(std::make_unique<Impl>()) {
  impl_->state_dir = strip_trailing_slashes(std::move(state_dir));
  impl_->config_dir = strip_trailing_slashes(std::move(config_dir));
}

MeshConfigStore::~MeshConfigStore() = default;
MeshConfigStore::MeshConfigStore(MeshConfigStore &&) noexcept = default;
MeshConfigStore &
MeshConfigStore::operator=(MeshConfigStore &&) noexcept = default;

MeshConfigStore MeshConfigStore::open(const std::string &state_dir,
                                      const std::string &config_dir) {
  MeshConfigStore store(state_dir, config_dir);
  store.load();
  return store;
}

void MeshConfigStore::load() {
  std::lock_guard<std::mutex> lock(impl_->mu);
  impl_->active.clear();
  impl_->last_good.clear();
  impl_->conflicts.clear();

  impl_->load_trusted_keys_locked();
  impl_->load_local_overrides_locked();

  if (impl_->state_dir.empty())
    return;

  for (const auto &ns : allowed_config_namespaces()) {
    if (auto b = impl_->load_persisted_bundle(impl_->active_path(ns), ns))
      impl_->active.emplace(ns, std::move(*b));
    if (auto lg = impl_->load_persisted_bundle(impl_->last_good_path(ns), ns))
      impl_->last_good.emplace(ns, std::move(*lg));
    if (auto raw_c = read_regular_file(impl_->conflict_path(ns),
                                       kMaxConfigBundleBytes)) {
      auto parsed = parse_json_strict(*raw_c, kMaxConfigBundleBytes, 4);
      if (parsed.ok) {
        if (auto c = conflict_from_json(parsed.value))
          impl_->conflicts.emplace(ns, std::move(*c));
      }
    }
  }
}

void MeshConfigStore::reload_trusted_keys() {
  std::lock_guard<std::mutex> lock(impl_->mu);
  impl_->load_trusted_keys_locked();
}

void MeshConfigStore::reload_local_overrides() {
  std::lock_guard<std::mutex> lock(impl_->mu);
  impl_->load_local_overrides_locked();
}

void MeshConfigStore::add_trusted_key(std::string key_id,
                                      std::string pubkey_pem) {
  if (!is_safe_identifier(key_id))
    throw Problem(ErrorCode::Invalid, "invalid key_id");
  std::string normalized = normalize_pubkey_pem(pubkey_pem);
  std::lock_guard<std::mutex> lock(impl_->mu);
  impl_->trusted_keys[std::move(key_id)] = std::move(normalized);
}

bool MeshConfigStore::sync_enabled() {
  const char *env = std::getenv("SIDE2_MESH_CONFIG_SYNC");
  if (!env || env[0] == '\0')
    return true;
  std::string v = to_lower_ascii(trim_ascii(env));
  if (v == "0" || v == "false" || v == "off" || v == "no")
    return false;
  return true;
}

ConfigApplyResult
MeshConfigStore::verify_and_apply(std::string_view bundle_json_str,
                                  uint64_t now_ms, bool force_resolve) {
  ConfigApplyResult res;

  if (!sync_enabled()) {
    res.status = ConfigApplyStatus::SyncDisabled;
    res.message = "sync_disabled";
    return res;
  }

  // Enforce raw byte size limit before parsing.
  if (bundle_json_str.size() > kMaxConfigBundleBytes) {
    res.status = ConfigApplyStatus::SchemaRejected;
    res.message = "config bundle exceeds 256 KiB limit";
    return res;
  }

  // Strict JSON parse: rejects duplicate keys anywhere and excessive nesting.
  // Outer envelope adds 1 container level above `data` (max 12 inside `data`).
  auto parsed = parse_json_strict(bundle_json_str, kMaxConfigBundleBytes,
                                  kMaxConfigJsonDepth + 1);
  if (!parsed.ok) {
    res.status = parsed.depth_exceeded || parsed.size_exceeded
                     ? ConfigApplyStatus::SchemaRejected
                     : ConfigApplyStatus::InvalidFormat;
    res.message = parsed.error;
    return res;
  }

  auto extracted = extract_bundle_from_json(parsed.value);
  if (!extracted.ok) {
    res.status = extracted.fail_status;
    res.message = extracted.error;
    return res;
  }
  MeshConfigBundle &bundle = extracted.bundle;

  // Schema & hard denylist validation.
  auto valid = validate_config_bundle_data(bundle.ns, bundle.data);
  if (!valid.ok) {
    res.status = ConfigApplyStatus::SchemaRejected;
    res.message = valid.reason;
    return res;
  }

  // Canonical digest verification.
  std::string canonical = canonical_unsigned_bundle_json(bundle);
  std::string computed_sha = crypto::sha256_hex(canonical);
  if (!crypto::constant_time_equal(computed_sha, bundle.sha256)) {
    res.status = ConfigApplyStatus::InvalidSignature;
    res.message = "bundle sha256 does not match canonical unsigned payload";
    return res;
  }

  auto sig_bytes = crypto::hex_decode(bundle.ed25519_sig);
  if (!sig_bytes || sig_bytes->size() != 64) {
    res.status = ConfigApplyStatus::InvalidSignature;
    res.message = "malformed ed25519_sig hex encoding";
    return res;
  }

  std::lock_guard<std::mutex> lock(impl_->mu);

  // Trusted signing key lookup.
  auto key_it = impl_->trusted_keys.find(bundle.key_id);
  if (key_it == impl_->trusted_keys.end()) {
    res.status = ConfigApplyStatus::UntrustedKey;
    res.message = "untrusted or unknown key_id '" + bundle.key_id + "'";
    return res;
  }

  // Ed25519 signature verification over canonical unsigned JSON with domain
  // "config-bundle-v1".
  if (!HostIdentity::ed25519_verify(key_it->second, kConfigBundleSignDomain,
                                    canonical,
                                    std::span<const uint8_t>(*sig_bytes))) {
    res.status = ConfigApplyStatus::InvalidSignature;
    res.message = "Ed25519 signature verification failed";
    return res;
  }

  // Expiry check (strict: expired at or after expires_at_ms).
  if (now_ms >= bundle.expires_at_ms) {
    res.status = ConfigApplyStatus::Expired;
    res.message = "config bundle expired";
    return res;
  }

  // Monotonic revision & divergent parent check.
  auto cur_it = impl_->active.find(bundle.ns);
  if (cur_it != impl_->active.end()) {
    const MeshConfigBundle &current = cur_it->second;
    if (bundle.revision <= current.revision) {
      res.status = ConfigApplyStatus::StaleRevision;
      res.message = "incoming revision " + std::to_string(bundle.revision) +
                    " is not greater than active revision " +
                    std::to_string(current.revision);
      return res;
    }

    if (!force_resolve && bundle.parent_sha256 != current.sha256) {
      ConfigConflict conflict;
      conflict.ns = bundle.ns;
      conflict.current_revision = current.revision;
      conflict.current_sha256 = current.sha256;
      conflict.incoming_revision = bundle.revision;
      conflict.incoming_sha256 = bundle.sha256;
      conflict.incoming_parent_sha256 = bundle.parent_sha256;
      conflict.incoming_publisher = bundle.publisher;
      conflict.incoming_key_id = bundle.key_id;
      collect_diff_keys(current.data, bundle.data, "", conflict.diff_keys);

      try {
        impl_->ensure_storage_dirs_locked();
        write_file_atomic(impl_->conflict_path(bundle.ns),
                          conflict_to_json(conflict).dump(2) + "\n", 0600);
      } catch (const std::exception &e) {
        res.status = ConfigApplyStatus::IoError;
        res.message =
            std::string("failed to persist conflict metadata: ") + e.what();
        return res;
      }

      impl_->conflicts[bundle.ns] = conflict;
      res.status = ConfigApplyStatus::Conflict;
      res.message = "divergent parent_sha256 detected; manual resolution "
                    "required";
      res.conflict = std::move(conflict);
      return res;
    }
  }

  // Atomic apply: archive previous bundle as last_good, persist new active
  // bundle with 0600 temp + fsync + rename, clear any pending conflict.
  try {
    impl_->ensure_storage_dirs_locked();
    if (cur_it != impl_->active.end()) {
      std::string prev_json = bundle_to_json(cur_it->second).dump(2) + "\n";
      write_file_atomic(impl_->last_good_path(bundle.ns), prev_json, 0600);
    }
    std::string next_json = bundle_to_json(bundle).dump(2) + "\n";
    write_file_atomic(impl_->active_path(bundle.ns), next_json, 0600);
    remove_file_if_exists(impl_->conflict_path(bundle.ns));
  } catch (const std::exception &e) {
    res.status = ConfigApplyStatus::IoError;
    res.message = std::string("failed to persist config bundle: ") + e.what();
    return res;
  }

  if (cur_it != impl_->active.end())
    impl_->last_good[bundle.ns] = cur_it->second;
  impl_->conflicts.erase(bundle.ns);
  impl_->active[bundle.ns] = bundle;

  res.status = ConfigApplyStatus::Applied;
  res.message = "applied";
  res.applied = std::move(bundle);
  return res;
}

EffectiveConfig MeshConfigStore::effective_config(std::string_view ns) const {
  if (!is_allowed_config_namespace(ns))
    throw Problem(ErrorCode::Invalid,
                  "unknown config namespace '" + std::string(ns) + "'");
  std::lock_guard<std::mutex> lock(impl_->mu);
  return impl_->effective_config_locked(ns);
}

bool MeshConfigStore::rollback(std::string_view ns, std::string *error) {
  if (!is_allowed_config_namespace(ns)) {
    if (error)
      *error = "unknown config namespace '" + std::string(ns) + "'";
    return false;
  }

  std::lock_guard<std::mutex> lock(impl_->mu);
  std::string key(ns);
  auto lg_it = impl_->last_good.find(key);
  if (lg_it == impl_->last_good.end()) {
    if (error)
      *error = "no last_good bundle available for namespace '" + key + "'";
    return false;
  }

  MeshConfigBundle restored = lg_it->second;
  try {
    impl_->ensure_storage_dirs_locked();
    write_file_atomic(impl_->active_path(key),
                      bundle_to_json(restored).dump(2) + "\n", 0600);
    remove_file_if_exists(impl_->last_good_path(key));
    remove_file_if_exists(impl_->conflict_path(key));
  } catch (const std::exception &e) {
    if (error)
      *error = std::string("rollback I/O failure: ") + e.what();
    return false;
  }

  impl_->active[key] = std::move(restored);
  impl_->last_good.erase(lg_it);
  impl_->conflicts.erase(key);
  return true;
}

std::optional<MeshConfigBundle>
MeshConfigStore::active_bundle(std::string_view ns) const {
  std::lock_guard<std::mutex> lock(impl_->mu);
  auto it = impl_->active.find(std::string(ns));
  if (it == impl_->active.end())
    return std::nullopt;
  return it->second;
}

std::optional<MeshConfigBundle>
MeshConfigStore::last_good_bundle(std::string_view ns) const {
  std::lock_guard<std::mutex> lock(impl_->mu);
  auto it = impl_->last_good.find(std::string(ns));
  if (it == impl_->last_good.end())
    return std::nullopt;
  return it->second;
}

std::optional<ConfigConflict>
MeshConfigStore::pending_conflict(std::string_view ns) const {
  std::lock_guard<std::mutex> lock(impl_->mu);
  auto it = impl_->conflicts.find(std::string(ns));
  if (it == impl_->conflicts.end())
    return std::nullopt;
  return it->second;
}

json MeshConfigStore::status_json() const {
  std::lock_guard<std::mutex> lock(impl_->mu);
  json out;
  out["sync_enabled"] = sync_enabled();
  out["trusted_keys_source"] = impl_->trusted_keys_source;

  json key_ids = json::array();
  for (const auto &[kid, _] : impl_->trusted_keys)
    key_ids.push_back(kid);
  out["trusted_key_ids"] = std::move(key_ids);

  json namespaces = json::object();
  for (const auto &ns : allowed_config_namespaces()) {
    json ns_obj;
    auto act_it = impl_->active.find(ns);
    if (act_it != impl_->active.end()) {
      const auto &b = act_it->second;
      ns_obj["active"] = true;
      ns_obj["revision"] = b.revision;
      ns_obj["sha256"] = b.sha256;
      ns_obj["parent_sha256"] = b.parent_sha256;
      ns_obj["publisher"] = b.publisher;
      ns_obj["key_id"] = b.key_id;
      ns_obj["issued_at_ms"] = b.issued_at_ms;
      ns_obj["expires_at_ms"] = b.expires_at_ms;
    } else {
      ns_obj["active"] = false;
      ns_obj["revision"] = uint64_t{0};
      ns_obj["sha256"] = "";
      ns_obj["parent_sha256"] = "";
      ns_obj["publisher"] = "";
      ns_obj["key_id"] = "";
      ns_obj["issued_at_ms"] = uint64_t{0};
      ns_obj["expires_at_ms"] = uint64_t{0};
    }

    auto lg_it = impl_->last_good.find(ns);
    ns_obj["has_last_good"] = (lg_it != impl_->last_good.end());
    ns_obj["last_good_revision"] =
        (lg_it != impl_->last_good.end()) ? lg_it->second.revision : uint64_t{0};

    auto eff = impl_->effective_config_locked(ns);
    json origins = json::object();
    for (const auto &[k, origin] : eff.origins)
      origins[k] = origin;
    ns_obj["effective_data"] = eff.data;
    ns_obj["effective_origins"] = origins;

    json ov_keys = json::array();
    auto ov_it = impl_->local_overrides.find(ns);
    if (ov_it != impl_->local_overrides.end()) {
      for (const auto &[k, _] : ov_it->second.items())
        ov_keys.push_back(k);
    }
    ns_obj["local_override_keys"] = std::move(ov_keys);

    namespaces[ns] = std::move(ns_obj);
  }
  out["namespaces"] = std::move(namespaces);

  json eff_all = json::object();
  for (const auto &ns : allowed_config_namespaces()) {
    auto eff = impl_->effective_config_locked(ns);
    json origins = json::object();
    for (const auto &[k, origin] : eff.origins)
      origins[k] = origin;
    eff_all[ns] = json{{"data", std::move(eff.data)},
                       {"origins", std::move(origins)}};
  }
  out["effective_config"] = std::move(eff_all);

  json conflicts = json::array();
  for (const auto &[_, c] : impl_->conflicts)
    conflicts.push_back(conflict_to_json(c));
  out["conflicts"] = std::move(conflicts);

  return out;
}

std::string MeshConfigStore::state_dir() const {
  std::lock_guard<std::mutex> lock(impl_->mu);
  return impl_->state_dir;
}

std::string MeshConfigStore::config_dir() const {
  std::lock_guard<std::mutex> lock(impl_->mu);
  return impl_->config_dir;
}

} // namespace side2
