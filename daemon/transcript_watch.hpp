#pragma once
#include "shared/io.hpp"
#include <cstdint>
#include <map>
#include <set>
#include <string>
#include <sys/types.h>
#include <utility>
#include <vector>

namespace side2 {

class TranscriptWatcher {
  struct Subscription {
    std::string client_path;
    uint64_t offset{};
    uint32_t max_bytes{262144};
    bool has_identity{false};
    dev_t dev{};
    ino_t ino{};
    uint64_t last_size{};
    bool saw_missing{false};
    bool recent_only{};
    bool skipping_fragment{};
  };
  struct DirWatch {
    int wd{-1};
    size_t refs{0};
  };

  Fd inotify_fd;
  std::map<std::string, std::map<uint64_t, Subscription>> path_subs;
  std::map<uint64_t, std::set<std::string>> client_paths;
  std::map<std::string, DirWatch> dir_watches;
  std::map<int, std::set<std::string>> wd_to_dirs;
  std::set<std::string> pending_dirty;
  std::string round_robin_cursor;

  void acquire_dir_watch(const std::string &dir);
  void release_dir_watch(const std::string &dir);
  void try_reacquire_dir_watches();
  void mark_dir_paths_dirty(const std::string &dir, bool mark_replaced = false);
  void poll_inotify_events();
  void remove_subscription(uint64_t client_cookie,
                           const std::string &canonical_path);

public:
  static constexpr size_t max_watches_per_client = 32;
  // Opt in to the latest complete records without replaying an entire log.
  static constexpr uint64_t recent_offset = UINT64_MAX;
  static constexpr uint32_t min_chunk_bytes = 4;
  static constexpr uint32_t max_chunk_bytes = 2 * 1024 * 1024;
  static constexpr uint64_t default_tick_budget_bytes = 4 * 1024 * 1024;

  TranscriptWatcher();
  ~TranscriptWatcher() = default;
  TranscriptWatcher(const TranscriptWatcher &) = delete;
  TranscriptWatcher &operator=(const TranscriptWatcher &) = delete;

  int fd() const { return inotify_fd.fd; }
  bool empty() const { return path_subs.empty(); }
  bool has_pending_work() const { return !pending_dirty.empty(); }

  TranscriptUpdate watch(uint64_t client_cookie, const std::string &path,
                         uint64_t offset, uint32_t max_bytes);
  void unwatch(uint64_t client_cookie, const std::string &path);
  void remove_client(uint64_t client_cookie);
  std::vector<std::pair<uint64_t, TranscriptUpdate>> drain();
  std::vector<std::pair<uint64_t, TranscriptUpdate>>
  drain_budgeted(uint64_t tick_budget_bytes);
  std::vector<std::pair<uint64_t, TranscriptUpdate>>
  drain_pending(uint64_t tick_budget_bytes = default_tick_budget_bytes);
};

} // namespace side2
