#include "tools/updater.hpp"

#include "shared/io.hpp"
#include "shared/protocol.hpp"

#include <algorithm>
#include <array>
#include <atomic>
#include <cctype>
#include <cerrno>
#include <chrono>
#include <csignal>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <nlohmann/json.hpp>
#include <openssl/evp.h>
#include <optional>
#include <poll.h>
#include <set>
#include <sstream>
#include <string>
#include <string_view>
#include <sys/file.h>
#include <sys/random.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <thread>
#include <unistd.h>
#include <vector>

namespace fs = std::filesystem;

namespace side2 {
namespace {

using json = nlohmann::json;

std::atomic<uint64_t> g_tmp_counter{1};

uint64_t wall_now_ms() {
  using namespace std::chrono;
  return static_cast<uint64_t>(
      duration_cast<milliseconds>(system_clock::now().time_since_epoch())
          .count());
}

int64_t steady_now_ms() {
  using namespace std::chrono;
  return duration_cast<milliseconds>(steady_clock::now().time_since_epoch())
      .count();
}

std::string env_or(const char *key, std::string fallback) {
  const char *v = std::getenv(key);
  return (v && *v) ? std::string(v) : std::move(fallback);
}

std::string default_release_root() {
  std::string explicit_root = env_or("SIDE2_RELEASE_ROOT", "");
  if (!explicit_root.empty())
    return explicit_root;
  std::string data_home =
      env_or("XDG_DATA_HOME", env_or("HOME", ".") + "/.local/share");
  return data_home + "/side2";
}

std::string hex_encode_bytes(const uint8_t *data, size_t len) {
  static constexpr char kHex[] = "0123456789abcdef";
  std::string out;
  out.reserve(len * 2);
  for (size_t i = 0; i < len; ++i) {
    out.push_back(kHex[data[i] >> 4]);
    out.push_back(kHex[data[i] & 0x0F]);
  }
  return out;
}

std::string random_hex(size_t num_bytes) {
  std::vector<uint8_t> buf(num_bytes, 0);
  size_t filled = 0;
  while (filled < buf.size()) {
    ssize_t n = getrandom(buf.data() + filled, buf.size() - filled, 0);
    if (n < 0) {
      if (errno == EINTR)
        continue;
      break;
    }
    filled += static_cast<size_t>(n);
  }
  return hex_encode_bytes(buf.data(), buf.size());
}

uint64_t random_u64() {
  uint64_t v = 0;
  ssize_t n = getrandom(&v, sizeof(v), 0);
  if (n != static_cast<ssize_t>(sizeof(v)) || v == 0)
    v = wall_now_ms() ^ static_cast<uint64_t>(getpid());
  return v;
}

std::optional<std::string> normalize_sha256(std::string_view raw) {
  if (raw.size() != 64)
    return std::nullopt;
  std::string out;
  out.reserve(64);
  for (unsigned char c : raw) {
    if (!std::isxdigit(c))
      return std::nullopt;
    out.push_back(static_cast<char>(std::tolower(c)));
  }
  return out;
}

bool valid_release_id(std::string_view id) {
  if (id.empty() || id.size() > 128 || id == "." || id == "..")
    return false;
  for (unsigned char c : id) {
    if (!(std::isalnum(c) || c == '.' || c == '_' || c == '-'))
      return false;
  }
  return true;
}

bool safe_release_target(std::string_view target) {
  if (target.empty() || target.find('\0') != std::string_view::npos)
    return false;
  fs::path p(target);
  for (const auto &part : p) {
    if (part == "..")
      return false;
  }
  return true;
}

fs::path resolve_release_dir(const fs::path &release_root,
                             std::string_view target) {
  fs::path p(target);
  if (p.is_absolute())
    return p;
  return release_root / p;
}

std::string errno_str(int err) { return std::strerror(err); }

bool fsync_dir(const fs::path &dir, std::string &error) {
  Fd dfd(open(dir.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC));
  if (dfd.fd < 0) {
    error = "open dir for fsync failed (" + dir.string() + "): " +
            errno_str(errno);
    return false;
  }
  if (fsync(dfd.fd) != 0) {
    int e = errno;
    if (e != EINVAL && e != EROFS && e != EBADF) {
      error = "fsync dir failed (" + dir.string() + "): " + errno_str(e);
      return false;
    }
  }
  return true;
}

bool write_all_fd(int fd, const uint8_t *data, size_t len, std::string &error) {
  size_t written = 0;
  while (written < len) {
    ssize_t n = write(fd, data + written, len - written);
    if (n < 0) {
      if (errno == EINTR)
        continue;
      error = "write failed: " + errno_str(errno);
      return false;
    }
    written += static_cast<size_t>(n);
  }
  return true;
}

bool atomic_write_file(const fs::path &path, std::string_view content,
                       mode_t mode, std::string &error) {
  std::error_code ec;
  fs::path parent = path.parent_path();
  if (!parent.empty()) {
    fs::create_directories(parent, ec);
    if (ec) {
      error = "create_directories failed (" + parent.string() +
              "): " + ec.message();
      return false;
    }
  }
  uint64_t seq = g_tmp_counter.fetch_add(1, std::memory_order_relaxed);
  fs::path tmp = parent / ("." + path.filename().string() + ".tmp." +
                           std::to_string(getpid()) + "." + std::to_string(seq));
  Fd fd(open(tmp.c_str(), O_CREAT | O_EXCL | O_WRONLY | O_CLOEXEC | O_NOFOLLOW,
             mode));
  if (fd.fd < 0) {
    error = "open temp file failed (" + tmp.string() + "): " + errno_str(errno);
    return false;
  }
  auto cleanup = [&]() {
    fd = Fd{};
    unlink(tmp.c_str());
  };
  if (!write_all_fd(fd.fd, reinterpret_cast<const uint8_t *>(content.data()),
                    content.size(), error)) {
    cleanup();
    return false;
  }
  if (fchmod(fd.fd, mode) != 0) {
    error = "fchmod failed (" + tmp.string() + "): " + errno_str(errno);
    cleanup();
    return false;
  }
  if (fsync(fd.fd) != 0) {
    error = "fsync failed (" + tmp.string() + "): " + errno_str(errno);
    cleanup();
    return false;
  }
  fd = Fd{};
  if (rename(tmp.c_str(), path.c_str()) != 0) {
    error = "rename failed (" + tmp.string() + " -> " + path.string() +
            "): " + errno_str(errno);
    unlink(tmp.c_str());
    return false;
  }
  if (!parent.empty() && !fsync_dir(parent, error))
    return false;
  return true;
}

bool atomic_copy_and_verify_sha256(const fs::path &src, const fs::path &dst,
                                   std::string_view expected_sha256,
                                   mode_t mode, std::string &actual_sha256,
                                   std::string &error) {
  struct stat st {};
  if (stat(src.c_str(), &st) != 0) {
    error = "stat candidate failed (" + src.string() + "): " + errno_str(errno);
    return false;
  }
  if (!S_ISREG(st.st_mode)) {
    error = "candidate is not a regular file: " + src.string();
    return false;
  }

  Fd in_fd(open(src.c_str(), O_RDONLY | O_CLOEXEC));
  if (in_fd.fd < 0) {
    error = "open candidate failed (" + src.string() + "): " + errno_str(errno);
    return false;
  }

  std::error_code ec;
  fs::path parent = dst.parent_path();
  fs::create_directories(parent, ec);
  if (ec) {
    error = "create_directories failed (" + parent.string() +
            "): " + ec.message();
    return false;
  }

  uint64_t seq = g_tmp_counter.fetch_add(1, std::memory_order_relaxed);
  fs::path tmp = parent / ("." + dst.filename().string() + ".tmp." +
                           std::to_string(getpid()) + "." + std::to_string(seq));
  Fd out_fd(open(tmp.c_str(),
                 O_CREAT | O_EXCL | O_WRONLY | O_CLOEXEC | O_NOFOLLOW, 0600));
  if (out_fd.fd < 0) {
    error = "open staged temp failed (" + tmp.string() +
            "): " + errno_str(errno);
    return false;
  }

  EVP_MD_CTX *ctx = EVP_MD_CTX_new();
  if (!ctx) {
    out_fd = Fd{};
    unlink(tmp.c_str());
    error = "EVP_MD_CTX_new failed";
    return false;
  }
  auto cleanup = [&]() {
    EVP_MD_CTX_free(ctx);
    out_fd = Fd{};
    unlink(tmp.c_str());
  };

  if (EVP_DigestInit_ex(ctx, EVP_sha256(), nullptr) != 1) {
    cleanup();
    error = "EVP_DigestInit_ex failed";
    return false;
  }

  std::array<uint8_t, 65536> buf{};
  for (;;) {
    ssize_t n = read(in_fd.fd, buf.data(), buf.size());
    if (n < 0) {
      if (errno == EINTR)
        continue;
      error = "read candidate failed: " + errno_str(errno);
      cleanup();
      return false;
    }
    if (n == 0)
      break;
    if (EVP_DigestUpdate(ctx, buf.data(), static_cast<size_t>(n)) != 1) {
      error = "EVP_DigestUpdate failed";
      cleanup();
      return false;
    }
    if (!write_all_fd(out_fd.fd, buf.data(), static_cast<size_t>(n), error)) {
      cleanup();
      return false;
    }
  }

  unsigned char digest[EVP_MAX_MD_SIZE]{};
  unsigned int digest_len = 0;
  if (EVP_DigestFinal_ex(ctx, digest, &digest_len) != 1 || digest_len != 32) {
    error = "EVP_DigestFinal_ex failed";
    cleanup();
    return false;
  }
  EVP_MD_CTX_free(ctx);
  ctx = nullptr;

  actual_sha256 = hex_encode_bytes(digest, digest_len);
  if (actual_sha256 != expected_sha256) {
    out_fd = Fd{};
    unlink(tmp.c_str());
    error = "sha256 mismatch: expected " + std::string(expected_sha256) +
            ", got " + actual_sha256;
    return false;
  }

  if (fchmod(out_fd.fd, mode) != 0) {
    error = "fchmod staged binary failed: " + errno_str(errno);
    out_fd = Fd{};
    unlink(tmp.c_str());
    return false;
  }
  if (fsync(out_fd.fd) != 0) {
    error = "fsync staged binary failed: " + errno_str(errno);
    out_fd = Fd{};
    unlink(tmp.c_str());
    return false;
  }
  out_fd = Fd{};

  if (rename(tmp.c_str(), dst.c_str()) != 0) {
    error = "rename staged binary failed: " + errno_str(errno);
    unlink(tmp.c_str());
    return false;
  }
  if (!fsync_dir(parent, error))
    return false;
  return true;
}

bool atomic_switch_symlink(const fs::path &release_root,
                           const std::string &target, std::string &error) {
  if (!safe_release_target(target)) {
    error = "unsafe symlink target: " + target;
    return false;
  }
  uint64_t seq = g_tmp_counter.fetch_add(1, std::memory_order_relaxed);
  fs::path tmp = release_root / (".current.tmp." + std::to_string(getpid()) +
                                 "." + std::to_string(seq));
  fs::path cur = release_root / "current";
  unlink(tmp.c_str());
  if (symlink(target.c_str(), tmp.c_str()) != 0) {
    error = "symlink failed (" + tmp.string() + " -> " + target +
            "): " + errno_str(errno);
    return false;
  }
  if (rename(tmp.c_str(), cur.c_str()) != 0) {
    error = "rename symlink failed (" + tmp.string() + " -> " + cur.string() +
            "): " + errno_str(errno);
    unlink(tmp.c_str());
    return false;
  }
  if (!fsync_dir(release_root, error))
    return false;
  return true;
}

std::optional<std::string> read_symlink_target(const fs::path &link) {
  struct stat st {};
  if (lstat(link.c_str(), &st) != 0 || !S_ISLNK(st.st_mode))
    return std::nullopt;
  std::vector<char> buf(4096);
  ssize_t n = readlink(link.c_str(), buf.data(), buf.size() - 1);
  if (n <= 0)
    return std::nullopt;
  return std::string(buf.data(), static_cast<size_t>(n));
}

std::optional<std::string> read_file_text(const fs::path &path) {
  std::ifstream in(path, std::ios::binary);
  if (!in)
    return std::nullopt;
  std::ostringstream ss;
  ss << in.rdbuf();
  return ss.str();
}

std::string trim_whitespace(std::string s) {
  while (!s.empty() && std::isspace(static_cast<unsigned char>(s.back())))
    s.pop_back();
  size_t i = 0;
  while (i < s.size() && std::isspace(static_cast<unsigned char>(s[i])))
    ++i;
  return s.substr(i);
}

bool acquire_updater_lock(const fs::path &release_root, Fd &lock_fd, bool &busy,
                          std::string &error) {
  busy = false;
  std::error_code ec;
  fs::create_directories(release_root, ec);
  if (ec) {
    error = "create release_root failed (" + release_root.string() +
            "): " + ec.message();
    return false;
  }
  fs::path lock_path = release_root / "updater.lock";
  Fd fd(open(lock_path.c_str(),
             O_CREAT | O_RDWR | O_CLOEXEC | O_NOFOLLOW, 0600));
  if (fd.fd < 0) {
    error = "open updater.lock failed: " + errno_str(errno);
    return false;
  }
  if (flock(fd.fd, LOCK_EX | LOCK_NB) != 0) {
    if (errno == EWOULDBLOCK || errno == EAGAIN) {
      busy = true;
      error = "another update or deployment holds updater.lock";
      return false;
    }
    error = "flock updater.lock failed: " + errno_str(errno);
    return false;
  }
  lock_fd = std::move(fd);
  return true;
}

// ---------------------------------------------------------------------------
// Durable Transaction Journal (<release_root>/pending_tx.json)
// ---------------------------------------------------------------------------

struct PendingTx {
  std::string tx_id;
  std::string state;
  std::string candidate_release;
  std::string candidate_sha256;
  std::string last_good_release;
  std::vector<uint64_t> expected_session_ids;
  uint64_t prev_daemon_id{0};
  uint64_t started_at_ms{0};
  uint64_t updated_at_ms{0};
  int attempts{0};
  std::string last_error;

