#include "daemon/accept_ready.hpp"
#include "daemon/activity.hpp"
#include "daemon/agent_api.hpp"
#include "daemon/audit.hpp"
#include "daemon/auth.hpp"
#include "daemon/child_wait.hpp"
#include "daemon/config_store.hpp"
#include "daemon/crypto.hpp"
#include "daemon/fleet.hpp"
#include "daemon/holder.hpp"
#include "daemon/image_fetch.hpp"
#include "daemon/image_upload.hpp"
#include "daemon/log.hpp"
#include "daemon/lsp.hpp"
#include "daemon/mcp.hpp"
#include "daemon/mesh_config.hpp"
#include "daemon/mesh_server.hpp"
#include "daemon/ops.hpp"
#include "daemon/reaper.hpp"
#include "daemon/reboot_recovery.hpp"
#include "daemon/release.hpp"
#include "daemon/search.hpp"
#include "daemon/store.hpp"
#include "daemon/terminal.hpp"
#include "daemon/terminal_timestamps.hpp"
#include "daemon/transcript_watch.hpp"
#include "daemon/watcher.hpp"
#include "daemon/ws_v2.hpp"
#include "shared/workspace_util.hpp"
#include <algorithm>
#include <array>
#include <cerrno>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <fcntl.h>
#include <filesystem>
#include <fstream>
#include <future>
#include <memory>
#include <set>
#include <sstream>
#include <sys/epoll.h>
#include <sys/random.h>
#include <sys/signalfd.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/wait.h>

