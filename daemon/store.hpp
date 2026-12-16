#pragma once
#include "daemon/syntax.hpp"
#include "shared/io.hpp"
#include <condition_variable>
#include <deque>
#include <filesystem>
#include <functional>
#include <map>
#include <mutex>
#include <span>
#include <thread>

namespace side2 {
struct DiskFingerprint {
  bool exists{false};
  uint64_t size{0};
  std::array<uint8_t, 32> sha256{};
  bool operator==(const DiskFingerprint &) const = default;
};

struct DiskState {
  bool exists{false};
  std::string text;
  DiskFingerprint fingerprint() const;
  bool operator==(const DiskState &) const = default;
};

class Store {
  std::string dir;
  Fd lock;
  std::map<BufferId, BufferSnapshot> buffers;
  std::map<BufferId, DiskFingerprint> disk_baselines;
  std::map<BufferId, DiskFingerprint> pending_disk_states;
  struct History {
    std::deque<HistoryDelta> undo, redo;
    BufferRev content, saved;
    std::vector<size_t> lines;
    void remember(HistoryDelta);
    void index(std::string_view);
    void splice(const BufferEdit &);
  };
  std::map<BufferId, Syntax> trees;
  std::map<BufferId, History> histories;
  void snapshot(BufferSnapshot);
  void apply_edit(const BufferEdit &, BufferSnapshot);
  uint64_t next_id{1};
  uint64_t next_space{1}, next_tab{1}, next_session_{1};
  LayoutSnapshot layout_;
  WorkspaceState workspace_;
  std::map<BufferId, std::vector<ProposalCreated>> pending;
  uint64_t next_proposal{1};
  static void write_all(int fd, std::span<const uint8_t> b);
  static void sync_directory(const std::filesystem::path &p);
  static void atomic_file(const std::filesystem::path &target,
                          const std::function<void(int)> &writer);
  void shift(const BufferEdit &);
  void load_workspace(
      const std::function<void(const std::string &, const char *,
                               const std::string &)> &quarantine);
  void commit_workspace(WorkspaceState);
  void save_disk_baselines();
  void load_disk_baselines();
  void save_session_seq();
  void load_session_seq();

  Fd journal_fd;
  std::mutex journal_mu;
  std::condition_variable journal_cv;
  bool journal_dirty{};
  bool journal_stop{};
  int journal_sync_errno{};
  size_t journal_bytes_since_compact{};
  std::thread journal_worker;
  void open_journal_fd();
  void start_journal_worker();
  void flush_journal();
  void append(const Message &);
  void maybe_compact();
  void recover(int journal_fd);
  void compact();

public:
  ~Store();
  const Syntax &syntax(BufferId id) const {
    get(id);
    return trees.at(id);
  }
  static DiskState disk_state(const std::string &);
  static std::string disk_text(const std::string &);
  std::optional<DiskFingerprint> disk_baseline(BufferId) const;
  void set_disk_baseline(BufferId, DiskFingerprint);
  void note_disk_state(BufferId, DiskFingerprint);
  bool has_disk_proposals(BufferId) const;
  uint64_t allocate_session_id();
  void reserve_session_id(uint64_t);
  ProposalCreated propose(BufferProposeDiff);
  bool has_proposals(BufferId id) const {
    auto i = pending.find(id);
    return i != pending.end() && !i->second.empty();
  }
  ProposalListing listing(BufferId) const;
  std::optional<BufferUpdated> resolve(const BufferResolveHunk &);
  void clear_disk_proposals(BufferId);
  void reload_disk(const DiskReload &, bool persist = true);
  explicit Store(std::string directory);
  const BufferSnapshot &open_buffer(const std::string &path);
  const BufferSnapshot &get(BufferId) const;
  std::vector<BufferSummary> list() const;
  BufferEditResult edit(const BufferEdit &);
  BufferOffset set_cursor(const BufferSetCursor &);
  const BufferSnapshot &step(BufferId, BufferRev, bool redo,
                             bool persist = true);
  BufferOffset position(const BufferPosition &) const;
  const BufferSnapshot &save(const BufferSave &);
  void close_buffer(BufferId);
  const LayoutSnapshot &layout() const { return layout_; }
  void layout_set(const std::string &);
  const WorkspaceState &workspace() const { return workspace_; }
  SpaceState space_create(const SpaceCreate &, bool focus = false);
  SpaceState space_update(const SpaceUpdate &);
  void space_delete(SpaceId);
  const WorkspaceState &space_select(SpaceId);
  TabState tab_create(const TabCreate &, bool focus = true);
  TabState tab_update(const TabUpdate &);
  SpaceState tab_reorder(const TabReorder &);
  void tab_close(TabId);
  SpaceState tab_select(const TabSelect &);
  bool register_terminal_session(const TerminalSessionRegister &);
  bool terminal_rename(const TerminalRename &);
  bool detach_reaped_terminal(SessionId);
  bool close_terminal_pane(SessionId);
};
} // namespace side2