  json to_json() const {
    return json{
        {"tx_id", tx_id},
        {"state", state},
        {"candidate_release", candidate_release},
        {"candidate_sha256", candidate_sha256},
        {"last_good_release", last_good_release},
        {"expected_session_ids", expected_session_ids},
        {"prev_daemon_id", prev_daemon_id},
        {"started_at_ms", started_at_ms},
        {"updated_at_ms", updated_at_ms},
        {"attempts", attempts},
        {"last_error", last_error},
    };
  }

  static std::optional<PendingTx> from_json(const json &j) {
    if (!j.is_object())
      return std::nullopt;
    PendingTx tx;
    tx.tx_id = j.value("tx_id", std::string{});
    tx.state = j.value("state", std::string{});
    tx.candidate_release = j.value("candidate_release", std::string{});
    tx.candidate_sha256 = j.value("candidate_sha256", std::string{});
    tx.last_good_release = j.value("last_good_release", std::string{});
    tx.prev_daemon_id = j.value("prev_daemon_id", uint64_t{0});
    tx.started_at_ms = j.value("started_at_ms", uint64_t{0});
    tx.updated_at_ms = j.value("updated_at_ms", uint64_t{0});
    tx.attempts = j.value("attempts", 0);
    tx.last_error = j.value("last_error", std::string{});
    if (j.contains("expected_session_ids") &&
        j["expected_session_ids"].is_array()) {
      for (const auto &v : j["expected_session_ids"]) {
        if (v.is_number_unsigned())
          tx.expected_session_ids.push_back(v.get<uint64_t>());
        else if (v.is_number_integer() && v.get<int64_t>() >= 0)
          tx.expected_session_ids.push_back(
              static_cast<uint64_t>(v.get<int64_t>()));
      }
    }
    return tx;
  }
};

std::optional<PendingTx> load_pending_tx(const fs::path &release_root,
                                         std::string &error) {
  fs::path p = release_root / "pending_tx.json";
  auto raw = read_file_text(p);
  if (!raw)
    return std::nullopt;
  try {
    json j = json::parse(*raw);
    auto tx = PendingTx::from_json(j);
    if (!tx)
      error = "pending_tx.json is not a JSON object";
    return tx;
  } catch (const std::exception &e) {
    error = std::string("failed to parse pending_tx.json: ") + e.what();
    return std::nullopt;
  }
}

bool save_pending_tx(const fs::path &release_root, PendingTx &tx,
                     std::string &error) {
  tx.updated_at_ms = wall_now_ms();
  fs::path p = release_root / "pending_tx.json";
  return atomic_write_file(p, tx.to_json().dump(2) + "\n", 0600, error);
}

// ---------------------------------------------------------------------------
// Durable Trust / Quarantine Store (<state_dir>/update_trust.json)
// ---------------------------------------------------------------------------

json load_trust_json(const fs::path &state_dir) {
  fs::path p = state_dir / "update_trust.json";
  auto raw = read_file_text(p);
  if (raw && !raw->empty()) {
    try {
      json j = json::parse(*raw);
      if (j.is_object())
        return j;
    } catch (...) {
    }
  }
  return json::object();
}

bool save_trust_json(const fs::path &state_dir, const json &j,
                     std::string &error) {
  json out = j.is_object() ? j : json::object();
  if (!out.contains("schema_version"))
    out["schema_version"] = uint32_t{1};
  fs::path p = state_dir / "update_trust.json";
  return atomic_write_file(p, out.dump(2) + "\n", 0600, error);
}

bool is_sha_quarantined(const fs::path &state_dir, std::string_view sha256) {
  json j = load_trust_json(state_dir);
  if (!j.contains("quarantined") || !j["quarantined"].is_object())
    return false;
  return j["quarantined"].contains(std::string(sha256));
}

bool record_quarantine(const fs::path &state_dir, const std::string &sha256,
                       const std::string &reason, const std::string &release_id,
                       const std::string &tx_id, std::string &error) {
  if (sha256.empty())
    return true;
  json root = load_trust_json(state_dir);
  if (!root.contains("quarantined") || !root["quarantined"].is_object())
    root["quarantined"] = json::object();
  root["quarantined"][sha256] = json{
      {"reason", reason},
      {"quarantined_at_ms", wall_now_ms()},
      {"release_id", release_id},
      {"tx_id", tx_id},
  };
  return save_trust_json(state_dir, root, error);
}

bool append_trust_history(const fs::path &state_dir, const json &entry,
                          std::string &error) {
  json root = load_trust_json(state_dir);
  if (!root.contains("history") || !root["history"].is_array())
    root["history"] = json::array();
  json normalized = entry.is_object() ? entry : json::object();
  if (!normalized.contains("ts_ms") || !normalized["ts_ms"].is_number_unsigned())
    normalized["ts_ms"] = wall_now_ms();
  if (!normalized.contains("action") || !normalized["action"].is_string())
    normalized["action"] = "updater";
  if (!normalized.contains("sha256") || !normalized["sha256"].is_string())
    normalized["sha256"] = normalized.value("candidate_sha256", std::string{});
  if (!normalized.contains("release_seq") ||
      !normalized["release_seq"].is_number_unsigned())
    normalized["release_seq"] = uint64_t{0};
  if (!normalized.contains("version") || !normalized["version"].is_string())
    normalized["version"] = normalized.value("release_id", std::string{});
  if (!normalized.contains("detail") || !normalized["detail"].is_string()) {
    std::string det = normalized.value("reason", std::string{});
    if (det.empty())
      det = normalized.value("rollback_error", std::string{});
    normalized["detail"] = std::move(det);
  }
  root["history"].push_back(std::move(normalized));
  constexpr size_t kMaxHistory = 50;
  if (root["history"].size() > kMaxHistory) {
    json trimmed = json::array();
    size_t start = root["history"].size() - kMaxHistory;
    for (size_t i = start; i < root["history"].size(); ++i)
      trimmed.push_back(root["history"][i]);
    root["history"] = std::move(trimmed);
  }
  return save_trust_json(state_dir, root, error);
}

// ---------------------------------------------------------------------------
// Bounded Subprocess Execution
// ---------------------------------------------------------------------------

struct CmdResult {
  bool started{false};
  bool timed_out{false};
  int exit_code{-1};
  int term_signal{0};
  std::string output;
  std::string error;