namespace side2 {
namespace {
constexpr size_t queue_limit = 24 * 1024 * 1024;
namespace fs = std::filesystem;
const fs::path claude_root = ".claude/projects";
const fs::path codex_root = ".codex/sessions";
const fs::path agy_root = ".gemini/antigravity-cli/brain";
const fs::path agy_history = ".gemini/antigravity-cli/history.jsonl";

fs::path daemon_home() {
  const char *env = getenv("HOME");
  std::error_code ec;
  if (env && fs::path(env).is_absolute()) {
    auto home = fs::canonical(env, ec);
    if (!ec)
      return home;
  }
  throw Problem(ErrorCode::Io, "daemon HOME unavailable");
}

std::string default_phone_token_path() {
  if (const char *ov = getenv("SIDE2_PHONE_TOKEN_FILE"); ov && *ov)
    return ov;
  if (const char *xdg = getenv("XDG_CONFIG_HOME"); xdg && *xdg)
    return std::string(xdg) + "/side2/phone_token";
  const char *home = getenv("HOME");
  return std::string(home && *home ? home : ".") + "/.config/side2/phone_token";
}

std::string default_host_label() {
  char buf[256]{};
  if (gethostname(buf, sizeof(buf) - 1) == 0 && buf[0] != '\0')
    return std::string(buf);
  return "local";
}

std::string default_config_dir() {
  if (const char *xdg = getenv("XDG_CONFIG_HOME"); xdg && *xdg)
    return std::string(xdg) + "/side2";
  const char *home = getenv("HOME");
  return std::string(home && *home ? home : ".") + "/.config/side2";
}

std::string default_release_root_dir() {
  if (const char *ov = getenv("SIDE2_RELEASE_ROOT"); ov && *ov)
    return ov;
  if (const char *xdg = getenv("XDG_DATA_HOME"); xdg && *xdg)
    return std::string(xdg) + "/side2";
  const char *home = getenv("HOME");
  return std::string(home && *home ? home : ".") + "/.local/share/side2";
}

std::string default_trusted_release_keys_path() {
  if (const char *ov = getenv("SIDE2_TRUSTED_RELEASE_KEYS"); ov && *ov)
    return ov;
  return default_config_dir() + "/trusted_release_keys.pub";
}

std::string parse_auto_update_mode(std::string_view raw,
                                   std::string_view source) {
  std::string s(raw);
  for (char &c : s)
    c = char(std::tolower(static_cast<unsigned char>(c)));
  if (s == "off" || s == "stage" || s == "apply")
    return s;
  throw std::runtime_error("invalid " + std::string(source) + " value '" +
                           std::string(raw) + "' (expected off|stage|apply)");
}

std::string parse_update_channel(std::string_view raw,
                                 std::string_view source) {
  std::string s(raw);
  for (char &c : s)
    c = char(std::tolower(static_cast<unsigned char>(c)));
  if (s == "stable" || s == "canary")
    return s;
  throw std::runtime_error("invalid " + std::string(source) + " value '" +
                           std::string(raw) + "' (expected stable|canary)");
}

struct UpdatePolicyConfig {
  std::string auto_update_mode{"stage"};
  std::string update_channel{"stable"};
  std::string config_dir;
  std::string release_root;
  std::string trusted_release_keys_path;
};

uint64_t file_mtime_ms(const struct stat &st) {
  return st.st_mtim.tv_sec < 0 ? 0
                               : uint64_t(st.st_mtim.tv_sec) * 1000 +
                                     st.st_mtim.tv_nsec / 1000000;
}

bool inside(const fs::path &path, const fs::path &root) {
  auto rel = path.lexically_relative(root);
  return !rel.empty() && rel != "." && *rel.begin() != "..";
}

struct TranscriptFile {
  fs::path path;
  Fd fd;
  struct stat info{};
};

TranscriptFile open_transcript(const fs::path &home, const fs::path &path,
                               bool history = false) {
  if (!path.is_absolute() || path.native().find('\0') != std::string::npos)
    throw Problem(ErrorCode::Invalid, "invalid transcript path");
  std::error_code ec;
  auto real = fs::weakly_canonical(path, ec);
  if (ec || (history ? real != home / agy_history
                     : !(inside(real, home / claude_root) ||
                         inside(real, home / codex_root) ||
                         inside(real, home / agy_root))))
    throw Problem(ErrorCode::Invalid, "path outside transcript roots");

  // Pin each directory during descent. A rename or symlink substitution
  // between canonicalization and open must never redirect the final read.
  Fd fd(open(home.c_str(), O_DIRECTORY | O_RDONLY | O_CLOEXEC | O_NOFOLLOW));
  if (fd.fd < 0)
    throw Problem(ErrorCode::Io, "cannot open daemon HOME");
  auto rel = real.lexically_relative(home);
  for (auto it = rel.begin(); it != rel.end(); ++it) {
    int flags = O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK;
    if (std::next(it) != rel.end())
      flags |= O_DIRECTORY;
    Fd next(openat(fd.fd, it->c_str(), flags));
    if (next.fd < 0) {
      auto code = errno == ENOENT                      ? ErrorCode::Missing
                  : errno == ELOOP || errno == ENOTDIR ? ErrorCode::Invalid
                                                       : ErrorCode::Io;
      throw Problem(code, "cannot open transcript path");
    }
    fd = std::move(next);
  }
  TranscriptFile file{real, std::move(fd)};
  if (fstat(file.fd.fd, &file.info) != 0)
    throw Problem(ErrorCode::Io, "cannot stat transcript");
  if (!S_ISREG(file.info.st_mode))
    throw Problem(ErrorCode::Invalid, "expected regular transcript file");
  return file;
}

TranscriptChunk tail_transcript(const TranscriptTail &req) {
  auto file = open_transcript(daemon_home(), req.path);
  auto limit = std::clamp(req.max_bytes, 1u, 1048576u);
  TranscriptChunk out;
  out.file_size = uint64_t(file.info.st_size);
  out.truncated = req.offset > out.file_size;
  out.next_offset =
      out.truncated ? out.file_size - std::min<uint64_t>(limit, out.file_size)
                    : req.offset;
  out.data.resize(std::min<uint64_t>(limit, out.file_size - out.next_offset));
  size_t used = 0;
  while (used < out.data.size()) {
    auto n = pread(file.fd.fd, out.data.data() + used, out.data.size() - used,
                   static_cast<off_t>(out.next_offset));
    if (n < 0 && errno == EINTR)
      continue;
    if (n < 0)
      throw Problem(ErrorCode::Io, "cannot read transcript");
    if (!n)
      break;
    out.next_offset += n;
    used += n;
  }
  out.data.resize(used);
  return out;
}

// Read only the metadata line for a rollout. History may contain several
// entries, so stream it with bounded memory and skip oversized records.
using LookupClock = std::chrono::steady_clock;
struct LookupDeadline {
  LookupClock::time_point until;
  std::stop_token cancel;
  bool expired() const {
    return cancel.stop_requested() || LookupClock::now() >= until;
  }
};
template <class Visit>
void json_lines(const Fd &fd, bool first_only, LookupDeadline deadline,
                Visit visit) {
  constexpr size_t max_line = 4 * 1024 * 1024;
  std::array<char, 8192> chunk;
  std::string line;
  bool oversized = false;
  auto finish_line = [&] {
    if (!oversized && !line.empty()) {
      auto record = Json::parse(line, nullptr, false);
      if (record.is_object())
        visit(record);
    }
    line.clear();
    oversized = false;
  };
  while (!deadline.expired()) {
    auto n = read(fd.fd, chunk.data(), chunk.size());
    if (n < 0 && errno == EINTR)
      continue;
    if (n <= 0) {
      if (n == 0)
        finish_line();
      return;
    }
    std::string_view rest(chunk.data(), size_t(n));
    while (!rest.empty()) {
      auto end = rest.find('\n');
      auto part = rest.substr(0, end);
      if (line.size() + part.size() > max_line) {
        if (first_only)
          return;
        oversized = true;
      }
      if (!oversized)
        line.append(part);
      if (end == rest.npos)
        break;
      finish_line();
      if (first_only)
        return;
      rest.remove_prefix(end + 1);
    }
  }
}

std::string string_field(const Json &j, const char *key) {
  auto it = j.find(key);
  return it != j.end() && it->is_string() ? it->get<std::string>() : "";
}

std::string workspace_path(const fs::path &path) {
  if (!path.is_absolute())
    return {};
  auto s = path.lexically_normal().string();
  while (s.size() > 1 && s.back() == '/')
    s.pop_back();
  if (s == "/var/home" || s.starts_with("/var/home/"))
    s.erase(0, 4);
  return s;
}

bool single_name(const std::string &id) {
  return !id.empty() && id != "." && id != ".." && id.find('/') == id.npos &&
         id.find('\0') == id.npos;
}

template <class Visit>
void entries(const fs::path &dir, LookupDeadline deadline, Visit visit) {
  if (deadline.expired())
    return;
  std::error_code ec;
  if (fs::symlink_status(dir, ec).type() != fs::file_type::directory)
    return;
  fs::directory_iterator it(dir, fs::directory_options::skip_permission_denied, ec);
  for (fs::directory_iterator end; !ec && it != end && !deadline.expired();
       it.increment(ec))
    visit(*it);
}

struct Candidate {
  fs::path path;
  std::string id;
  fs::file_time_type mtime;
};

TranscriptPath find_transcript(const TranscriptFind &req, uint64_t earliest_ms,
                               LookupDeadline deadline) {
  if (deadline.expired())
    return {};
  const auto &h = req.harness, &id = req.external_session_id;
  auto cwd = workspace_path(req.cwd);
  if ((!id.empty() && !single_name(id)) || (id.empty() && cwd.empty()) ||
      (h != "claude" && h != "codex" && h != "agy"))
    return {};
  auto home = daemon_home();
  std::vector<Candidate> candidates;
  auto add = [&](const fs::path &p, const std::string &candidate_id) {
    std::error_code ec;
    auto mtime = fs::last_write_time(p, ec);
    if (!ec)
      candidates.push_back({p, candidate_id, mtime});
  };
  if (h == "claude") {
    auto project_key = [](std::string s) {
      for (char &c : s)
        if (!((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
              (c >= '0' && c <= '9')))
          c = '-';
      return s;
    };
    auto key = project_key(cwd);
    auto alias = cwd == "/home" || cwd.starts_with("/home/")
                     ? project_key("/var" + cwd)
                     : key;
    entries(home / claude_root, deadline, [&](const auto &project) {
      if (!id.empty()) {
        add(project.path() / (id + ".jsonl"), id);
      } else if (project.path().filename() == key ||
                 project.path().filename() == alias) {
        entries(project.path(), deadline, [&](const auto &file) {
          if (file.path().extension() == ".jsonl")
            add(file.path(), file.path().stem().string());
        });
      }
    });
  } else if (h == "codex") {
    std::vector<fs::path> dirs{home / codex_root};
    for (size_t digits : {4, 2, 2}) {
      std::vector<fs::path> next;
      for (const auto &dir : dirs)
        entries(dir, deadline, [&](const auto &e) {
          auto name = e.path().filename().string();
          if (name.size() == digits &&
              name.find_first_not_of("0123456789") == name.npos)
            next.push_back(e.path());
        });
      dirs = std::move(next);
    }
    for (const auto &day : dirs)
      entries(day, deadline, [&](const auto &file) {
        auto p = file.path();
        auto stem = p.stem().string();
        constexpr std::string_view prefix = "rollout-";
        constexpr size_t stamp_end =
            prefix.size() + sizeof("YYYY-MM-DDTHH-MM-SS") - 1;
        if (p.extension() != ".jsonl" || !stem.starts_with(prefix))
          return;
        // Normal rollout names encode the complete ID after a timestamp.
        // An exact ID needs no metadata read, even while the file is new.
        std::string cid;
        if (stem.size() > stamp_end && stem[stamp_end] == '-')
          cid = stem.substr(stamp_end + 1);
        if (id.empty() || cid == id ||
            (cid.empty() && stem.ends_with("-" + id)))
          add(p, cid);
      });
  } else {
    auto conversation = [&](const std::string &cid) {
      if (single_name(cid))
        add(home / agy_root / cid / ".system_generated/logs/transcript.jsonl",
            cid);
    };
    if (!id.empty())
      conversation(id);
    else {
      std::set<std::string> seen;
      try {
        auto file = open_transcript(home, home / agy_history, true);
        json_lines(file.fd, false, deadline, [&](const Json &line) {
          auto cid = string_field(line, "conversationId");
          if (workspace_path(string_field(line, "workspace")) == cwd &&
              seen.insert(cid).second)
            conversation(cid);
        });
      } catch (const Problem &) {
        return {};
      }
    }
  }

  if (deadline.expired())
    return {};
  std::sort(candidates.begin(), candidates.end(),
            [](const auto &a, const auto &b) {
              return std::tie(a.mtime, a.path) > std::tie(b.mtime, b.path);
            });
  for (auto &candidate : candidates) {
    if (deadline.expired())
      return {};
    try {
      auto file = open_transcript(home, candidate.path);
      if (file_mtime_ms(file.info) < earliest_ms)
        break;
      if (h == "codex" && (id.empty() || candidate.id != id)) {
        std::string matched;
        json_lines(file.fd, true, deadline, [&](const Json &meta) {
          auto payload = meta.find("payload");
          if (string_field(meta, "type") != "session_meta" ||
              payload == meta.end() || !payload->is_object())
            return;
          auto cid = string_field(*payload, "id");
          if (cid.empty())
            cid = candidate.id;
          if (id.empty() ? workspace_path(string_field(*payload, "cwd")) == cwd
                         : cid == id)
            matched = std::move(cid);
        });
        if (matched.empty())
          continue;
        candidate.id = std::move(matched);
      }
      return {file.path.string(), h, candidate.id};
    } catch (const Problem &) {
      // A candidate may disappear or be a symlink out of the allowed roots.
    }
  }
  return {};
}

uint64_t parse_iso8601_utc_ms(std::string_view ts) {
  // Parse YYYY-MM-DDTHH:MM:SS(.mmm)?Z into UTC epoch milliseconds.
  if (ts.size() < 20 || ts[4] != '-' || ts[7] != '-' ||
      (ts[10] != 'T' && ts[10] != 't') || ts[13] != ':' || ts[16] != ':')
    return 0;
  auto parse_int = [](std::string_view s, int &out) {
    auto [ptr, ec] = std::from_chars(s.data(), s.data() + s.size(), out);
    return ec == std::errc() && ptr == s.data() + s.size();
  };
  int Y{}, M{}, D{}, h{}, m{}, sec{};
  if (!parse_int(ts.substr(0, 4), Y) || !parse_int(ts.substr(5, 2), M) ||
      !parse_int(ts.substr(8, 2), D) || !parse_int(ts.substr(11, 2), h) ||
      !parse_int(ts.substr(14, 2), m) || !parse_int(ts.substr(17, 2), sec))
    return 0;
  size_t pos = 19;
  uint64_t frac_ms = 0;
  if (pos < ts.size() && ts[pos] == '.') {
    ++pos;
    uint64_t scale = 100;
    while (pos < ts.size() &&
           std::isdigit(static_cast<unsigned char>(ts[pos]))) {
      if (scale > 0) {
        frac_ms += uint64_t(ts[pos] - '0') * scale;
        scale /= 10;
      }
      ++pos;
    }
  }
  if (pos >= ts.size() || (ts[pos] != 'Z' && ts[pos] != 'z'))
    return 0;
  std::tm tm{};
  tm.tm_year = Y - 1900;
  tm.tm_mon = M - 1;
  tm.tm_mday = D;
  tm.tm_hour = h;
  tm.tm_min = m;
  tm.tm_sec = sec;
  time_t epoch = timegm(&tm);
  if (epoch < 0)
    return 0;
  return uint64_t(epoch) * 1000ULL + frac_ms;
}

// Disambiguate Codex sessions sharing a cwd when codex app-server owns the
// rollout fds and hooks: match the foreground codex PID's start time against
// unowned rollout session_meta timestamps within [-1s, +15s], requiring a
// unique rollout and no competing unidentified codex PID in that same window.
TranscriptPath find_codex_rollout_by_start_time(
    const std::string &raw_cwd, uint64_t proc_start_ms,
    const std::set<std::string> &owned_ids,
    const std::vector<uint64_t> &competing_starts, LookupDeadline deadline) {
  if (!proc_start_ms || deadline.expired())
    return {};
  auto cwd = workspace_path(raw_cwd);
  if (cwd.empty())
    return {};
  auto home = daemon_home();
  std::vector<fs::path> dirs{home / codex_root};
  for (size_t digits : {4, 2, 2}) {
    std::vector<fs::path> next;
    for (const auto &dir : dirs)
      entries(dir, deadline, [&](const auto &e) {
        auto name = e.path().filename().string();
        if (name.size() == digits &&
            name.find_first_not_of("0123456789") == name.npos)
          next.push_back(e.path());
      });
    dirs = std::move(next);
  }
  std::vector<Candidate> candidates;
  for (const auto &day : dirs)
    entries(day, deadline, [&](const auto &file) {
      auto p = file.path();
      auto stem = p.stem().string();
      constexpr std::string_view prefix = "rollout-";
      constexpr size_t stamp_end =
          prefix.size() + sizeof("YYYY-MM-DDTHH-MM-SS") - 1;
      if (p.extension() != ".jsonl" || !stem.starts_with(prefix))
        return;
      std::string cid;
      if (stem.size() > stamp_end && stem[stamp_end] == '-')
        cid = stem.substr(stamp_end + 1);
      if (!cid.empty() && owned_ids.contains(cid))
        return;
      std::error_code ec;
      auto mtime = fs::last_write_time(p, ec);
      if (!ec)
        candidates.push_back({p, std::move(cid), mtime});
    });
  if (deadline.expired())
    return {};
  std::sort(candidates.begin(), candidates.end(),
            [](const auto &a, const auto &b) {
              return std::tie(a.mtime, a.path) > std::tie(b.mtime, b.path);
            });
  const uint64_t win_lo = proc_start_ms > 1000 ? proc_start_ms - 1000 : 0;
  const uint64_t win_hi = proc_start_ms + 15000;
  const uint64_t min_mtime = proc_start_ms > 5000 ? proc_start_ms - 5000 : 0;
  TranscriptPath match;
  uint64_t match_ts = 0;
  size_t match_count = 0;
  for (auto &candidate : candidates) {
    if (deadline.expired())
      return {};
    try {
      auto file = open_transcript(home, candidate.path);
      if (file_mtime_ms(file.info) < min_mtime)
        break;
      std::string cid;
      uint64_t ts_ms = 0;
      json_lines(file.fd, true, deadline, [&](const Json &meta) {
        auto payload = meta.find("payload");
        if (string_field(meta, "type") != "session_meta" ||
            payload == meta.end() || !payload->is_object())
          return;
        if (workspace_path(string_field(*payload, "cwd")) != cwd)
          return;
        auto found_id = string_field(*payload, "id");
        if (found_id.empty())
          found_id = candidate.id;
        if (found_id.empty() || owned_ids.contains(found_id))
          return;
        uint64_t pts = parse_iso8601_utc_ms(string_field(*payload, "timestamp"));
        if (!pts)
          pts = parse_iso8601_utc_ms(string_field(meta, "timestamp"));
        if (!pts || pts < win_lo || pts > win_hi)
          return;
        cid = std::move(found_id);
        ts_ms = pts;
      });
      if (!cid.empty()) {
        ++match_count;
        if (match_count > 1)
          return {};
        match = {file.path.string(), "codex", std::move(cid)};
        match_ts = ts_ms;
      }
    } catch (const Problem &) {
    }
  }
  if (match_count != 1)
    return {};
  for (uint64_t other_start : competing_starts) {
    if (!other_start)
      continue;
    uint64_t o_lo = other_start > 1000 ? other_start - 1000 : 0;
    uint64_t o_hi = other_start + 15000;
    if (match_ts >= o_lo && match_ts <= o_hi)
      return {};
  }
  return match;
}

struct Client {
  Fd socket;
  uint64_t cookie{};
  CallerContext caller;
  bool bridge{}, config_capable{}, fleet_bound{}, fleet_hub{};
  SessionId bound_session_id{};
  bool ready{}, drop{}, closing{};
  Bytes incoming;
  std::deque<std::shared_ptr<const Bytes>> outgoing;
  size_t offset{}, queued{};
  std::set<SessionId> attached;
  std::map<SessionId, Generation> last_sent;
  std::set<SessionId> pending_frames;
  uint64_t last_frame_ms{};
  uint64_t capabilities{WireCapNone};
  uint16_t min_frame_interval_ms{16};
  uint32_t max_queued_bytes{1024 * 1024};
};
class Server {
  static constexpr size_t max_event_ring = 512;
  static constexpr uint64_t supported_wire_caps =
      WireCapCompactFrames | WireCapEventReplay | WireCapTranscriptPush |
      WireCapFleetMesh | WireCapHeartbeat | WireCapImageFetch |
      WireCapTerminalRename | WireCapLifecycleEvents | WireCapTabUpdateIfRevision |
      WireCapTerminalSendSignal | WireCapWorkspaceEdits | WireCapImageUpload |
      WireCapAgentV1 | WireCapPromptV2;
  Store store;
  AuthStore auth_store;
  AuditLog audit_log;
  HostIdentity host_identity;
  std::unique_ptr<KnownPeersStore> known_peers;
  std::unique_ptr<MeshConfigStore> mesh_config;
  std::unique_ptr<ReleaseTrustStore> release_trust;
  std::unique_ptr<ReleaseCache> release_cache;
  std::vector<std::string> unavailable;
  UpdatePolicyConfig update_cfg;
  std::string current_exe_sha256;
  Search search, file_search;
  struct FileQuery {
    uint64_t cookie;
    McpHostOps::FileTask work;
    HeldTerminal::RpcReply reply;
  };
  std::deque<FileQuery> file_queries;
  std::stop_source file_stop;
  std::future<Message> file_result;

  // One bounded discovery worker, independent of interactive file searches.
  // The loop takes an identity snapshot before queuing and checks it again
  // before binding a path. A WS subscription only looks up a path.
  struct LookupPlan {
    TranscriptFind req;
    std::string cwd, observed_cwd, harness, external_id;
    uint64_t created{};
    uint64_t process_start_ms{};
    std::set<std::string> owned_ids;
    std::vector<uint64_t> competing_starts;
    bool known{}, bind{}, alive{};
    LookupDeadline deadline;
  };
  struct LookupJob {
    uint64_t ipc_cookie;
    LookupPlan plan;
    std::stop_source cancel;
    HeldTerminal::RpcReply reply;
  };
  struct LookupMatch {
    TranscriptPath path;
    bool bind{};
    bool start_time_matched{};
  };
  std::deque<LookupJob> lookups;
  std::future<LookupMatch> lookup_result;
  Watcher watcher;
  TranscriptWatcher transcript_watcher;
  std::unique_ptr<AgentApi> agents;
  std::unique_ptr<FleetMesh> fleet;
  std::unique_ptr<WsV2Server> ws_v2;
  std::unique_ptr<MeshServer> mesh_server;
  std::string path, state_dir, ws_unix_path, ws_v2_listen_addr, mesh_listen_addr;
  bool ws_v2_tls{false};
  bool use_holders{true};
  ReapConfig reap_cfg;
  RebootRecoveryConfig recovery_cfg;
  std::deque<PendingSessionRecovery> pending_recoveries;
  struct PendingHolder {
    std::string path, reason;
    uint64_t due_ms{}, delay_ms{250};
  };
  struct HolderResult {
    std::unique_ptr<HeldTerminal> terminal;
    std::string reason;
    bool gone{};
  };
  std::map<SessionId, PendingHolder> late_holders;
  SessionId adopting{};
  std::future<HolderResult> adoption;
  struct PendingCreation {
    SessionId sid;
    std::string cwd, socket;
    int client_fd;
    uint64_t cookie;
    HeldTerminal::RpcReply reply;
    std::future<std::unique_ptr<HeldTerminal>> ready;
  };
  std::deque<PendingCreation> launching;
  std::deque<SessionId> reconnect_queue;
  std::map<SessionId, std::future<HolderResult>> reconnecting;
  std::vector<SessionRecoveryRecord> recovered_sessions;
  std::vector<SessionRecoveryRecord> failed_recoveries;
  size_t auto_recovered_count{0};
  uint64_t next_recovery_ms{0};
  Fd socket_lock, listener, loop, signals;
  Activity activity;
  bool bound{}, running{true};
  DaemonId id;
  std::string boot_id_hex;
  uint64_t daemon_epoch{};
  std::map<int, Client> clients;
  std::unique_ptr<Lsp> lsp;
  std::unique_ptr<Mcp> mcp;
  uint64_t next_client{};
  uint64_t next_event_seq{0};
  std::deque<std::pair<uint64_t, Message>> event_ring;
  std::map<SessionId, std::unique_ptr<HeldTerminal>> terminals;
  struct IdentityProbe {
    ForegroundAgent process;
    bool direct{};
    uint64_t next_probe_ms{}, next_lookup_ms{};
    std::optional<uint64_t> checked_workspace_rev;
    std::string checked_cwd;
    // Recovered holders use the creation time of their private socket.
    uint64_t created_ms =
        std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::system_clock::now().time_since_epoch())
            .count();
    std::string launch_cwd;
    TranscriptPath discovered;
    AgentState previous_state{AgentState::Unknown};
    std::optional<Generation> screen_generation;
    std::string screen_harness;
    AgentStatusUpdate screen_status;
    std::pair<std::string, std::string> published;
    bool has_published_status{};
    AgentState published_state{AgentState::Unknown};
    std::string published_source;
    std::string published_detail;
  };
  std::map<SessionId, IdentityProbe> probes;
  uint64_t identity_tick_ms{};
  std::map<int, SessionId> masters;
  std::map<SessionId, TerminalExited> pending_exit;
  std::map<SessionId, uint64_t> dead_since_ms;
  std::map<SessionId, TerminalTimestamps> session_timestamps;
  bool timestamps_dirty{};
  uint64_t last_timestamps_flush_ms{};
  static constexpr uint64_t kTimestampsFlushIntervalMs = 10000;
  TerminalTimestamps note_terminal_activity(HeldTerminal &t, bool notify_ws) {
    int64_t now = int64_t(wall_now_ms());
    t.touch_activity(now);
    auto sid = t.summary.session_id;
    auto &ts = session_timestamps[sid];
    if (t.created_at_ms > 0 &&
        (ts.created_at_ms <= 0 || t.created_at_ms < ts.created_at_ms))
      ts.created_at_ms = t.created_at_ms;
    else if (ts.created_at_ms > 0 && t.created_at_ms != ts.created_at_ms)
      t.created_at_ms = ts.created_at_ms;
    touch_terminal_timestamps(ts, t.last_activity_ms);
    t.last_activity_ms = ts.last_activity_ms;
    timestamps_dirty = true;
    if (notify_ws && ws_v2)
      ws_v2->on_terminal_activity(sid, ts);
    return ts;
  }
  void note_terminal_activity(SessionId sid, bool notify_ws) {
    if (!sid.value)
      return;
    if (auto it = terminals.find(sid); it != terminals.end())
      (void)note_terminal_activity(*it->second, notify_ws);
  }
  void flush_terminal_timestamps(bool force = false) {
    if (!timestamps_dirty)
      return;
    uint64_t now = now_ms();
    if (!force && last_timestamps_flush_ms > 0 &&
        now >= last_timestamps_flush_ms &&
        now - last_timestamps_flush_ms < kTimestampsFlushIntervalMs)
      return;
    save_terminal_timestamps(state_dir, session_timestamps);
    timestamps_dirty = false;
    last_timestamps_flush_ms = now;
  }
  struct QueuedSubmit {
    std::string text;
    bool append_cr{};
    bool body_sent{};
    uint64_t due_ms{};
    uint64_t delay_ms{60};
    std::optional<TerminalKeyEvent> key;
    bool paste{};
  };
  std::map<SessionId, std::deque<QueuedSubmit>> submit_queues;
  void queue_after_submit(std::deque<QueuedSubmit> &q, QueuedSubmit input) {
    size_t bytes = 0;
    auto size = [](const auto &entry) {
      return entry.key ? entry.key->utf8.size() : entry.text.size();
    };
    for (const auto &entry : q)
      bytes += size(entry);
    if (q.size() >= 256 || bytes + size(input) > 4 * 1024 * 1024)
      throw Problem(ErrorCode::Limit, "terminal submit queue full");
    q.push_back(std::move(input));
  }
  void enqueue_terminal_send(SessionId sid, std::string text, bool append_cr,
                             uint64_t delay_ms) {
    auto &t = term(sid);
    auto &q = submit_queues[sid];
    if (q.empty()) {
      if (!append_cr) {
        if (!text.empty()) {
          with_holder_write(t, [&] { t.queue(text); });
          note_terminal_activity(t, true);
        }
        submit_queues.erase(sid);
      } else if (text.empty()) {
        with_holder_write(t, [&] { t.queue("\r"); });
        note_terminal_activity(t, true);
        submit_queues.erase(sid);
      } else {
        with_holder_write(t, [&] { t.queue(text); });
        note_terminal_activity(t, true);
        q.push_back(QueuedSubmit{"", true, true, now_ms() + delay_ms, delay_ms});
      }
      return;
    }
    queue_after_submit(q, QueuedSubmit{std::move(text), append_cr, false, 0, delay_ms});
    note_terminal_activity(t, true);
  }
  void drain_submit_queues() {
    if (submit_queues.empty())
      return;
    uint64_t now = now_ms();
    for (auto it = submit_queues.begin(); it != submit_queues.end();) {
      auto tit = terminals.find(it->first);
      if (tit == terminals.end() || !tit->second->summary.alive) {
        it = submit_queues.erase(it);
        continue;
      }
      auto &t = *tit->second;
      auto &q = it->second;
      while (!q.empty()) {
        auto &front = q.front();
        if (front.body_sent) {
          if (front.due_ms > now)
            break;
          try {
            with_holder_write(t, [&] { t.queue("\r"); });
            note_terminal_activity(t, true);
          } catch (...) {
            q.clear();
            break;
          }
          q.pop_front();
        } else {
          if (!front.append_cr) {
            if (front.key || front.paste || !front.text.empty()) {
              try {
                with_holder_write(t, [&] {
                  if (front.key)
                    t.key(*front.key);
                  else if (front.paste)
                    t.paste(front.text);
                  else
                    t.queue(front.text);
                });
                note_terminal_activity(t, true);
              } catch (...) {
                q.clear();
                break;
              }
            }
            q.pop_front();
          } else if (front.text.empty()) {
            try {
              with_holder_write(t, [&] { t.queue("\r"); });
              note_terminal_activity(t, true);
            } catch (...) {
              q.clear();
              break;
            }
            q.pop_front();
          } else {
            try {
              with_holder_write(t, [&] { t.queue(front.text); });
              note_terminal_activity(t, true);
            } catch (...) {
              q.clear();
              break;
            }
            front.text.clear();
            front.body_sent = true;
            front.due_ms = now + front.delay_ms;
            break;
          }
        }
      }
      if (q.empty())
        it = submit_queues.erase(it);
      else
        ++it;
    }
  }
  void watch(int fd, uint32_t events, int op = EPOLL_CTL_MOD) {
    epoll_event e{};
    e.events = events;
    e.data.fd = fd;
    sys_check(epoll_ctl(loop.fd, op, fd, &e) == 0, "epoll_ctl");
  }
  void arm(Client &c) {
    watch(c.socket.fd, (c.closing ? 0u : (EPOLLIN | EPOLLRDHUP)) |
                           (!c.outgoing.empty() ? EPOLLOUT : 0u));
  }
  void enqueue(Client &c, std::shared_ptr<const Bytes> data) {
    if (c.drop || c.closing)
      return;
    if (data->size() > queue_limit - c.queued) {
      c.drop = true;
      return;
    }
    c.queued += data->size();
    bool first = c.outgoing.empty();
    c.outgoing.push_back(std::move(data));
    if (first)
      arm(c);
  }
  static bool is_replayable_event(const Message &m) {
    return std::holds_alternative<WorkspaceStateUpdated>(m) ||
           std::holds_alternative<TerminalStatusUpdate>(m) ||
           std::holds_alternative<AgentStatusUpdate>(m) ||
           std::holds_alternative<PromptOpened>(m) ||
           std::holds_alternative<PromptResult>(m) ||
           std::holds_alternative<PromptV2Opened>(m) ||
           std::holds_alternative<PromptV2Result>(m) ||
           std::holds_alternative<ConfigChanged>(m) ||
           std::holds_alternative<TerminalExited>(m) ||
           std::holds_alternative<TerminalLifecycleEvent>(m);
  }
  void replay_events(Client &c, uint64_t resume_event_seq) {
    uint64_t last_sent_seq = resume_event_seq;
    for (const auto &[seq, ev] : event_ring) {
      if (seq <= resume_event_seq)
        continue;
      if (!c.config_capable && std::holds_alternative<ConfigChanged>(ev))
        continue;
      if ((c.capabilities & WireCapLifecycleEvents) == 0 &&
          std::holds_alternative<TerminalLifecycleEvent>(ev))
        continue;
      if ((c.capabilities & WireCapPromptV2) == 0) {
        if (const auto *p2 = std::get_if<PromptV2Opened>(&ev)) {
          enqueue(c, std::make_shared<const Bytes>(
                         encode({{}, downgrade_prompt_v1(*p2)})));
        } else if (const auto *r2 = std::get_if<PromptV2Result>(&ev)) {
          enqueue(c, std::make_shared<const Bytes>(
                         encode({{}, downgrade_result_v1(*r2)})));
        } else {
          enqueue(c, std::make_shared<const Bytes>(encode({{}, ev})));
        }
      } else {
        enqueue(c, std::make_shared<const Bytes>(encode({{}, ev})));
      }
      enqueue(c, std::make_shared<const Bytes>(
                     encode({{}, EventSeqMarker{seq}})));
      last_sent_seq = seq;
      if (c.drop || c.closing)
        break;
    }
    if (!c.drop && !c.closing && !event_ring.empty() &&
        event_ring.back().first > last_sent_seq &&
        (c.capabilities & WireCapEventReplay) != 0) {
      enqueue(c, std::make_shared<const Bytes>(
                     encode({{}, EventSeqMarker{event_ring.back().first}})));
    }
  }
  void emit(const Message &m, std::optional<SessionId> session = {}) {
    if (auto *b = std::get_if<BufferUpdated>(&m);
        b && (b->end_byte > b->start_byte || !b->replacement_utf8.empty()))
      lsp->sync(b->buffer_id);
    if (mcp)
      mcp->event(m);
    if (agents)
      agents->directory.event(m);
    if (const auto *po2 = std::get_if<PromptV2Opened>(&m))
      note_terminal_activity(po2->session_id, true);
    else if (const auto *po = std::get_if<PromptOpened>(&m))
      note_terminal_activity(po->session_id, true);
    else if (const auto *pr2 = std::get_if<PromptV2Result>(&m); pr2 && mcp)
      note_terminal_activity(mcp->prompt_session(pr2->prompt_id, pr2->prompt_epoch), true);
    else if (const auto *pr = std::get_if<PromptResult>(&m); pr && mcp)
      note_terminal_activity(mcp->prompt_session(pr->prompt_id, pr->prompt_epoch), true);
    uint64_t seq = 0;
    if (is_replayable_event(m)) {
      seq = ++next_event_seq;
      event_ring.emplace_back(seq, m);
      while (event_ring.size() > max_event_ring)
        event_ring.pop_front();
    }
    if (ws_v2)
      ws_v2->on_event(seq, m);
    std::shared_ptr<const Bytes> blob;
    std::shared_ptr<const Bytes> v1_prompt_blob;
    std::shared_ptr<const Bytes> seq_blob;
    const auto *p2 = std::get_if<PromptV2Opened>(&m);
    const auto *r2 = std::get_if<PromptV2Result>(&m);
    for (auto &[fd, c] : clients)
      if (c.ready && !c.drop && !c.fleet_bound &&
          (c.config_capable || !std::holds_alternative<ConfigChanged>(m)) &&
          ((c.capabilities & WireCapLifecycleEvents) != 0 ||
           !std::holds_alternative<TerminalLifecycleEvent>(m)) &&
          c.bridge == std::holds_alternative<McpNotification>(m) &&
          (!session || c.attached.contains(*session))) {
        if ((p2 || r2) && (c.capabilities & WireCapPromptV2) == 0) {
          if (!v1_prompt_blob) {
            if (p2)
              v1_prompt_blob = std::make_shared<const Bytes>(
                  encode({{}, downgrade_prompt_v1(*p2)}));
            else
              v1_prompt_blob = std::make_shared<const Bytes>(
                  encode({{}, downgrade_result_v1(*r2)}));
          }
          enqueue(c, v1_prompt_blob);
        } else {
          if (!blob)
            blob = std::make_shared<const Bytes>(encode({{}, m}));
          enqueue(c, blob);
        }
        if (seq && (c.capabilities & WireCapEventReplay) != 0) {
          if (!seq_blob)
            seq_blob = std::make_shared<const Bytes>(
                encode({{}, EventSeqMarker{seq}}));
          enqueue(c, seq_blob);
        }
      }
  }
  HeldTerminal &term(SessionId sid) {
    auto it = terminals.find(sid);
    if (it == terminals.end())
      throw Problem(ErrorCode::Missing, "unknown terminal");
    return *it->second;
  }
  auto list() const {
    std::vector<TerminalSummary> out;
    for (auto &[sid, t] : terminals)
      out.push_back(t->summary);
    return out;
  }
  std::string activity_snapshot() const {
    // Use already published state. Do not probe processes, attach to panes,
    // clear unread marks or issue fresh RPCs to other hosts for observers.
    std::vector<AgentStatusUpdate> reports;
    for (const auto &[sid, probe] : probes) {
      if (!probe.has_published_status)
        continue;
      AgentStatusUpdate item{};
      item.session_id = sid;
      item.state = probe.published_state;
      item.source = probe.published_source;
      item.harness = probe.published.first;
      reports.push_back(std::move(item));
    }
    return activity_json(now_ms(), fleet->local_label(), store.workspace(),
                         list(), reports, mcp->prompts(), fleet->list_peers());
  }
  void arm(HeldTerminal &t) {
    if (t.fd.fd >= 0)
      watch(t.fd.fd, EPOLLIN | (t.wants_write() ? EPOLLOUT : 0u));
  }
  static uint64_t now_ms() {
    return uint64_t(std::chrono::duration_cast<std::chrono::milliseconds>(
                        std::chrono::steady_clock::now().time_since_epoch())
                        .count());
  }
  static uint64_t wall_now_ms() {
    return uint64_t(std::chrono::duration_cast<std::chrono::milliseconds>(
                        std::chrono::system_clock::now().time_since_epoch())
                        .count());
  }
  std::vector<ReapCandidate> reap_candidates() const {
    std::vector<ReapCandidate> out;
    out.reserve(terminals.size());
    for (const auto &[sid, t] : terminals)
      out.push_back({sid, t->summary.alive, t->summary.exit_status});
    return out;
  }
  bool record_terminal_dead(SessionId sid, bool persist = true) {
    auto [it, inserted] = dead_since_ms.emplace(sid, wall_now_ms());
    if (inserted && persist)
      save_dead_timestamps(state_dir, dead_since_ms);
    return inserted;
  }
  std::set<SessionId> referenced_workspace_sessions() const {
    std::set<SessionId> out;
    for (const auto &tab : store.workspace().tabs)
      for (const auto &node : tab.nodes)
        if (!node.is_split && node.kind == PaneKind::Terminal &&
            node.session_id.value)
          out.insert(node.session_id);
    return out;
  }
  void emit_detached_terminals(const std::set<SessionId> &before,
                               std::string_view cause) {
    auto after = referenced_workspace_sessions();
    uint64_t rev = store.workspace().workspace_rev;
    for (SessionId sid : before) {
      if (!after.contains(sid)) {
        if (auto it = terminals.find(sid); it != terminals.end()) {
          emit(TerminalLifecycleEvent{sid, TerminalLifecycleKind::Detached,
                                      it->second->summary.exit_status, rev,
                                      std::string(cause)});
        }
      }
    }
  }
  bool destroy_terminal(SessionId sid,
                        ReapPaneAction pane_action = ReapPaneAction::None,
                        bool persist_dead = true,
                        std::string_view cause = "closed") {
    auto it = terminals.find(sid);
    if (it == terminals.end())
      return false;
    auto &t = *it->second;
    int32_t exit_status = t.summary.exit_status;
    note_terminal_activity(t, false);
    if (t.fd.fd >= 0) {
      epoll_ctl(loop.fd, EPOLL_CTL_DEL, t.fd.fd, nullptr);
      masters.erase(t.fd.fd);
    }
    t.close_holder();
    for (auto &[fd, p] : clients) {
      p.attached.erase(sid);
      p.last_sent.erase(sid);
      p.pending_frames.erase(sid);
    }
    if (ws_v2)
      ws_v2->on_terminal_removed(sid);
    terminals.erase(it);
    probes.erase(sid);
    submit_queues.erase(sid);
    pending_exit.erase(sid);
    bool removed_dead = dead_since_ms.erase(sid) > 0;
    if (removed_dead && persist_dead)
      save_dead_timestamps(state_dir, dead_since_ms);
    bool ws_changed = false;
    if (pane_action == ReapPaneAction::ClosePane)
      ws_changed = store.close_terminal_pane(sid);
    else if (pane_action == ReapPaneAction::DetachKeep)
      ws_changed = store.detach_reaped_terminal(sid);
    if (ws_changed)
      emit(WorkspaceStateUpdated{store.workspace()});
    emit(TerminalLifecycleEvent{sid, TerminalLifecycleKind::Removed,
                                exit_status, store.workspace().workspace_rev,
                                std::string(cause)});
    if (session_timestamps.erase(sid) > 0) {
      timestamps_dirty = true;
      flush_terminal_timestamps(true);
    }
    return true;
  }
  void reap_dead_terminals() {
    bool dead_dirty = false;
    auto to_reap =
        plan_reap_sweep(reap_cfg, store.workspace(), reap_candidates(),
                        dead_since_ms, wall_now_ms(), dead_dirty);
    for (const auto &decision : to_reap) {
      if (destroy_terminal(decision.session_id, decision.action,
                           /*persist_dead=*/false, "reaped"))
        dead_dirty = true;
    }
    if (dead_dirty)
      save_dead_timestamps(state_dir, dead_since_ms);
  }
  // Keep guesses outside the holder's tracker. Its registered identity is
  // authoritative and participates in stale-hook rejection.
  AgentStatusUpdate resolved_status(HeldTerminal &t) {
    auto &probe = probes[t.summary.session_id];
    auto now = now_ms();
    if (t.summary.alive && now >= probe.next_probe_ms) {
      pid_t root = t.is_held() ? holder_pty_child(t.fd.fd) : t.local_pid();
      auto process = inspect_pty_foreground(root);
      if (process.pid != probe.process.pid ||
          process.harness != probe.process.harness) {
        probe.discovered = {};
        probe.screen_generation.reset();
      }
      probe.direct = process.pid == root && direct_agent(root, process.harness);
      probe.process = std::move(process);
      probe.next_probe_ms = now + 1000;
    }
    if (probe.screen_generation != t.summary.generation) {
      auto lines = frame_plain_lines(t.current_screen());
      probe.screen_harness = visible_agent_harness(lines);
      if (t.summary.alive && (t.is_held() || probe.process.harness == "codex")) {
        AgentStatusTracker local_screen(t.summary.session_id);
        std::string h = !t.current_agent_status().harness.empty()
                            ? t.current_agent_status().harness
                            : (!probe.process.harness.empty()
                                   ? probe.process.harness
                                   : probe.screen_harness);
        if (!h.empty())
          local_screen.set_identity(h, "");
        local_screen.observe_screen(lines);
        probe.screen_status = local_screen.status();
      } else {
        probe.screen_status = {};
      }
      probe.screen_generation = t.summary.generation;
    }
    auto ag = with_detected_identity(t.current_agent_status(), probe.process,
                                     probe.screen_harness);
    // Reclassify surviving holders in the daemon, including ones from
    // before inline questions existed. A hook owns the activity state.
    bool pending = question_pending(probe.screen_status) && ag.harness == "codex";
    if (t.summary.alive &&
        (pending || (t.is_held() && probe.screen_status.state != AgentState::Unknown))) {
      auto source = activity_source(ag);
      bool holder_is_explicit = !source.empty() && source != "unknown" &&
                                source != "hook" && !source.starts_with("screen:");
      bool daemon_high_priority =
          probe.screen_status.source == "screen:approval" ||
          probe.screen_status.source == "screen:question";
      if (!holder_is_explicit &&
          (daemon_high_priority || source.empty() ||
           source == "unknown" || source.starts_with("screen:"))) {
        ag.state = probe.screen_status.state;
        ag.source = probe.screen_status.source;
        ag.detail = probe.screen_status.detail;
      }
      if (pending)
        mark_question_pending(ag);
    }
    if (ag.harness.empty())
      ag.harness = probe.discovered.harness;
    if (ag.external_session_id.empty() &&
        ag.harness == probe.discovered.harness)
      ag.external_session_id = probe.discovered.external_session_id;
    return ag;
  }
  bool transcript_conflicts(SessionId sid, const TranscriptPath &found,
                            const std::string &matched_cwd) {
    for (const auto &tab : store.workspace().tabs)
      for (const auto &node : tab.nodes)
        if (!node.is_split && node.kind == PaneKind::Terminal &&
            node.session_id != sid &&
            node.keep.external_session_id == found.external_session_id)
          return true;
    for (auto &[other, t] : terminals) {
      if (other == sid || !t->summary.alive)
        continue;
      const auto ag = resolved_status(*t);
      if (ag.external_session_id == found.external_session_id)
        return true;
      // Two unidentified agents in the same directory cannot be distinguished
      // by mtime. Wait for a hook or an explicit ID to disambiguate them.
      const auto &other_cwd = probes[other].process.cwd.empty()
                                  ? probes[other].launch_cwd
                                  : probes[other].process.cwd;
      if (!matched_cwd.empty() && ag.harness == found.harness &&
          ag.external_session_id.empty() &&
          workspace_path(other_cwd) == workspace_path(matched_cwd))
        return true;
    }
    return false;
  }
  std::set<std::string> owned_external_ids(SessionId exclude) {
    std::set<std::string> ids;
    for (const auto &tab : store.workspace().tabs)
      for (const auto &node : tab.nodes)
        if (!node.is_split && node.kind == PaneKind::Terminal &&
            node.session_id != exclude && !node.keep.external_session_id.empty())
          ids.insert(node.keep.external_session_id);
    for (auto &[other, t] : terminals) {
      if (other == exclude || !t->summary.alive)
        continue;
      const auto ag = resolved_status(*t);
      if (!ag.external_session_id.empty())
        ids.insert(ag.external_session_id);
    }
    return ids;
  }
  std::vector<uint64_t> competing_codex_starts(SessionId exclude,
                                               const std::string &cwd) {
    std::vector<uint64_t> starts;
    auto target_cwd = workspace_path(cwd);
    if (target_cwd.empty())
      return starts;
    for (auto &[other, t] : terminals) {
      if (other == exclude || !t->summary.alive)
        continue;
      const auto ag = resolved_status(*t);
      if (ag.harness != "codex" || !ag.external_session_id.empty())
        continue;
      const auto &other_cwd = probes[other].process.cwd.empty()
                                  ? probes[other].launch_cwd
                                  : probes[other].process.cwd;
      if (workspace_path(other_cwd) == target_cwd &&
          probes[other].process.harness == "codex" &&
          probes[other].process.start_time_ms)
        starts.push_back(probes[other].process.start_time_ms);
    }
    return starts;
  }
  SessionId resolve_hook_report_target(const CallerContext &caller,
                                       const AgentReport &r) {
    if (r.source != "hook" || r.external_session_id.empty())
      return r.session_id;
    auto cur = terminals.find(r.session_id);
    if (cur != terminals.end() && cur->second->summary.alive) {
      const auto cur_ag = resolved_status(*cur->second);
      if (cur_ag.external_session_id == r.external_session_id)
        return r.session_id;
    }
    for (auto &[other, t] : terminals) {
      if (other == r.session_id || !t->summary.alive)
        continue;
      const auto ag = resolved_status(*t);
      if (ag.external_session_id != r.external_session_id)
        continue;
      if (!r.harness.empty() && !ag.harness.empty() && ag.harness != r.harness)
        continue;
      AgentReport check = r;
      check.session_id = other;
      try {
        authorize_message(caller, check);
        return other;
      } catch (const PermissionDenied &) {
        return r.session_id;
      }
    }
    return r.session_id;
  }
  bool persist_identity(const AgentStatusUpdate &ag, const std::string &cwd) {
    if (ag.harness.empty() || ag.external_session_id.empty())
      return true;
    try {
      if (store.register_terminal_session(
              {ag.session_id, ag.harness, ag.external_session_id, cwd}))
        emit(WorkspaceStateUpdated{store.workspace()});
    } catch (const std::exception &e) {
      SIDE2_LOG_WARN("server", "persist session identity: " << e.what());
      return false;
    }
    return true;
  }
  AgentStatusUpdate publish_agent(HeldTerminal &t,
                                  bool only_if_changed = false,
                                  const AgentTurnReport *turn = nullptr) {
    auto ag = resolved_status(t);
    auto sid = t.summary.session_id;
    auto &probe = probes[sid];
    auto &published = probe.published;
    auto &cwd =
        probe.process.cwd.empty() ? probe.launch_cwd : probe.process.cwd;
    if (t.summary.alive && !ag.harness.empty() &&
        ag.external_session_id.empty() && !cwd.empty() &&
        now_ms() >= probe.next_lookup_ms) {
      probe.next_lookup_ms = now_ms() + 5000;
      try {
        LookupDeadline dl{LookupClock::now() + std::chrono::milliseconds(40), {}};
        TranscriptPath found;
        bool by_start = false;
        if (ag.harness == "codex" && probe.process.harness == "codex" &&
            probe.process.start_time_ms) {
          found = find_codex_rollout_by_start_time(
              cwd, probe.process.start_time_ms, owned_external_ids(sid),
              competing_codex_starts(sid, cwd), dl);
          by_start = !found.external_session_id.empty();
        }
        if (found.external_session_id.empty())
          found = find_transcript({sid, ag.harness, cwd, {}},
                                  probe.created_ms - 5000, dl);
        if (!found.external_session_id.empty() &&
            !transcript_conflicts(sid, found, by_start ? "" : cwd)) {
          ag.external_session_id = found.external_session_id;
          probe.discovered = std::move(found);
        }
      } catch (const Problem &) {
        // HOME or the transcript directory can be temporarily unavailable.
      }
    }
    auto identity = std::make_pair(ag.harness, ag.external_session_id);
    if (probe.checked_workspace_rev != store.workspace().workspace_rev ||
        identity != published || cwd != probe.checked_cwd) {
      if (persist_identity(ag, cwd)) {
        probe.checked_workspace_rev = store.workspace().workspace_rev;
        probe.checked_cwd = cwd;
      } else {
        probe.checked_workspace_rev.reset();
      }
    }
    bool unread = t.unread;
    if (ag.state == AgentState::Working)
      t.unread = false;
    else if (probe.previous_state == AgentState::Working &&
             (ag.state == AgentState::Idle || ag.state == AgentState::Unknown ||
              (ag.state == AgentState::Exited && ag.source == "hook")))
      t.unread = true;
    bool newly_blocked = ag.state == AgentState::Blocked &&
                         probe.previous_state != AgentState::Blocked &&
                         !t.attention;
    probe.previous_state = ag.state;
    t.attention |= newly_blocked;
    bool status_changed = !probe.has_published_status ||
                          ag.state != probe.published_state ||
                          ag.source != probe.published_source ||
                          ag.detail != probe.published_detail;
    if (unread != t.unread || newly_blocked || !only_if_changed ||
        (probe.has_published_status &&
         (identity != published || status_changed)))
      note_terminal_activity(t, false);
    if (unread != t.unread || newly_blocked)
      emit(TerminalStatusUpdate{sid, t.attention, t.unread, t.summary.alive,
                                t.summary.exit_status});
    if (agents) {
      bool ready = ag.state == AgentState::Idle && probe.direct &&
                   probe.process.harness == ag.harness && t.supports_submit() &&
                   t.fd.fd >= 0 && !question_pending(ag) &&
                   empty_agent_prompt(t.current_screen(), ag.harness,
                                      t.supports_prompt_v2());
      if (turn && matches_report(ag, turn->report))
        agents->directory.status(ag, ready, turn->round_id, turn->outcome);
      else
        agents->directory.status(ag, ready);
    }
    if (!only_if_changed || identity != published || status_changed) {
      published = std::move(identity);
      probe.has_published_status = true;
      probe.published_state = ag.state;
      probe.published_source = ag.source;
      probe.published_detail = ag.detail;
      emit(ag);
    }
    return ag;
  }
  // Terminal creation and tab creation are separate RPCs. A short-lived agent
  // can report its identity (and exit) before its first pane exists.
  void seed_pane_identities(std::vector<SplitNode> &nodes) {
    for (auto &node : nodes) {
      if (node.is_split || node.kind != PaneKind::Terminal ||
          !node.keep.external_session_id.empty())
        continue;
      auto it = probes.find(node.session_id);
      if (it == probes.end())
        continue;
      const auto &probe = it->second;
      const auto &[harness, external_id] = probe.published;
      if (harness.empty() || external_id.empty() ||
          (!node.keep.harness.empty() && node.keep.harness != harness))
        continue;
      const auto &cwd =
          probe.process.cwd.empty() ? probe.launch_cwd : probe.process.cwd;
      if (harness.size() > 64 || external_id.size() > 256 ||
          !valid_utf8(harness) || !valid_utf8(external_id))
        continue;
      node.keep.enabled = true;
      node.keep.harness = harness;
      node.keep.external_session_id = external_id;
      if (!cwd.empty() && cwd.size() <= 4096 && valid_utf8(cwd))
        node.keep.cwd = cwd;
    }
  }
  void flush_client_frames(Client &c, bool force = false) {
    if (c.pending_frames.empty() || c.drop || c.closing || !c.ready)
      return;
    // Never overflow a slow client with terminal frames: hold pending until
    // its send queue drains below max_queued_bytes, then catch up with a
    // coalesced diff/snapshot!
    if (c.queued >= c.max_queued_bytes)
      return;
    uint64_t now = now_ms();
    if (!force && (c.queued > 0 || c.min_frame_interval_ms > 16) &&
        c.last_frame_ms > 0 && now >= c.last_frame_ms &&
        now - c.last_frame_ms < c.min_frame_interval_ms)
      return;
    auto todo = std::exchange(c.pending_frames, {});
    for (auto it_sid = todo.begin(); it_sid != todo.end(); ++it_sid) {
      if (c.queued >= c.max_queued_bytes) {
        c.pending_frames.insert(it_sid, todo.end());
        break;
      }
      auto sid = *it_sid;
      auto it = terminals.find(sid);
      if (it == terminals.end() || !c.attached.contains(sid))
        continue;
      auto seen = c.last_sent.contains(sid) ? c.last_sent[sid] : Generation{0};
      if (seen == it->second->summary.generation)
        continue;
      auto frame = it->second->attach(seen);
      std::shared_ptr<const Bytes> blob;
      if ((c.capabilities & WireCapCompactFrames) != 0)
        blob = std::make_shared<const Bytes>(encode({{}, pack_frame(frame)}));
      else
        blob = std::make_shared<const Bytes>(encode({{}, frame}));
      // Never drop a slow client due to terminal frames alone.
      if (blob->size() > queue_limit - c.queued) {
        c.pending_frames.insert(it_sid, todo.end());
        break;
      }
      c.last_sent[sid] = frame.generation;
      enqueue(c, std::move(blob));
    }
    c.last_frame_ms = now;
  }
  void notify_frame(HeldTerminal &t) {
    auto sid = t.summary.session_id;
    if (ws_v2)
      ws_v2->on_terminal_frame(sid);
    for (auto &[fd, c] : clients) {
      if (c.ready && !c.drop && !c.bridge && c.attached.contains(sid)) {
        c.pending_frames.insert(sid);
        if (c.queued == 0)
          flush_client_frames(c, c.min_frame_interval_ms <= 16);
      }
    }
  }
  void drain_holder_pushes(HeldTerminal &t) {
    if (!t.has_pending_pushes())
      return;
    auto res = t.drain_pushes();
    apply_pump_result(t, res);
  }
  void apply_pump_result(HeldTerminal &t, HeldTerminal::PumpResult &res) {
    bool status_changed = false;
    auto sid = t.summary.session_id;
    bool had_activity = res.frame_updated || res.agent_updated ||
                        !res.signals.empty() || res.exited.has_value();
    if (had_activity)
      note_terminal_activity(t, false);
    if (res.frame_updated)
      notify_frame(t);
    for (auto &s : res.signals) {
      emit(s, sid);
      if ((s.kind == SignalKind::Notification || s.kind == SignalKind::Bell) &&
          !t.attention) {
        t.attention = true;
        status_changed = true;
      }
    }
    // Preserve rapid transitions even when a single socket read or PTY
    // buffer contains a whole round. The legacy UI still gets its last state.
    if (agents)
      for (const auto &a : res.transitions)
        agents->directory.status(a.status, false, a.round_id, a.outcome);
    if (res.agent_updated)
      publish_agent(t);
    else if (res.frame_updated && t.is_held())
      publish_agent(t, true);
    if (res.exited) {
      record_terminal_dead(sid);
      emit(*res.exited, sid);
      emit(TerminalLifecycleEvent{sid, TerminalLifecycleKind::Exited,
                                  t.summary.exit_status,
                                  store.workspace().workspace_rev, "exited"});
      status_changed = true;
    }
    if (status_changed)
      emit(TerminalStatusUpdate{sid, t.attention, t.unread, t.summary.alive,
                                t.summary.exit_status});
    if ((res.frame_updated || !res.signals.empty()) && ws_v2)
      ws_v2->on_terminal_activity(sid, t.timestamps());
    for (auto &[reply, msg] : res.rpc_replies)
      if (reply)
        reply(std::move(msg));
  }
  void mark_holder_gone(HeldTerminal &t) {
    auto sid = t.summary.session_id;
    if (t.fd.fd >= 0) {
      epoll_ctl(loop.fd, EPOLL_CTL_DEL, t.fd.fd, nullptr);
      masters.erase(t.fd.fd);
      t.fd = Fd{};
    }
    t.fail_pending_rpcs(ErrorCode::Io, "holder disconnected");
    if (!t.summary.alive)
      return;
    t.summary.alive = false;
    t.summary.exit_status = -1;
    note_terminal_activity(t, false);
    record_terminal_dead(sid);
    emit(TerminalExited{sid, -1, 0}, sid);
    emit(TerminalLifecycleEvent{sid, TerminalLifecycleKind::Exited, -1,
                                store.workspace().workspace_rev,
                                "holder_gone"});
    emit(TerminalStatusUpdate{sid, t.attention, t.unread, false, -1});
    publish_agent(t);
  }
  static auto probe_holder(SessionId sid, std::string sock) {
    return std::async(std::launch::async, [sid, sock = std::move(sock)] {
      HolderResult result;
      result.terminal = HeldTerminal::reconnect_held(
          sid, sock, &result.reason, &result.gone);
      return result;
    });
  }
  void try_reconnect_holder(HeldTerminal &t) {
    if (!t.is_held())
      return;
    if (t.fd.fd >= 0) {
      epoll_ctl(loop.fd, EPOLL_CTL_DEL, t.fd.fd, nullptr);
      masters.erase(t.fd.fd);
      t.fd = Fd{};
    }
    auto sid = t.summary.session_id;
    if (!reconnecting.contains(sid) &&
        std::find(reconnect_queue.begin(), reconnect_queue.end(), sid) ==
            reconnect_queue.end())
      reconnect_queue.push_back(sid);
  }
  void install_holder(std::unique_ptr<HeldTerminal> &slot, HolderResult result) {
    if (!result.terminal) {
      if (result.gone)
        mark_holder_gone(*slot);
      else
        slot->fail_pending_rpcs(ErrorCode::Io, "holder disconnected");
      return;
    }
    auto &t = *result.terminal;
    int hfd = t.fd.fd;
    watch(hfd, EPOLLIN, EPOLL_CTL_ADD);
    masters.emplace(hfd, t.summary.session_id);
    t.resume_from(*slot);
    slot = std::move(result.terminal);
    notify_frame(t);
    drain_holder_pushes(t);
    publish_agent(t, true);
    if (!t.summary.alive) {
      record_terminal_dead(t.summary.session_id);
      emit(TerminalStatusUpdate{t.summary.session_id, t.attention, t.unread,
                                false, t.summary.exit_status});
    }
    if (t.has_pending_rpcs()) {
      t.replay_pending_rpcs(now_ms());
      arm(t);
    }
  }
  void poll_reconnects() {
    using namespace std::chrono_literals;
    // Only this thread touches live terminals and their callbacks. Limit
    // probes to two concurrent handshakes and one queued entry per session.
    for (auto it = reconnecting.begin(); it != reconnecting.end();) {
      if (it->second.wait_for(0ms) != std::future_status::ready) {
        ++it;
        continue;
      }
      auto probe = reconnecting.extract(it++);
      auto slot = terminals.find(probe.key());
      if (slot != terminals.end() && slot->second->fd.fd < 0)
        install_holder(slot->second, probe.mapped().get());
    }
    while (reconnecting.size() < 2 && !reconnect_queue.empty()) {
      auto sid = reconnect_queue.front();
      reconnect_queue.pop_front();
      auto it = terminals.find(sid);
      if (it == terminals.end() || it->second->fd.fd >= 0)
        continue;
      try {
        reconnecting.emplace(sid, probe_holder(sid, it->second->socket_path()));
      } catch (const std::system_error &) {
        it->second->fail_pending_rpcs(ErrorCode::Io, "holder probe unavailable");
      }
    }
  }
  void require_connection(HeldTerminal &t) {
    if (t.is_held() && t.fd.fd < 0) {
      try_reconnect_holder(t);
      throw Problem(ErrorCode::Io, "holder reconnecting");
    }
  }
  template <class F> auto with_holder_rpc(HeldTerminal &t, F &&fn) {
    require_connection(t);
    try {
      return fn();
    } catch (const Problem &e) {
      if (t.is_held() && e.code == ErrorCode::Io)
        try_reconnect_holder(t);
      throw;
    }
  }
  template <class F>
  void with_holder_write(HeldTerminal &t, F &&fn) {
    require_connection(t);
    int before_fd = t.fd.fd;
    try {
      fn();
    } catch (const Problem &e) {
      if (!t.is_held() || e.code != ErrorCode::Io)
        throw;
      if (t.fd.fd < 0)
        masters.erase(before_fd);
      try_reconnect_holder(t);
      throw Problem(ErrorCode::Io,
                    "holder write outcome unknown after disconnect");
    }
    arm(t);
  }
  TerminalCreated register_created(SessionId sid, const std::string &cwd,
                                   std::unique_ptr<HeldTerminal> obj,
                                   Client *client) {
    auto &t = *obj;
    int64_t created = t.created_at_ms > 0 ? t.created_at_ms
                                          : int64_t(wall_now_ms());
    t.created_at_ms = created;
    if (t.last_activity_ms < created)
      t.last_activity_ms = created;
    watch(t.fd.fd, EPOLLIN, EPOLL_CTL_ADD);
    masters.emplace(t.fd.fd, sid);
    terminals.emplace(sid, std::move(obj));
    auto &probe = probes[sid];
    probe.launch_cwd = cwd;
    probe.created_ms = uint64_t(created);
    session_timestamps[sid] = t.timestamps();
    timestamps_dirty = true;
    flush_terminal_timestamps(true);
    auto initial = t.attach({});
    if (client) {
      client->attached.insert(sid);
      client->last_sent[sid] = initial.generation;
    }
    emit(TerminalStatusUpdate{sid, false, false, t.summary.alive,
                              t.summary.exit_status});
    emit(TerminalLifecycleEvent{sid, TerminalLifecycleKind::Created, -1,
                                store.workspace().workspace_rev, "created"});
    publish_agent(t);
    return TerminalCreated{sid, std::move(initial)};
  }
  void poll_creations() {
    using namespace std::chrono_literals;
    for (auto it = launching.begin(); it != launching.end();) {
      if (it->ready.wait_for(0ms) != std::future_status::ready) {
        ++it;
        continue;
      }
      auto job = std::move(*it);
      it = launching.erase(it);
      auto owner = clients.find(job.client_fd);
      Client *attach = owner != clients.end() &&
                               owner->second.cookie == job.cookie &&
                               !owner->second.drop && !owner->second.fleet_bound
                           ? &owner->second : nullptr;
      Message result;
      try {
        result = register_created(job.sid, job.cwd, job.ready.get(), attach);
      } catch (const std::exception &) {
        // An accepted creation may already own a live shell. Reconcile its
        // original socket if it appears late. Never submit a second launch.
        if (!terminals.contains(job.sid))
          late_holders.emplace(job.sid, PendingHolder{
              job.socket, "creation handshake failed", now_ms() + 250});
        result = ErrorResponse{ErrorCode::Io, "holder creation not confirmed"};
      }
      job.reply(std::move(result));
    }
  }
  void queue_upload(ImageUpload request, uint64_t cookie,
                    HeldTerminal::RpcReply reply) {
    auto sid = request.session_id;
    if (!term(sid).summary.alive)
      throw Problem(ErrorCode::Missing, "terminal has exited");
    if (request.png.size() > max_upload_bytes)
      throw Problem(ErrorCode::Limit, "PNG exceeds 2 MiB");
    auto created = probes.at(sid).created_ms;
    queue_file_task(
        cookie,
        [root = state_dir, req = std::move(request)](std::stop_token stop) {
          return store_image_upload(root, req, stop);
        },
        [this, sid, created, reply = std::move(reply)](Message result) {
          if (auto *file = std::get_if<ImageUploaded>(&result)) {
            auto it = terminals.find(sid);
            auto probe = probes.find(sid);
            if (it == terminals.end() || !it->second->summary.alive ||
                probe == probes.end() || probe->second.created_ms != created) {
              unlink(file->path.c_str());
              reply(ErrorResponse{ErrorCode::Missing, "terminal changed during upload"});
              return;
            }
          }
          reply(std::move(result));
        });
  }
  bool dispatch_async_holder(Message &message, HeldTerminal::RpcReply respond,
                             Client *client = nullptr, uint64_t deadline = 0) {
    if (auto *create = std::get_if<TerminalCreate>(&message); create && use_holders) {
      if (launching.size() >= 4 ||
          terminals.size() + late_holders.size() + launching.size() >= 128)
        throw Problem(ErrorCode::Limit, "terminal creation limit reached");
      SessionId sid{store.allocate_session_id()};
      // Fork and reap the short-lived launcher on the owning thread. Only
      // the wait for the detached holder uses the worker. Reserve a worker
      // before launching so thread exhaustion cannot strand a new session.
      // Destroy the promise first on a launch exception so the waiting
      // future always observes a value or a broken promise before join.
      std::future<std::unique_ptr<HeldTerminal>> ready;
      std::promise<std::string> socket;
      ready = std::async(std::launch::async,
          [sid, input = socket.get_future()]() mutable {
            return HeldTerminal::await_holder(sid, input.get());
          });
      auto sock = HeldTerminal::launch_holder(sid, *create, id, path,
                                               state_dir + "/holders");
      socket.set_value(sock);
      launching.push_back({sid, create->cwd, std::move(sock),
                           client ? client->socket.fd : -1,
                           client ? client->cookie : 0,
                           std::move(respond), std::move(ready)});
      return true;
    }
    auto start_on = [&](SessionId sid, Message req,
                        HeldTerminal::RpcReply cb) -> bool {
      auto &t = term(sid);
      if (!t.is_held())
        return false;
      require_connection(t);
      int before_fd = t.fd.fd;
      t.start_rpc(std::move(req), deadline ? deadline : now_ms() + 2500,
                  std::move(cb));
      if (t.fd.fd < 0) {
        masters.erase(before_fd);
        try_reconnect_holder(t);
      }
      arm(t);
      return true;
    };
    if (auto *r = std::get_if<AgentSubmit>(&message))
      return start_on(r->session_id, *r, std::move(respond));
    if (auto *r = std::get_if<TerminalResize>(&message))
      return start_on(r->session_id, *r, std::move(respond));
    if (auto *r = std::get_if<TerminalScrollbackRead>(&message))
      return start_on(r->session_id, *r, std::move(respond));
    if (auto *r = std::get_if<TerminalBlocksRead>(&message))
      return start_on(r->session_id, *r, std::move(respond));
    if (auto *r = std::get_if<AgentTurnReport>(&message)) {
      if (client) {
        SessionId target = resolve_hook_report_target(client->caller, r->report);
        if (target != r->report.session_id)
          r->report.session_id = target;
      }
      const auto &a = r->report;
      if (!agents || r->round_id.empty() || r->round_id.size() > 128 ||
          !valid_utf8(r->round_id) ||
          (!r->outcome.empty() &&
           ((a.state != AgentState::Idle && a.state != AgentState::Exited) ||
            (r->outcome != "completed" && r->outcome != "cancelled" &&
             r->outcome != "failed"))))
        throw Problem(ErrorCode::Invalid, "invalid round metadata");
      auto *s = agents->directory.find(a.session_id.value);
      if (s && !s->reported_round.empty() &&
          ((a.state != AgentState::Working && s->reported_round != r->round_id) ||
           (a.state == AgentState::Working && !s->active &&
            s->reported_round == r->round_id)))
        throw Problem(ErrorCode::Invalid, "stale round report");
      if (start_on(a.session_id, *r, respond))
        return true;
      auto &t = term(a.session_id);
      t.apply_agent_report(a);
      respond(publish_agent(t, false, r));
      return true;
    }
    if (auto *r = std::get_if<AgentReport>(&message)) {
      if (client) {
        SessionId target = resolve_hook_report_target(client->caller, *r);
        if (target != r->session_id)
          r->session_id = target;
      }
      SessionId sid = r->session_id;
      auto wrapped = [this, sid,
                      respond = std::move(respond)](Message reply) mutable {
        if (std::holds_alternative<AgentStatusUpdate>(reply)) {
          if (auto it = terminals.find(sid); it != terminals.end()) {
            auto &t = *it->second;
            respond(publish_agent(t));
            return;
          }
        }
        respond(std::move(reply));
      };
      return start_on(sid, *r, std::move(wrapped));
    }
    return false;
  }
  // Build the append from the current tab both before and after an async
  // holder handshake. Never create a missing tab or replace the active pane.
  TabUpdate agent_tab(uint64_t space, uint64_t tab) {
    for (const auto &t : store.workspace().tabs) {
      if (t.tab_id.value != tab || t.space_id.value != space)
        continue;
      TabUpdate update{t.tab_id, t.title, t.pinned, t.active_leaf, t.nodes,
                       t.labels, t.meta_json};
      flatten_split_nodes(update.nodes, update.active_leaf);
      if (update.nodes.size() < 64)
        return update;
      break;
    }
    throw Problem(ErrorCode::Invalid, "agent destination unavailable");
  }

  void launch_agent(const AgentProfile &p, uint64_t space, uint64_t tab,
                    std::function<void(uint64_t)> done) {
    // Policy and executable are local to this daemon. No fallback shell,
    // workspace-provided command, client arguments, or cwd inheritance.
    (void)agent_tab(space, tab);
    std::error_code ec;
    auto exe = fs::canonical(p.executable, ec);
    if (ec)
      throw AgentBackend::UnavailableProfile{};
    struct stat st{};
    std::array<char, 4> magic{};
    Fd bin(open(exe.c_str(), O_RDONLY | O_NONBLOCK | O_CLOEXEC | O_NOFOLLOW));
    if (!native_agent_path(exe.native(), p.harness) || bin.fd < 0 ||
        fstat(bin.fd, &st) || !S_ISREG(st.st_mode) ||
        (st.st_uid != geteuid() && st.st_uid != 0) ||
        (st.st_mode & (0022 | S_ISUID | S_ISGID)) || access(exe.c_str(), X_OK) ||
        read(bin.fd, magic.data(), magic.size()) != 4 ||
        std::string_view(magic.data(), magic.size()) != "\177ELF" ||
        !fs::is_directory(p.cwd, ec) || access(p.cwd.c_str(), X_OK))
      throw AgentBackend::UnavailableProfile{};

    auto place = [this, space, tab, p, done](Message reply) {
      auto *created = std::get_if<TerminalCreated>(&reply);
      if (!created)
        return done(0);
      const auto sid = created->session_id;
      try {
        auto update = agent_tab(space, tab);
        auto &leaf = update.nodes.emplace_back();
        leaf.session_id = sid;
        leaf.pane_name = p.label;
        leaf.keep.harness = p.harness;
        leaf.keep.cwd = p.cwd;
        store.tab_update(update);
        emit(WorkspaceStateUpdated{store.workspace()});
      } catch (const std::exception &) {
        // Only reap an uncommitted process from this request. A notification
        // failure after commit must never tear down an existing tab.
        if (!referenced_workspace_sessions().contains(sid))
          destroy_terminal(sid, ReapPaneAction::None, true, "agent_add_failed");
        return done(0);
      }
      done(sid.value);
    };
    Message create = TerminalCreate{100, 30, p.cwd, {p.executable}};
    if (dispatch_async_holder(create, place))
      return;
    Client local;
    local.ready = true;
    place(handle(local, create));
  }

  void message_agent(const AgentSession &s, const std::string &text,
                     std::function<void(AgentBackend::Submission)> done) {
    using Result = AgentBackend::Submission;
    SessionId sid{s.id};
    auto &t = term(sid);
    if (t.fd.fd < 0 || !t.summary.alive || !t.supports_submit() ||
        t.has_pending_rpcs() || t.wants_write() || submit_queues.contains(sid))
      return done(Result::Refused);
    auto status = resolved_status(t);
    if (status.state != AgentState::Idle || status.harness != s.harness ||
        status.external_session_id != s.external || question_pending(status) ||
        !empty_agent_prompt(t.current_screen(), s.harness, t.supports_prompt_v2()))
      return done(Result::Refused);
    Message send = AgentSubmit{sid, t.summary.generation, s.harness, s.external, text};
    auto receive = [this, sid, done](Message m) {
      if (std::holds_alternative<Ack>(m)) {
        note_terminal_activity(sid, true);
        return done(Result::Submitted);
      }
      auto *e = std::get_if<ErrorResponse>(&m);
      done(e && e->code == ErrorCode::Invalid ? Result::Refused : Result::Uncertain);
    };
    if (dispatch_async_holder(send, receive))
      return;
    try {
      t.submit_local_agent(std::get<AgentSubmit>(send));
    } catch (const Problem &e) {
      return receive(ErrorResponse{e.code, {}});
    }
    receive(Ack{});
  }

  AgentBackend agent_backend() {
    AgentBackend backend;
    backend.wall_now_ms = [] { return Server::wall_now_ms(); };
    backend.launch = [this](const AgentProfile &p, uint64_t sp, uint64_t tab, auto done) {
      launch_agent(p, sp, tab, std::move(done));
    };
    backend.message = [this](const AgentSession &s, const std::string &text, auto done) {
      message_agent(s, text, std::move(done));
    };
    backend.route = [this](AgentRpc rpc, FleetMesh::RpcReplyFn done) {
      auto route = rpc.host;
      try {
        fleet->call_peer(route, std::move(rpc), done);
      } catch (const Problem &e) {
        // Only pre-queue errors prove non-delivery. Any ambiguous transport
        // error is handled like a disconnect by the request ledger.
        if (e.code == ErrorCode::Version || e.code == ErrorCode::Missing) {
          done(AgentRpcResult{e.code == ErrorCode::Version ? "unsupported" : "peer_unavailable", "{}"});
          return;
        }
        done(ErrorResponse{e.code, {}});
      }
    };
    return backend;
  }
  void publish_proposals(BufferId id) {
    emit(ProposalsUpdated{store.listing(id)});
  }
  void reconcile() {
    for (auto &path : watcher.changes())
      for (auto &s : store.list())
        if (s.path == path) {
          try {
            auto cur = Store::disk_state(path);
            auto cur_fp = cur.fingerprint();
            if (!watcher.changed(path, cur.text)) {
              auto base = store.disk_baseline(s.buffer_id);
              if (!base || *base == cur_fp)
                continue;
            }
            const auto &b = store.get(s.buffer_id);
            auto old_size = b.text.size();
            store.clear_disk_proposals(b.buffer_id);
            if (b.text != cur.text) {
              if (b.dirty) {
                store.note_disk_state(b.buffer_id, cur_fp);
                store.propose({b.buffer_id, b.buffer_rev, "disk-change",
                               line_diff(b.text, cur.text)});
              } else {
                store.reload_disk({b.buffer_id, cur.text});
                if (!cur.exists)
                  store.set_disk_baseline(b.buffer_id, cur_fp);
                emit(BufferUpdated{b.buffer_id, b.buffer_rev, false,
                                   b.cursor_byte_offset, 0, old_size, b.text});
              }
            } else if (cur.exists || !b.dirty) {
              store.set_disk_baseline(b.buffer_id, cur_fp);
            }
            publish_proposals(b.buffer_id);
          } catch (const std::exception &e) {
            SIDE2_LOG_WARN("server", "disk reconciliation: " << e.what());
          }
        }
  }
  void flush_transcript_updates(bool pending_only = false) {
    auto updates = pending_only ? transcript_watcher.drain_pending()
                                : transcript_watcher.drain();
    for (auto &[cookie, upd] : updates) {
      if (cookie == kWsV2TranscriptCookie) {
        if (ws_v2)
          ws_v2->on_transcript_update(upd);
        continue;
      }
      auto blob = std::make_shared<const Bytes>(encode({{}, std::move(upd)}));
      for (auto &[fd, c] : clients) {
        if (c.cookie == cookie && c.ready && !c.drop && !c.closing &&
            !c.fleet_bound) {
          enqueue(c, blob);
          break;
        }
      }
    }
  }
  void flush_fleet_updates() {
    if (!fleet)
      return;
    for (auto &peer : fleet->take_dirty_peers()) {
      if (ws_v2)
        ws_v2->on_fleet_update(peer);
      auto blob = std::make_shared<const Bytes>(
          encode({{}, FleetPeerUpdated{std::move(peer)}}));
      for (auto &[fd, c] : clients) {
        if (c.ready && !c.drop && !c.closing && !c.bridge && !c.fleet_bound &&
            (c.capabilities & WireCapFleetMesh) != 0) {
          enqueue(c, blob);
        }
      }
    }
  }
  Message handle(Client &c, Message &message) {
    if (auto *fb = std::get_if<FleetBind>(&message)) {
      authorize_message(c.caller, message);
      if (c.ready || c.fleet_bound)
        throw Problem(ErrorCode::Invalid, "FleetBind must precede Hello");
      if (!fleet)
        throw Problem(ErrorCode::Missing, "fleet mesh unavailable");
      int cfd = c.socket.fd;
      uint64_t cookie = c.cookie;
      fleet->bind_client(
          cookie, fb->peer_id,
          [this, cfd, cookie](std::shared_ptr<const Bytes> blob) {
            auto it = clients.find(cfd);
            if (it != clients.end() && it->second.cookie == cookie &&
                !it->second.drop && !it->second.closing)
              enqueue(it->second, std::move(blob));
          },
          [this, cfd, cookie](std::string) {
            auto it = clients.find(cfd);
            if (it != clients.end() && it->second.cookie == cookie) {
              it->second.drop = true;
              if (it->second.socket.fd >= 0)
                shutdown(it->second.socket.fd, SHUT_RDWR);
            }
          });
      c.fleet_bound = true;
      return Ack{};
    }
    if (auto *h = std::get_if<Hello>(&message)) {
      authorize_message(c.caller, message);
      if (h->version < protocol_version ||
          h->version > lifecycle_server_revision)
        throw Problem(ErrorCode::Version, "unsupported protocol version");
      if (c.ready)
        throw Problem(ErrorCode::Invalid, "duplicate Hello");
      c.fleet_hub = h->client_name == "side2-fleet";
      c.bridge = h->client_name == "side2-mcp" ||
                 h->client_name.starts_with("side2-mcp:");
      c.bound_session_id = {};
      if (h->client_name.starts_with("side2-mcp:sid=")) {
        auto sid_str = h->client_name.substr(std::strlen("side2-mcp:sid="));
        try {
          size_t pos = 0;
          uint64_t sid = std::stoull(sid_str, &pos);
          if (sid > 0 && pos == sid_str.size())
            c.bound_session_id = SessionId{sid};
        } catch (...) {
        }
      }
      c.config_capable = h->version >= config_server_revision;
      c.ready = true;
      return Welcome{id, lifecycle_server_revision, list(), store.list(),
                     store.layout()};
    }
    if (!c.ready)
      throw Problem(ErrorCode::Version, "send Hello first");
    authorize_message(c.caller, message);
    return std::visit(
        [&]<class T>(T &m) -> Message {
          if constexpr (std::is_same_v<T, DaemonReload>) {
            mcp->reload();
            return Ack{};
          } else if constexpr (std::is_same_v<T, EditorContext>) {
            if (m.buffer_id.value)
              store.get(m.buffer_id);
            mcp->set_context(m);
            return Ack{};
          } else if constexpr (std::is_same_v<T, PromptAnswer>)
            return mcp->answer(m);
          else if constexpr (std::is_same_v<T, PromptsRead>)
            return mcp->prompts();
          else if constexpr (std::is_same_v<T, PromptV2Answer>)
            return mcp->answer_v2(m);
          else if constexpr (std::is_same_v<T, PromptsV2Read>)
            return mcp->prompts_v2();
          else if constexpr (std::is_same_v<T, AnnotationsRead>)
            return mcp->annotations(m.buffer_id);
          else if constexpr (std::is_same_v<T, WorkspaceSearch>)
            return search.run(m, store, list());
          else if constexpr (std::is_same_v<T, TerminalCreate>) {
            if (terminals.size() + late_holders.size() + launching.size() >= 128)
              throw Problem(ErrorCode::Limit, "terminal limit reached");
            SessionId sid{store.allocate_session_id()};
            std::unique_ptr<HeldTerminal> obj;
            if (use_holders)
              obj = HeldTerminal::spawn_held(sid, m, id, path,
                                             state_dir + "/holders");
            else
              obj = std::make_unique<HeldTerminal>(
                  std::make_unique<Terminal>(sid, m, id, path));
            // Nested workspace edits keep their revision check and commit
            // serialized. Direct UDS and WS creates use dispatch_async_holder.
            return register_created(sid, m.cwd, std::move(obj), &c);
          } else if constexpr (std::is_same_v<T, TerminalBlocksRead>) {
            auto &t = term(m.session_id);
            auto out = with_holder_rpc(t, [&] { return t.blocks(m.max_blocks); });
            drain_holder_pushes(t);
            return out;
          } else if constexpr (std::is_same_v<T, TerminalList>)
            return TerminalListing{list()};
          else if constexpr (std::is_same_v<T, TerminalAttach>) {
            if (!terminals.contains(m.session_id))
              (void)recover_pending_session(m.session_id);
            auto &t = term(m.session_id);
            if (t.summary.alive)
              require_connection(t);
            drain_holder_pushes(t);
            auto frame = t.attach(m.last_seen_generation);
            c.attached.insert(m.session_id);
            c.last_sent[m.session_id] = frame.generation;
            c.pending_frames.erase(m.session_id);
            return frame;
          } else if constexpr (std::is_same_v<T, TerminalDetach>) {
            c.attached.erase(m.session_id);
            c.last_sent.erase(m.session_id);
            c.pending_frames.erase(m.session_id);
            return Ack{};
          } else if constexpr (std::is_same_v<T, TerminalInputBytes> ||
                               std::is_same_v<T, TerminalKeyEvent> ||
                               std::is_same_v<T, TerminalPaste>) {
            auto &t = term(m.session_id);
            bool has_input = true;
            if constexpr (std::is_same_v<T, TerminalInputBytes>)
              has_input = !m.bytes.empty();
            else if constexpr (std::is_same_v<T, TerminalPaste>)
              has_input = !m.utf8.empty();
            // A delayed Enter belongs to its original submitter. Keep CLI,
            // interactive and bridge input behind it on this session only.
            if (auto it = submit_queues.find(m.session_id);
                it != submit_queues.end() && !it->second.empty()) {
              QueuedSubmit input;
              if constexpr (std::is_same_v<T, TerminalKeyEvent>)
                input.key = m;
              else if constexpr (std::is_same_v<T, TerminalPaste>) {
                input.text = m.utf8;
                input.paste = true;
              } else
                input.text = m.bytes;
              queue_after_submit(it->second, std::move(input));
              if (has_input)
                note_terminal_activity(t, true);
              return Ack{};
            }
            with_holder_write(t, [&] {
              if constexpr (std::is_same_v<T, TerminalKeyEvent>)
                t.key(m);
              else if constexpr (std::is_same_v<T, TerminalPaste>)
                t.paste(m.utf8);
              else
                t.queue(m.bytes);
            });
            if (has_input)
              note_terminal_activity(t, true);
            return Ack{};
          } else if constexpr (std::is_same_v<T, TerminalScrollbackRead>) {
            auto &t = term(m.session_id);
            auto out = with_holder_rpc(t, [&] { return t.history(m); });
            drain_holder_pushes(t);
            return out;
          } else if constexpr (std::is_same_v<T, TerminalResize>) {
            auto &t = term(m.session_id);
            bool changed = false;
            with_holder_write(
                t, [&] { changed = t.resize(m); });
            if (changed)
              notify_frame(t);
            return Ack{};
          } else if constexpr (std::is_same_v<T, TerminalSendSignal>) {
            if (m.signal <= 0 || m.signal >= NSIG)
              throw Problem(ErrorCode::Invalid, "invalid signal");
            auto &t = term(m.session_id);
            if (t.is_held() && t.summary.alive && t.fd.fd < 0)
              try_reconnect_holder(t);
            if (!t.summary.alive)
              throw Problem(ErrorCode::Invalid, "terminal has already exited");
            with_holder_write(t, [&] { t.send_signal(m.signal); });
            return Ack{};
          } else if constexpr (std::is_same_v<T, TerminalClose>) {
            auto &t = term(m.session_id);
            if (m.signal < 0 || m.signal >= NSIG)
              throw Problem(ErrorCode::Invalid, "invalid signal");
            if (t.is_held() && t.summary.alive && t.fd.fd < 0)
              try_reconnect_holder(t);
            if (t.summary.alive) {
              try {
                with_holder_write(
                    t, [&] { t.send_signal(m.signal ? m.signal : SIGHUP); });
              } catch (const Problem &e) {
                if (!t.summary.alive)
                  goto remove_dead_terminal;
                throw;
              }
            } else {
            remove_dead_terminal:
              destroy_terminal(m.session_id, ReapPaneAction::None);
            }
            return Ack{};
          } else if constexpr (std::is_same_v<T, BufferOpen>) {
            auto &b = store.open_buffer(m.path);
            if (!b.path.empty() && !watcher.tracks(b.path))
              watcher.track(b.path,
                            b.dirty ? Store::disk_text(b.path) : b.text);
            lsp->sync(b.buffer_id);
            return b;
          } else if constexpr (std::is_same_v<T, DiagnosticsRead>) {
            store.get(m.buffer_id);
            return lsp->diagnostics(m.buffer_id);
          } else if constexpr (std::is_same_v<T, BufferProposeDiff>) {
            auto p = store.propose(m);
            publish_proposals(m.buffer_id);
            return p;
          } else if constexpr (std::is_same_v<T, BufferListProposals>)
            return store.listing(m.buffer_id);
          else if constexpr (std::is_same_v<T, BufferResolveHunk>) {
            if (auto u = store.resolve(m))
              emit(*u);
            publish_proposals(m.buffer_id);
            return Ack{};
          } else if constexpr (std::is_same_v<T, BufferGet>)
            return store.get(m.buffer_id);
          else if constexpr (std::is_same_v<T, BufferList>)
            return BufferListing{store.list()};
          else if constexpr (std::is_same_v<T, BufferSetCursor>)
            return store.set_cursor(m);
          else if constexpr (std::is_same_v<T, BufferEdit>) {
            bool had = store.has_proposals(m.buffer_id);
            auto result = store.edit(m);
            if (result.ok)
              emit(BufferUpdated{m.buffer_id, result.buffer_rev,
                                 store.get(m.buffer_id).dirty,
                                 m.new_cursor_byte_offset, m.start_byte,
                                 m.end_byte, m.replacement_utf8});
            if (had && result.ok)
              publish_proposals(m.buffer_id);
            return result;
          } else if constexpr (std::is_same_v<T, BufferHighlightsRead>) {
            return store.syntax(m.buffer_id)
                .highlights(store.get(m.buffer_id), m.start_line, m.line_count);
          } else if constexpr (std::is_same_v<T, BufferFoldsRead>) {
            return store.syntax(m.buffer_id).folds(store.get(m.buffer_id));
          } else if constexpr (std::is_same_v<T, BufferAstMove>) {
            auto &b = store.get(m.buffer_id);
            return BufferOffset{b.buffer_rev,
                                store.syntax(m.buffer_id).move(b, m)};
          } else if constexpr (std::is_same_v<T, BufferAstRange>) {
            auto &b = store.get(m.buffer_id);
            return store.syntax(m.buffer_id).function_range(b, m);
          } else if constexpr (std::is_same_v<T, BufferPosition>) {
            return store.position(m);
          } else if constexpr (std::is_same_v<T, BufferUndo> ||
                               std::is_same_v<T, BufferRedo>) {
            bool had = store.has_proposals(m.buffer_id);
            auto size = store.get(m.buffer_id).text.size();
            const auto &b = store.step(m.buffer_id, m.base_rev,
                                       std::is_same_v<T, BufferRedo>);
            emit(BufferUpdated{b.buffer_id, b.buffer_rev, b.dirty,
                               b.cursor_byte_offset, 0, size, b.text});
            if (had)
              publish_proposals(m.buffer_id);
            return b;
          } else if constexpr (std::is_same_v<T, BufferSave>) {
            auto old = store.get(m.buffer_id).path;
            const BufferSnapshot *saved = nullptr;
            try {
              saved = &store.save(m);
            } catch (const Problem &e) {
              if (e.code == ErrorCode::RevisionConflict && !old.empty() &&
                  (m.path.empty() || old == m.path) &&
                  !store.has_disk_proposals(m.buffer_id)) {
                try {
                  auto cur = Store::disk_state(old);
                  const auto &cur_b = store.get(m.buffer_id);
                  if (cur_b.text != cur.text) {
                    store.note_disk_state(cur_b.buffer_id, cur.fingerprint());
                    auto hunks = line_diff(cur_b.text, cur.text);
                    if (!hunks.empty()) {
                      store.propose({cur_b.buffer_id, cur_b.buffer_rev,
                                     "disk-change", std::move(hunks)});
                      publish_proposals(cur_b.buffer_id);
                    }
                  }
                } catch (...) {
                }
              }
              throw;
            }
            auto &b = *saved;
            lsp->sync(b.buffer_id, true);
            if (old != b.path)
              watcher.forget(old);
            watcher.track(b.path, b.text);
            store.clear_disk_proposals(b.buffer_id);
            publish_proposals(b.buffer_id);
            emit(BufferUpdated{b.buffer_id,
                               b.buffer_rev,
                               false,
                               b.cursor_byte_offset,
                               0,
                               0,
                               {}});
            return b;
          } else if constexpr (std::is_same_v<T, BufferClose>) {
            watcher.forget(store.get(m.buffer_id).path);
            mcp->closed(m.buffer_id);
            lsp->close(m.buffer_id);
            store.close_buffer(m.buffer_id);
            return Ack{};
          } else if constexpr (std::is_same_v<T, LayoutGet>)
            return store.layout();
          else if constexpr (std::is_same_v<T, LayoutSet>) {
            store.layout_set(m.blob);
            emit(LayoutUpdated{store.layout()});
            return store.layout();
          } else if constexpr (std::is_same_v<T, WorkspaceGet>) {
            return store.workspace();
          } else if constexpr (std::is_same_v<T, SpaceCreate>) {
            auto s = store.space_create(m);
            emit(WorkspaceStateUpdated{store.workspace()});
            return s;
          } else if constexpr (std::is_same_v<T, SpaceUpdateIfRevision>) {
            if (store.workspace().workspace_rev != m.workspace_rev)
              throw Problem(ErrorCode::RevisionConflict, "workspace changed");
            Message rename = std::move(m.update);
            return handle(c, rename);
          } else if constexpr (std::is_same_v<T, SpaceUpdate>) {
            auto s = store.space_update(m);
            emit(WorkspaceStateUpdated{store.workspace()});
            return s;
          } else if constexpr (std::is_same_v<T, SpaceDelete>) {
            auto before = referenced_workspace_sessions();
            store.space_delete(m.space_id);
            prune_unreferenced_pending();
            emit(WorkspaceStateUpdated{store.workspace()});
            emit_detached_terminals(before, "space_deleted");
            return Ack{};
          } else if constexpr (std::is_same_v<T, SpaceSelect>) {
            auto ws_state = store.space_select(m.space_id);
            emit(WorkspaceStateUpdated{ws_state});
            return ws_state;
          } else if constexpr (std::is_same_v<T, TabAddShellIfRevision>) {
            const auto &ws = store.workspace();
            if (ws.workspace_rev != m.workspace_rev)
              throw Problem(ErrorCode::RevisionConflict, "workspace changed");
            auto tab = std::find_if(ws.tabs.begin(), ws.tabs.end(),
                                    [&](const auto &t) { return t.tab_id == m.tab_id; });
            if (tab == ws.tabs.end())
              throw Problem(ErrorCode::Missing, "unknown tab");
            auto nodes = tab->nodes;
            uint32_t active = tab->active_leaf;
            flatten_split_nodes(nodes, active);
            if (nodes.size() >= 64)
              throw Problem(ErrorCode::Limit, "tab shell limit reached");
            if (m.pane_name.size() > 256 || !valid_utf8(m.pane_name))
              throw Problem(ErrorCode::Invalid, "invalid shell name");
            SplitNode leaf;
            leaf.pane_name = m.pane_name;
            leaf.keep = m.keep;
            nodes.push_back(std::move(leaf));
            TabUpdate update{tab->tab_id, tab->title, tab->pinned,
                             uint32_t(nodes.size() - 1), std::move(nodes),
                             tab->labels, tab->meta_json};
            Message create = TerminalCreate{m.cols, m.rows, m.keep.cwd, m.keep.argv};
            // A shell creation is not a subscription. Its snapshots must
            // never be delivered to the shared fleet or bridge connection.
            Client creator;
            creator.ready = true;
            creator.caller = c.caller;
            auto created = handle(creator, create);
            auto sid = std::get<TerminalCreated>(created).session_id;
            update.nodes.back().session_id = sid;
            try {
              Message append = TabUpdateIfRevision{m.workspace_rev, std::move(update)};
              return handle(c, append);
            } catch (...) {
              // Never close a committed shell on a notification failure.
              if (!referenced_workspace_sessions().contains(sid))
                destroy_terminal(sid, ReapPaneAction::None, true, "shell_add_failed");
              throw;
            }
          } else if constexpr (std::is_same_v<T, TabCreate>) {
            uint32_t dummy_active = 0;
            flatten_split_nodes(m.nodes, dummy_active);
            seed_pane_identities(m.nodes);
            auto tab = store.tab_create(m);
            emit(WorkspaceStateUpdated{store.workspace()});
            return tab;
          } else if constexpr (std::is_same_v<T, TabUpdate> ||
                               std::is_same_v<T, TabUpdateIfRevision>) {
            // This event loop owns the workspace. Check before any side effects
            // and apply without yielding, even when the hub mirror was stale.
            auto &update = [&]() -> TabUpdate & {
              if constexpr (std::is_same_v<T, TabUpdateIfRevision>) {
                if (m.workspace_rev != store.workspace().workspace_rev)
                  throw Problem(ErrorCode::RevisionConflict, "workspace changed");
                return m.update;
              } else {
                return m;
              }
            }();
            auto before = referenced_workspace_sessions();
            flatten_split_nodes(update.nodes, update.active_leaf);
            seed_pane_identities(update.nodes);
            auto tab = store.tab_update(update);
            prune_unreferenced_pending();
            emit(WorkspaceStateUpdated{store.workspace()});
            emit_detached_terminals(before, "pane_detached");
            return tab;
          } else if constexpr (std::is_same_v<T, TabReorder>) {
            auto s = store.tab_reorder(m);
            emit(WorkspaceStateUpdated{store.workspace()});
            return s;
          } else if constexpr (std::is_same_v<T, TabClose> ||
                               std::is_same_v<T, TabCloseIfRevision>) {
            if constexpr (std::is_same_v<T, TabCloseIfRevision>)
              if (m.workspace_rev != store.workspace().workspace_rev)
                throw Problem(ErrorCode::RevisionConflict, "workspace changed");
            auto before = referenced_workspace_sessions();
            store.tab_close(m.tab_id);
            prune_unreferenced_pending();
            emit(WorkspaceStateUpdated{store.workspace()});
            emit_detached_terminals(before, "tab_closed");
            return Ack{};
          } else if constexpr (std::is_same_v<T, TabSelect>) {
            auto s = store.tab_select(m);
            emit(WorkspaceStateUpdated{store.workspace()});
            (void)recover_pending_for_tab(m.tab_id);
            return s;
          } else if constexpr (std::is_same_v<T, TerminalSessionRegister>) {
            if (store.register_terminal_session(m))
              emit(WorkspaceStateUpdated{store.workspace()});
            // A probe may still carry the forked child's pre-chdir directory.
            // Refresh it before publishing this explicit identity.
            if (auto pit = probes.find(m.session_id); pit != probes.end())
              pit->second.next_probe_ms = 0;
            if (auto it = terminals.find(m.session_id); it != terminals.end()) {
              if (it->second->summary.alive) {
                try {
                  with_holder_write(
                      *it->second,
                      [&] {
                        it->second->set_agent_identity(m.harness,
                                                       m.external_session_id);
                      });
                } catch (const Problem &) {
                }
              }
              // A detached holder publishes its new identity asynchronously.
              if (!it->second->is_held())
                publish_agent(*it->second);
            }
            return Ack{};
          } else if constexpr (std::is_same_v<T, AgentReport>) {
            AgentReport rep = m;
            rep.session_id = resolve_hook_report_target(c.caller, rep);
            auto &t = term(rep.session_id);
            with_holder_rpc(t, [&] { t.apply_agent_report(rep); });
            drain_holder_pushes(t);
            return publish_agent(t);
          } else if constexpr (std::is_same_v<T, ConfigManifestGet>) {
            c.config_capable = true;
            return read_config_manifest();
          } else if constexpr (std::is_same_v<T, ConfigFileGet>) {
            c.config_capable = true;
            return read_config_file(m.relpath);
          } else if constexpr (std::is_same_v<T, ConfigFilePut>) {
            c.config_capable = true;
            if (write_config_file(m))
              emit(ConfigChanged{m.relpath, m.mtime_ms});
            return Ack{};
          } else if constexpr (std::is_same_v<T, TranscriptTail>) {
            return tail_transcript(m);
          } else if constexpr (std::is_same_v<T, AgentStatusList>) {
            AgentStatusListing out;
            for (auto &[sid, t] : terminals) {
              out.items.push_back(resolved_status(*t));
              if (!c.bridge && c.socket.fd >= 0 && (t->attention || t->unread))
                enqueue(c,
                        std::make_shared<const Bytes>(encode(
                            {{},
                             TerminalStatusUpdate{sid, t->attention, t->unread,
                                                  t->summary.alive,
                                                  t->summary.exit_status}})));
            }
            return out;
          } else if constexpr (std::is_same_v<T, ClientNegotiate>) {
            c.capabilities = m.capabilities & supported_wire_caps;
            c.min_frame_interval_ms =
                m.min_frame_interval_ms == 0
                    ? uint16_t{16}
                    : std::min<uint16_t>(m.min_frame_interval_ms, 500);
            c.max_queued_bytes =
                m.max_queued_bytes == 0
                    ? uint32_t{1024 * 1024}
                    : std::clamp<uint32_t>(m.max_queued_bytes, 64 * 1024,
                                           8 * 1024 * 1024);
            uint64_t oldest_event_seq =
                event_ring.empty() ? 0 : event_ring.front().first;
            bool replay_gap = false;
            if (m.resume_event_seq > 0 &&
                (c.capabilities & WireCapEventReplay) != 0) {
              if (m.resume_event_seq > next_event_seq ||
                  (oldest_event_seq > 0 &&
                   m.resume_event_seq < oldest_event_seq - 1)) {
                replay_gap = true;
              }
            }
            return ServerCapabilities{c.capabilities, next_event_seq,
                                      oldest_event_seq, replay_gap};
          } else if constexpr (std::is_same_v<T, Ping>) {
            return Pong{m.nonce, m.sent_ms, now_ms(), next_event_seq};
          } else if constexpr (std::is_same_v<T, TranscriptWatch>) {
            return transcript_watcher.watch(c.cookie, m.path, m.offset,
                                            m.max_bytes);
          } else if constexpr (std::is_same_v<T, TranscriptUnwatch>) {
            transcript_watcher.unwatch(c.cookie, m.path);
            return Ack{};
          } else if constexpr (std::is_same_v<T, FleetPeersList>) {
            return fleet ? fleet->list_peers() : FleetPeersListing{};
          } else if constexpr (std::is_same_v<T, FleetPeerUpsert>) {
            if (!fleet)
              throw Problem(ErrorCode::Missing, "fleet mesh unavailable");
            fleet->upsert_peer(m.spec);
            flush_fleet_updates();
            return Ack{};
          } else if constexpr (std::is_same_v<T, FleetPeerRemove>) {
            if (!fleet)
              throw Problem(ErrorCode::Missing, "fleet mesh unavailable");
            fleet->remove_peer(m.id);
            flush_fleet_updates();
            return Ack{};
          } else if constexpr (std::is_same_v<T, FleetPeerReconnect>) {
            if (!fleet)
              throw Problem(ErrorCode::Missing, "fleet mesh unavailable");
            fleet->reconnect_peer(m.id);
            flush_fleet_updates();
            return Ack{};
          } else if constexpr (std::is_same_v<T, ImageFetch>) {
            return fetch_image(m);
          } else if constexpr (std::is_same_v<T, TerminalRename>) {
            if (!m.session_id.value)
              throw Problem(ErrorCode::Invalid, "session_id is required");
            if (m.name.size() > 256 || !valid_utf8(m.name))
              throw Problem(ErrorCode::Invalid, "invalid terminal name");
            if (store.terminal_rename(m))
              emit(WorkspaceStateUpdated{store.workspace()});
            return Ack{};
          } else if constexpr (std::is_same_v<T, TerminalClearFlags>) {
            auto &t = term(m.session_id);
            if (t.attention || t.unread) {
              t.attention = false;
              t.unread = false;
              emit(TerminalStatusUpdate{t.summary.session_id, false, false,
                                        t.summary.alive,
                                        t.summary.exit_status});
            }
            return Ack{};
          } else
            throw Problem(ErrorCode::Invalid, "expected request opcode");
        },
        message);
  }
  void audit_ipc(const CallerContext &ctx, std::string_view op,
                 std::string_view scope, std::string_view target,
                 std::string_view decision, std::string_view outcome) {
    AuditEntry e;
    e.ts_ms = wall_now_ms();
    e.principal = ctx.principal.empty() ? "anonymous" : ctx.principal;
    e.token_id = ctx.token_id;
    e.host = fleet ? fleet->local_label() : "local";
    e.op = std::string(op);
    e.scope = std::string(scope);
    e.target = std::string(target);
    e.decision = std::string(decision);
    e.outcome = std::string(outcome);
    (void)audit_log.record(e);
  }
  void drop_ipc_clients_for_token(std::string_view token_id) {
    if (token_id.empty())
      return;
    for (auto &[fd, c] : clients) {
      if (!c.caller.token_id.empty() && c.caller.token_id == token_id) {
        c.drop = true;
        if (c.socket.fd >= 0)
          shutdown(c.socket.fd, SHUT_RDWR);
      }
    }
  }
  static std::string ipc_audit_target(const Message &m) {
    return std::visit(
        [](const auto &v) -> std::string {
          using T = std::decay_t<decltype(v)>;
          if constexpr (requires { v.session_id; }) {
            return "session:" + std::to_string(v.session_id.value);
          } else if constexpr (std::is_same_v<T, AgentTurnReport>) {
            return "session:" + std::to_string(v.report.session_id.value);
          } else if constexpr (requires { v.space_id; }) {
            return "space:" + std::to_string(v.space_id.value);
          } else if constexpr (requires { v.tab_id; }) {
            return "tab:" + std::to_string(v.tab_id.value);
          } else if constexpr (requires { v.buffer_id; }) {
            return "buffer:" + std::to_string(v.buffer_id.value);
          } else if constexpr (requires { v.prompt_id; }) {
            return "prompt:" + std::to_string(v.prompt_id);
          } else if constexpr (std::is_same_v<T, AuthenticateToken>) {
            return "ipc:auth";
          } else {
            return "local";
          }
        },
        m);
  }
  void read_client(Client &c) {
    uint8_t block[32768];
    auto n = recv(c.socket.fd, block, sizeof block, 0);
    if (n < 0 && (errno == EINTR || errno == EAGAIN))
      return;
    if (n <= 0) {
      c.closing = true;
      if (n < 0 || c.outgoing.empty())
        c.drop = true;
      else
        arm(c);
      return;
    }
    c.incoming.insert(c.incoming.end(), block, block + n);
    size_t offset = 0;
    try {
      while (!c.drop && c.incoming.size() - offset >= 4) {
        auto data = std::span(c.incoming).subspan(offset);
        size_t size = payload_size(data);
        if (data.size() < size + 4)
          break;
        auto packet = decode(data.subspan(4, size));
        offset += 4 + size;
        if (c.fleet_bound) {
          if (fleet)
            fleet->forward_from_client(c.cookie, std::move(packet));
          continue;
        }
        uint64_t replay_resume_seq = 0;
        if (auto *neg = std::get_if<ClientNegotiate>(&packet.message))
          replay_resume_seq = neg->resume_event_seq;
        try {
          if (!packet.request_id.value)
            throw Problem(ErrorCode::Invalid, "request ID zero reserved");
          auto respond = [this, fd = c.socket.fd, cookie = c.cookie,
                          id = packet.request_id](Message response) {
            auto it = clients.find(fd);
            if (it != clients.end() && it->second.cookie == cookie)
              enqueue(it->second, std::make_shared<const Bytes>(
                                      encode({id, std::move(response)})));
          };
          c.caller.req_id = packet.request_id.value;
          if (auto *auth = std::get_if<AuthenticateToken>(&packet.message)) {
            // Only the MCP bridge enforces resource grants on the IPC side.
            if (!c.ready || !c.bridge || !c.caller.token_id.empty())
              throw PermissionDenied("permission_denied: authentication requires a fresh MCP bridge");
            auto verified = auth_store.verify_token(
                auth->token, wall_now_ms(), /*for_v2_or_mesh=*/true);
            if (verified && !verified->v1_only) {
              c.caller = std::move(*verified);
              c.caller.conn_generation = c.cookie;
              c.caller.req_id = packet.request_id.value;
              audit_ipc(c.caller, "AuthenticateToken", "auth",
                        "token:" + c.caller.token_id, "allow", "ok");
              packet.message = Ack{};
            } else {
              // Fail-closed: never fall back to UID Scope::All!
              c.caller.scopes = Scope::None;
              c.caller.auth_kind = "denied";
              c.caller.token_id.clear();
              audit_ipc(c.caller, "AuthenticateToken", "auth", "ipc", "deny",
                        "invalid_token");
              packet.message =
                  ErrorResponse{ErrorCode::Invalid, "invalid or revoked token"};
            }
            enqueue(c, std::make_shared<const Bytes>(encode(packet)));
            continue;
          }
          if (c.caller.expires_at_ms && wall_now_ms() >= c.caller.expires_at_ms) {
            c.drop = true;
            return;
          }
          if (c.caller.auth_kind == "denied")
            throw PermissionDenied(
                "permission_denied: client authentication failed");
          if (c.ready)
            authorize_message(c.caller, packet.message);
          auto make_mcp_respond = [&](std::string mcp_method_hint) {
            CallerContext caller_copy = c.caller;
            return [this, respond, caller_copy = std::move(caller_copy),
                    hint = std::move(mcp_method_hint)](Message response) mutable {
              if (auto *mr = std::get_if<McpResponse>(&response)) {
                if (mr->json.find("\"permission_denied\"") !=
                    std::string::npos) {
                  audit_ipc(caller_copy, "mcp.tool", "mcp", hint, "deny",
                            "permission_denied");
                }
              }
              respond(std::move(response));
            };
          };
          auto extract_mcp_hint = [](const std::string &json_wire) -> std::string {
            auto j = Json::parse(json_wire, nullptr, false);
            if (!j.is_object())
              return "mcp";
            std::string m = j.value("method", std::string("mcp"));
            if (m == "tools/call" && j.contains("params") &&
                j["params"].is_object()) {
              std::string tname = j["params"].value("name", std::string("tool"));
              return "tool:" + tname;
            }
            return m;
          };
          auto effective_mcp_caller = [&]() {
            CallerContext mc = c.caller;
            if (mc.auth_kind == "uds_peercred")
              mc.scopes &= default_scopes_from_env("SIDE2_MCP_DEFAULT_SCOPES");
            return mc;
          };
          if (c.ready && c.bridge) {
            auto req = std::get_if<McpRequest>(&packet.message);
            if (!req)
              throw Problem(ErrorCode::Invalid, "expected MCP request");
            std::string hint = extract_mcp_hint(req->json);
            mcp->rpc(c.cookie, c.bound_session_id, effective_mcp_caller(),
                     req->json, make_mcp_respond(std::move(hint)));
            continue;
          }
          if (c.ready) {
            if (auto req = std::get_if<McpRequest>(&packet.message)) {
              std::string hint = extract_mcp_hint(req->json);
              mcp->rpc(c.cookie, c.bound_session_id, effective_mcp_caller(),
                       req->json, make_mcp_respond(std::move(hint)));
              continue;
            }
          }
          if (auto *image = std::get_if<ImageUpload>(&packet.message);
              c.ready && image) {
            auto target = ipc_audit_target(packet.message);
            queue_upload(std::move(*image), c.cookie, respond);
            audit_ipc(c.caller, "ImageUpload", "term:write", target, "allow", "queued");
            continue;
          }
          if (auto *rpc = std::get_if<AgentRpc>(&packet.message); c.ready && rpc) {
            if (!c.fleet_hub || c.caller.auth_kind != "uds_peercred" ||
                !(c.capabilities & WireCapAgentV1) || !agents)
              throw PermissionDenied("permission_denied: restricted fleet operation");
            agents->accept(*rpc, respond);
            continue;
          }
          if (auto *q = std::get_if<TranscriptFind>(&packet.message);
              c.ready && q) {
            queue_lookup(std::move(*q), c.cookie, respond);
            continue;
          }
          if (auto *q = std::get_if<WorkspaceSearch>(&packet.message);
              c.ready && q && (q->mode == SearchMode::Files ||
                               q->mode == SearchMode::Grep)) {
            queue_file_task(
                c.cookie,
                [worker = &file_search,
                 query = std::move(*q)](std::stop_token cancel) {
                  return worker->run_files(query, cancel);
                },
                respond);
            continue;
          }
          if (c.ready && lsp->request(packet.message, respond))
            continue;
          if (c.ready && dispatch_async_holder(packet.message, respond, &c)) {
            const auto &op = classify_message(packet.message);
            if (op.kind != OpKind::Read)
              audit_ipc(c.caller, op.name, format_scopes(op.required_scopes),
                        ipc_audit_target(packet.message), "allow", "queued");
            continue;
          }
          const OpSpec &spec = classify_message(packet.message);
          std::string target = ipc_audit_target(packet.message);
          packet.message = handle(c, packet.message);
          if (spec.kind != OpKind::Read &&
              !std::holds_alternative<Hello>(packet.message)) {
            audit_ipc(c.caller, spec.name, format_scopes(spec.required_scopes),
                      target, "allow", "ok");
          }
        } catch (const PermissionDenied &e) {
          const OpSpec &spec = classify_message(packet.message);
          audit_ipc(c.caller, spec.name, format_scopes(spec.required_scopes),
                    ipc_audit_target(packet.message), "deny",
                    "permission_denied");
          packet.message = ErrorResponse{e.code, e.what()};
        } catch (const Problem &e) {
          packet.message = ErrorResponse{e.code, e.what()};
        } catch (const std::exception &e) {
          packet.message = ErrorResponse{ErrorCode::Io, e.what()};
        }
        enqueue(c, std::make_shared<const Bytes>(encode(packet)));
        if (replay_resume_seq > 0 &&
            (c.capabilities & WireCapEventReplay) != 0) {
          if (auto *caps = std::get_if<ServerCapabilities>(&packet.message);
              caps && !caps->replay_gap) {
            replay_events(c, replay_resume_seq);
          }
        }
      }
    } catch (const Problem &e) {
      enqueue(c, std::make_shared<const Bytes>(
                     encode({{}, ErrorResponse{e.code, e.what()}})));
      c.closing = true;
      arm(c);
    }
    c.incoming.erase(c.incoming.begin(), c.incoming.begin() + offset);
  }
  void write_client(Client &c) {
    size_t budget = 256 * 1024;
    while (budget && !c.outgoing.empty()) {
      auto &b = *c.outgoing.front();
      auto n = send(c.socket.fd, b.data() + c.offset,
                    std::min(budget, b.size() - c.offset), MSG_NOSIGNAL);
      if (n < 0 && (errno == EAGAIN || errno == EINTR))
        break;
      if (n <= 0) {
        c.drop = true;
        return;
      }
      budget -= n;
      c.offset += n;
      c.queued -= n;
      if (c.offset == b.size()) {
        c.offset = 0;
        c.outgoing.pop_front();
      }
    }
    if (c.closing && c.outgoing.empty())
      c.drop = true;
    else {
      if (!c.pending_frames.empty() && c.queued < c.max_queued_bytes / 2)
        flush_client_frames(c);
      arm(c);
    }
  }
  void accept_client() {
    auto s = accept_ready(listener.fd);
    if (s.fd < 0 && (errno == EINTR || errno == EAGAIN))
      return;
    sys_check(s.fd >= 0, "accept");
    if (clients.size() >= 64 || !peer_is(s.fd, geteuid()))
      return;
    int fd = s.fd;
    watch(fd, EPOLLIN | EPOLLRDHUP, EPOLL_CTL_ADD);
    Client cl;
    cl.socket = std::move(s);
    cl.cookie = ++next_client;
    cl.caller.principal = "uid:" + std::to_string(geteuid());
    cl.caller.auth_kind = "uds_peercred";
    cl.caller.scopes = default_scopes_from_env("SIDE2_IPC_DEFAULT_SCOPES");
    cl.caller.conn_generation = cl.cookie;
    clients.emplace(fd, std::move(cl));
  }
  void finish(HeldTerminal &t) {
    auto sid = t.summary.session_id;
    auto it = pending_exit.find(sid);
    if (t.fd.fd >= 0 || it == pending_exit.end())
      return;
    int32_t exit_status = it->second.term_signal ? 128 + it->second.term_signal
                                                 : it->second.exit_code;
    t.mark_local_exited(exit_status);
    note_terminal_activity(t, false);
    record_terminal_dead(sid);
    emit(it->second, sid);
    emit(TerminalLifecycleEvent{sid, TerminalLifecycleKind::Exited, exit_status,
                                store.workspace().workspace_rev, "exited"});
    emit(TerminalStatusUpdate{sid, t.attention, t.unread, false, exit_status});
    publish_agent(t);
    pending_exit.erase(it);
  }
  void handle_pty(int fd, uint32_t events) {
    auto sid = masters.at(fd);
    auto &t = term(sid);
    if (events & (EPOLLIN | EPOLLHUP | EPOLLERR)) {
      auto res = t.pump_read();
      apply_pump_result(t, res);
      if (res.eof) {
        epoll_ctl(loop.fd, EPOLL_CTL_DEL, fd, nullptr);
        masters.erase(fd);
        if (!t.is_held())
          finish(t);
        else
          try_reconnect_holder(t);
        return;
      }
    }
    if ((events & EPOLLOUT) && t.fd.fd >= 0) {
      if (!t.pump_write()) {
        epoll_ctl(loop.fd, EPOLL_CTL_DEL, fd, nullptr);
        masters.erase(fd);
        if (t.is_held())
          try_reconnect_holder(t);
        return;
      }
    }
    arm(t);
  }
  void handle_signal() {
    signalfd_siginfo s{};
    if (read(signals.fd, &s, sizeof s) != sizeof s)
      return;
    if (s.ssi_signo != SIGCHLD) {
      running = false;
      return;
    }
    int status;
    pid_t pid;
    while ((pid = reap_child(&status)) > 0) {
      activity.reaped(pid, status);
      lsp->reaped(pid);
      if (fleet)
        fleet->reaped(pid);
      for (auto &[sid, t] : terminals)
        if (t->local_pid() == pid) {
          t->clear_local_pid();
          pending_exit[sid] =
              TerminalExited{sid, WIFEXITED(status) ? WEXITSTATUS(status) : -1,
                             WIFSIGNALED(status) ? WTERMSIG(status) : 0};
          finish(*t);
          break;
        }
    }
  }
  PendingSessionRecovery holder_record(SessionId sid) const {
    PendingSessionRecovery r;
    r.session_id = sid;
    for (const auto &tab : store.workspace().tabs)
      for (const auto &node : tab.nodes)
        if (!node.is_split && node.kind == PaneKind::Terminal &&
            node.session_id == sid) {
          r.space_id = tab.space_id;
          r.tab_id = tab.tab_id;
          r.pane_name = node.pane_name;
          r.template_name = node.keep.template_name;
          r.harness = node.keep.harness;
          r.external_session_id = node.keep.external_session_id;
          r.cwd = node.keep.cwd;
          if (!r.external_session_id.empty())
            return r;
        }
    return r;
  }

  void adopt_holder(SessionId sid, const std::string &socket_path,
                    std::unique_ptr<HeldTerminal> ht) {
    auto &probe = probes[sid];
    int64_t created_ms = 0;
    int64_t last_act_ms = 0;
    if (auto it = session_timestamps.find(sid);
        it != session_timestamps.end() && it->second.created_at_ms > 0) {
      created_ms = it->second.created_at_ms;
      last_act_ms = std::max(it->second.last_activity_ms, created_ms);
    } else {
      struct stat st {};
      if (lstat(socket_path.c_str(), &st) == 0 && file_mtime_ms(st) > 0)
        created_ms = int64_t(file_mtime_ms(st));
      else
        created_ms = int64_t(wall_now_ms());
      last_act_ms = created_ms;
    }
    ht->created_at_ms = created_ms;
    ht->last_activity_ms = last_act_ms;
    probe.created_ms = uint64_t(created_ms);
    session_timestamps[sid] = ht->timestamps();
    timestamps_dirty = true;
    probe.process = inspect_pty_foreground(holder_pty_child(ht->fd.fd));
    // Restore the association before attempting cwd-based discovery.
    auto r = holder_record(sid);
    if (!r.external_session_id.empty()) {
      probe.discovered = {{}, r.harness, r.external_session_id};
      probe.launch_cwd = r.cwd;
    }
    int hfd = ht->fd.fd;
    watch(hfd, EPOLLIN, EPOLL_CTL_ADD);
    masters.emplace(hfd, sid);
    terminals.emplace(sid, std::move(ht));
  }

  // One bounded handshake at a time, without blocking the PTY event loop.
  // Only this thread touches daemon state. A probe never launches a process,
  // replays an RPC or writes terminal input.
  int poll_late_holders(uint64_t now) {
    using namespace std::chrono_literals;
    if (adoption.valid()) {
      if (adoption.wait_for(0ms) != std::future_status::ready)
        return 25;
      SessionId sid = adopting;
      auto &item = late_holders.at(sid);
      HolderResult result;
      try {
        result = adoption.get();
        if (result.terminal && !terminals.contains(sid))
          adopt_holder(sid, item.path, std::move(result.terminal));
      } catch (const std::exception &e) {
        result.reason = e.what();
      }
      if (terminals.contains(sid) || result.gone) {
        late_holders.erase(sid);
        auto r = holder_record(sid);
        SessionRecoveryRecord rec{sid, r.space_id, r.tab_id, r.pane_name,
                                  r.template_name, r.harness,
                                  r.external_session_id, r.cwd, {}};
        if (result.gone) {
          rec.error = "preserved holder exited before adoption";
          failed_recoveries.push_back(std::move(rec));
        } else {
          recovered_sessions.push_back(std::move(rec));
          auto &t = *terminals.at(sid);
          emit(TerminalLifecycleEvent{sid, TerminalLifecycleKind::Created, -1,
                                      store.workspace().workspace_rev,
                                      "holder_adopted"});
          emit(TerminalStatusUpdate{sid, t.attention, t.unread,
                                    t.summary.alive, t.summary.exit_status});
          publish_agent(t, true);
          SIDE2_LOG_INFO("holder", "adopted delayed holder " << sid.value);
        }
      } else {
        item.reason = std::move(result.reason);
        item.delay_ms = std::min<uint64_t>(item.delay_ms * 2, 30000);
        item.due_ms = now + item.delay_ms;
      }
    }
    auto next = std::min_element(late_holders.begin(), late_holders.end(),
      [](const auto &a, const auto &b) {
        return a.second.due_ms < b.second.due_ms;
      });
    if (next == late_holders.end())
      return -1;
    if (next->second.due_ms > now)
      return int(next->second.due_ms - now);
    adopting = next->first;
    try {
      adoption = probe_holder(adopting, next->second.path);
    } catch (const std::system_error &) {
      next->second.reason = "holder probe unavailable";
      next->second.due_ms = now + 1000;
    }
    return 25;
  }

  void recover_holders() {
    if (!use_holders)
      return;
    std::filesystem::path hdir = std::filesystem::path(state_dir) / "holders";
    std::error_code ec;
    if (!std::filesystem::exists(hdir, ec))
      return;
    for (auto &entry : std::filesystem::directory_iterator(hdir, ec)) {
      auto name = entry.path().filename().string();
      if (!name.starts_with("term-") || !name.ends_with(".sock"))
        continue;
      auto id_str = name.substr(5, name.size() - 10);
      uint64_t raw_id = 0;
      try {
        size_t pos = 0;
        raw_id = std::stoull(id_str, &pos);
        if (pos != id_str.size())
          continue;
      } catch (...) {
        continue;
      }
      if (!raw_id || raw_id == UINT64_MAX || id_str != std::to_string(raw_id))
        continue;
      SessionId sid{raw_id};
      std::string sock_path = entry.path().string();
      std::string reason;
      if (auto ht = HeldTerminal::reconnect_held(sid, sock_path, &reason)) {
        store.reserve_session_id(raw_id);
        adopt_holder(sid, sock_path, std::move(ht));
      } else {
        struct stat st{};
        if (lstat(sock_path.c_str(), &st) == 0) {
          store.reserve_session_id(raw_id);
          late_holders.emplace(sid, PendingHolder{sock_path, reason, now_ms() + 250});
          SIDE2_LOG_WARN("holder",
                         "side2d: failed to recover holder term-"
                             << raw_id << " (" << sock_path << "): "
                             << (reason.empty() ? "unavailable" : reason)
                             << " (preserved on disk; session id reserved)");
        } else {
          SIDE2_LOG_INFO("holder", "side2d: skipped stale holder term-"
                                       << raw_id << " (" << sock_path << "): "
                                       << (reason.empty() ? "removed" : reason));
        }
      }
    }
  }
  bool spawn_recovered_terminal(const PendingSessionRecovery &rec) {
    auto record_failure = [&](std::string reason, std::string effective_cwd) {
      SIDE2_LOG_WARN("recovery",
                     "reboot_recovery: skipped/failed session "
                         << rec.session_id.value << " harness=" << rec.harness
                         << ": " << reason);
      failed_recoveries.push_back(SessionRecoveryRecord{
          rec.session_id, rec.space_id, rec.tab_id, rec.pane_name,
          rec.template_name, rec.harness, rec.external_session_id,
          std::move(effective_cwd), std::move(reason)});
      return false;
    };

    if (terminals.contains(rec.session_id))
      return false;
    if (use_holders) {
      std::string sock_path = state_dir + "/holders/term-" +
                              std::to_string(rec.session_id.value) + ".sock";
      struct stat st {};
      if (lstat(sock_path.c_str(), &st) == 0)
        return record_failure("preserved holder socket exists on disk",
                              rec.cwd);
    }
    if (terminals.size() + late_holders.size() + launching.size() >= 128)
      return record_failure("terminal limit reached", rec.cwd);

    auto argv = build_resume_argv(rec.harness, rec.external_session_id);
    if (!argv)
      return record_failure("unsupported harness or invalid external_session_id",
                            rec.cwd);

    auto effective_cwd = resolve_recovery_cwd(rec.cwd);
    if (!effective_cwd)
      return record_failure("working directory unavailable", rec.cwd);

    if (!is_executable_command((*argv)[0]))
      return record_failure("resume binary not found or not executable: " +
                                (*argv)[0],
                            *effective_cwd);

    TerminalCreate create{rec.cols, rec.rows, *effective_cwd, std::move(*argv)};
    store.reserve_session_id(rec.session_id.value);

    try {
      std::unique_ptr<HeldTerminal> obj;
      if (use_holders)
        obj = HeldTerminal::spawn_held(rec.session_id, create, id, path,
                                       state_dir + "/holders");
      else
        obj = std::make_unique<HeldTerminal>(
            std::make_unique<Terminal>(rec.session_id, create, id, path));
      auto &t = *obj;
      watch(t.fd.fd, EPOLLIN, EPOLL_CTL_ADD);
      masters.emplace(t.fd.fd, rec.session_id);
      terminals.emplace(rec.session_id, std::move(obj));

      if (dead_since_ms.erase(rec.session_id) > 0)
        save_dead_timestamps(state_dir, dead_since_ms);

      if (auto ts_it = session_timestamps.find(rec.session_id);
          ts_it != session_timestamps.end() && ts_it->second.created_at_ms > 0) {
        t.created_at_ms = ts_it->second.created_at_ms;
      }
      auto ts = note_terminal_activity(t, false);
      flush_terminal_timestamps(true);

      auto &probe = probes[rec.session_id];
      probe.created_ms = uint64_t(ts.created_at_ms);
      probe.process = inspect_pty_foreground(
          t.is_held() ? holder_pty_child(t.fd.fd) : t.local_pid());
      probe.next_probe_ms = now_ms() + 1000;
      probe.discovered = {{}, rec.harness, rec.external_session_id};
      probe.launch_cwd = *effective_cwd;
      try {
        with_holder_write(
            t,
            [&] { t.set_agent_identity(rec.harness, rec.external_session_id); });
      } catch (const Problem &) {
      }

      emit(TerminalStatusUpdate{rec.session_id, false, false, true, -1});
      emit(TerminalLifecycleEvent{rec.session_id,
                                  TerminalLifecycleKind::Created, -1,
                                  store.workspace().workspace_rev,
                                  "reboot_recovery"});
      publish_agent(t);

      recovered_sessions.push_back(SessionRecoveryRecord{
          rec.session_id, rec.space_id, rec.tab_id, rec.pane_name,
          rec.template_name, rec.harness, rec.external_session_id,
          *effective_cwd, {}});
      SIDE2_LOG_INFO("recovery",
                     "reboot_recovery: recovered session "
                         << rec.session_id.value
                         << " harness=" << rec.harness
                         << " pane=" << rec.pane_name
                         << " cwd=" << *effective_cwd);
      return true;
    } catch (const std::exception &e) {
      return record_failure(e.what(), *effective_cwd);
    }
  }
  bool recover_pending_session(SessionId sid) {
    auto it = std::find_if(
        pending_recoveries.begin(), pending_recoveries.end(),
        [&](const PendingSessionRecovery &r) { return r.session_id == sid; });
    if (it == pending_recoveries.end())
      return false;
    auto rec = std::move(*it);
    pending_recoveries.erase(it);
    return spawn_recovered_terminal(rec);
  }
  size_t recover_pending_for_tab(TabId tab_id) {
    if (pending_recoveries.empty() || !tab_id.value)
      return 0;
    std::set<SessionId> tab_sids;
    for (const auto &tab : store.workspace().tabs) {
      if (tab.tab_id != tab_id)
        continue;
      for (const auto &node : tab.nodes) {
        if (!node.is_split && node.kind == PaneKind::Terminal &&
            node.session_id.value)
          tab_sids.insert(node.session_id);
      }
      break;
    }
    std::vector<SessionId> to_recover;
    for (const auto &r : pending_recoveries) {
      if (r.tab_id == tab_id || tab_sids.contains(r.session_id))
        to_recover.push_back(r.session_id);
    }
    size_t count = 0;
    for (SessionId sid : to_recover) {
      if (recover_pending_session(sid))
        ++count;
    }
    return count;
  }
  void recover_all_pending() {
    while (!pending_recoveries.empty()) {
      auto rec = std::move(pending_recoveries.front());
      pending_recoveries.pop_front();
      (void)spawn_recovered_terminal(rec);
    }
    next_recovery_ms = 0;
  }
  void prune_unreferenced_pending() {
    if (pending_recoveries.empty())
      return;
    auto referenced = referenced_workspace_sessions();
    std::erase_if(pending_recoveries, [&](const PendingSessionRecovery &r) {
      return !referenced.contains(r.session_id);
    });
    if (pending_recoveries.empty())
      next_recovery_ms = 0;
  }
  RebootRecoveryStatus reboot_recovery_status() const {
    RebootRecoveryStatus st;
    st.mode = recovery_cfg.mode;
    st.pending.assign(pending_recoveries.begin(), pending_recoveries.end());
    for (const auto &[sid, h] : late_holders) {
      auto r = holder_record(sid);
      r.holder_error = h.reason.empty() ? "waiting for holder" : h.reason;
      st.pending.push_back(std::move(r));
    }
    st.recovered = recovered_sessions;
    st.failed = failed_recoveries;
    return st;
  }
  void init_reboot_recovery() {
    if (recovery_cfg.mode == RebootRecoveryMode::Off)
      return;
    std::set<SessionId> active;
    for (const auto &[sid, _] : terminals)
      active.insert(sid);
    for (const auto &[sid, _] : late_holders)
      active.insert(sid);
    std::string holders_dir = use_holders ? (state_dir + "/holders") : "";
    auto candidates = collect_reboot_recovery_candidates(
        store.workspace(), active, holders_dir);
    for (auto &cand : candidates)
      pending_recoveries.push_back(std::move(cand));
    if (!pending_recoveries.empty()) {
      SIDE2_LOG_INFO("recovery",
                     "reboot_recovery: initialized mode="
                         << reboot_recovery_mode_str(recovery_cfg.mode)
                         << " pending=" << pending_recoveries.size()
                         << " stagger_ms=" << recovery_cfg.stagger_ms
                         << " max_auto=" << recovery_cfg.max_auto);
      if (recovery_cfg.mode == RebootRecoveryMode::Eager &&
          recovery_cfg.max_auto > 0) {
        next_recovery_ms = now_ms() + recovery_cfg.stagger_ms;
      }
    }
  }

public:
  Server(std::string socket_path, std::string state,
         std::map<std::string, std::string> commands, bool allow,
         bool holders = true, ReapConfig reap = {},
         std::string ws_unix = {}, std::string ws_v2_listen = {},
         bool ws_v2_use_tls = false, std::string mesh_listen = {},
         UpdatePolicyConfig update_policy = {},
         RebootRecoveryConfig recovery = {},
         WsV2TlsOptions ws_tls = {}, uint64_t ws_idle_ping_ms = 120000)
      : store(state), auth_store(state), audit_log(state),
        host_identity(
            HostIdentity::load_or_create(state, default_host_label())),
        update_cfg(std::move(update_policy)),
        path(std::move(socket_path)), state_dir(std::move(state)),
        ws_unix_path(std::move(ws_unix)),
        ws_v2_listen_addr(std::move(ws_v2_listen)),
        mesh_listen_addr(std::move(mesh_listen)), ws_v2_tls(ws_v2_use_tls),
        use_holders(holders), reap_cfg(reap), recovery_cfg(recovery) {
    if (update_cfg.config_dir.empty())
      update_cfg.config_dir = default_config_dir();
    if (update_cfg.release_root.empty())
      update_cfg.release_root = default_release_root_dir();
    if (update_cfg.trusted_release_keys_path.empty())
      update_cfg.trusted_release_keys_path = default_trusted_release_keys_path();
    // Keep terminals usable if an optional store needs repair. A missing
    // store is never replaced with empty trust data or a permissive default.
    // The caller checks these pointers before enabling each dependent RPC.
    auto optional_store = [this](const char *feature, auto open_store) {
      try {
        open_store();
      } catch (const std::bad_alloc &) {
        throw;
      } catch (const std::exception &) {
        unavailable.emplace_back(feature);
        SIDE2_LOG_WARN("server", "disabled " << feature
                         << ": cannot open persistent state; repair and restart");
      }
    };
    optional_store("mesh", [&] {
      known_peers = std::make_unique<KnownPeersStore>(
          KnownPeersStore::open(state_dir, host_identity.fingerprint_hex));
    });
    optional_store("config", [&] {
      mesh_config = std::make_unique<MeshConfigStore>(
          MeshConfigStore::open(state_dir, update_cfg.config_dir));
    });
    optional_store("updates", [&] {
      auto trust = std::make_unique<ReleaseTrustStore>(
          ReleaseTrustStore::open(state_dir));
      release_cache = std::make_unique<ReleaseCache>(state_dir);
      release_trust = std::move(trust);
    });
    try {
      auto exe_path = std::filesystem::read_symlink("/proc/self/exe");
      auto dig = hash_file_streaming(exe_path.string());
      current_exe_sha256 = dig.sha256_hex;
      if (release_cache)
        release_cache->set_active_sha256(current_exe_sha256);
    } catch (const std::exception &e) {
      SIDE2_LOG_WARN("release",
                     "could not hash running executable: " << e.what());
    }
    search.exclude_dir(state_dir);
    file_search.exclude_dir(state_dir);
    try {
      if (auth_store.import_legacy_phone_token(default_phone_token_path(),
                                               wall_now_ms())) {
        SIDE2_LOG_INFO("auth",
                       "imported legacy phone_token as v1-only token 'legacy-phone'");
      }
    } catch (const std::exception &e) {
      SIDE2_LOG_WARN("auth",
                     "legacy phone_token import skipped: " << e.what());
    }
    sys_check(getrandom(&id.value, sizeof id.value, 0) == sizeof id.value,
              "daemon id");
    {
      std::array<uint8_t, 16> boot_bytes{};
      sys_check(getrandom(boot_bytes.data(), boot_bytes.size(), 0) ==
                    ssize_t(boot_bytes.size()),
                "boot id");
      static constexpr char kHex[] = "0123456789abcdef";
      boot_id_hex.reserve(32);
      for (uint8_t b : boot_bytes) {
        boot_id_hex.push_back(kHex[b >> 4]);
        boot_id_hex.push_back(kHex[b & 0x0f]);
      }
      sys_check(getrandom(&daemon_epoch, sizeof daemon_epoch, 0) ==
                    sizeof daemon_epoch,
                "daemon epoch");
      if (daemon_epoch == 0)
        daemon_epoch = 1;
    }
    auto address_ = address(path);
    private_directory(std::filesystem::path(path).parent_path().string());
    socket_lock = lock_file(path + ".lock");
    struct stat s{};
    if (lstat(path.c_str(), &s) == 0) {
      if (!S_ISSOCK(s.st_mode) || s.st_uid != geteuid())
        throw Problem(ErrorCode::Invalid,
                      "existing path is not an owned socket");
      sys_check(unlink(path.c_str()) == 0, "remove stale socket");
    }
    listener =
        Fd(socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0));
    sys_check(listener.fd >= 0, "socket");
    sys_check(bind(listener.fd, (sockaddr *)&address_, sizeof address_) == 0,
              "bind");
    bound = true;
    sys_check(chmod(path.c_str(), 0600) == 0 && listen(listener.fd, 32) == 0,
              "listen");
    sigset_t mask;
    sigemptyset(&mask);
    for (int sig : {SIGTERM, SIGINT, SIGCHLD})
      sigaddset(&mask, sig);
    sys_check(sigprocmask(SIG_BLOCK, &mask, nullptr) == 0, "mask signals");
    signals = Fd(signalfd(-1, &mask, SFD_CLOEXEC | SFD_NONBLOCK));
    sigemptyset(&mask);
    sigaddset(&mask, SIGPIPE);
    sigprocmask(SIG_BLOCK, &mask, nullptr);
    loop = Fd(epoll_create1(EPOLL_CLOEXEC));
    sys_check(loop.fd >= 0 && signals.fd >= 0, "event loop");
    lsp = std::make_unique<Lsp>(store, loop.fd, std::move(commands),
                                [this](auto &d) { emit(d); });
    McpHostOps host_ops;
    host_ops.run_file_task = [this](uint64_t owner, McpHostOps::FileTask work,
                                    HeldTerminal::RpcReply reply) {
      queue_file_task(owner, std::move(work), std::move(reply));
    };
    host_ops.async_terminal_read = [this](Message &req, uint64_t due,
                                          HeldTerminal::RpcReply reply) {
      return dispatch_async_holder(req, std::move(reply), nullptr, due);
    };
    host_ops.active_caller = [this](uint64_t owner,
                                    const CallerContext &caller) {
      for (const auto &[fd, c] : clients)
        if (c.cookie == owner)
          return !c.drop && c.caller.token_id == caller.token_id &&
                 (caller.token_id.empty() ||
                  auth_store.is_token_active(caller.token_id, wall_now_ms()));
      return false;
    };
    host_ops.create_space = [this](const SpaceCreate &req, bool focus) {
      auto s = store.space_create(req, focus);
      emit(WorkspaceStateUpdated{store.workspace()});
      return s;
    };
    host_ops.create_tab = [this](const TabCreate &req, bool focus) {
      TabCreate copy = req;
      uint32_t dummy_active = 0;
      flatten_split_nodes(copy.nodes, dummy_active);
      seed_pane_identities(copy.nodes);
      auto t = store.tab_create(copy, focus);
      emit(WorkspaceStateUpdated{store.workspace()});
      return t;
    };
    host_ops.list_fleet_peers = [this]() {
      return fleet ? fleet->list_peers() : FleetPeersListing{};
    };
    host_ops.local_host_label = [this]() {
      return fleet ? fleet->local_label() : std::string("local");
    };
    host_ops.is_local_host = [this](const std::string &h) {
      return fleet ? fleet->is_local_host(h) : (h.empty() || h == "local");
    };
    host_ops.call_fleet_peer = [this](const std::string &host, Message msg,
                                      std::function<void(Message)> reply) {
      if (!fleet)
        throw Problem(ErrorCode::Io, "fleet mesh unavailable");
      return fleet->call_peer(host, std::move(msg), std::move(reply));
    };
    mcp = std::make_unique<Mcp>(
        id,
        [this](Message message) {
          Client local;
          local.ready = true;
          return handle(local, message);
        },
        [this](Message message) { emit(message); }, allow,
        [this](SessionId sid, std::string bytes, bool append_cr,
               uint64_t delay_ms) {
          enqueue_terminal_send(sid, std::move(bytes), append_cr, delay_ms);
        },
        std::move(host_ops));
    activity.open(path);
    if (activity.fd() >= 0)
      watch(activity.fd(), EPOLLIN, EPOLL_CTL_ADD);
    watch(listener.fd, EPOLLIN, EPOLL_CTL_ADD);
    watch(signals.fd, EPOLLIN, EPOLL_CTL_ADD);
    watch(watcher.fd.fd, EPOLLIN, EPOLL_CTL_ADD);
    watch(transcript_watcher.fd(), EPOLLIN, EPOLL_CTL_ADD);
    fleet = std::make_unique<FleetMesh>(loop.fd, "", id);
    fleet->load_default_config();
    agents = std::make_unique<AgentApi>(fleet->local_label(), host_identity.fingerprint_hex,
                                         id.value, daemon_epoch, state_dir, agent_backend());
    agents->directory.workspace(store.workspace());
    if (known_peers && !mesh_listen_addr.empty()) {
      MeshServerStores mesh_stores;
      mesh_stores.release_cache = release_cache.get();
      mesh_stores.release_trust = release_trust.get();
      mesh_stores.mesh_config = mesh_config.get();
      mesh_stores.default_channel = update_cfg.update_channel;
      mesh_server = std::make_unique<MeshServer>(
          loop.fd, mesh_listen_addr, host_identity, *known_peers, audit_log,
          [this]() { return fleet ? fleet->local_label() : default_host_label(); },
          []() { return Server::now_ms(); },
          []() { return Server::wall_now_ms(); }, std::move(mesh_stores));
    }
    if (!ws_unix_path.empty() || !ws_v2_listen_addr.empty() ||
        !ws_tls.listen_addr.empty()) {
      WsV2Host ws_host;
      ws_host.peer_id = [this]() {
        return fleet ? fleet->local_label() : std::string("local");
      };
      ws_host.daemon_id = [this]() { return id; };
      ws_host.boot_id = [this]() { return boot_id_hex; };
      ws_host.epoch = [this]() { return daemon_epoch; };
      ws_host.current_cursor = [this]() { return next_event_seq; };
      ws_host.workspace = [this]() -> const WorkspaceState & {
        return store.workspace();
      };
      ws_host.list_terminals = [this]() {
        std::vector<WsV2TerminalInfo> out;
        out.reserve(terminals.size());
        for (auto &[sid, t] : terminals) {
          WsV2TerminalInfo ti;
          ti.summary = t->summary;
          ti.created_at_ms = t->created_at_ms;
          ti.last_activity_ms = t->last_activity_ms;
          ti.attention = t->attention;
          ti.unread = t->unread;
          ti.agent = resolved_status(*t);
          out.push_back(std::move(ti));
        }
        return out;
      };
      ws_host.list_fleet_peers = [this]() {
        return fleet ? fleet->list_peers() : FleetPeersListing{};
      };
      ws_host.is_local_host = [this](const std::string &h) {
        return fleet ? fleet->is_local_host(h) : (h.empty() || h == "local");
      };
      ws_host.prompt_session = [this](uint64_t id, uint64_t epoch) {
        return mcp->prompt_session(id, epoch);
      };
      ws_host.dispatch_local = [this](const CallerContext &caller, Message msg,
                                      std::function<void(Message)> reply) {
        try {
          authorize_message(caller, msg);
          if (auto *rep = std::get_if<AgentReport>(&msg))
            rep->session_id = resolve_hook_report_target(caller, *rep);
          else if (auto *turn = std::get_if<AgentTurnReport>(&msg))
            turn->report.session_id =
                resolve_hook_report_target(caller, turn->report);
          if (auto *image = std::get_if<ImageUpload>(&msg)) {
            queue_upload(std::move(*image), 0, reply);
            return;
          }
          if (dispatch_async_holder(msg, reply))
            return;
          Client local;
          local.ready = true;
          local.caller = caller;
          Message res = handle(local, msg);
          reply(std::move(res));
        } catch (const PermissionDenied &e) {
          reply(ErrorResponse{ErrorCode::Invalid, e.what()});
        } catch (const Problem &e) {
          reply(ErrorResponse{e.code, e.what()});
        } catch (const std::exception &e) {
          reply(ErrorResponse{ErrorCode::Io, e.what()});
        }
      };
      ws_host.dispatch_fleet = [this](const std::string &target_host,
                                      const CallerContext &caller, Message msg,
                                      std::function<void(Message)> reply) {
        try {
          authorize_message(caller, msg);
          if (!fleet)
            throw Problem(ErrorCode::Io, "fleet mesh unavailable");
          // Keep the error continuation alive if queuing throws.
          fleet->call_peer(target_host, std::move(msg), reply);
        } catch (const PermissionDenied &e) {
          reply(ErrorResponse{ErrorCode::Invalid, e.what()});
        } catch (const Problem &e) {
          reply(ErrorResponse{e.code, e.what()});
        } catch (const std::exception &e) {
          reply(ErrorResponse{ErrorCode::Io, e.what()});
        }
      };
      ws_host.bind_peer_client = [this](uint64_t peer_cookie,
                                        const std::string &peer_id,
                                        WsV2Host::PeerSendFn send_fn,
                                        WsV2Host::PeerCloseFn close_fn) {
        if (!fleet)
          throw Problem(ErrorCode::Io, "fleet mesh unavailable");
        return fleet->bind_client(peer_cookie, peer_id, std::move(send_fn),
                                  std::move(close_fn));
      };
      ws_host.unbind_peer_client = [this](uint64_t peer_cookie) {
        if (fleet)
          fleet->unbind_client(peer_cookie);
      };
      ws_host.forward_peer_packet = [this](uint64_t peer_cookie, Packet &&pkt) {
        if (fleet)
          fleet->forward_from_client(peer_cookie, std::move(pkt));
      };
      ws_host.snapshot_terminal = [this](SessionId sid, Generation seen) {
        auto &t = term(sid);
        if (t.summary.alive)
          require_connection(t);
        drain_holder_pushes(t);
        return t.attach(seen);
      };
      ws_host.terminal_summary = [this](SessionId sid)
          -> std::optional<TerminalSummary> {
        auto it = terminals.find(sid);
        if (it == terminals.end())
          return std::nullopt;
        return it->second->summary;
      };
      ws_host.terminal_timestamps = [this](SessionId sid)
          -> std::optional<TerminalTimestamps> {
        if (auto it = terminals.find(sid); it != terminals.end())
          return it->second->timestamps();
        if (auto it = session_timestamps.find(sid);
            it != session_timestamps.end())
          return it->second;
        return std::nullopt;
      };
      ws_host.ensure_session_recovered = [this](SessionId sid) -> bool {
        if (terminals.contains(sid))
          return true;
        return recover_pending_session(sid);
      };
      ws_host.recover_sessions = [this](std::optional<SessionId> target_sid,
                                        bool dry_run) {
        if (!dry_run) {
          if (target_sid) {
            (void)recover_pending_session(*target_sid);
          } else {
            recover_all_pending();
          }
        }
        return reboot_recovery_status();
      };
      ws_host.resume_ring = [this](uint64_t req_epoch, uint64_t req_cursor) {
        WsV2ResumeResult res;
        res.epoch = daemon_epoch;
        res.cursor = next_event_seq;
        if (req_epoch != daemon_epoch) {
          res.resync_required = true;
          return res;
        }
        if (req_cursor > next_event_seq) {
          res.resync_required = true;
          return res;
        }
        if (req_cursor == next_event_seq) {
          res.resync_required = false;
          return res;
        }
        if (event_ring.empty()) {
          res.resync_required = true;
          return res;
        }
        uint64_t oldest = event_ring.front().first;
        if (req_cursor + 1 < oldest) {
          res.resync_required = true;
          return res;
        }
        res.resync_required = false;
        for (const auto &[seq, ev] : event_ring) {
          if (seq > req_cursor)
            res.events.emplace_back(seq, ev);
        }
        return res;
      };
      ws_host.find_transcript = [this](SessionId sid,
                                       const std::string &harness,
                                       HeldTerminal::RpcReply reply) {
        return queue_lookup({sid, harness, {}, {}}, 0, std::move(reply));
      };
      ws_host.watch_transcript = [this](uint64_t cookie,
                                        const std::string &path,
                                        uint64_t offset, uint32_t max_bytes) {
        return transcript_watcher.watch(cookie, path, offset, max_bytes);
      };
      ws_host.unwatch_transcript = [this](uint64_t cookie,
                                          const std::string &path) {
        transcript_watcher.unwatch(cookie, path);
      };
      ws_host.now_ms = []() { return Server::now_ms(); };
      ws_host.wall_now_ms = []() { return Server::wall_now_ms(); };
      ws_host.agents = agents.get();
      ws_host.auth_store = &auth_store;
      ws_host.audit_log = &audit_log;
      ws_host.host_identity = &host_identity;
      ws_host.known_peers = known_peers.get();
      ws_host.release_trust = release_trust.get();
      ws_host.release_cache = release_cache.get();
      ws_host.mesh_config = mesh_config.get();
      ws_host.unavailable = unavailable;
      ws_host.state_dir = state_dir;
      ws_host.ipc_socket_path = path;
      ws_host.release_root = update_cfg.release_root;
      ws_host.auto_update_mode = update_cfg.auto_update_mode;
      ws_host.update_channel = update_cfg.update_channel;
      ws_host.trusted_release_keys_path = update_cfg.trusted_release_keys_path;
      ws_host.current_exe_sha256 = current_exe_sha256;
      ws_host.mesh_listen_addr = [this]() {
        return mesh_server ? mesh_server->listen_address() : std::string{};
      };
      ws_host.on_token_revoked = [this](const std::string &token_id) {
        drop_ipc_clients_for_token(token_id);
      };
      ws_host.tcp_listen_addr = ws_v2_listen_addr;
      ws_host.tcp_tls = ws_v2_tls;
      ws_host.tls = std::move(ws_tls);
      ws_host.idle_ping_ms = ws_idle_ping_ms;
      ws_v2 = std::make_unique<WsV2Server>(loop.fd, ws_unix_path,
                                           std::move(ws_host));
    }
    dead_since_ms = load_dead_timestamps(state_dir);
    session_timestamps = load_terminal_timestamps(state_dir);
    recover_holders();
    for (auto &[sid, t] : terminals) {
      agents->directory.status(resolved_status(*t), false);
      if (!t->summary.alive)
        agents->directory.event(TerminalStatusUpdate{sid, false, false, false,
                                                     t->summary.exit_status});
    }
    if (reconcile_dead_timestamps(dead_since_ms, reap_candidates(),
                                  wall_now_ms()))
      save_dead_timestamps(state_dir, dead_since_ms);
    init_reboot_recovery();
    {
      std::set<SessionId> keep_ts;
      for (const auto &[sid, _] : terminals)
        keep_ts.insert(sid);
      for (const auto &[sid, _] : late_holders)
        keep_ts.insert(sid);
      for (const auto &r : pending_recoveries)
        keep_ts.insert(r.session_id);
      if (reconcile_terminal_timestamps(session_timestamps, keep_ts))
        timestamps_dirty = true;
      flush_terminal_timestamps(true);
    }
    for (auto &s : store.list())
      if (!s.path.empty()) {
        try {
          auto cur = Store::disk_state(s.path);
          auto cur_fp = cur.fingerprint();
          const auto &b = store.get(s.buffer_id);
          auto base = store.disk_baseline(s.buffer_id);
          bool diverged = base ? (*base != cur_fp) : (b.text != cur.text);
          if (diverged) {
            if (!b.dirty) {
              if (b.text != cur.text)
                store.reload_disk({b.buffer_id, cur.text});
              if (!cur.exists || b.text == cur.text)
                store.set_disk_baseline(b.buffer_id, cur_fp);
            } else {
              if (b.text != cur.text) {
                store.note_disk_state(b.buffer_id, cur_fp);
                auto hunks = line_diff(b.text, cur.text);
                if (!hunks.empty())
                  store.propose({b.buffer_id, b.buffer_rev, "disk-change",
                                 std::move(hunks)});
              } else if (cur.exists) {
                store.set_disk_baseline(b.buffer_id, cur_fp);
              }
            }
          }
          watcher.track(s.path, cur.text);
          lsp->sync(s.buffer_id);
        } catch (const std::exception &e) {
          SIDE2_LOG_WARN("server", "startup buffer reconciliation: " << e.what());
        }
      }
  }
  ~Server() {
    flush_terminal_timestamps(true);
    if (!lookups.empty())
      lookups.front().cancel.request_stop();
    file_stop.request_stop();
    if (bound)
      unlink(path.c_str());
  }
  std::stop_source queue_lookup(TranscriptFind req, uint64_t ipc_cookie,
                                HeldTerminal::RpcReply reply) {
    if (lookups.size() >= 8)
      throw Problem(ErrorCode::Limit, "transcript lookup queue full");
    std::stop_source cancel;
    LookupPlan p{};
    p.deadline = {LookupClock::now() + std::chrono::seconds(2),
                  cancel.get_token()};
    if (auto it = terminals.find(req.session_id); it != terminals.end()) {
      auto &t = *it->second;
      auto ag = resolved_status(t);
      auto &probe = probes[req.session_id];
      p.known = true;
      p.alive = t.summary.alive;
      p.created = probe.created_ms;
      p.harness = ag.harness;
      p.external_id = ag.external_session_id;
      p.observed_cwd =
          probe.process.cwd.empty() ? probe.launch_cwd : probe.process.cwd;
      p.cwd = p.observed_cwd;
      if (req.harness.empty())
        req.harness = ag.harness;
      if (req.external_session_id.empty() && req.harness == ag.harness)
        req.external_session_id = ag.external_session_id;
      if (req.cwd.empty() && req.external_session_id.empty()) {
        // Preserve holder ordering for the rare missing-cwd fallback.
        // This nested RPC shares the holder's 40 ms deadline.
        if (ipc_cookie && p.cwd.empty() && p.alive) {
          try {
            p.cwd = with_holder_rpc(t, [&] { return t.blocks(1); }).cwd;
            drain_holder_pushes(t);
          } catch (const Problem &) {
          }
        }
        req.cwd = p.cwd;
      }
      p.bind = ipc_cookie && p.alive && ag.external_session_id.empty() &&
               (ag.harness.empty() || ag.harness == req.harness);
      if (p.alive && req.harness == "codex" &&
          req.external_session_id.empty()) {
        if (probe.process.harness != "codex" || !probe.process.start_time_ms) {
          probe.next_probe_ms = 0;
          ag = resolved_status(t);
          p.harness = ag.harness;
          p.external_id = ag.external_session_id;
          if (req.external_session_id.empty() && req.harness == ag.harness)
            req.external_session_id = ag.external_session_id;
          p.observed_cwd =
              probe.process.cwd.empty() ? probe.launch_cwd : probe.process.cwd;
          if (!p.observed_cwd.empty()) {
            p.cwd = p.observed_cwd;
            req.cwd = p.cwd;
          }
        }
        if (req.external_session_id.empty() &&
            probe.process.harness == "codex" && probe.process.start_time_ms) {
          p.process_start_ms = probe.process.start_time_ms;
          p.owned_ids = owned_external_ids(req.session_id);
          p.competing_starts = competing_codex_starts(req.session_id, p.cwd);
        }
      }
    }
    p.req = std::move(req);
    lookups.push_back({ipc_cookie, std::move(p), cancel, std::move(reply)});
    return cancel;
  }

