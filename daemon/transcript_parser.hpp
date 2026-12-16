#pragma once

#include <cstddef>
#include <cstdint>
#include <deque>
#include <map>
#include <nlohmann/json.hpp>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

namespace side2 {

struct TranscriptImageRef {
  std::string ref_id;
  std::string mime;
  std::string label;
  std::string resolved_path;

  bool operator==(const TranscriptImageRef &) const = default;
};

struct TranscriptMeta {
  std::string harness;     // canonical: "claude" | "codex" | "agy"
  std::string model;
  std::string session_id;
  std::string cwd;
  std::string status_hint; // "working" | "idle" | ""
  uint64_t lines_processed{0};
  uint64_t bad_lines{0};
  uint64_t dropped_entries{0};

  bool operator==(const TranscriptMeta &) const = default;
};

struct ChatEntry {
  uint64_t epoch{1};
  uint64_t change_cursor{0};
  std::string uid;
  uint64_t display_pos{0};
  uint32_t rev{1};
  std::string role;          // "user" | "assistant" | "thinking" | "tool" | "system"
  std::string subtype;       // optional: "", "meta", "checkpoint", "command", "interrupted", "truncated"
  std::string timestamp;     // "HH:MM" if available
  std::string markdown;
  std::string tool_name;
  std::string tool_category; // "bash" | "edit" | "read" | "search" | "mcp" | "subagent" | "generic"
  std::string tool_call_id;
  std::string tool_summary;
  std::string tool_target;
  std::string tool_diff;
  std::string tool_args_json;
  std::string tool_result;
  std::string status;        // "running" | "complete" | "failed" | "interrupted" | "unknown"
  std::optional<int> exit_code;
  std::optional<uint64_t> thinking_duration_ms;
  std::vector<TranscriptImageRef> images;
  bool truncated_line{false};

  bool operator==(const ChatEntry &) const = default;
};

struct ChatDelta {
  std::string path;
  uint64_t epoch{1};
  uint64_t change_cursor{0};
  bool reset{false};
  TranscriptMeta meta;
  std::vector<ChatEntry> entries;
};

struct TranscriptSnapshot {
  std::string path;
  std::string harness;
  uint64_t epoch{1};
  uint64_t watermark_cursor{0};
  bool resync_required{false};
  TranscriptMeta meta;
  std::vector<ChatEntry> entries;
};

struct TranscriptStreamOptions {
  size_t max_entries{600};
  size_t max_change_ring{2048};
  size_t max_line_bytes{2 * 1024 * 1024};
  size_t max_json_depth{64};
  size_t max_text_bytes{60000};
  size_t max_result_bytes{60000};
};

std::string canonical_harness(std::string_view harness);
std::string classify_tool_category(std::string_view tool_name);

nlohmann::json to_json(const TranscriptImageRef &ref);
nlohmann::json to_json(const TranscriptMeta &meta);
nlohmann::json to_json(const ChatEntry &entry);
nlohmann::json to_json(const ChatDelta &delta);
nlohmann::json to_json(const TranscriptSnapshot &snap);

class TranscriptStream {
  struct ChangeRecord {
    uint64_t cursor{0};
    ChatEntry entry;
  };

  std::string harness_;
  std::string path_;
  TranscriptStreamOptions opts_;

  uint64_t epoch_{1};
  uint64_t next_change_cursor_{1};
  uint64_t oldest_retained_cursor_{1};
  uint64_t next_display_pos_{0};
  uint64_t next_uid_seq_{1};
  uint64_t next_image_seq_{1};

  TranscriptMeta meta_;
  std::deque<ChatEntry> entries_;
  std::deque<ChangeRecord> change_ring_;
  std::unordered_map<std::string, uint64_t> by_call_;
  std::unordered_map<int64_t, uint64_t> agy_steps_;
  std::deque<uint64_t> agy_pending_;
  std::unordered_map<std::string, TranscriptImageRef> image_refs_;

  std::string partial_line_;
  bool discarding_oversized_line_{false};
  size_t oversized_discarded_bytes_{0};
  std::string cur_timestamp_;

  // Per-ingest batch change accumulator (ordered by latest change_cursor).
  std::vector<uint64_t> batch_changed_cursors_;
  std::unordered_map<std::string, ChatEntry> batch_changed_by_uid_;

  void reset_epoch();
  void process_line(std::string_view raw_line);
  void emit_truncated_marker(std::string message);