  bool ok() const {
    return started && !timed_out && term_signal == 0 && exit_code == 0;
  }
};

CmdResult run_command_bounded(
    const std::vector<std::string> &argv,
    const std::vector<std::pair<std::string, std::string>> &extra_env,
    int64_t timeout_ms, bool isolate_pgrp) {
  CmdResult res;
  if (argv.empty()) {
    res.error = "empty command";
    return res;
  }

  int pipefd[2]{-1, -1};
  if (pipe2(pipefd, O_CLOEXEC | O_NONBLOCK) != 0) {
    res.error = "pipe2 failed: " + errno_str(errno);
    return res;
  }

  pid_t pid = fork();
  if (pid < 0) {
    res.error = "fork failed: " + errno_str(errno);
    close(pipefd[0]);
    close(pipefd[1]);
    return res;
  }

  if (pid == 0) {
    if (isolate_pgrp)
      setpgid(0, 0);
    int devnull = open("/dev/null", O_RDONLY);
    if (devnull >= 0) {
      dup2(devnull, STDIN_FILENO);
      close(devnull);
    }
    dup2(pipefd[1], STDOUT_FILENO);
    dup2(pipefd[1], STDERR_FILENO);
    close(pipefd[0]);
    close(pipefd[1]);
    for (const auto &[k, v] : extra_env)
      setenv(k.c_str(), v.c_str(), 1);
    std::vector<char *> cargv;
    cargv.reserve(argv.size() + 1);
    for (const auto &s : argv)
      cargv.push_back(const_cast<char *>(s.c_str()));
    cargv.push_back(nullptr);
    execvp(cargv[0], cargv.data());
    _exit(127);
  }

  close(pipefd[1]);
  Fd read_fd(pipefd[0]);
  res.started = true;

  auto drain_pipe = [&]() {
    constexpr size_t kMaxCapture = 16384;
    std::array<char, 4096> buf{};
    for (;;) {
      ssize_t n = read(read_fd.fd, buf.data(), buf.size());
      if (n > 0) {
        if (res.output.size() < kMaxCapture) {
          size_t take =
              std::min(static_cast<size_t>(n), kMaxCapture - res.output.size());
          res.output.append(buf.data(), take);
        }
        continue;
      }
      if (n < 0 && errno == EINTR)
        continue;
      break;
    }
  };

  int64_t deadline = steady_now_ms() + std::max<int64_t>(timeout_ms, 100);
  int status = 0;
  bool exited = false;

  for (;;) {
    pid_t w = waitpid(pid, &status, WNOHANG);
    if (w == pid) {
      exited = true;
      break;
    }
    if (w < 0 && errno != EINTR) {
      res.error = "waitpid failed: " + errno_str(errno);
      break;
    }

    drain_pipe();

    int64_t now = steady_now_ms();
    if (now >= deadline) {
      res.timed_out = true;
      if (isolate_pgrp)
        kill(-pid, SIGKILL);
      kill(pid, SIGKILL);
      waitpid(pid, &status, 0);
      drain_pipe();
      res.error = "command timed out after " + std::to_string(timeout_ms) + "ms";
      return res;
    }

    int wait_ms =
        static_cast<int>(std::min<int64_t>(25, std::max<int64_t>(1, deadline - now)));
    pollfd pfd{};
    pfd.fd = read_fd.fd;
    pfd.events = POLLIN;
    poll(&pfd, 1, wait_ms);
  }

  // Drain any immediately buffered output without blocking for EOF (so a
  // background daemon spawned by a supervisor script that kept fd 1/2 open
  // cannot stall the updater).
  drain_pipe();

  if (exited) {
    if (WIFEXITED(status)) {
      res.exit_code = WEXITSTATUS(status);
    } else if (WIFSIGNALED(status)) {
      res.term_signal = WTERMSIG(status);
    }
  }
  return res;
}

// ---------------------------------------------------------------------------
// Deadline-Bounded Local Binary IPC Client
// ---------------------------------------------------------------------------

class TimedIpcClient {
public:
  TimedIpcClient() = default;

  bool connect(const std::string &socket_path, int64_t deadline_ms,
               std::string &error, bool &conn_refused_or_missing) {
    conn_refused_or_missing = false;
    sockaddr_un addr{};
    try {
      addr = address(socket_path);
    } catch (const std::exception &e) {
      error = e.what();
      return false;
    }

    Fd s(socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0));
    if (s.fd < 0) {
      error = "socket failed: " + errno_str(errno);
      return false;
    }