  static LookupMatch lookup_transcript(LookupPlan p) {
    const bool guess = p.req.external_session_id.empty();
    const auto earliest = p.created > 5000 ? p.created - 5000 : 0;
    const bool same =
        !p.cwd.empty() && workspace_path(p.cwd) == workspace_path(p.req.cwd);
    bool bind = p.bind && (!guess || same);
    if (guess && p.req.harness == "codex" && p.process_start_ms && !p.cwd.empty()) {
      auto by_start = find_codex_rollout_by_start_time(
          p.cwd, p.process_start_ms, p.owned_ids, p.competing_starts, p.deadline);
      if (!by_start.path.empty())
        return {std::move(by_start), true, true};
    }
    auto found =
        find_transcript(p.req, bind && guess ? earliest : 0, p.deadline);
    if (found.path.empty() && guess && !p.cwd.empty() && !same) {
      // A stale caller-supplied cwd may differ from the live process cwd.
      p.req.cwd = p.cwd;
      bind = p.bind;
      found = find_transcript(p.req, bind ? earliest : 0, p.deadline);
    }
    if (p.deadline.expired())
      throw Problem(ErrorCode::Io, "transcript lookup timed out");
    return {std::move(found), bind, false};
  }

  TranscriptPath finish_lookup(const LookupPlan &p, LookupMatch match) {
    const auto sid = p.req.session_id;
    auto it = terminals.find(sid);
    if (it == terminals.end())
      return p.known ? TranscriptPath{} : std::move(match.path);
    if (!p.known)
      return {};
    auto &t = *it->second;
    auto &probe = probes[sid];
    const auto &cwd =
        probe.process.cwd.empty() ? probe.launch_cwd : probe.process.cwd;
    auto ag = resolved_status(t);
    if (p.created != probe.created_ms || p.alive != t.summary.alive ||
        p.harness != ag.harness || p.external_id != ag.external_session_id ||
        (p.req.external_session_id.empty() && p.observed_cwd != cwd))
      return {}; // Identity changed while the background read was running.
    const bool guessed = p.req.external_session_id.empty();
    if (!match.path.external_session_id.empty() && (match.bind || guessed)) {
      const std::string conflict_cwd =
          (guessed && !match.start_time_matched) ? p.cwd : "";
      if (transcript_conflicts(sid, match.path, conflict_cwd))
        return {};
      if (match.bind || (match.start_time_matched && p.alive &&
                         ag.external_session_id.empty())) {
        probe.discovered = match.path;
        publish_agent(t);
      }
    }
    return std::move(match.path);
  }

