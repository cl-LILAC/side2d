#include "daemon/self_check.hpp"
#include "daemon/crypto.hpp"
#include "daemon/release.hpp"
#include "shared/io.hpp"
#include "shared/protocol.hpp"
#include <cerrno>
#include <cstring>
#include <fcntl.h>
#include <filesystem>
#include <nlohmann/json.hpp>
#include <optional>
#include <sstream>
#include <string>
#include <string_view>
#include <sys/stat.h>
#include <unistd.h>
#include <variant>

namespace side2 {
namespace {
namespace fs = std::filesystem;
using Json = nlohmann::json;

constexpr size_t kMaxWorkspaceBytes = 8 * 1024 * 1024;
constexpr size_t kMaxLayoutBytes = 2 * 1024 * 1024;
constexpr size_t kMaxDiskBaselinesBytes = 16 * 1024 * 1024;
constexpr size_t kMaxJournalScanBytes = 128 * 1024 * 1024;
constexpr size_t kMaxDeadTerminalsBytes = 4 * 1024 * 1024;
constexpr size_t kMaxTokensBytes = 4 * 1024 * 1024;
constexpr size_t kMaxPeersBytes = 2 * 1024 * 1024;
constexpr size_t kMaxTrustBytes = 2 * 1024 * 1024;
constexpr size_t kMaxSessionSeqBytes = 1024;

struct ReadOnlyOpen {
  bool present{false};
  bool ok{true};
  Fd fd;
  uint64_t size{0};
  std::string error;
};

// Opens a regular file strictly read-only without following symlinks and
// without ever creating, modifying, or locking anything.
ReadOnlyOpen open_readonly_regular(const fs::path &path, size_t max_bytes) {
  ReadOnlyOpen out;
  int raw_fd = ::open(path.c_str(), O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
  if (raw_fd < 0) {
    if (errno == ENOENT) {
      out.present = false;
      out.ok = true;
      return out;
    }
    out.present = true;
    out.ok = false;
    out.error = std::string("cannot open read-only: ") + std::strerror(errno);
    return out;
  }
  out.present = true;
  out.fd = Fd(raw_fd);

  struct stat st {};
  if (::fstat(out.fd.fd, &st) < 0) {
    out.ok = false;
    out.error = std::string("fstat failed: ") + std::strerror(errno);
    return out;
  }
  if (!S_ISREG(st.st_mode)) {
    out.ok = false;
    out.error = "expected regular file";
    return out;
  }
  if (st.st_size < 0 || static_cast<uint64_t>(st.st_size) > max_bytes) {
    out.ok = false;
    out.error = "file exceeds read-only check size limit";
    return out;
  }
  out.size = static_cast<uint64_t>(st.st_size);
  return out;
}

bool read_all_fd_bounded(int fd, size_t max_bytes, Bytes &out,
                         std::string &err) {
  out.clear();
  uint8_t buf[16384];
  for (;;) {
    ssize_t n = ::read(fd, buf, sizeof(buf));
    if (n < 0 && errno == EINTR)
      continue;
    if (n < 0) {
      err = std::string("read failed: ") + std::strerror(errno);
      return false;
    }
    if (n == 0)
      break;
    if (out.size() + static_cast<size_t>(n) > max_bytes) {
      err = "file grew past read-only size limit";
      return false;
    }
    out.insert(out.end(), buf, buf + n);
  }
  return true;
}

// Reads up to dst.size() bytes into dst. Returns bytes read (< dst.size() on
// EOF), or -1 on I/O error.
ssize_t read_exact_or_eof(int fd, uint8_t *dst, size_t len, std::string &err) {
  size_t got = 0;
  while (got < len) {
    ssize_t n = ::read(fd, dst + got, len - got);
    if (n < 0 && errno == EINTR)
      continue;
    if (n < 0) {
      err = std::string("read failed: ") + std::strerror(errno);
      return -1;
    }
    if (n == 0)
      break;
    got += static_cast<size_t>(n);
  }
  return static_cast<ssize_t>(got);
}

bool is_lower_hex_64(std::string_view s) {
  if (s.size() != 64)
    return false;
  for (char c : s) {
    if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f')))
      return false;
  }
  return true;
}

bool parse_strict_u64(std::string_view sv, uint64_t &out) {
  if (sv.empty() || sv.size() > 20)
    return false;
  uint64_t val = 0;
  for (char c : sv) {
    if (c < '0' || c > '9')
      return false;
    uint64_t d = static_cast<uint64_t>(c - '0');
    if (val > (UINT64_MAX - d) / 10)
      return false;
    val = val * 10 + d;
  }
  out = val;
  return true;
}

uint32_t read_le_u32(const Bytes &raw, size_t pos) {
  uint32_t v = 0;
  for (int i = 0; i < 4; ++i)
    v |= static_cast<uint32_t>(raw[pos + static_cast<size_t>(i)]) << (8 * i);
  return v;
}

bool validate_workspace_state(const WorkspaceState &ws, std::string &err) {
  if (ws.spaces.size() > 64) {
    err = "workspace exceeds 64 spaces";
    return false;
  }
  if (ws.tabs.size() > 512) {
    err = "workspace exceeds 512 tabs";
    return false;
  }
  for (const auto &s : ws.spaces) {
    if (s.space_id.value == 0 || s.name.empty() || s.name.size() > 256 ||
        !valid_utf8(s.name) || s.cwd.size() > 4096 || !valid_utf8(s.cwd) ||
        s.meta_json.size() > 65536 || !valid_utf8(s.meta_json)) {
      err = "invalid space metadata in workspace";
      return false;
    }
    if (s.labels.size() > 64) {
      err = "space exceeds 64 labels";
      return false;
    }
    for (const auto &l : s.labels) {
      if (l.key.empty() || l.key.size() > 128 || l.value.size() > 1024 ||
          !valid_utf8(l.key) || !valid_utf8(l.value)) {
        err = "invalid space label in workspace";
        return false;
      }
    }
  }
  for (const auto &t : ws.tabs) {
    if (t.tab_id.value == 0 || t.space_id.value == 0 || t.title.empty() ||
        t.title.size() > 256 || !valid_utf8(t.title) ||
        t.meta_json.size() > 65536 || !valid_utf8(t.meta_json)) {
      err = "invalid tab metadata in workspace";
      return false;
    }
    if (t.nodes.empty() || t.nodes.size() > 64) {
      err = "tab must contain 1..64 layout nodes";
      return false;
    }
    for (size_t i = 0; i < t.nodes.size(); ++i) {
      const auto &n = t.nodes[i];
      if (n.is_split) {
        if (n.first >= t.nodes.size() || n.second >= t.nodes.size() ||
            n.first == i || n.second == i || n.first == n.second ||
            n.ratio_milli < 50 || n.ratio_milli > 950) {
          err = "invalid split node in workspace";
          return false;
        }
      } else {
        if (!valid_utf8(n.pane_name) || !valid_utf8(n.keep.template_name) ||
            !valid_utf8(n.keep.cwd) || !valid_utf8(n.keep.harness) ||
            !valid_utf8(n.keep.external_session_id)) {
          err = "invalid leaf UTF-8 metadata in workspace";
          return false;
        }
      }
    }
  }
  return true;
}

void record_file_result(SelfCheckResult &res, SelfCheckFileStatus st) {
  if (!st.ok) {
    res.ok = false;
    res.errors.push_back(st.name + ": " + st.detail);
  }
  res.files.push_back(std::move(st));
}

void check_binary_workspace(const fs::path &dir, SelfCheckResult &res) {
  SelfCheckFileStatus st;
  st.name = "workspace";
  auto opened = open_readonly_regular(dir / st.name, kMaxWorkspaceBytes);
  st.present = opened.present;
  st.size_bytes = opened.size;
  if (!opened.present) {
    st.detail = "not present";
    record_file_result(res, std::move(st));
    return;
  }
  if (!opened.ok) {
    st.ok = false;
    st.detail = opened.error;
    record_file_result(res, std::move(st));
    return;
  }

  Bytes raw;
  std::string err;
  if (!read_all_fd_bounded(opened.fd.fd, kMaxWorkspaceBytes, raw, err)) {
    st.ok = false;
    st.detail = err;
    record_file_result(res, std::move(st));
    return;
  }
  if (raw.size() < 4) {
    st.ok = false;
    st.detail = "truncated workspace header";
    record_file_result(res, std::move(st));
    return;
  }
  try {
    uint32_t expected = payload_size(std::span<const uint8_t>(raw.data(), 4));
    if (raw.size() != static_cast<size_t>(expected) + 4) {
      st.ok = false;
      st.detail = "workspace frame length mismatch";
      record_file_result(res, std::move(st));
      return;
    }
    auto msg =
        decode(std::span<const uint8_t>(raw.data() + 4, expected)).message;
    auto *ws = std::get_if<WorkspaceState>(&msg);
    if (!ws) {
      st.ok = false;
      st.detail = "unexpected message variant in workspace file";
      record_file_result(res, std::move(st));
      return;
    }
    if (!validate_workspace_state(*ws, err)) {
      st.ok = false;
      st.detail = err;
      record_file_result(res, std::move(st));
      return;
    }
    st.records = ws->spaces.size() + ws->tabs.size();
    st.detail = "spaces=" + std::to_string(ws->spaces.size()) +
                " tabs=" + std::to_string(ws->tabs.size()) +
                " rev=" + std::to_string(ws->workspace_rev);
  } catch (const std::exception &e) {
    st.ok = false;
    st.detail = std::string("decode failed: ") + e.what();
  }
  record_file_result(res, std::move(st));
}

void check_json_workspace(const fs::path &dir, const char *filename,
                          SelfCheckResult &res) {
  SelfCheckFileStatus st;
  st.name = filename;
  auto opened = open_readonly_regular(dir / filename, kMaxWorkspaceBytes);
  st.present = opened.present;
  st.size_bytes = opened.size;
  if (!opened.present) {
    st.detail = "not present";
    record_file_result(res, std::move(st));
    return;
  }
  if (!opened.ok) {
    st.ok = false;
    st.detail = opened.error;
    record_file_result(res, std::move(st));
    return;
  }

  Bytes raw;
  std::string err;
  if (!read_all_fd_bounded(opened.fd.fd, kMaxWorkspaceBytes, raw, err)) {
    st.ok = false;
    st.detail = err;
    record_file_result(res, std::move(st));
    return;
  }
  std::string_view sv(reinterpret_cast<const char *>(raw.data()), raw.size());
  if (!validate_json_no_duplicate_keys(sv, &err)) {
    st.ok = false;
    st.detail = "JSON validation failed: " + err;
    record_file_result(res, std::move(st));
    return;
  }
  try {
    Json j = Json::parse(sv);
    if (!j.is_object()) {
      st.ok = false;
      st.detail = "root must be JSON object";
      record_file_result(res, std::move(st));
      return;
    }
    if (j.contains("version") &&
        (!j["version"].is_number_unsigned() || j["version"].get<uint64_t>() != 1)) {
      st.ok = false;
      st.detail = "unsupported workspace JSON version";
      record_file_result(res, std::move(st));
      return;
    }
    uint64_t spaces = 0;
    uint64_t tabs = 0;
    if (j.contains("spaces")) {
      if (!j["spaces"].is_array() || j["spaces"].size() > 64) {
        st.ok = false;
        st.detail = "invalid spaces array";
        record_file_result(res, std::move(st));
        return;
      }
      for (const auto &s : j["spaces"]) {
        if (!s.is_object() || !s.contains("space_id") ||
            !s["space_id"].is_number_unsigned() ||
            s["space_id"].get<uint64_t>() == 0 || !s.contains("name") ||
            !s["name"].is_string() || s["name"].get<std::string>().empty()) {
          st.ok = false;
          st.detail = "invalid space entry";
          record_file_result(res, std::move(st));
          return;
        }
      }
      spaces = j["spaces"].size();
    }
    if (j.contains("tabs")) {
      if (!j["tabs"].is_array() || j["tabs"].size() > 512) {
        st.ok = false;
        st.detail = "invalid tabs array";
        record_file_result(res, std::move(st));
        return;
      }
      for (const auto &t : j["tabs"]) {
        if (!t.is_object() || !t.contains("tab_id") ||
            !t["tab_id"].is_number_unsigned() ||
            t["tab_id"].get<uint64_t>() == 0 || !t.contains("space_id") ||
            !t["space_id"].is_number_unsigned() ||
            t["space_id"].get<uint64_t>() == 0 || !t.contains("title") ||
            !t["title"].is_string() || t["title"].get<std::string>().empty()) {
          st.ok = false;
          st.detail = "invalid tab entry";
          record_file_result(res, std::move(st));
          return;
        }
      }
      tabs = j["tabs"].size();
    }
    st.records = spaces + tabs;
    st.detail =
        "spaces=" + std::to_string(spaces) + " tabs=" + std::to_string(tabs);
  } catch (const std::exception &e) {
    st.ok = false;
    st.detail = std::string("parse failed: ") + e.what();
  }
  record_file_result(res, std::move(st));
}

void check_binary_layout(const fs::path &dir, SelfCheckResult &res) {
  SelfCheckFileStatus st;
  st.name = "layout";
  auto opened = open_readonly_regular(dir / st.name, kMaxLayoutBytes);
  st.present = opened.present;
  st.size_bytes = opened.size;
  if (!opened.present) {
    st.detail = "not present";
    record_file_result(res, std::move(st));
    return;
  }
  if (!opened.ok) {
    st.ok = false;
    st.detail = opened.error;
    record_file_result(res, std::move(st));
    return;
  }

  Bytes raw;
  std::string err;
  if (!read_all_fd_bounded(opened.fd.fd, kMaxLayoutBytes, raw, err)) {
    st.ok = false;
    st.detail = err;
    record_file_result(res, std::move(st));
    return;
  }
  if (raw.size() < 4) {
    st.ok = false;
    st.detail = "truncated layout header";
    record_file_result(res, std::move(st));
    return;
  }
  try {
    uint32_t expected = payload_size(std::span<const uint8_t>(raw.data(), 4));
    if (raw.size() != static_cast<size_t>(expected) + 4) {
      st.ok = false;
      st.detail = "layout frame length mismatch";
      record_file_result(res, std::move(st));
      return;
    }
    auto msg =
        decode(std::span<const uint8_t>(raw.data() + 4, expected)).message;
    auto *snap = std::get_if<LayoutSnapshot>(&msg);
    if (!snap) {
      st.ok = false;
      st.detail = "unexpected message variant in layout file";
      record_file_result(res, std::move(st));
      return;
    }
    if (snap->blob.size() > 1024 * 1024 || !valid_utf8(snap->blob)) {
      st.ok = false;
      st.detail = "invalid UTF-8 or oversized layout blob";
      record_file_result(res, std::move(st));
      return;
    }
    st.records = 1;
    st.detail = "layout_rev=" + std::to_string(snap->layout_rev);
  } catch (const std::exception &e) {
    st.ok = false;
    st.detail = std::string("decode failed: ") + e.what();
  }
  record_file_result(res, std::move(st));
}

bool is_valid_journal_record(const Message &msg) {
  return std::holds_alternative<BufferSnapshot>(msg) ||
         std::holds_alternative<BufferEdit>(msg) ||
         std::holds_alternative<BufferUndo>(msg) ||
         std::holds_alternative<BufferRedo>(msg) ||
         std::holds_alternative<HistoryCheckpoint>(msg) ||
         std::holds_alternative<HistoryDelta>(msg) ||
         std::holds_alternative<DiskReload>(msg) ||
         std::holds_alternative<BufferClose>(msg);
}

void check_buffers_journal(const fs::path &dir, SelfCheckResult &res) {
  SelfCheckFileStatus st;
  st.name = "buffers.journal";
  auto opened = open_readonly_regular(dir / st.name, kMaxJournalScanBytes);
  st.present = opened.present;
  st.size_bytes = opened.size;
  if (!opened.present) {
    st.detail = "not present";
    record_file_result(res, std::move(st));
    return;
  }
  if (!opened.ok) {
    st.ok = false;
    st.detail = opened.error;
    record_file_result(res, std::move(st));
    return;
  }

  uint64_t frames = 0;
  uint64_t scanned = 0;
  std::string err;

  for (;;) {
    uint8_t prefix[4]{};
    ssize_t got = read_exact_or_eof(opened.fd.fd, prefix, 4, err);
    if (got < 0) {
      st.ok = false;
      st.detail = err;
      break;
    }
    if (got == 0)
      break; // Clean EOF
    if (got < 4) {
      st.ok = false;
      st.detail = "truncated frame header at offset " + std::to_string(scanned);
      break;
    }

    uint32_t body_len = 0;
    try {
      body_len = payload_size(std::span<const uint8_t>(prefix, 4));
    } catch (const std::exception &e) {
      st.ok = false;
      st.detail = "invalid frame length at offset " + std::to_string(scanned) +
                  ": " + e.what();
      break;
    }

    if (scanned + 4 + body_len > kMaxJournalScanBytes) {
      st.ok = false;
      st.detail = "buffers.journal exceeds read-only scan limit";
      break;
    }

    Bytes body(body_len);
    ssize_t bgot = read_exact_or_eof(opened.fd.fd, body.data(), body_len, err);
    if (bgot < 0) {
      st.ok = false;
      st.detail = err;
      break;
    }
    if (static_cast<size_t>(bgot) != body_len) {
      st.ok = false;
      st.detail = "truncated frame body at offset " + std::to_string(scanned);
      break;
    }

    try {
      auto msg = decode(body).message;
      if (!is_valid_journal_record(msg)) {
        st.ok = false;
        st.detail =
            "unexpected journal message type at frame " + std::to_string(frames);
        break;
      }
    } catch (const std::exception &e) {
      st.ok = false;
      st.detail = "corrupt journal frame " + std::to_string(frames) + ": " +
                  e.what();
      break;
    }

    ++frames;
    scanned += 4 + body_len;
  }

  if (st.ok) {
    st.records = frames;
    st.detail = "frames=" + std::to_string(frames);
  }
  record_file_result(res, std::move(st));
}

void check_buffers_disk(const fs::path &dir, SelfCheckResult &res) {
  SelfCheckFileStatus st;
  st.name = "buffers.disk";
  auto opened = open_readonly_regular(dir / st.name, kMaxDiskBaselinesBytes);
  st.present = opened.present;
  st.size_bytes = opened.size;
  if (!opened.present) {
    st.detail = "not present";
    record_file_result(res, std::move(st));
    return;
  }
  if (!opened.ok) {
    st.ok = false;
    st.detail = opened.error;
    record_file_result(res, std::move(st));
    return;
  }

  Bytes raw;
  std::string err;
  if (!read_all_fd_bounded(opened.fd.fd, kMaxDiskBaselinesBytes, raw, err)) {
    st.ok = false;
    st.detail = err;
    record_file_result(res, std::move(st));
    return;
  }
  if (raw.size() < 12 || std::memcmp(raw.data(), "S2DF", 4) != 0) {
    st.ok = false;
    st.detail = "invalid S2DF header";
    record_file_result(res, std::move(st));
    return;
  }
  uint32_t version = read_le_u32(raw, 4);
  uint32_t count = read_le_u32(raw, 8);
  if (version != 2) {
    st.ok = false;
    st.detail = "unsupported buffers.disk version " + std::to_string(version);
    record_file_result(res, std::move(st));
    return;
  }
  constexpr uint64_t kEntryBytes = 8 + 1 + 8 + 32; // bid, exists, size, sha256
  uint64_t expected_size = 12ULL + static_cast<uint64_t>(count) * kEntryBytes;
  if (raw.size() != expected_size) {
    st.ok = false;
    st.detail = "buffers.disk length mismatch (expected " +
                std::to_string(expected_size) + ", got " +
                std::to_string(raw.size()) + ")";
    record_file_result(res, std::move(st));
    return;
  }
  for (uint32_t i = 0; i < count; ++i) {
    size_t exists_off = 12 + static_cast<size_t>(i) * kEntryBytes + 8;
    if (raw[exists_off] > 1) {
      st.ok = false;
      st.detail = "invalid exists flag in buffers.disk entry " +
                  std::to_string(i);
      record_file_result(res, std::move(st));
      return;
    }
  }
  st.records = count;
  st.detail = "entries=" + std::to_string(count);
  record_file_result(res, std::move(st));
}

void check_session_seq(const fs::path &dir, SelfCheckResult &res) {
  SelfCheckFileStatus st;
  st.name = "session_seq";
  auto opened = open_readonly_regular(dir / st.name, kMaxSessionSeqBytes);
  st.present = opened.present;
  st.size_bytes = opened.size;
  if (!opened.present) {
    st.detail = "not present";
    record_file_result(res, std::move(st));
    return;
  }
  if (!opened.ok) {
    st.ok = false;
    st.detail = opened.error;
    record_file_result(res, std::move(st));
    return;
  }

  Bytes raw;
  std::string err;
  if (!read_all_fd_bounded(opened.fd.fd, kMaxSessionSeqBytes, raw, err)) {
    st.ok = false;
    st.detail = err;
    record_file_result(res, std::move(st));
    return;
  }
  std::string text(reinterpret_cast<const char *>(raw.data()), raw.size());
  while (!text.empty() &&
         (text.back() == '\n' || text.back() == '\r' || text.back() == ' '))
    text.pop_back();
  if (text.empty()) {
    st.detail = "empty";
    record_file_result(res, std::move(st));
    return;
  }
  uint64_t val = 0;
  if (!parse_strict_u64(text, val) || val == 0) {
    st.ok = false;
    st.detail = "invalid session_seq value";
    record_file_result(res, std::move(st));
    return;
  }
  st.records = 1;
  st.detail = "next_session=" + std::to_string(val);
  record_file_result(res, std::move(st));
}

void check_dead_terminals(const fs::path &dir, SelfCheckResult &res) {
  SelfCheckFileStatus st;
  st.name = "dead_terminals";
  auto opened = open_readonly_regular(dir / st.name, kMaxDeadTerminalsBytes);
  st.present = opened.present;
  st.size_bytes = opened.size;
  if (!opened.present) {
    st.detail = "not present";
    record_file_result(res, std::move(st));
    return;
  }
  if (!opened.ok) {
    st.ok = false;
    st.detail = opened.error;
    record_file_result(res, std::move(st));
    return;
  }

  Bytes raw;
  std::string err;
  if (!read_all_fd_bounded(opened.fd.fd, kMaxDeadTerminalsBytes, raw, err)) {
    st.ok = false;
    st.detail = err;
    record_file_result(res, std::move(st));
    return;
  }

  std::string text(reinterpret_cast<const char *>(raw.data()), raw.size());
  std::istringstream in(text);
  std::string line;
  uint64_t line_no = 0;
  uint64_t entries = 0;
  while (std::getline(in, line)) {
    ++line_no;
    if (!line.empty() && line.back() == '\r')
      line.pop_back();
    size_t first = line.find_first_not_of(" \t");
    if (first == std::string::npos)
      continue;
    std::istringstream ls(line);
    std::string tok1, tok2, extra;
    if (!(ls >> tok1 >> tok2) || (ls >> extra)) {
      st.ok = false;
      st.detail = "malformed line " + std::to_string(line_no) +
                  " (expected '<session_id> <timestamp_ms>')";
      record_file_result(res, std::move(st));
      return;
    }
    uint64_t sid = 0;
    uint64_t ts = 0;
    if (!parse_strict_u64(tok1, sid) || !parse_strict_u64(tok2, ts) ||
        sid == 0 || ts == 0) {
      st.ok = false;
      st.detail = "invalid numeric fields on line " + std::to_string(line_no);
      record_file_result(res, std::move(st));
      return;
    }
    ++entries;
  }

  st.records = entries;
  st.detail = "entries=" + std::to_string(entries);
  record_file_result(res, std::move(st));
}

void check_tokens_json(const fs::path &dir, SelfCheckResult &res) {
  SelfCheckFileStatus st;
  st.name = "tokens.json";
  auto opened = open_readonly_regular(dir / st.name, kMaxTokensBytes);
  st.present = opened.present;
  st.size_bytes = opened.size;
  if (!opened.present) {
    st.detail = "not present";
    record_file_result(res, std::move(st));
    return;
  }
  if (!opened.ok) {
    st.ok = false;
    st.detail = opened.error;
    record_file_result(res, std::move(st));
    return;
  }

  Bytes raw;
  std::string err;
  if (!read_all_fd_bounded(opened.fd.fd, kMaxTokensBytes, raw, err)) {
    st.ok = false;
    st.detail = err;
    record_file_result(res, std::move(st));
    return;
  }
  std::string_view sv(reinterpret_cast<const char *>(raw.data()), raw.size());
  if (!validate_json_no_duplicate_keys(sv, &err)) {
    st.ok = false;
    st.detail = "JSON validation failed: " + err;
    record_file_result(res, std::move(st));
    return;
  }

  try {
    Json doc = Json::parse(sv);
    if (!doc.is_object()) {
      st.ok = false;
      st.detail = "root must be JSON object";
      record_file_result(res, std::move(st));
      return;
    }
    if (doc.contains("schema_version") &&
        (!doc["schema_version"].is_number_unsigned() ||
         doc["schema_version"].get<uint64_t>() != 1)) {
      st.ok = false;
      st.detail = "unsupported tokens.json schema_version";
      record_file_result(res, std::move(st));
      return;
    }
    if (doc.contains("legacy_phone_imported") &&
        !doc["legacy_phone_imported"].is_boolean()) {
      st.ok = false;
      st.detail = "legacy_phone_imported must be boolean";
      record_file_result(res, std::move(st));
      return;
    }
    uint64_t count = 0;
    if (doc.contains("tokens")) {
      if (!doc["tokens"].is_array()) {
        st.ok = false;
        st.detail = "'tokens' must be array";
        record_file_result(res, std::move(st));
        return;
      }
      for (const auto &item : doc["tokens"]) {
        if (!item.is_object() || !item.contains("token_id") ||
            !item["token_id"].is_string() ||
            item["token_id"].get<std::string>().empty() ||
            !item.contains("sha256_hash") ||
            !item["sha256_hash"].is_string() ||
            item["sha256_hash"].get<std::string>().empty()) {
          st.ok = false;
          st.detail = "invalid token entry schema";
          record_file_result(res, std::move(st));
          return;
        }
        if (item.contains("scopes") && !item["scopes"].is_number_unsigned()) {
          st.ok = false;
          st.detail = "token scopes must be unsigned integer";
          record_file_result(res, std::move(st));
          return;
        }
        if (item.contains("v1_only") && !item["v1_only"].is_boolean()) {
          st.ok = false;
          st.detail = "token v1_only must be boolean";
          record_file_result(res, std::move(st));
          return;
        }
      }
      count = doc["tokens"].size();
    }
    st.records = count;
    st.detail = "tokens=" + std::to_string(count);
  } catch (const std::exception &e) {
    st.ok = false;
    st.detail = std::string("parse failed: ") + e.what();
  }
  record_file_result(res, std::move(st));
}

void check_known_peers_json(const fs::path &dir, SelfCheckResult &res) {
  SelfCheckFileStatus st;
  st.name = "known_peers.json";
  auto opened = open_readonly_regular(dir / st.name, kMaxPeersBytes);
  st.present = opened.present;
  st.size_bytes = opened.size;
  if (!opened.present) {
    st.detail = "not present";
    record_file_result(res, std::move(st));
    return;
  }
  if (!opened.ok) {
    st.ok = false;
    st.detail = opened.error;
    record_file_result(res, std::move(st));
    return;
  }

  Bytes raw;
  std::string err;
  if (!read_all_fd_bounded(opened.fd.fd, kMaxPeersBytes, raw, err)) {
    st.ok = false;
    st.detail = err;
    record_file_result(res, std::move(st));
    return;
  }
  std::string_view sv(reinterpret_cast<const char *>(raw.data()), raw.size());
  if (!validate_json_no_duplicate_keys(sv, &err)) {
    st.ok = false;
    st.detail = "JSON validation failed: " + err;
    record_file_result(res, std::move(st));
    return;
  }

  try {
    Json root = Json::parse(sv);
    if (!root.is_object()) {
      st.ok = false;
      st.detail = "root must be JSON object";
      record_file_result(res, std::move(st));
      return;
    }
    if (!root.contains("schema_version") ||
        !root["schema_version"].is_number_unsigned() ||
        root["schema_version"].get<uint64_t>() != 1) {
      st.ok = false;
      st.detail = "unsupported known_peers.json schema_version";
      record_file_result(res, std::move(st));
      return;
    }
    uint64_t peers = 0;
    if (root.contains("peers")) {
      if (!root["peers"].is_array()) {
        st.ok = false;
        st.detail = "'peers' must be array";
        record_file_result(res, std::move(st));
        return;
      }
      for (const auto &jp : root["peers"]) {
        if (!jp.is_object() || !jp.contains("peer_id") ||
            !jp["peer_id"].is_string() || !jp.contains("pubkey_pem") ||
            !jp["pubkey_pem"].is_string() || !jp.contains("fingerprint") ||
            !jp["fingerprint"].is_string()) {
          st.ok = false;
          st.detail = "invalid peer entry schema";
          record_file_result(res, std::move(st));
          return;
        }
        std::string computed =
            spki_fingerprint_from_pubkey_pem(jp["pubkey_pem"].get<std::string>());
        if (computed != jp["fingerprint"].get<std::string>()) {
          st.ok = false;
          st.detail = "peer fingerprint mismatch for " +
                      jp["peer_id"].get<std::string>();
          record_file_result(res, std::move(st));
          return;
        }
      }
      peers = root["peers"].size();
    }
    if (root.contains("invites")) {
      if (!root["invites"].is_array()) {
        st.ok = false;
        st.detail = "'invites' must be array";
        record_file_result(res, std::move(st));
        return;
      }
      for (const auto &ji : root["invites"]) {
        if (!ji.is_object() || !ji.contains("invite_id") ||
            !ji["invite_id"].is_string() || !ji.contains("secret_sha256") ||
            !ji["secret_sha256"].is_string()) {
          st.ok = false;
          st.detail = "invalid invite entry schema";
          record_file_result(res, std::move(st));
          return;
        }
      }
    }
    st.records = peers;
    st.detail = "peers=" + std::to_string(peers);
  } catch (const std::exception &e) {
    st.ok = false;
    st.detail = std::string("parse failed: ") + e.what();
  }
  record_file_result(res, std::move(st));
}

void check_update_trust_json(const fs::path &dir, SelfCheckResult &res) {
  SelfCheckFileStatus st;
  st.name = "update_trust.json";
  auto opened = open_readonly_regular(dir / st.name, kMaxTrustBytes);
  st.present = opened.present;
  st.size_bytes = opened.size;
  if (!opened.present) {
    st.detail = "not present";
    record_file_result(res, std::move(st));
    return;
  }
  if (!opened.ok) {
    st.ok = false;
    st.detail = opened.error;
    record_file_result(res, std::move(st));
    return;
  }

  Bytes raw;
  std::string err;
  if (!read_all_fd_bounded(opened.fd.fd, kMaxTrustBytes, raw, err)) {
    st.ok = false;
    st.detail = err;
    record_file_result(res, std::move(st));
    return;
  }
  std::string_view sv(reinterpret_cast<const char *>(raw.data()), raw.size());
  if (!validate_json_no_duplicate_keys(sv, &err)) {
    st.ok = false;
    st.detail = "JSON validation failed: " + err;
    record_file_result(res, std::move(st));
    return;
  }

  try {
    Json root = Json::parse(sv);
    if (!root.is_object()) {
      st.ok = false;
      st.detail = "root must be JSON object";
      record_file_result(res, std::move(st));
      return;
    }
    if (!root.contains("schema_version") ||
        !root["schema_version"].is_number_unsigned() ||
        root["schema_version"].get<uint64_t>() != kReleaseTrustSchemaVersion) {
      st.ok = false;
      st.detail = "unsupported update_trust.json schema_version";
      record_file_result(res, std::move(st));
      return;
    }
    if (root.contains("highest_accepted_seq")) {
      if (!root["highest_accepted_seq"].is_object()) {
        st.ok = false;
        st.detail = "highest_accepted_seq must be object";
        record_file_result(res, std::move(st));
        return;
      }
      for (auto it = root["highest_accepted_seq"].begin();
           it != root["highest_accepted_seq"].end(); ++it) {
        if (!it->is_number_unsigned()) {
          st.ok = false;
          st.detail = "highest_accepted_seq values must be unsigned";
          record_file_result(res, std::move(st));
          return;
        }
      }
    }
    uint64_t qcount = 0;
    if (root.contains("quarantined")) {
      if (!root["quarantined"].is_object()) {
        st.ok = false;
        st.detail = "quarantined must be object";
        record_file_result(res, std::move(st));
        return;
      }
      for (auto it = root["quarantined"].begin();
           it != root["quarantined"].end(); ++it) {
        if (!is_lower_hex_64(it.key()) || !it->is_object() ||
            !it->contains("reason") || !(*it)["reason"].is_string() ||
            !it->contains("quarantined_at_ms") ||
            !(*it)["quarantined_at_ms"].is_number_unsigned()) {
          st.ok = false;
          st.detail = "invalid quarantined entry";
          record_file_result(res, std::move(st));
          return;
        }
      }
      qcount = root["quarantined"].size();
    }
    if (root.contains("history")) {
      if (!root["history"].is_array()) {
        st.ok = false;
        st.detail = "history must be array";
        record_file_result(res, std::move(st));
        return;
      }
      for (const auto &ev : root["history"]) {
        if (!ev.is_object() || !ev.contains("ts_ms") ||
            !ev["ts_ms"].is_number_unsigned() || !ev.contains("action") ||
            !ev["action"].is_string() || !ev.contains("sha256") ||
            !ev["sha256"].is_string() || !ev.contains("release_seq") ||
            !ev["release_seq"].is_number_unsigned() || !ev.contains("version") ||
            !ev["version"].is_string() || !ev.contains("detail") ||
            !ev["detail"].is_string()) {
          st.ok = false;
          st.detail = "invalid history entry";
          record_file_result(res, std::move(st));
          return;
        }
      }
    }
    st.records = qcount;
    st.detail = "quarantined=" + std::to_string(qcount);
  } catch (const std::exception &e) {
    st.ok = false;
    st.detail = std::string("parse failed: ") + e.what();
  }
  record_file_result(res, std::move(st));
}

} // namespace

SelfCheckResult run_self_check(const SelfCheckOptions &opts) {
  SelfCheckResult res;
  res.ok = true;
  res.version = current_release_version();
  res.git_sha = current_release_git_sha();
  res.target_os = current_target_os();
  res.target_arch = current_target_arch();
  res.abi_floor = current_abi_floor();
  res.state_schema_version = current_state_schema_version();
  res.holder_protocol_rev = current_holder_protocol_rev();
  res.checkpoint_dir = opts.checkpoint_dir;
  res.checkpoint_inspected = false;

  if (res.version.empty() || res.target_os == "unknown" ||
      res.target_arch == "unknown") {
    res.ok = false;
    res.errors.push_back("invalid binary runtime metadata");
  }

  if (opts.checkpoint_dir.empty())
    return res;

  struct stat dst {};
  if (::stat(opts.checkpoint_dir.c_str(), &dst) != 0) {
    if (errno == ENOENT && !opts.require_checkpoint_dir)
      return res;
    res.ok = false;
    res.errors.push_back("checkpoint_dir unavailable: " +
                         std::string(std::strerror(errno)));
    return res;
  }
  if (!S_ISDIR(dst.st_mode)) {
    res.ok = false;
    res.errors.push_back("checkpoint_dir is not a directory");
    return res;
  }

  res.checkpoint_inspected = true;
  fs::path dir(opts.checkpoint_dir);

  check_binary_workspace(dir, res);
  check_json_workspace(dir, "workspace.json", res);
  check_json_workspace(dir, "workspace.json.bak", res);
  check_binary_layout(dir, res);
  check_buffers_journal(dir, res);
  check_buffers_disk(dir, res);
  check_session_seq(dir, res);
  check_dead_terminals(dir, res);
  check_tokens_json(dir, res);
  check_known_peers_json(dir, res);
  check_update_trust_json(dir, res);

  return res;
}

std::string to_json(const SelfCheckResult &result) {
  Json jfiles = Json::array();
  for (const auto &f : result.files) {
    jfiles.push_back(Json{
        {"name", f.name},
        {"present", f.present},
        {"ok", f.ok},
        {"size_bytes", f.size_bytes},
        {"records", f.records},
        {"detail", f.detail},
    });
  }

  Json root = Json{
      {"ok", result.ok},
      {"version", result.version},
      {"git_sha", result.git_sha},
      {"target_os", result.target_os},
      {"target_arch", result.target_arch},
      {"abi_floor", result.abi_floor},
      {"state_schema_version", result.state_schema_version},
      {"holder_protocol_rev", result.holder_protocol_rev},
      {"checkpoint_dir", result.checkpoint_dir},
      {"checkpoint_inspected", result.checkpoint_inspected},
      {"files", std::move(jfiles)},
      {"errors", result.errors},
  };
  return root.dump();
}

} // namespace side2