    int rc = ::connect(s.fd, reinterpret_cast<sockaddr *>(&addr), sizeof(addr));
    if (rc < 0) {
      int e = errno;
      if (e == EINPROGRESS || e == EAGAIN) {
        int64_t rem = deadline_ms - steady_now_ms();
        if (rem <= 0) {
          error = "connect timed out";
          return false;
        }
        pollfd pfd{s.fd, POLLOUT, 0};
        int prc = poll(&pfd, 1, static_cast<int>(std::min<int64_t>(rem, 60000)));
        if (prc <= 0) {
          error = prc == 0 ? "connect timed out" : "poll connect failed";
          return false;
        }
        int so_err = 0;
        socklen_t len = sizeof(so_err);
        if (getsockopt(s.fd, SOL_SOCKET, SO_ERROR, &so_err, &len) != 0 ||
            so_err != 0) {
          if (so_err == ECONNREFUSED || so_err == ENOENT)
            conn_refused_or_missing = true;
          error = "connect failed: " + errno_str(so_err ? so_err : errno);
          return false;
        }
      } else {
        if (e == ECONNREFUSED || e == ENOENT)
          conn_refused_or_missing = true;
        error = "connect failed: " + errno_str(e);
        return false;
      }
    }

    if (!peer_is(s.fd, geteuid())) {
      error = "unexpected daemon uid (SO_PEERCRED mismatch)";
      return false;
    }

    fd_ = std::move(s);
    next_req_ = 1;
    return true;
  }

  bool send_pkt(const Packet &pkt, int64_t deadline_ms, std::string &error) {
    Bytes b;
    try {
      b = encode(pkt);
    } catch (const std::exception &e) {
      error = std::string("encode failed: ") + e.what();
      return false;
    }
    size_t pos = 0;
    while (pos < b.size()) {
      int64_t rem = deadline_ms - steady_now_ms();
      if (rem <= 0) {
        error = "send timed out";
        return false;
      }
      pollfd pfd{fd_.fd, POLLOUT, 0};
      int prc = poll(&pfd, 1, static_cast<int>(std::min<int64_t>(rem, 60000)));
      if (prc < 0) {
        if (errno == EINTR)
          continue;
        error = "poll send failed: " + errno_str(errno);
        return false;
      }
      if (prc == 0) {
        error = "send timed out";
        return false;
      }
      ssize_t n = send(fd_.fd, b.data() + pos, b.size() - pos, MSG_NOSIGNAL);
      if (n < 0) {
        if (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK)
          continue;
        error = "send failed: " + errno_str(errno);
        return false;
      }
      if (n == 0) {
        error = "socket closed during send";
        return false;
      }
      pos += static_cast<size_t>(n);
    }
    return true;
  }

  bool recv_exact(uint8_t *dst, size_t len, int64_t deadline_ms,
                  std::string &error, bool &eof) {
    eof = false;
    size_t pos = 0;
    while (pos < len) {
      int64_t rem = deadline_ms - steady_now_ms();
      if (rem <= 0) {
        error = "recv timed out";
        return false;
      }
      pollfd pfd{fd_.fd, POLLIN, 0};
      int prc = poll(&pfd, 1, static_cast<int>(std::min<int64_t>(rem, 60000)));
      if (prc < 0) {
        if (errno == EINTR)
          continue;
        error = "poll recv failed: " + errno_str(errno);
        return false;
      }
      if (prc == 0) {
        error = "recv timed out";
        return false;
      }
      ssize_t n = recv(fd_.fd, dst + pos, len - pos, 0);
      if (n < 0) {
        if (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK)
          continue;
        if (errno == ECONNRESET)
          eof = true;
        error = "recv failed: " + errno_str(errno);
        return false;
      }
      if (n == 0) {
        eof = true;
        error = "socket closed";
        return false;
      }
      pos += static_cast<size_t>(n);
    }
    return true;
  }

  std::optional<Packet> recv_pkt(int64_t deadline_ms, std::string &error,
                                 bool &eof) {
    uint8_t hdr[4]{};
    if (!recv_exact(hdr, sizeof(hdr), deadline_ms, error, eof))
      return std::nullopt;
    uint32_t sz = 0;
    try {
      sz = payload_size(hdr);
    } catch (const std::exception &e) {
      error = std::string("invalid frame header: ") + e.what();
      return std::nullopt;
    }
    Bytes payload(sz);
    if (!recv_exact(payload.data(), payload.size(), deadline_ms, error, eof))
      return std::nullopt;
    try {
      return decode(payload);
    } catch (const std::exception &e) {
      error = std::string("decode failed: ") + e.what();
      return std::nullopt;
    }
  }

  std::optional<Message> call(Message req, int64_t deadline_ms,
                              std::string &error, bool &eof) {
    eof = false;
    RequestId rid{next_req_++};
    if (!send_pkt(Packet{rid, std::move(req)}, deadline_ms, error))
      return std::nullopt;
    for (;;) {
      auto pkt = recv_pkt(deadline_ms, error, eof);
      if (!pkt)
        return std::nullopt;
      if (pkt->request_id.value == 0)
        continue; // Skip unsolicited server push events.
      if (pkt->request_id != rid)
        continue;
      if (auto *err = std::get_if<ErrorResponse>(&pkt->message)) {
        error = "daemon error: " + err->message;
        return std::nullopt;
      }
      return std::move(pkt->message);
    }
  }