  void poll_lookups() {
    using namespace std::chrono_literals;
    if (lookup_result.valid()) {
      if (lookup_result.wait_for(0ms) != std::future_status::ready)
        return;
      auto job = std::move(lookups.front());
      lookups.pop_front();
      Message result;
      try {
        auto match = lookup_result.get();
        if (!job.cancel.stop_requested())
          result = finish_lookup(job.plan, std::move(match));
      } catch (const Problem &e) {
        result = ErrorResponse{e.code, e.what()};
      } catch (const std::exception &) {
        result = ErrorResponse{ErrorCode::Io, "transcript lookup failed"};
      }
      if (!job.cancel.stop_requested())
        job.reply(std::move(result));
    }
    while (!lookups.empty() && lookups.front().cancel.stop_requested())
      lookups.pop_front();
    if (lookups.empty())
      return;
    try {
      lookup_result = std::async(std::launch::async, lookup_transcript,
                                 lookups.front().plan);
    } catch (const std::system_error &) {
      auto reply = std::move(lookups.front().reply);
      lookups.pop_front();
      reply(ErrorResponse{ErrorCode::Io, "transcript worker unavailable"});
    }
  }

  void queue_file_task(uint64_t cookie, McpHostOps::FileTask work,
                       HeldTerminal::RpcReply reply) {
    if (file_queries.size() >= 4)
      throw Problem(ErrorCode::Limit, "file worker queue full");
    file_queries.push_back({cookie, std::move(work), std::move(reply)});
  }
  void poll_file_queries() {
    using namespace std::chrono_literals;
    if (file_result.valid()) {
      if (file_result.wait_for(0ms) != std::future_status::ready)
        return;
      auto reply = std::move(file_queries.front().reply);
      file_queries.pop_front();
      Message result;
      try {
        result = file_result.get();
      } catch (const Problem &e) {
        result = ErrorResponse{e.code, e.what()};
      } catch (const std::exception &) {
        result = ErrorResponse{ErrorCode::Io, "file operation failed"};
      }
      if (reply)
        reply(std::move(result));
    }
    if (file_queries.empty())
      return;
    file_stop = std::stop_source{};
    try {
      file_result =
          std::async(std::launch::async, std::move(file_queries.front().work),
                     file_stop.get_token());
    } catch (const std::system_error &) {
      auto reply = std::move(file_queries.front().reply);
      file_queries.pop_front();
      reply(ErrorResponse{ErrorCode::Io, "file worker unavailable"});
    }
  }
  void cancel_file_queries(uint64_t cookie) {
    for (auto it = file_queries.begin(); it != file_queries.end();) {
      if (it->cookie != cookie)
        ++it;
      else if (it == file_queries.begin() && file_result.valid()) {
        file_stop.request_stop();
        it->reply = {};
        ++it;
      } else
        it = file_queries.erase(it);
    }
  }