  ChatEntry *find_entry(uint64_t display_pos);
  const ChatEntry *find_entry(uint64_t display_pos) const;
  ChatEntry &push_entry(ChatEntry entry);
  void touch_entry(ChatEntry &entry);
  void record_change(const ChatEntry &entry);

  ChatEntry *push_text(std::string role, std::string_view text,
                       std::vector<TranscriptImageRef> images = {},
                       std::string subtype = {},
                       std::string status = "complete");
  ChatEntry &push_tool(std::string_view name, const nlohmann::json &input,
                       std::string_view call_id);
  ChatEntry &apply_tool_result(std::string_view call_id, std::string_view output,
                               bool is_error, std::optional<int> exit_code,
                               std::vector<TranscriptImageRef> images = {});

  std::optional<TranscriptImageRef>
  register_image_block(const nlohmann::json &block);
  std::optional<TranscriptImageRef>
  register_image_path(std::string_view raw_path, std::string_view explicit_mime,
                      std::string_view label);
  std::optional<TranscriptImageRef>
  register_inline_image(std::string_view mime, std::string_view base64_data,
                        std::string_view label);

  void parse_claude(const nlohmann::json &obj);
  void parse_codex(const nlohmann::json &obj);
  void parse_agy(const nlohmann::json &obj);

  ChatEntry *claude_user_string(std::string_view text,
                                const nlohmann::json &obj,
                                std::vector<TranscriptImageRef> &pending_imgs);

  ChatDelta build_batch_delta(bool reset);

public:
  TranscriptStream(std::string harness, std::string path,
                   TranscriptStreamOptions opts = {});

  ChatDelta ingest_bytes(std::string_view bytes, bool truncated_or_reset = false);
  ChatDelta flush_partial();

  TranscriptSnapshot snapshot(uint64_t from_epoch = 0, uint64_t from_cursor = 0,
                              size_t limit = 0) const;

  std::optional<TranscriptImageRef>
  resolve_image_ref(const std::string &ref_id) const;

  uint64_t epoch() const { return epoch_; }
  uint64_t watermark_cursor() const {
    return next_change_cursor_ > 1 ? (next_change_cursor_ - 1) : 0;
  }
  uint64_t oldest_retained_cursor() const { return oldest_retained_cursor_; }
  const std::string &harness() const { return harness_; }
  const std::string &path() const { return path_; }
  const TranscriptMeta &meta() const { return meta_; }
  const std::deque<ChatEntry> &entries() const { return entries_; }
  bool has_partial_line() const {
    return !partial_line_.empty() || discarding_oversized_line_;
  }
};

class TranscriptStreamManager {
public:
  struct SubscriberDelta {
    uint64_t sub_id{0};
    uint64_t client_id{0};
    ChatDelta delta;
  };

private:
  struct Subscription {
    uint64_t sub_id{0};
    uint64_t client_id{0};
    std::string path;
    uint64_t last_epoch{0};
    uint64_t last_cursor{0};
  };

  TranscriptStreamOptions default_opts_;
  std::map<std::string, TranscriptStream> streams_;
  std::map<uint64_t, Subscription> subs_;
  std::map<std::string, std::set<uint64_t>> path_subs_;
  std::map<uint64_t, std::set<uint64_t>> client_subs_;

public:
  explicit TranscriptStreamManager(TranscriptStreamOptions default_opts = {});

  TranscriptSnapshot subscribe(uint64_t sub_id, const std::string &harness,
                               const std::string &path, uint64_t from_epoch,
                               uint64_t from_cursor, size_t limit,
                               uint64_t client_id = 0);

  std::vector<SubscriberDelta> ingest_bytes(const std::string &path,
                                            std::string_view bytes,
                                            bool truncated_or_reset = false);

  std::vector<SubscriberDelta> flush_partial(const std::string &path);

  TranscriptSnapshot resume(uint64_t sub_id, uint64_t client_epoch,
                            uint64_t client_cursor, size_t limit = 0);

  void unsubscribe(uint64_t sub_id);
  void remove_client(uint64_t client_id);

  const TranscriptStream *find_stream(const std::string &path) const;
  std::optional<TranscriptImageRef>
  resolve_image_ref(const std::string &path, const std::string &ref_id) const;
  bool empty() const { return subs_.empty(); }
};

} // namespace side2