  void close_socket() { fd_ = Fd{}; }

private:
  Fd fd_;
  uint64_t next_req_{1};
};

// ---------------------------------------------------------------------------
// Live Daemon Snapshot & Verified Probe
// ---------------------------------------------------------------------------

struct LiveInventory {
  bool connected{false};
  uint64_t daemon_id{0};
  std::vector<uint64_t> session_ids;
};

LiveInventory capture_live_inventory(const std::string &socket_path,
                                     int64_t timeout_ms) {
  LiveInventory inv;
  int64_t deadline = steady_now_ms() + timeout_ms;
  TimedIpcClient cli;
  std::string err;
  bool refused = false;
  if (!cli.connect(socket_path, deadline, err, refused))
    return inv;

  bool eof = false;
  auto w_msg = cli.call(Hello{protocol_version, "side2-updater-prepare"},
                        deadline, err, eof);
  if (!w_msg)
    return inv;
  auto *welcome = std::get_if<Welcome>(&*w_msg);
  if (!welcome)
    return inv;

  inv.connected = true;
  inv.daemon_id = welcome->daemon_id.value;

  auto l_msg = cli.call(TerminalList{}, deadline, err, eof);
  if (l_msg) {
    if (auto *listing = std::get_if<TerminalListing>(&*l_msg)) {
      for (const auto &t : listing->terminals)
        inv.session_ids.push_back(t.session_id.value);
    }
  } else {
    // Fallback to Welcome's terminal list if TerminalList failed.
    for (const auto &t : welcome->terminals)
      inv.session_ids.push_back(t.session_id.value);
  }
  std::sort(inv.session_ids.begin(), inv.session_ids.end());
  inv.session_ids.erase(
      std::unique(inv.session_ids.begin(), inv.session_ids.end()),
      inv.session_ids.end());
  return inv;
}

struct ProbeResult {
  bool ok{false};
  uint64_t new_daemon_id{0};
  size_t verified_holders{0};
  std::string error;
};

ProbeResult probe_daemon(const std::string &socket_path,
                         uint64_t avoid_daemon_id,
                         const std::vector<uint64_t> &expected_session_ids,
                         int64_t crash_detect_ms, int64_t ready_timeout_ms,
                         int64_t stability_ms,
                         const std::string &restart_err_note) {
  ProbeResult res;
  int64_t start = steady_now_ms();
  int64_t ready_deadline = start + std::max<int64_t>(ready_timeout_ms, 500);
  int64_t crash_deadline =
      start + std::min<int64_t>(std::max<int64_t>(crash_detect_ms, 200),
                                std::max<int64_t>(ready_timeout_ms, 500));

  TimedIpcClient cli;
  int handshake_eofs = 0;
  bool connected_new = false;
  uint64_t new_daemon_id = 0;

  while (steady_now_ms() < ready_deadline) {
    int64_t now = steady_now_ms();
    int64_t step_deadline = std::min(ready_deadline, crash_deadline);
    if (now >= crash_deadline) {
      res.error = "candidate_crash_or_no_listen";
      if (!restart_err_note.empty())
        res.error += " (" + restart_err_note + ")";
      return res;
    }

    std::string err;
    bool refused = false;
    if (!cli.connect(socket_path, std::min(step_deadline, now + 500), err,
                     refused)) {
      if (steady_now_ms() >= crash_deadline) {
        res.error = "candidate_crash_or_no_listen: " + err;
        if (!restart_err_note.empty())
          res.error += " (" + restart_err_note + ")";
        return res;
      }
      std::this_thread::sleep_for(std::chrono::milliseconds(50));
      continue;
    }

    bool eof = false;
    auto msg = cli.call(Hello{protocol_version, "side2-updater-probe"},
                        step_deadline, err, eof);
    if (!msg) {
      cli.close_socket();
      if (eof)
        ++handshake_eofs;
      if (steady_now_ms() >= crash_deadline || handshake_eofs >= 5) {
        res.error = "candidate_hello_failed: " + err;
        return res;
      }
      std::this_thread::sleep_for(std::chrono::milliseconds(50));
      continue;
    }

    auto *welcome = std::get_if<Welcome>(&*msg);
    if (!welcome) {
      cli.close_socket();
      res.error = "unexpected response to Hello";
      return res;
    }

    if (avoid_daemon_id != 0 && welcome->daemon_id.value == avoid_daemon_id) {
      cli.close_socket();
      if (steady_now_ms() >= crash_deadline) {
        res.error = "daemon_id_unchanged";
        return res;
      }
      std::this_thread::sleep_for(std::chrono::milliseconds(50));
      continue;
    }

    new_daemon_id = welcome->daemon_id.value;
    connected_new = true;
    break;
  }

  if (!connected_new) {
    res.error = "candidate_ready_timeout";
    return res;
  }
  res.new_daemon_id = new_daemon_id;

  // Step 4b: Verify WorkspaceGet returns WorkspaceState.
  {
    std::string err;
    bool eof = false;
    auto msg = cli.call(WorkspaceGet{}, ready_deadline, err, eof);
    if (!msg || !std::holds_alternative<WorkspaceState>(*msg)) {
      res.error = "workspace_get_failed: " +
                  (err.empty() ? std::string("unexpected message type") : err);
      return res;
    }
  }

  // Step 4c: Verify TerminalList contains EVERY expected session_id.
  if (!expected_session_ids.empty()) {
    int64_t list_grace_deadline =
        std::min(ready_deadline, steady_now_ms() + 1000);
    std::vector<uint64_t> missing;
    for (;;) {
      std::string err;
      bool eof = false;
      auto msg = cli.call(TerminalList{}, ready_deadline, err, eof);
      if (!msg || !std::holds_alternative<TerminalListing>(*msg)) {
        res.error = "terminal_list_failed: " +
                    (err.empty() ? std::string("unexpected message type") : err);
        return res;
      }
      const auto &listing = std::get<TerminalListing>(*msg);
      std::set<uint64_t> present;
      for (const auto &t : listing.terminals)
        present.insert(t.session_id.value);

      missing.clear();
      for (uint64_t sid : expected_session_ids) {
        if (!present.contains(sid))
          missing.push_back(sid);
      }
      if (missing.empty())
        break;
      if (steady_now_ms() >= list_grace_deadline) {
        std::ostringstream oss;
        oss << "missing_expected_holders: [";
        for (size_t i = 0; i < missing.size(); ++i) {
          if (i)
            oss << ",";
          oss << missing[i];
        }
        oss << "]";
        res.error = oss.str();
        return res;
      }
      std::this_thread::sleep_for(std::chrono::milliseconds(100));
    }
  }

  // Step 4d: Non-mutating TerminalAttach{sid, 0} on every expected session,
  // proving the holder socket is genuinely reattached and responsive.
  for (uint64_t sid : expected_session_ids) {
    std::string err;
    bool eof = false;
    auto msg = cli.call(TerminalAttach{SessionId{sid}, Generation{0}},
                        ready_deadline, err, eof);
    if (!msg) {
      res.error = "holder_attach_failed (sid=" + std::to_string(sid) +
                  "): " + err;
      return res;
    }
    bool valid_frame = false;
    if (auto *tf = std::get_if<TerminalFrame>(&*msg)) {
      valid_frame = (tf->session_id.value == sid);
    } else if (auto *cf = std::get_if<CompactTerminalFrame>(&*msg)) {
      valid_frame = (cf->session_id.value == sid);
    }
    if (!valid_frame) {
      res.error = "holder_attach_invalid_frame (sid=" + std::to_string(sid) +
                  ")";
      return res;
    }
    // Non-mutating cleanup detach.
    (void)cli.call(TerminalDetach{SessionId{sid}}, ready_deadline, err, eof);
    ++res.verified_holders;
  }

  cli.close_socket();

  // Step 4e: Post-start stability window + fresh round-trip (Hello same
  // daemon_id + Ping/Pong + WorkspaceGet) proving event loop stays alive.
  if (stability_ms > 0)
    std::this_thread::sleep_for(std::chrono::milliseconds(stability_ms));

  {
    int64_t stab_deadline = std::max(ready_deadline, steady_now_ms() + 3000);
    TimedIpcClient cli2;
    std::string err;
    bool refused = false;
    if (!cli2.connect(socket_path, stab_deadline, err, refused)) {
      res.error = "stability_reconnect_failed: " + err;
      return res;
    }
    bool eof = false;
    auto h = cli2.call(Hello{protocol_version, "side2-updater-stability"},
                       stab_deadline, err, eof);
    if (!h || !std::holds_alternative<Welcome>(*h)) {
      res.error = "stability_hello_failed: " + err;
      return res;
    }
    if (std::get<Welcome>(*h).daemon_id.value != new_daemon_id) {
      res.error = "stability_daemon_restarted";
      return res;
    }
    uint64_t nonce = random_u64();
    auto p = cli2.call(Ping{nonce, wall_now_ms()}, stab_deadline, err, eof);
    if (!p || !std::holds_alternative<Pong>(*p) ||
        std::get<Pong>(*p).nonce != nonce) {
      res.error = "stability_ping_failed: " +
                  (err.empty() ? std::string("invalid pong") : err);
      return res;
    }
    auto ws = cli2.call(WorkspaceGet{}, stab_deadline, err, eof);
    if (!ws || !std::holds_alternative<WorkspaceState>(*ws)) {
      res.error = "stability_workspace_get_failed: " +
                  (err.empty() ? std::string("unexpected response") : err);
      return res;
    }
  }

  res.ok = true;
  return res;
}

// ---------------------------------------------------------------------------
// Rollback Helper
// ---------------------------------------------------------------------------

int execute_rollback(const fs::path &release_root, const fs::path &state_dir,
                     const std::string &socket_path,
                     const std::string &restart_cmd, PendingTx &tx,
                     const std::string &fail_reason, uint64_t avoid_daemon_id,
                     int64_t crash_detect_ms, int64_t ready_timeout_ms,
                     int64_t stability_ms, bool is_resume) {
  std::string io_err;
  std::string release_id =
      fs::path(tx.candidate_release).filename().string();

  // Durably quarantine candidate SHA-256 (preserving all other trust fields).
  if (!tx.candidate_sha256.empty()) {
    (void)record_quarantine(state_dir, tx.candidate_sha256, fail_reason,
                            release_id, tx.tx_id, io_err);
  }

  // Fallback to <release_root>/last_good if pending_tx lacked it.
  if (tx.last_good_release.empty()) {
    if (auto lg = read_file_text(release_root / "last_good")) {
      std::string trimmed = trim_whitespace(*lg);
      if (!trimmed.empty() && safe_release_target(trimmed))
        tx.last_good_release = trimmed;
    }
  }

  auto halt_manual = [&](const std::string &rb_err) {
    tx.state = "halted_manual_repair";
    tx.last_error = fail_reason + "; rollback: " + rb_err;
    std::string e;
    (void)save_pending_tx(release_root, tx, e);
    (void)append_trust_history(
        state_dir,
        json{
            {"tx_id", tx.tx_id},
            {"action", "halted_manual_repair"},
            {"release_id", release_id},
            {"candidate_sha256", tx.candidate_sha256},
            {"last_good_release", tx.last_good_release},
            {"reason", fail_reason},
            {"rollback_error", rb_err},
            {"ts_ms", wall_now_ms()},
        },
        e);
    json out{
        {"ok", false},
        {"action", "halted_manual_repair"},
        {"tx_id", tx.tx_id},
        {"reason", fail_reason},
        {"rollback_error", rb_err},
        {"quarantined_sha256", tx.candidate_sha256},
        {"last_good_release", tx.last_good_release},
        {"resumed", is_resume},
    };
    std::cout << out.dump() << "\n";
    return 2;
  };

  if (tx.last_good_release.empty() || !safe_release_target(tx.last_good_release))
    return halt_manual("no valid last_good_release available");

  fs::path last_good_bin =
      resolve_release_dir(release_root, tx.last_good_release) / "side2d";
  if (!fs::exists(last_good_bin))
    return halt_manual("last_good binary missing: " + last_good_bin.string());

  tx.state = "rolling_back";
  tx.last_error = fail_reason;
  if (!save_pending_tx(release_root, tx, io_err))
    return halt_manual("failed persisting rolling_back state: " + io_err);

  if (!atomic_switch_symlink(release_root, tx.last_good_release, io_err))
    return halt_manual("failed restoring current symlink: " + io_err);

  int64_t restart_timeout =
      std::max<int64_t>(ready_timeout_ms, std::max<int64_t>(crash_detect_ms, 5000));
  CmdResult restart_res =
      run_command_bounded({"/bin/sh", "-c", restart_cmd}, {}, restart_timeout,
                          false);
  std::string restart_note;
  if (!restart_res.ok()) {
    restart_note = restart_res.timed_out
                       ? "restart_cmd timed out"
                       : ("restart_cmd exited " +
                          std::to_string(restart_res.exit_code));
  }

  ProbeResult rb_probe = probe_daemon(
      socket_path, avoid_daemon_id, tx.expected_session_ids, crash_detect_ms,
      ready_timeout_ms, stability_ms, restart_note);
  if (!rb_probe.ok)
    return halt_manual(rb_probe.error);

  tx.state = "rolled_back";
  tx.last_error = fail_reason;
  (void)save_pending_tx(release_root, tx, io_err);
  (void)append_trust_history(
      state_dir,
      json{
          {"tx_id", tx.tx_id},
          {"action", "rolled_back"},
          {"resumed", is_resume},
          {"release_id", release_id},
          {"candidate_sha256", tx.candidate_sha256},
          {"restored_release", tx.last_good_release},
          {"reason", fail_reason},
          {"verified_holders", rb_probe.verified_holders},
          {"ts_ms", wall_now_ms()},
      },
      io_err);

  json out{
      {"ok", is_resume},
      {"action", "rolled_back"},
      {"resumed", is_resume},
      {"tx_id", tx.tx_id},
      {"reason", fail_reason},
      {"quarantined_sha256", tx.candidate_sha256},
      {"restored_release", tx.last_good_release},
      {"new_daemon_id", rb_probe.new_daemon_id},
      {"verified_holders", rb_probe.verified_holders},
  };
  std::cout << out.dump() << "\n";
  return is_resume ? 0 : 1;
}

// ---------------------------------------------------------------------------
// Argument Parsing Helpers
// ---------------------------------------------------------------------------

bool match_flag(int argc, char **argv, int &i, std::string_view flag,
                std::string &out) {
  std::string_view arg = argv[i];
  if (arg == flag) {
    if (i + 1 >= argc)
      throw std::runtime_error("missing value for " + std::string(flag));
    out = argv[++i];
    return true;
  }
  std::string prefix = std::string(flag) + "=";
  if (arg.starts_with(prefix)) {
    out = std::string(arg.substr(prefix.size()));
    return true;
  }
  return false;
}

int64_t parse_i64(const std::string &s, std::string_view flag) {
  size_t pos = 0;
  long long v = 0;
  try {
    v = std::stoll(s, &pos, 10);
  } catch (...) {
    throw std::runtime_error("invalid integer for " + std::string(flag) + ": " +
                             s);
  }
  if (pos != s.size() || v < 0)
    throw std::runtime_error("invalid non-negative integer for " +
                             std::string(flag) + ": " + s);
  return static_cast<int64_t>(v);
}

void print_usage() {
  std::cout
      << "Usage: side2d updater <subcommand> [options]\n\n"
      << "Subcommands:\n"
      << "  apply  --candidate <bin> --sha256 <hex> [--release-root <dir>]\n"
      << "         [--state-dir <dir>] [--socket <path>] [--release-id <id>]\n"
      << "         [--restart-cmd <cmd>] [--self-check-cmd <cmd>]\n"
      << "         [--crash-detect-ms 5000] [--ready-timeout-ms 15000]\n"
      << "         [--stability-ms 1500] [--no-self-check] [--allow-quarantined]\n"
      << "  resume [--release-root <dir>] [--state-dir <dir>] [--socket <path>]\n"
      << "         [--restart-cmd <cmd>] [--crash-detect-ms 5000]\n"
      << "         [--ready-timeout-ms 15000] [--stability-ms 1000]\n"
      << "  status [--release-root <dir>] [--state-dir <dir>]\n";
}

// ---------------------------------------------------------------------------
// Subcommand Implementations
// ---------------------------------------------------------------------------

int cmd_apply(int argc, char **argv) {
  std::string candidate;
  std::string expected_sha_raw;
  std::string release_root_str = default_release_root();
  std::string state_dir_str = default_state();
  std::string socket_path = default_socket();
  std::string release_id;
  std::string restart_cmd = "systemctl --user restart side2d.service";
  std::string self_check_cmd;
  int64_t crash_detect_ms = 5000;
  int64_t ready_timeout_ms = 15000;
  int64_t stability_ms = 1500;
  bool no_self_check = false;
  bool allow_quarantined = false;

  try {
    for (int i = 2; i < argc; ++i) {
      std::string_view arg = argv[i];
      std::string val;
      if (arg == "-h" || arg == "--help") {
        print_usage();
        return 0;
      } else if (match_flag(argc, argv, i, "--candidate", val)) {
        candidate = std::move(val);
      } else if (match_flag(argc, argv, i, "--sha256", val)) {
        expected_sha_raw = std::move(val);
      } else if (match_flag(argc, argv, i, "--release-root", val)) {
        release_root_str = std::move(val);
      } else if (match_flag(argc, argv, i, "--state-dir", val)) {
        state_dir_str = std::move(val);
      } else if (match_flag(argc, argv, i, "--socket", val)) {
        socket_path = std::move(val);
      } else if (match_flag(argc, argv, i, "--release-id", val)) {
        release_id = std::move(val);
      } else if (match_flag(argc, argv, i, "--restart-cmd", val)) {
        restart_cmd = std::move(val);
      } else if (match_flag(argc, argv, i, "--self-check-cmd", val)) {
        self_check_cmd = std::move(val);
      } else if (match_flag(argc, argv, i, "--crash-detect-ms", val)) {
        crash_detect_ms = parse_i64(val, "--crash-detect-ms");
      } else if (match_flag(argc, argv, i, "--ready-timeout-ms", val)) {
        ready_timeout_ms = parse_i64(val, "--ready-timeout-ms");
      } else if (match_flag(argc, argv, i, "--stability-ms", val)) {
        stability_ms = parse_i64(val, "--stability-ms");
      } else if (arg == "--no-self-check") {
        no_self_check = true;
      } else if (arg == "--allow-quarantined") {
        allow_quarantined = true;
      } else {
        throw std::runtime_error("unknown option: " + std::string(arg));
      }
    }
  } catch (const std::exception &e) {
    std::cout << json{{"ok", false}, {"error", "invalid_args"},
                      {"message", e.what()}}
                     .dump()
              << "\n";
    return 1;
  }

  if (candidate.empty() || expected_sha_raw.empty()) {
    std::cout << json{{"ok", false},
                      {"error", "invalid_args"},
                      {"message", "--candidate and --sha256 are required"}}
                     .dump()
              << "\n";
    return 1;
  }

  auto expected_sha = normalize_sha256(expected_sha_raw);
  if (!expected_sha) {
    std::cout << json{{"ok", false},
                      {"error", "invalid_sha256"},
                      {"message", "--sha256 must be 64 hex characters"}}
                     .dump()
              << "\n";
    return 1;
  }

  if (release_id.empty())
    release_id = expected_sha->substr(0, 12);
  if (!valid_release_id(release_id)) {
    std::cout << json{{"ok", false},
                      {"error", "invalid_release_id"},
                      {"message", "unsafe --release-id: " + release_id}}
                     .dump()
              << "\n";
    return 1;
  }

  fs::path release_root(release_root_str);
  fs::path state_dir(state_dir_str);

  // Exclusive serialization via <release_root>/updater.lock
  Fd lock_fd;
  bool busy = false;
  std::string err;
  if (!acquire_updater_lock(release_root, lock_fd, busy, err)) {
    std::cout << json{{"ok", false},
                      {"error", busy ? "updater_busy" : "lock_failed"},
                      {"message", err}}
                     .dump()
              << "\n";
    return 1;
  }

  // Refuse to start a new transaction over an unfinished/halted one.
  {
    std::string parse_err;
    if (auto existing = load_pending_tx(release_root, parse_err)) {
      if (existing->state == "switching" || existing->state == "rolling_back" ||
          existing->state == "halted_manual_repair") {
        std::cout << json{{"ok", false},
                          {"action", "blocked"},
                          {"error", "pending_tx_unfinished"},
                          {"state", existing->state},
                          {"tx_id", existing->tx_id},
                          {"message",
                           "unfinished transaction exists; run updater resume"}}
                         .dump()
                  << "\n";
        return 1;
      }
    }
  }

  // Reject already-quarantined candidate digests unless explicitly overridden.
  if (!allow_quarantined && is_sha_quarantined(state_dir, *expected_sha)) {
    std::cout << json{{"ok", false},
                      {"action", "rejected"},
                      {"error", "candidate_quarantined"},
                      {"sha256", *expected_sha},
                      {"release_id", release_id}}
                     .dump()
              << "\n";
    return 1;
  }

  // -------------------------------------------------------------------------
  // Step 1: Stage — verify SHA-256 while streaming into release_root/releases/<id>/side2d
  // -------------------------------------------------------------------------
  std::string candidate_rel = "releases/" + release_id;
  fs::path release_dir = release_root / "releases" / release_id;
  fs::path staged_bin = release_dir / "side2d";
  std::string actual_sha;
  if (!atomic_copy_and_verify_sha256(candidate, staged_bin, *expected_sha, 0755,
                                     actual_sha, err)) {
    std::cout << json{{"ok", false},
                      {"action", "aborted"},
                      {"error", actual_sha.empty() ? "stage_failed"
                                                   : "sha256_mismatch"},
                      {"expected", *expected_sha},
                      {"actual", actual_sha},
                      {"message", err}}
                     .dump()
              << "\n";
    return 1;
  }

  if (!atomic_write_file(release_dir / "sha256", *expected_sha + "  side2d\n",
                         0644, err)) {
    std::cout << json{{"ok", false},
                      {"action", "aborted"},
                      {"error", "stage_meta_failed"},
                      {"message", err}}
                     .dump()
              << "\n";
    return 1;
  }

  // -------------------------------------------------------------------------
  // Step 2: Prepare — record current release, capture live holders, run self-check,
  //                   persist pending_tx.json (state = "switching")
  // -------------------------------------------------------------------------
  std::string last_good_release;
  if (auto cur = read_symlink_target(release_root / "current")) {
    if (*cur != candidate_rel) {
      last_good_release = *cur;
    } else if (auto lg = read_file_text(release_root / "last_good")) {
      std::string trimmed = trim_whitespace(*lg);
      if (!trimmed.empty() && trimmed != candidate_rel &&
          safe_release_target(trimmed))
        last_good_release = trimmed;
    }
  }

  LiveInventory inv = capture_live_inventory(socket_path, 5000);
  std::string tx_id = random_hex(8);

  if (!no_self_check) {
    std::vector<std::string> sc_argv;
    std::vector<std::pair<std::string, std::string>> sc_env;
    if (!self_check_cmd.empty()) {
      sc_argv = {"/bin/sh", "-c", self_check_cmd};
      sc_env = {
          {"SIDE2_CANDIDATE_BIN", staged_bin.string()},
          {"SIDE2_STATE_DIR", state_dir.string()},
          {"SIDE2_CANDIDATE_SHA256", *expected_sha},
      };
    } else {
      sc_argv = {staged_bin.string(), "--self-check", "--checkpoint",
                 state_dir.string()};
    }

    CmdResult sc_res = run_command_bounded(sc_argv, sc_env, 10000, true);
    if (!sc_res.ok()) {
      std::string detail = sc_res.timed_out
                               ? "self-check timed out"
                               : (!sc_res.error.empty()
                                      ? sc_res.error
                                      : ("exit_code=" +
                                         std::to_string(sc_res.exit_code) +
                                         (sc_res.output.empty()
                                              ? ""
                                              : ": " + trim_whitespace(
                                                           sc_res.output))));
      std::string trust_err;
      (void)record_quarantine(state_dir, *expected_sha,
                              "self_check_failed: " + detail, release_id, tx_id,
                              trust_err);
      (void)append_trust_history(
          state_dir,
          json{
              {"tx_id", tx_id},
              {"action", "aborted"},
              {"release_id", release_id},
              {"candidate_sha256", *expected_sha},
              {"reason", "self_check_failed"},
              {"detail", detail},
              {"ts_ms", wall_now_ms()},
          },
          trust_err);
      std::cout << json{{"ok", false},
                        {"action", "aborted"},
                        {"tx_id", tx_id},
                        {"reason", "self_check_failed"},
                        {"detail", detail},
                        {"release_id", release_id},
                        {"sha256", *expected_sha},
                        {"quarantined_sha256", *expected_sha}}
                       .dump()
                << "\n";
      return 1;
    }
  }

  PendingTx tx;
  tx.tx_id = tx_id;
  tx.state = "switching";
  tx.candidate_release = candidate_rel;
  tx.candidate_sha256 = *expected_sha;
  tx.last_good_release = last_good_release;
  tx.expected_session_ids = inv.session_ids;
  tx.prev_daemon_id = inv.daemon_id;
  tx.started_at_ms = wall_now_ms();
  tx.attempts = 1;

  if (!save_pending_tx(release_root, tx, err)) {
    std::cout << json{{"ok", false},
                      {"action", "aborted"},
                      {"error", "tx_persist_failed"},
                      {"message", err}}
                     .dump()
              << "\n";
    return 1;
  }

  // -------------------------------------------------------------------------
  // Step 3: Atomic Switch — <release_root>/current -> releases/<release_id>
  // -------------------------------------------------------------------------
  if (!atomic_switch_symlink(release_root, candidate_rel, err)) {
    return execute_rollback(release_root, state_dir, socket_path, restart_cmd,
                            tx, "switch_symlink_failed: " + err, 0,
                            crash_detect_ms, ready_timeout_ms, stability_ms,
                            false);
  }

  // -------------------------------------------------------------------------
  // Step 4: Restart & Verified Probe
  // -------------------------------------------------------------------------
  int64_t restart_timeout =
      std::max<int64_t>(ready_timeout_ms, std::max<int64_t>(crash_detect_ms, 5000));
  CmdResult restart_res =
      run_command_bounded({"/bin/sh", "-c", restart_cmd}, {}, restart_timeout,
                          false);
  std::string restart_note;
  if (!restart_res.ok()) {
    restart_note = restart_res.timed_out
                       ? "restart_cmd timed out"
                       : ("restart_cmd exited " +
                          std::to_string(restart_res.exit_code));
  }

  ProbeResult probe =
      probe_daemon(socket_path, tx.prev_daemon_id, tx.expected_session_ids,
                   crash_detect_ms, ready_timeout_ms, stability_ms, restart_note);

  // -------------------------------------------------------------------------
  // Step 5: Commit or Automatic Rollback + Quarantine
  // -------------------------------------------------------------------------
  if (probe.ok) {
    if (!last_good_release.empty() && last_good_release != candidate_rel) {
      (void)atomic_write_file(release_root / "last_good",
                              last_good_release + "\n", 0644, err);
    }
    tx.state = "committed";
    tx.last_error.clear();
    (void)save_pending_tx(release_root, tx, err);
    (void)append_trust_history(
        state_dir,
        json{
            {"tx_id", tx.tx_id},
            {"action", "committed"},
            {"release_id", release_id},
            {"candidate_sha256", tx.candidate_sha256},
            {"last_good_release", tx.last_good_release},
            {"prev_daemon_id", tx.prev_daemon_id},
            {"new_daemon_id", probe.new_daemon_id},
            {"verified_holders", probe.verified_holders},
            {"ts_ms", wall_now_ms()},
        },
        err);

    std::cout << json{{"ok", true},
                      {"action", "committed"},
                      {"tx_id", tx.tx_id},
                      {"release_id", release_id},
                      {"sha256", tx.candidate_sha256},
                      {"prev_daemon_id", tx.prev_daemon_id},
                      {"new_daemon_id", probe.new_daemon_id},
                      {"verified_holders", probe.verified_holders}}
                     .dump()
              << "\n";
    return 0;
  }

  return execute_rollback(release_root, state_dir, socket_path, restart_cmd, tx,
                          probe.error, probe.new_daemon_id, crash_detect_ms,
                          ready_timeout_ms, stability_ms, false);
}

int cmd_resume(int argc, char **argv) {
  std::string release_root_str = default_release_root();
  std::string state_dir_str = default_state();
  std::string socket_path = default_socket();
  std::string restart_cmd = "systemctl --user restart side2d.service";
  int64_t crash_detect_ms = 5000;
  int64_t ready_timeout_ms = 15000;
  int64_t stability_ms = 1000;

  try {
    for (int i = 2; i < argc; ++i) {
      std::string_view arg = argv[i];
      std::string val;
      if (arg == "-h" || arg == "--help") {
        print_usage();
        return 0;
      } else if (match_flag(argc, argv, i, "--release-root", val)) {
        release_root_str = std::move(val);
      } else if (match_flag(argc, argv, i, "--state-dir", val)) {
        state_dir_str = std::move(val);
      } else if (match_flag(argc, argv, i, "--socket", val)) {
        socket_path = std::move(val);
      } else if (match_flag(argc, argv, i, "--restart-cmd", val)) {
        restart_cmd = std::move(val);
      } else if (match_flag(argc, argv, i, "--crash-detect-ms", val)) {
        crash_detect_ms = parse_i64(val, "--crash-detect-ms");
      } else if (match_flag(argc, argv, i, "--ready-timeout-ms", val)) {
        ready_timeout_ms = parse_i64(val, "--ready-timeout-ms");
      } else if (match_flag(argc, argv, i, "--stability-ms", val)) {
        stability_ms = parse_i64(val, "--stability-ms");
      } else {
        throw std::runtime_error("unknown option: " + std::string(arg));
      }
    }
  } catch (const std::exception &e) {
    std::cout << json{{"ok", false}, {"error", "invalid_args"},
                      {"message", e.what()}}
                     .dump()
              << "\n";
    return 1;
  }

  fs::path release_root(release_root_str);
  fs::path state_dir(state_dir_str);

  Fd lock_fd;
  bool busy = false;
  std::string err;
  if (!acquire_updater_lock(release_root, lock_fd, busy, err)) {
    std::cout << json{{"ok", false},
                      {"error", busy ? "updater_busy" : "lock_failed"},
                      {"message", err}}
                     .dump()
              << "\n";
    return 1;
  }

  std::string parse_err;
  auto tx_opt = load_pending_tx(release_root, parse_err);
  if (!tx_opt) {
    if (!parse_err.empty()) {
      std::cout << json{{"ok", false},
                        {"action", "halted_manual_repair"},
                        {"error", "corrupt_pending_tx"},
                        {"message", parse_err}}
                       .dump()
                << "\n";
      return 2;
    }
    std::cout << json{{"ok", true},
                      {"action", "noop"},
                      {"reason", "no_pending_tx"}}
                     .dump()
              << "\n";
    return 0;
  }

  PendingTx tx = std::move(*tx_opt);
  if (tx.state == "committed" || tx.state == "rolled_back" ||
      tx.state == "aborted") {
    std::cout << json{{"ok", true},
                      {"action", "noop"},
                      {"state", tx.state},
                      {"tx_id", tx.tx_id}}
                     .dump()
              << "\n";
    return 0;
  }

  if (tx.state == "halted_manual_repair") {
    std::cout << json{{"ok", false},
                      {"action", "halted_manual_repair"},
                      {"tx_id", tx.tx_id},
                      {"reason", "previously_halted"},
                      {"last_error", tx.last_error}}
                     .dump()
              << "\n";
    return 2;
  }

  if (tx.attempts >= 2) {
    tx.state = "halted_manual_repair";
    tx.last_error = "max_recovery_attempts_exceeded";
    (void)save_pending_tx(release_root, tx, err);
    std::cout << json{{"ok", false},
                      {"action", "halted_manual_repair"},
                      {"tx_id", tx.tx_id},
                      {"reason", "max_recovery_attempts_exceeded"},
                      {"attempts", tx.attempts}}
                     .dump()
              << "\n";
    return 2;
  }

  tx.attempts += 1;
  return execute_rollback(release_root, state_dir, socket_path, restart_cmd, tx,
                          "interrupted_tx_resume", 0, crash_detect_ms,
                          ready_timeout_ms, stability_ms, true);
}

int cmd_status(int argc, char **argv) {
  std::string release_root_str = default_release_root();
  std::string state_dir_str = default_state();

  try {
    for (int i = 2; i < argc; ++i) {
      std::string_view arg = argv[i];
      std::string val;
      if (arg == "-h" || arg == "--help") {
        print_usage();
        return 0;
      } else if (match_flag(argc, argv, i, "--release-root", val)) {
        release_root_str = std::move(val);
      } else if (match_flag(argc, argv, i, "--state-dir", val)) {
        state_dir_str = std::move(val);
      } else {
        throw std::runtime_error("unknown option: " + std::string(arg));
      }
    }
  } catch (const std::exception &e) {
    std::cout << json{{"ok", false}, {"error", "invalid_args"},
                      {"message", e.what()}}
                     .dump()
              << "\n";
    return 1;
  }

  fs::path release_root(release_root_str);
  fs::path state_dir(state_dir_str);

  json out = json::object();
  out["ok"] = true;
  out["release_root"] = release_root.string();
  out["state_dir"] = state_dir.string();

  if (auto cur = read_symlink_target(release_root / "current"))
    out["current"] = *cur;
  else
    out["current"] = nullptr;

  if (auto lg = read_file_text(release_root / "last_good"))
    out["last_good"] = trim_whitespace(*lg);
  else
    out["last_good"] = nullptr;

  bool lock_held = false;
  fs::path lock_path = release_root / "updater.lock";
  if (fs::exists(lock_path)) {
    Fd probe(open(lock_path.c_str(), O_RDWR | O_CLOEXEC | O_NOFOLLOW));
    if (probe.fd >= 0) {
      if (flock(probe.fd, LOCK_EX | LOCK_NB) != 0 &&
          (errno == EWOULDBLOCK || errno == EAGAIN)) {
        lock_held = true;
      } else {
        flock(probe.fd, LOCK_UN);
      }
    }
  }
  out["lock_held"] = lock_held;

  std::string parse_err;
  if (auto tx = load_pending_tx(release_root, parse_err))
    out["pending_tx"] = tx->to_json();
  else if (!parse_err.empty())
    out["pending_tx_error"] = parse_err;
  else
    out["pending_tx"] = nullptr;

  json trust = load_trust_json(state_dir);
  out["quarantined"] =
      trust.contains("quarantined") ? trust["quarantined"] : json::object();
  out["history_count"] =
      (trust.contains("history") && trust["history"].is_array())
          ? trust["history"].size()
          : size_t{0};

  std::cout << out.dump(2) << "\n";
  return 0;
}

} // namespace

int side2_updater_main(int argc, char **argv) {
  signal(SIGPIPE, SIG_IGN);
  if (argc < 2) {
    print_usage();
    return 1;
  }
  std::string_view sub = argv[1];
  if (sub == "-h" || sub == "--help" || sub == "help") {
    print_usage();
    return 0;
  }
  if (sub == "apply")
    return cmd_apply(argc, argv);
  if (sub == "resume")
    return cmd_resume(argc, argv);
  if (sub == "status")
    return cmd_status(argc, argv);

  std::cout << json{{"ok", false},
                    {"error", "unknown_subcommand"},
                    {"subcommand", std::string(sub)}}
                   .dump()
            << "\n";
  return 1;
}

} // namespace side2