  std::map<int, uint64_t> paused_listeners;
  std::map<std::string_view, uint64_t> source_failures;

  // Guard only the event boundary. Storage and request handlers propagate
  // failures to their caller. Never translate an unsuccessful write to Ack.
  template <class F> bool isolate(std::string_view source, F &&work) {
    try {
      work();
      return true;
    } catch (const std::bad_alloc &) {
      throw;
    } catch (const AcceptPressure &e) {
      watch(e.listener, 0);
      paused_listeners[e.listener] = now_ms() + 250;
    } catch (const std::exception &) {
      // The exception may contain a client payload or a private path.
    }
    auto failures = ++source_failures[source];
    if ((failures & (failures - 1)) == 0)
      SIDE2_LOG_WARN("event", source << " failed (count=" << failures << ")");
    return false;
  }
  void dispatch_event(int fd, uint32_t flags) {
    if (fd == listener.fd)
      isolate("ipc accept", [&] { accept_client(); });
    else if (fd == activity.fd())
      isolate("activity", [&] { activity.serve(activity_snapshot()); });
    else if (fd == watcher.fd.fd)
      isolate("watcher", [&] { reconcile(); });
    else if (fd == transcript_watcher.fd())
      isolate("transcript", [&] { flush_transcript_updates(); });
    else if (fd == signals.fd)
      isolate("signal", [&] { handle_signal(); });
    else if (fleet && fleet->owns_fd(fd)) {
      isolate("fleet", [&] {
        fleet->handle_fd(fd, flags);
        flush_fleet_updates();
      });
    } else if (ws_v2 && ws_v2->owns_fd(fd))
      isolate("websocket", [&] { ws_v2->handle_fd(fd, flags); });
    else if (mesh_server && mesh_server->owns_fd(fd))
      isolate("mesh", [&] { mesh_server->handle_fd(fd, flags); });
    else if (auto it = masters.find(fd); it != masters.end()) {
      auto sid = it->second;
      if (!isolate("terminal", [&] { handle_pty(fd, flags); })) {
        auto current = terminals.find(sid);
        if (current != terminals.end() && current->second->is_held()) {
          masters.erase(fd);
          try_reconnect_holder(*current->second);
        }
      }
    } else if (auto it = clients.find(fd); it != clients.end()) {
      auto &c = it->second;
      if (!isolate("ipc client", [&] {
            if (!c.drop && !c.closing && (flags & (EPOLLIN | EPOLLRDHUP)))
              read_client(c);
            if (!c.drop && (flags & EPOLLOUT))
              write_client(c);
          }) || (flags & (EPOLLHUP | EPOLLERR)))
        c.drop = true;
    } else {
      isolate("lsp", [&] { lsp->event(fd, flags); });
    }
  }
  void run() {
    std::array<epoll_event, 64> events;
    while (running) {
      isolate("queued input", [&] { drain_submit_queues(); });
      bool any_pending = false;
      int pending_wait_ms = 50;
      int expiry_wait_ms = -1;
      uint64_t loop_now = now_ms();
      if (fleet)
        isolate("fleet tick", [&] {
          fleet->tick(loop_now);
          flush_fleet_updates();
        });
      if (ws_v2)
        isolate("websocket tick", [&] { ws_v2->tick(loop_now); });
      if (mesh_server)
        isolate("mesh tick", [&] { mesh_server->tick(loop_now); });
      if (recovery_cfg.mode == RebootRecoveryMode::Eager &&
          !pending_recoveries.empty() &&
          auto_recovered_count < recovery_cfg.max_auto) {
        if (next_recovery_ms == 0 || loop_now >= next_recovery_ms) {
          auto rec = std::move(pending_recoveries.front());
          pending_recoveries.pop_front();
          ++auto_recovered_count;
          (void)spawn_recovered_terminal(rec);
          if (!pending_recoveries.empty() &&
              auto_recovered_count < recovery_cfg.max_auto) {
            next_recovery_ms = now_ms() + recovery_cfg.stagger_ms;
          } else {
            next_recovery_ms = 0;
          }
        }
      }
      if (transcript_watcher.has_pending_work())
        isolate("transcript tick", [&] {
          flush_transcript_updates(/*pending_only=*/true);
        });
      for (auto &[fd, c] : clients) {
        if (c.caller.expires_at_ms && !c.drop) {
          uint64_t now = wall_now_ms();
          if (now >= c.caller.expires_at_ms) {
            c.drop = true;
            shutdown(fd, SHUT_RDWR);
            continue;
          }
          int wait = int(std::min<uint64_t>(c.caller.expires_at_ms - now, 60000));
          if (expiry_wait_ms < 0 || wait < expiry_wait_ms)
            expiry_wait_ms = wait;
        }
        if (!c.pending_frames.empty() && !c.drop && !c.closing) {
          if (!isolate("frame output", [&] { flush_client_frames(c); })) {
            c.drop = true;
            continue;
          }
          if (!c.pending_frames.empty()) {
            any_pending = true;
            if (c.queued < c.max_queued_bytes) {
              uint64_t elapsed =
                  loop_now >= c.last_frame_ms ? loop_now - c.last_frame_ms : 0;
              uint64_t rem = elapsed < c.min_frame_interval_ms
                                 ? c.min_frame_interval_ms - elapsed
                                 : 1;
              int delay = int(std::clamp<uint64_t>(rem, 1, 50));
              pending_wait_ms = std::min(pending_wait_ms, delay);
            }
          }
        }
      }
      int timeout = lsp->timeout();
      for (auto it = paused_listeners.begin(); it != paused_listeners.end();) {
        if (it->second <= loop_now) {
          watch(it->first, EPOLLIN);
          it = paused_listeners.erase(it);
        } else {
          int wait = int(it->second - loop_now);
          timeout = timeout < 0 ? wait : std::min(timeout, wait);
          ++it;
        }
      }
      if (expiry_wait_ms >= 0 && (timeout < 0 || expiry_wait_ms < timeout))
        timeout = expiry_wait_ms;
      if (!terminals.empty()) {
        auto now = now_ms();
        uint64_t rpc_soonest = UINT64_MAX;
        for (auto &[sid, t] : terminals) {
          if (t->is_held() && t->has_pending_rpcs()) {
            isolate("holder expiry", [&] { t->expire_rpcs(now); });
            rpc_soonest = std::min(rpc_soonest, t->next_rpc_deadline_ms());
          } else if (!t->is_held()) {
            uint64_t hdl = t->next_local_hold_deadline_ms();
            if (hdl > 0) {
              if (now >= hdl) {
                isolate("pty flush", [&] {
                  auto hres = t->flush_local_hold_if_expired(now);
                  apply_pump_result(*t, hres);
                });
              } else {
                rpc_soonest = std::min(rpc_soonest, hdl);
              }
            }
          }
        }
        if (now >= identity_tick_ms) {
          identity_tick_ms = now + 1000;
          for (auto &[sid, t] : terminals) {
            if (!t->summary.alive)
              continue;
            if (t->is_held() && t->fd.fd < 0)
              try_reconnect_holder(*t);
            if (t->summary.alive) {
              isolate("identity", [&] {
                publish_agent(*t, true);
                identity_tick_ms =
                    std::min(identity_tick_ms, probes[sid].next_probe_ms);
              });
            }
          }
          isolate("reaper", [&] { reap_dead_terminals(); });
          isolate("timestamps flush", [&] { flush_terminal_timestamps(); });
        }
        int wait = identity_tick_ms <= now ? 1 : int(identity_tick_ms - now);
        timeout = timeout < 0 ? wait : std::min(timeout, wait);
        if (rpc_soonest != UINT64_MAX) {
          int wait_ms = rpc_soonest <= now
                            ? 1
                            : int(std::min<uint64_t>(rpc_soonest - now, 1000));
          timeout = timeout < 0 ? wait_ms : std::min(timeout, wait_ms);
        }
      }
      if (!launching.empty()) {
        isolate("holder creation", [&] { poll_creations(); });
        if (!launching.empty())
          timeout = timeout < 0 ? 5 : std::min(timeout, 5);
      }
      if (!lookups.empty()) {
        isolate("transcript lookup", [&] { poll_lookups(); });
        timeout = timeout < 0 ? 5 : std::min(timeout, 5);
      }
      if (!file_queries.empty()) {
        isolate("file search", [&] { poll_file_queries(); });
        timeout = timeout < 0 ? 5 : std::min(timeout, 5);
      }
      if (!reconnecting.empty() || !reconnect_queue.empty()) {
        isolate("holder reconnect", [&] { poll_reconnects(); });
        if (!reconnecting.empty())
          timeout = timeout < 0 ? 5 : std::min(timeout, 5);
      }
      if (!late_holders.empty()) {
        int wait = 250;
        isolate("holder adoption", [&] { wait = poll_late_holders(now_ms()); });
        if (wait >= 0)
          timeout = timeout < 0 ? wait : std::min(timeout, wait);
      }
      if (activity.timeout(loop_now) == 0)
        isolate("activity tick", [&] { activity.publish(activity_snapshot(), loop_now); });
      if (int wait = activity.timeout(loop_now); wait >= 0)
        timeout = timeout < 0 ? wait : std::min(timeout, wait);
      if (any_pending)
        timeout =
            timeout < 0 ? pending_wait_ms : std::min(timeout, pending_wait_ms);
      if (fleet) {
        int ft = fleet->next_timeout_ms(now_ms());
        if (ft >= 0)
          timeout = timeout < 0 ? ft : std::min(timeout, ft);
      }
      if (ws_v2) {
        int wt = ws_v2->next_timeout_ms(now_ms());
        if (wt >= 0)
          timeout = timeout < 0 ? wt : std::min(timeout, wt);
      }
      if (mesh_server) {
        int mt = mesh_server->next_timeout_ms(now_ms());
        if (mt >= 0)
          timeout = timeout < 0 ? mt : std::min(timeout, mt);
      }
      if (transcript_watcher.has_pending_work())
        timeout = 0;
      if (recovery_cfg.mode == RebootRecoveryMode::Eager &&
          !pending_recoveries.empty() &&
          auto_recovered_count < recovery_cfg.max_auto &&
          next_recovery_ms > 0) {
        uint64_t rnow = now_ms();
        int rwait = next_recovery_ms <= rnow
                        ? 0
                        : int(std::min<uint64_t>(next_recovery_ms - rnow, 1000));
        timeout = timeout < 0 ? rwait : std::min(timeout, rwait);
      }
      if (!submit_queues.empty()) {
        uint64_t now = now_ms();
        uint64_t soonest = UINT64_MAX;
        for (const auto &[_, q] : submit_queues)
          if (!q.empty() && q.front().body_sent)
            soonest = std::min(soonest, q.front().due_ms);
        if (soonest != UINT64_MAX) {
          int wait_ms = soonest <= now
                            ? 1
                            : int(std::min<uint64_t>(soonest - now, 1000));
          timeout = timeout < 0 ? wait_ms : std::min(timeout, wait_ms);
        }
      }
      int n = epoll_wait(loop.fd, events.data(), events.size(), timeout);
      if (n < 0 && errno == EINTR)
        continue;
      sys_check(n >= 0, "epoll_wait");
      for (int i = 0; i < n && running; i++)
        dispatch_event(events[i].data.fd, events[i].events);
      isolate("lsp tick", [&] { lsp->tick(); });
      for (auto &[fd, c] : clients) {
        if (c.drop) {
          for (auto &job : lookups)
            if (job.ipc_cookie == c.cookie)
              job.cancel.request_stop();
          cancel_file_queries(c.cookie);
          isolate("mcp cleanup", [&] { mcp->disconnected(c.cookie); });
          if (c.fleet_bound && fleet)
            isolate("fleet cleanup", [&] { fleet->unbind_client(c.cookie); });
          isolate("transcript cleanup", [&] {
            transcript_watcher.remove_client(c.cookie);
          });
        }
      }
      std::erase_if(clients, [this](const auto &entry) {
        if (!entry.second.drop)
          return false;
        // A forked peer can retain the socket until exec, keeping its epoll
        // registration alive after close. Remove it before the descriptor
        // number can be reused by another IPC or WebSocket connection.
        epoll_ctl(loop.fd, EPOLL_CTL_DEL, entry.first, nullptr);
        return true;
      });
    }
  }
};
} // namespace
} // namespace side2
#ifdef SIDE2_UNIFIED_BINARY
int side2_daemon_main(int argc, char **argv) {
#else
int main(int argc, char **argv) {
#endif
  try {
    auto path = side2::default_socket(), state = side2::default_state();
    std::string ws_unix;
    bool ws_unix_explicit = false;
    bool disable_ws_unix = false;
    std::string ws_v2_listen;
    bool ws_v2_tls = false;
    side2::WsV2TlsOptions ws_tls;
    uint64_t ws_idle_ping_ms = 120000;
    std::string mesh_listen;
    std::map<std::string, std::string> commands{
        {"cpp", "clangd -j=2 --log=error"}, {"lua", "lua-language-server"}};
    bool allow = false;
    bool holders = !(getenv("SIDE2_NO_HOLDERS") &&
                     std::string_view(getenv("SIDE2_NO_HOLDERS")) == "1");
    side2::ReapConfig reap;
    if (auto env = getenv("SIDE2_DEAD_ORPHAN_TTL"))
      reap.dead_orphan_ttl_s =
          side2::parse_ttl_seconds(env, "SIDE2_DEAD_ORPHAN_TTL");
    if (auto env = getenv("SIDE2_DEAD_KEPT_TTL"))
      reap.dead_kept_ttl_s =
          side2::parse_ttl_seconds(env, "SIDE2_DEAD_KEPT_TTL");
    if (auto env = getenv("SIDE2_AUTO_CLOSE_EXITED"))
      reap.auto_close_exited =
          side2::parse_auto_close_mode(env, "SIDE2_AUTO_CLOSE_EXITED");
    if (auto env = getenv("SIDE2_AUTO_CLOSE_GRACE_S"))
      reap.auto_close_grace_s =
          side2::parse_ttl_seconds(env, "SIDE2_AUTO_CLOSE_GRACE_S");
    side2::RebootRecoveryConfig recovery;
    if (auto env = getenv("SIDE2_REBOOT_RECOVERY"); env && *env)
      recovery.mode =
          side2::parse_reboot_recovery_mode(env, "SIDE2_REBOOT_RECOVERY");
    if (auto env = getenv("SIDE2_REBOOT_RECOVERY_STAGGER_MS"); env && *env)
      recovery.stagger_ms = side2::parse_reboot_recovery_uint(
          env, "SIDE2_REBOOT_RECOVERY_STAGGER_MS");
    if (auto env = getenv("SIDE2_REBOOT_RECOVERY_MAX"); env && *env)
      recovery.max_auto = static_cast<size_t>(
          side2::parse_reboot_recovery_uint(env, "SIDE2_REBOOT_RECOVERY_MAX"));
    side2::UpdatePolicyConfig update_policy;
    update_policy.config_dir = side2::default_config_dir();
    update_policy.release_root = side2::default_release_root_dir();
    update_policy.trusted_release_keys_path =
        side2::default_trusted_release_keys_path();
    if (auto env = getenv("SIDE2_AUTO_UPDATE"); env && *env)
      update_policy.auto_update_mode =
          side2::parse_auto_update_mode(env, "SIDE2_AUTO_UPDATE");
    if (auto env = getenv("SIDE2_UPDATE_CHANNEL"); env && *env)
      update_policy.update_channel =
          side2::parse_update_channel(env, "SIDE2_UPDATE_CHANNEL");
    auto log_level = side2::log::current_level();
    auto log_format = side2::log::current_format();
    auto configure = [&](std::string value) {
      auto eq = value.find('=');
      if (eq == value.npos)
        throw std::runtime_error("expected language=command");
      commands[value.substr(0, eq)] = value.substr(eq + 1);
    };
    if (auto env = getenv("SIDE2_LSP_MAP")) {
      std::istringstream in(env);
      for (std::string entry; std::getline(in, entry, ';');)
        configure(entry);
    }
    for (int i = 1; i < argc; i++) {
      std::string opt = argv[i];
      if (opt == "--allow-mcp-terminal-read") {
        allow = true;
        continue;
      }
      if (opt == "--no-holders") {
        holders = false;
        continue;
      }
      if (opt == "--holders") {
        holders = true;
        continue;
      }
      if (opt == "--no-ws-unix") {
        disable_ws_unix = true;
        continue;
      }
      if (opt == "--allow-cleartext-ws") {
        ws_tls.allow_cleartext = true;
        continue;
      }
      if (opt == "--ws-v2-tls") {
        ws_v2_tls = true;
        continue;
      }
      if (opt == "--no-auto-update") {
        update_policy.auto_update_mode = "off";
        continue;
      }
      if (opt.starts_with("--auto-update=")) {
        update_policy.auto_update_mode = side2::parse_auto_update_mode(
            std::string_view(opt).substr(14), "--auto-update");
        continue;
      }
      if (opt.starts_with("--update-channel=")) {
        update_policy.update_channel = side2::parse_update_channel(
            std::string_view(opt).substr(17), "--update-channel");
        continue;
      }
      auto option = [&](std::string_view key, std::string &value) {
        if (opt == key && i + 1 < argc)
          value = argv[++i];
        else if (opt.starts_with(key) && opt.size() > key.size() &&
                 opt[key.size()] == '=')
          value = opt.substr(key.size() + 1);
        else
          return false;
        if (value.empty() || value.starts_with("--"))
          throw std::runtime_error("missing value for " + std::string(key));
        return true;
      };
      if (option("--ws-v2-tls-listen", ws_tls.listen_addr) ||
          option("--ws-v2-tls-cert", ws_tls.cert_path) ||
          option("--ws-v2-tls-key", ws_tls.key_path))
        continue;
      std::string idle;
      if (option("--ws-v2-idle-ping-ms", idle)) {
        ws_idle_ping_ms = side2::parse_reboot_recovery_uint(idle, "--ws-v2-idle-ping-ms");
        if (ws_idle_ping_ms < 100 || ws_idle_ping_ms > 86400000)
          throw std::runtime_error("--ws-v2-idle-ping-ms expected 100 to 86400000");
        continue;
      }
      if (opt.starts_with("--ws-v2-listen=")) {
        ws_v2_listen = opt.substr(15);
        continue;
      }
      if (opt.starts_with("--mesh-listen=")) {
        mesh_listen = opt.substr(14);
        continue;
      }
      if (opt.starts_with("--ws-unix=")) {
        ws_unix = opt.substr(10);
        ws_unix_explicit = true;
        disable_ws_unix = false;
        continue;
      }
      if (opt.starts_with("--log-level=")) {
        log_level = side2::log::parse_level(std::string_view(opt).substr(12));
        continue;
      }
      if (opt.starts_with("--log-format=")) {
        log_format = side2::log::parse_format(std::string_view(opt).substr(13));
        continue;
      }
      if (opt.starts_with("--auto-close-exited=")) {
        reap.auto_close_exited = side2::parse_auto_close_mode(
            std::string_view(opt).substr(20), "--auto-close-exited");
        continue;
      }
      if (opt.starts_with("--auto-close-grace-s=")) {
        reap.auto_close_grace_s = side2::parse_ttl_seconds(
            std::string_view(opt).substr(21), "--auto-close-grace-s");
        continue;
      }
      if (opt.starts_with("--dead-orphan-ttl=")) {
        reap.dead_orphan_ttl_s = side2::parse_ttl_seconds(
            std::string_view(opt).substr(18), "--dead-orphan-ttl");
        continue;
      }
      if (opt.starts_with("--dead-kept-ttl=")) {
        reap.dead_kept_ttl_s = side2::parse_ttl_seconds(
            std::string_view(opt).substr(16), "--dead-kept-ttl");
        continue;
      }
      if (opt.starts_with("--reboot-recovery=")) {
        recovery.mode = side2::parse_reboot_recovery_mode(
            std::string_view(opt).substr(18), "--reboot-recovery");
        continue;
      }
      if (opt.starts_with("--reboot-recovery-stagger-ms=")) {
        recovery.stagger_ms = side2::parse_reboot_recovery_uint(
            std::string_view(opt).substr(29), "--reboot-recovery-stagger-ms");
        continue;
      }
      if (opt.starts_with("--reboot-recovery-max=")) {
        recovery.max_auto = static_cast<size_t>(
            side2::parse_reboot_recovery_uint(
                std::string_view(opt).substr(22), "--reboot-recovery-max"));
        continue;
      }
      if (i + 1 >= argc)
        throw std::runtime_error("expected value for " + opt);
      if (opt == "--socket")
        path = argv[++i];
      else if (opt == "--ws-unix") {
        ws_unix = argv[++i];
        ws_unix_explicit = true;
        disable_ws_unix = false;
      } else if (opt == "--ws-v2-listen") {
        ws_v2_listen = argv[++i];
      } else if (opt == "--mesh-listen") {
        mesh_listen = argv[++i];
      } else if (opt == "--log-level")
        log_level = side2::log::parse_level(argv[++i]);
      else if (opt == "--log-format")
        log_format = side2::log::parse_format(argv[++i]);
      else if (opt == "--lsp-cmd")
        configure(argv[++i]);
      else if (opt == "--state-dir")
        state = argv[++i];
      else if (opt == "--dead-orphan-ttl")
        reap.dead_orphan_ttl_s =
            side2::parse_ttl_seconds(argv[++i], "--dead-orphan-ttl");
      else if (opt == "--dead-kept-ttl")
        reap.dead_kept_ttl_s =
            side2::parse_ttl_seconds(argv[++i], "--dead-kept-ttl");
      else if (opt == "--auto-close-exited")
        reap.auto_close_exited =
            side2::parse_auto_close_mode(argv[++i], "--auto-close-exited");
      else if (opt == "--auto-update")
        update_policy.auto_update_mode =
            side2::parse_auto_update_mode(argv[++i], "--auto-update");
      else if (opt == "--update-channel")
        update_policy.update_channel =
            side2::parse_update_channel(argv[++i], "--update-channel");
      else if (opt == "--auto-close-grace-s")
        reap.auto_close_grace_s =
            side2::parse_ttl_seconds(argv[++i], "--auto-close-grace-s");
      else if (opt == "--reboot-recovery")
        recovery.mode = side2::parse_reboot_recovery_mode(
            argv[++i], "--reboot-recovery");
      else if (opt == "--reboot-recovery-stagger-ms")
        recovery.stagger_ms = side2::parse_reboot_recovery_uint(
            argv[++i], "--reboot-recovery-stagger-ms");
      else if (opt == "--reboot-recovery-max")
        recovery.max_auto = static_cast<size_t>(
            side2::parse_reboot_recovery_uint(argv[++i],
                                              "--reboot-recovery-max"));
      else
        throw std::runtime_error("unknown option " + opt);
    }
    side2::log::configure(log_level, log_format);
    sigset_t boot_mask;
    sigemptyset(&boot_mask);
    for (int sig : {SIGTERM, SIGINT, SIGCHLD, SIGPIPE})
      sigaddset(&boot_mask, sig);
    side2::sys_check(sigprocmask(SIG_BLOCK, &boot_mask, nullptr) == 0,
                     "mask signals");
    auto abs_socket = std::filesystem::absolute(path);
    auto abs_state = std::filesystem::absolute(state);
    SIDE2_LOG_INFO("server", "side2d starting socket=" << abs_socket.string()
                                                       << " state_dir="
                                                       << abs_state.string());
    std::string resolved_ws_unix;
    if (!disable_ws_unix) {
      if (ws_unix_explicit && !ws_unix.empty())
        resolved_ws_unix = std::filesystem::absolute(ws_unix).string();
      else if (!ws_unix_explicit)
        resolved_ws_unix = (abs_socket.parent_path() / "ws.sock").string();
    }
    // An inherited environment must never open a port in a local-only daemon.
    // Service units can opt into the extra TLS port alongside an explicit
    // network listener. Older binaries ignore these variables on rollback.
    if (!ws_v2_listen.empty() || !ws_tls.listen_addr.empty()) {
      auto default_env = [](std::string &value, const char *name) {
        if (value.empty())
          if (auto env = getenv(name))
            value = env;
      };
      default_env(ws_tls.listen_addr, "SIDE2_WS_V2_TLS_LISTEN");
      default_env(ws_tls.cert_path, "SIDE2_WS_V2_TLS_CERT");
      default_env(ws_tls.key_path, "SIDE2_WS_V2_TLS_KEY");
      if (auto identity = side2::installed_websocket_identity(update_policy.config_dir)) {
        // Installing a service identity requires encryption on every port.
        ws_v2_tls = true;
        if (ws_tls.cert_path.empty() && ws_tls.key_path.empty()) {
          ws_tls.cert_path = identity->certificate;
          ws_tls.key_path = identity->private_key;
        }
      }
    }
    if ((!ws_tls.cert_path.empty() || !ws_tls.key_path.empty()) &&
        ws_tls.listen_addr.empty() && !(ws_v2_tls && !ws_v2_listen.empty()))
      throw std::runtime_error("WSS files require a TLS listener");
    side2::Server server(abs_socket.string(), abs_state.string(),
                         std::move(commands), allow, holders, reap,
                         std::move(resolved_ws_unix), std::move(ws_v2_listen),
                         ws_v2_tls, std::move(mesh_listen),
                         std::move(update_policy), recovery, std::move(ws_tls),
                         ws_idle_ping_ms);
    server.run();
    return 0;
  } catch (const std::exception &e) {
    SIDE2_LOG_ERROR("server", "side2d: " << e.what());
    return 1;
  }
}
