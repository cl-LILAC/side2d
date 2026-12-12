#pragma once
#include "shared/io.hpp"
#include <chrono>
#include <condition_variable>
#include <deque>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <stop_token>
#include <thread>
namespace side2::ui {
class Workspace {
  Fd socket;
  pid_t bridge_pid{-1};
  mutable std::mutex mutex;
  std::condition_variable changed;
  std::deque<Packet> packets;
  std::string failure;
  std::thread reader;
  uint64_t serial{};
  std::function<void()> wake_ui;
  bool wake_pending{};
  std::set<SessionId> waiting_for_exit;
  struct ScrollCache {
    std::vector<Row> rows;
    uint32_t start{}, total{};
    // Distances from the live edge. Keep drawing shown while wanted is loading.
    uint32_t wanted{}, shown{};
    double remainder{};
    bool valid{};
    Generation generation{}, fetch_generation{};
    RequestId pending{};
    uint32_t fetch_start{};
    bool covers(uint32_t offset, uint32_t height) const;
  };
  std::map<SessionId, ScrollCache> scroll_caches;
  struct CachedBlocks {
    Generation generation;
    uint32_t max_blocks{};
    TerminalBlocks data;
  };
  std::map<SessionId, CachedBlocks> block_cache;
  Message request_sync(Message);
  Message config_request(Message);
  void update_scroll(SessionId, ScrollCache &, int direction);
  void receive_scroll(Packet &);
  void sync_active_history();
  void reset_scroll(SessionId);
  void forget_terminal(SessionId);
  void remove_exited_terminal(SessionId);
  using Deadline = std::chrono::steady_clock::time_point;
  void init_connection(std::stop_token stop = {});
  void send_until(const Packet &, Deadline);
  void fail_transport(std::string reason);
  void close_transport();
  void read_loop();
  void apply(Message &);
  void frame(TerminalFrame);

public:
  std::set<SessionId> subscribed, unread, attention, observed_alive;
  std::map<SessionId, TerminalFrame> screens;
  std::map<SessionId, TerminalStatusUpdate> statuses;
  std::map<SessionId, AgentStatusUpdate> agent_statuses;
  std::map<BufferId, BufferSnapshot> buffers;
  WorkspaceState space_state;
  std::vector<TerminalSummary> sessions();
  std::vector<ConfigChanged> pending_config_changes;
  uint64_t server_capabilities{WireCapNone};
  uint64_t last_event_seq{};
  uint32_t rtt_ms{};
  bool replay_gap{};
  std::string local_socket_path;
  ConfigManifest config_manifest();
  ConfigFileData config_get(std::string relpath);
  void config_put(std::string relpath, uint64_t mtime_ms, std::string content);
  std::vector<TranscriptUpdate> drain_transcript_updates();
  void send_ping();
  static std::unique_ptr<Workspace>
  connect_fleet_peer(const std::string &local_socket_path,
                     const std::string &peer_id, std::function<void()> wake,
                     std::stop_token stop = {});
  Welcome welcome;
  TerminalFrame screen;
  BufferSnapshot buffer;
  BufferDiagnostics diagnostics;
  std::vector<PromptOpened> prompts;
  AnnotationsUpdated annotations;
  std::optional<NavigateEditor> navigation;
  std::optional<EditorContext> last_context;
  ProposalListing proposals;
  LayoutSnapshot layout;
  // Active viewport aliases for the Lua API. Rows are owned by scroll_caches.
  std::span<const Row> history;
  uint64_t scroll_rpc_count{};
  uint32_t scroll{};
  std::string focus = "editor", notice;
  bool refresh_buffer{};
  bool terminal_exited{};
  explicit Workspace(const std::string &path, std::function<void()> wake);
  explicit Workspace(Fd connected_fd, std::function<void()> wake,
                     pid_t child_pid = -1, std::stop_token stop = {});
  ~Workspace();
  // Thread-safe. Interrupt the transport without releasing its descriptor
  // while a connector, sender or reader may still be using it.
  void interrupt();
  bool healthy() const;
  std::string error_text() const;
  Message request(Message);
  void drain();
  void refresh_workspace();
  bool kill_terminal(SessionId sid, int sig = 0);
  void terminal(SessionId, bool visited = true); // zero creates
  SessionId terminal_create(const std::string &cwd,
                            const std::vector<std::string> &argv,
                            uint16_t cols = 80, uint16_t rows = 24,
                            bool select = true);
  const TerminalFrame *screen_for(SessionId);
  const BufferSnapshot *buffer_for(BufferId);
  void clear_flags(SessionId);
  void open(BufferId, const std::string &path = {});
  void edit(size_t start, size_t end, std::string replacement, size_t cursor);
  void set_cursor(size_t cursor);
  void paste_terminal(SessionId, std::string utf8);
  void save(std::string path);
  void scroll_terminal(SessionId, double lines);
  void scroll_terminal(int lines) { scroll_terminal(screen.session_id, lines); }
  uint32_t scroll_for(SessionId) const;
  std::span<const Row> history_for(SessionId) const;
  void resize(int cols, int rows, int cw, int ch);
  void resize_session(SessionId, int cols, int rows, int cw, int ch);
  void claim_terminal_resize(SessionId id = {});

private:
  struct SentResize {
    uint16_t cols{}, rows{}, cw{}, ch{};
    bool operator==(const SentResize &) const = default;
  };
  uint16_t last_cw{}, last_ch{};
  std::map<SessionId, SentResize> last_sent_resize;
  std::vector<TranscriptUpdate> pending_transcript_updates;
  uint64_t ping_nonce{};
};
} // namespace side2::ui
