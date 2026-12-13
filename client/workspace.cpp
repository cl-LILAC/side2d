#include "client/workspace.hpp"
#include <algorithm>
#include <climits>
#include <cmath>
#include <csignal>
#include <iterator>
#include <poll.h>
#include <sys/socket.h>
#include <sys/wait.h>
namespace side2::ui {
namespace {
// Both request types use the same ordered socket. Tag asynchronous reads so
// their replies wake the UI even while it is idle between input events.
constexpr uint64_t scroll_request_bit = uint64_t{1} << 63;
constexpr uint64_t ping_request_bit = uint64_t{1} << 62;
constexpr uint32_t scroll_chunk = 512, scroll_limit = 4096,
                   prefetch_margin = 64;
using Clock = std::chrono::steady_clock;
constexpr auto rpc_timeout = std::chrono::seconds(6);

uint64_t now_ms() {
  return uint64_t(std::chrono::duration_cast<std::chrono::milliseconds>(
                      Clock::now().time_since_epoch())
                      .count());
}

TerminalFrame unpack_terminal_frame(Message &&m) {
  if (auto *cf = std::get_if<CompactTerminalFrame>(&m))
    return unpack_frame(*cf);
  return std::get<TerminalFrame>(std::move(m));
}

// A full Unix listener backlog can block connect() before we have a reader.
Fd connect_workspace(const std::string &path) {
  auto addr = address(path);
  Fd fd(::socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0));
  sys_check(fd.fd >= 0, "socket");
  timeval timeout{rpc_timeout.count(), 0};
  sys_check(setsockopt(fd.fd, SOL_SOCKET, SO_SNDTIMEO, &timeout, sizeof timeout) == 0,
            "set connect timeout");
  sys_check(connect(fd.fd, reinterpret_cast<sockaddr *>(&addr), sizeof addr) == 0,
            "connect");
  if (!peer_is(fd.fd, geteuid()))
    throw Problem(ErrorCode::Invalid, "unexpected daemon uid");
  return fd;
}

void send_raw_until(int fd, const Packet &packet, Clock::time_point deadline) {
  auto bytes = encode(packet);
  size_t sent = 0;
  while (sent < bytes.size()) {
    auto remaining = deadline - Clock::now();
    if (remaining <= Clock::duration::zero())
      throw std::runtime_error("workspace send timed out");
    auto n = send(fd, bytes.data() + sent, bytes.size() - sent,
                  MSG_DONTWAIT | MSG_NOSIGNAL);
    if (n > 0) {
      sent += size_t(n);
      continue;
    }
    if (n < 0 && errno == EINTR)
      continue;
    if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
      pollfd pfd{fd, POLLOUT, 0};
      auto ms = std::chrono::ceil<std::chrono::milliseconds>(remaining);
      if (poll(&pfd, 1, int(std::min<int64_t>(ms.count(), INT_MAX))) >= 0 ||
          errno == EINTR)
        continue;
    }
    throw std::runtime_error("workspace send failed");
  }
}

void recv_exact_until(int fd, uint8_t *dst, size_t n,
                      Clock::time_point deadline) {
  size_t got = 0;
  while (got < n) {
    auto remaining = deadline - Clock::now();
    if (remaining <= Clock::duration::zero())
      throw std::runtime_error("fleet bind timed out");
    pollfd pfd{fd, POLLIN, 0};
    auto ms = std::chrono::ceil<std::chrono::milliseconds>(remaining);
    int rc = poll(&pfd, 1, int(std::min<int64_t>(ms.count(), INT_MAX)));
    if (rc < 0 && errno == EINTR)
      continue;
    if (rc == 0)
      throw std::runtime_error("fleet bind timed out");
    if (rc < 0)
      throw std::runtime_error("fleet bind poll failed");
    auto r = recv(fd, dst + got, n - got, MSG_DONTWAIT);
    if (r > 0) {
      got += size_t(r);
      continue;
    }
    if (r < 0 && (errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK))
      continue;
    if (r == 0)
      throw std::runtime_error("fleet bind closed");
    throw std::runtime_error("fleet bind read failed");
  }
}

Packet receive_raw_until(int fd, Clock::time_point deadline) {
  uint8_t prefix[4];
  recv_exact_until(fd, prefix, 4, deadline);
  uint32_t size = payload_size(prefix);
  Bytes payload(size);
  recv_exact_until(fd, payload.data(), size, deadline);
  return decode(payload);
}
} // namespace
void Workspace::init_connection(std::stop_token stop) {
  try {
    // A stalled bridge can block before Welcome or partway through hydration.
    // Use the same cancellable request path for both. Idle readers have no
    // receive timeout, so quiet but healthy connections stay open.
    std::stop_callback cancel(stop, [this] { interrupt(); });
    reader = std::thread(&Workspace::read_loop, this);
    auto hello = [&](uint16_t revision) {
      return std::get<Welcome>(request_sync(Hello{revision, "side2"}));
    };
    constexpr uint16_t revisions[] = {image_fetch_server_revision,
                                      wire_v5_server_revision,
                                      config_server_revision, protocol_version};
    for (size_t i = 0; i < std::size(revisions); ++i) {
      try {
        welcome = hello(revisions[i]);
        break;
      } catch (const Problem &e) {
        if (e.code != ErrorCode::Version || i + 1 == std::size(revisions))
          throw;
      }
    }
    if (welcome.version >= wire_v5_server_revision) {
      constexpr uint64_t want_caps =
          WireCapCompactFrames | WireCapEventReplay | WireCapTranscriptPush |
          WireCapFleetMesh | WireCapHeartbeat | WireCapImageFetch;
      auto caps = std::get<ServerCapabilities>(
          request_sync(ClientNegotiate{want_caps, 16, 1024 * 1024, 0}));
      server_capabilities = caps.capabilities;
      last_event_seq = caps.current_event_seq;
      replay_gap = caps.replay_gap;
    }
    layout = welcome.layout;
    for (const auto &t : welcome.terminals) {
      if (t.alive)
        observed_alive.insert(t.session_id);
      statuses[t.session_id] = {t.session_id, false, false, t.alive,
                                t.exit_status};
    }
    try {
      space_state = std::get<WorkspaceState>(request(WorkspaceGet{}));
    } catch (const Problem &e) {
      throw std::runtime_error(
          std::string("daemon does not support Spaces/Tabs (older side2d still "
                      "running? restart side2d): ") +
          e.what());
    }
    try {
      auto agents = std::get<AgentStatusListing>(request(AgentStatusList{}));
      for (auto &a : agents.items)
        agent_statuses[a.session_id] = std::move(a);
    } catch (const Problem &) {
      // Older daemons may not support agent status.
    }
  } catch (...) {
    close_transport();
    throw;
  }
}
Workspace::Workspace(const std::string &path, std::function<void()> wake)
    : socket(connect_workspace(path)), wake_ui(std::move(wake)),
      local_socket_path(path) {
  init_connection();
}
Workspace::Workspace(Fd connected_fd, std::function<void()> wake,
                     pid_t child_pid, std::stop_token stop)
    : socket(std::move(connected_fd)), bridge_pid(child_pid),
      wake_ui(std::move(wake)) {
  init_connection(stop);
}
std::unique_ptr<Workspace>
Workspace::connect_fleet_peer(const std::string &local_socket_path,
                              const std::string &peer_id,
                              std::function<void()> wake,
                              std::stop_token stop) {
  if (stop.stop_requested())
    throw std::runtime_error("workspace interrupted");
  Fd fd = connect_workspace(local_socket_path);
  {
    std::stop_callback cancel(stop, [&] { shutdown(fd.fd, SHUT_RDWR); });
    auto deadline = Clock::now() + rpc_timeout;
    send_raw_until(fd.fd, Packet{{1}, FleetBind{peer_id}}, deadline);
    auto reply = receive_raw_until(fd.fd, deadline);
    if (reply.request_id.value != 1)
      throw Problem(ErrorCode::Invalid, "unexpected fleet bind reply ID");
    if (auto *err = std::get_if<ErrorResponse>(&reply.message))
      throw Problem(err->code, err->message);
    if (!std::holds_alternative<Ack>(reply.message))
      throw Problem(ErrorCode::Invalid, "expected Ack for FleetBind");
  }
  if (stop.stop_requested())
    throw std::runtime_error("workspace interrupted");
  return std::make_unique<Workspace>(std::move(fd), std::move(wake), -1, stop);
}
Workspace::~Workspace() { close_transport(); }

void Workspace::fail_transport(std::string reason) {
  {
    std::lock_guard lock(mutex);
    if (failure.empty())
      failure = std::move(reason);
  }
  shutdown(socket.fd, SHUT_RDWR);
  changed.notify_all();
}

void Workspace::interrupt() { fail_transport("workspace interrupted"); }

void Workspace::close_transport() {
  interrupt();
  if (reader.joinable())
    reader.join();
  socket = Fd{};
  if (bridge_pid > 0) {
    kill(bridge_pid, SIGTERM);
    // A custom bridge may ignore TERM. Bound its grace period even on exit.
    auto deadline = Clock::now() + std::chrono::milliseconds(100);
    while (Clock::now() < deadline) {
      auto rc = waitpid(bridge_pid, nullptr, WNOHANG);
      if (rc == bridge_pid || (rc < 0 && errno == ECHILD))
        return;
      std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    kill(bridge_pid, SIGKILL);
    while (waitpid(bridge_pid, nullptr, 0) < 0 && errno == EINTR) {}
  }
}
bool Workspace::healthy() const {
  std::lock_guard lock(mutex);
  return failure.empty();
}
std::string Workspace::error_text() const {
  std::lock_guard lock(mutex);
  return failure;
}
void Workspace::read_loop() {
  try {
    for (;;) {
      auto p = receive_packet(socket.fd);
      std::unique_lock lock(mutex);
      changed.wait(lock,
                   [&] { return packets.size() < 32 || !failure.empty(); });
      if (!failure.empty())
        return;
      bool notify =
          (!p.request_id.value ||
           (p.request_id.value & (scroll_request_bit | ping_request_bit))) &&
          !wake_pending;
      wake_pending |= notify;
      packets.push_back(std::move(p));
      lock.unlock();
      changed.notify_all();
      if (notify && wake_ui)
        wake_ui();
    }
  } catch (const std::exception &e) {
    {
      std::lock_guard lock(mutex);
      if (!failure.empty())
        return;
      failure = e.what();
    }
    changed.notify_all();
    if (wake_ui)
      wake_ui();
  }
}
Message Workspace::request(Message m) {
  if (auto *key = std::get_if<TerminalKeyEvent>(&m))
    reset_scroll(key->session_id);
  else if (auto *input = std::get_if<TerminalInputBytes>(&m))
    reset_scroll(input->session_id);
  else if (auto *paste = std::get_if<TerminalPaste>(&m))
    reset_scroll(paste->session_id);
  if (auto *blocks = std::get_if<TerminalBlocksRead>(&m)) {
    // Wheel events change row placement in the link overlay, but the command
    // blocks themselves can be reused until the terminal changes.
    auto sid = blocks->session_id;
    auto limit = blocks->max_blocks;
    auto sc = screens.find(sid);
    if (sc != screens.end()) {
      auto gen = sc->second.generation;
      auto it = block_cache.find(sid);
      if (it != block_cache.end() && it->second.generation == gen &&
          it->second.max_blocks == limit)
        return it->second.data;
      auto result = request_sync(std::move(m));
      block_cache[sid] = {gen, limit, std::get<TerminalBlocks>(result)};
      return result;
    }
  }
  return request_sync(std::move(m));
}
void Workspace::send_until(const Packet &packet, Deadline deadline) {
  auto bytes = encode(packet);
  size_t sent = 0;
  while (sent < bytes.size()) {
    auto remaining = deadline - Clock::now();
    if (remaining <= Clock::duration::zero()) {
      fail_transport("workspace send timed out");
      throw std::runtime_error(error_text());
    }
    auto n = send(socket.fd, bytes.data() + sent, bytes.size() - sent,
                  MSG_DONTWAIT | MSG_NOSIGNAL);
    if (n > 0) {
      sent += size_t(n);
      continue;
    }
    if (n < 0 && errno == EINTR)
      continue;
    if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
      pollfd pfd{socket.fd, POLLOUT, 0};
      auto ms = std::chrono::ceil<std::chrono::milliseconds>(remaining);
      if (poll(&pfd, 1, int(ms.count())) >= 0 || errno == EINTR)
        continue;
    }
    fail_transport("workspace send failed");
    throw std::runtime_error(error_text());
  }
}
Message Workspace::request_sync(Message m) {
  const auto deadline = Clock::now() + rpc_timeout;
  RequestId id{++serial};
  send_until({id, std::move(m)}, deadline);
  for (;;) {
    std::unique_lock lock(mutex);
    // Push traffic must not extend the deadline. Discard the connection on
    // timeout so a late reply cannot be consumed by a subsequent request.
    if (Clock::now() >= deadline ||
        !changed.wait_until(lock, deadline, [&] {
          return !packets.empty() || !failure.empty();
        })) {
      lock.unlock();
      fail_transport("workspace request timed out");
      throw std::runtime_error(error_text());
    }
    if (packets.empty())
      throw std::runtime_error(failure);
    auto p = std::move(packets.front());
    packets.pop_front();
    lock.unlock();
    changed.notify_all();
    if (!p.request_id.value) {
      apply(p.message);
      continue;
    }
    if (p.request_id.value & scroll_request_bit) {
      receive_scroll(p);
      continue;
    }
    if (p.request_id.value & ping_request_bit) {
      apply(p.message);
      continue;
    }
    if (p.request_id != id)
      throw std::runtime_error("unexpected reply ID");
    if (auto *err = std::get_if<ErrorResponse>(&p.message))
      throw Problem(err->code, err->message);
    return std::move(p.message);
  }
}
void Workspace::drain() {
  {
    std::lock_guard lock(mutex);
    wake_pending = false;
  }
  for (int i = 0; i < 128; ++i) {
    std::unique_lock lock(mutex);
    if (packets.empty()) {
      if (!failure.empty())
        throw std::runtime_error(failure);
      break;
    }
    auto p = std::move(packets.front());
    packets.pop_front();
    lock.unlock();
    changed.notify_all();
    if (p.request_id.value & scroll_request_bit)
      receive_scroll(p);
    else
      apply(p.message);
  }
  bool more = false;
  {
    std::lock_guard lock(mutex);
    more = !packets.empty() && !wake_pending;
    wake_pending |= more;
  }
  if (more && wake_ui)
    wake_ui();
  // RPC replies can interleave with pushes. Finish the second close here,
  // outside apply(), so there is only one outstanding request on this socket.
  for (auto it = waiting_for_exit.begin(); it != waiting_for_exit.end();) {
    auto sid = *it++;
    auto status = statuses.find(sid);
    if (status != statuses.end() && !status->second.alive)
      remove_exited_terminal(sid);
  }
  if (refresh_buffer) {
    buffer = std::get<BufferSnapshot>(request(BufferGet{buffer.buffer_id}));
    refresh_buffer = false;
  }
}
void Workspace::frame(TerminalFrame f) {
  auto sid = f.session_id;
  auto &slot = screens[sid];
  if (f.is_full_snapshot && (slot.cols != f.cols || slot.rows != f.rows ||
                             slot.active_screen != f.active_screen)) {
    scroll_caches.erase(sid);
    if (sid == screen.session_id)
      sync_active_history();
  }
  if (f.is_full_snapshot || slot.session_id != sid) {
    slot = std::move(f);
  } else if (f.generation > slot.generation) {
    slot.cursor = f.cursor;
    slot.active_screen = f.active_screen;
    slot.generation = f.generation;
    for (auto &row : f.changed)
      if (row.y < slot.changed.size())
        slot.changed[row.y] = std::move(row);
  }
  auto cache = scroll_caches.find(sid);
  if (cache != scroll_caches.end() && cache->second.valid &&
      !cache->second.wanted && cache->second.generation != slot.generation) {
    // Preserve sub-line input even when a busy live terminal updates between
    // two small wheel events.
    cache->second.valid = false;
    cache->second.rows.clear();
  }
  // After killing the selected PTY, a background frame must not claim focus.
  if (sid == screen.session_id || (!screen.session_id.value && !terminal_exited))
    screen = slot;
}
ConfigManifest Workspace::config_manifest() {
  return std::get<ConfigManifest>(config_request(ConfigManifestGet{}));
}
ConfigFileData Workspace::config_get(std::string relpath) {
  return std::get<ConfigFileData>(
      config_request(ConfigFileGet{std::move(relpath)}));
}
void Workspace::config_put(std::string relpath, uint64_t mtime_ms,
                           std::string content) {
  std::get<Ack>(config_request(
      ConfigFilePut{std::move(relpath), mtime_ms, std::move(content)}));
}
std::vector<TranscriptUpdate> Workspace::drain_transcript_updates() {
  return std::exchange(pending_transcript_updates, {});
}
void Workspace::send_ping() {
  if (!(server_capabilities & WireCapHeartbeat))
    return;
  RequestId id{ping_request_bit | ++serial};
  uint64_t nonce = ++ping_nonce;
  send_until({id, Ping{nonce, now_ms()}}, Clock::now() + rpc_timeout);
}
Message Workspace::config_request(Message m) {
  if (welcome.version < config_server_revision)
    throw Problem(ErrorCode::Version, "daemon does not support config sync");
  return request(std::move(m));
}
void Workspace::apply(Message &m) {
  // The reader schedules a UI wake for every batch containing a push.
  if (auto change = std::get_if<ConfigChanged>(&m)) {
    pending_config_changes.push_back(std::move(*change));
    return;
  }
  if (auto ws_up = std::get_if<WorkspaceStateUpdated>(&m))
    space_state = std::move(ws_up->state);
  else if (auto st = std::get_if<TerminalStatusUpdate>(&m)) {
    statuses[st->session_id] = *st;
    if (st->alive)
      observed_alive.insert(st->session_id);
    if (st->unread)
      unread.insert(st->session_id);
    else
      unread.erase(st->session_id);
    if (st->attention && st->session_id != screen.session_id)
      attention.insert(st->session_id);
    else if (!st->attention)
      attention.erase(st->session_id);
  } else if (auto a = std::get_if<AgentStatusUpdate>(&m)) {
    agent_statuses[a->session_id] = *a;
  } else if (auto p = std::get_if<PromptOpened>(&m))
    prompts.push_back(*p);
  else if (auto p = std::get_if<PromptResult>(&m))
    std::erase_if(prompts, [&](auto &v) {
      return p->prompt_id == v.prompt_id && p->prompt_epoch == v.prompt_epoch;
    });
  else if (auto a = std::get_if<AnnotationsUpdated>(&m)) {
    if (a->buffer_id == buffer.buffer_id)
      annotations = std::move(*a);
  } else if (auto n = std::get_if<NavigateEditor>(&m))
    navigation = *n;
  else if (auto d = std::get_if<BufferDiagnostics>(&m)) {
    if (d->buffer_id == buffer.buffer_id)
      diagnostics = std::move(*d);
  } else if (auto p = std::get_if<ProposalsUpdated>(&m)) {
    if (p->listing.buffer_id == buffer.buffer_id)
      proposals = std::move(p->listing);
  } else if (auto f = std::get_if<TerminalFrame>(&m)) {
    frame(std::move(*f));
  } else if (auto cf = std::get_if<CompactTerminalFrame>(&m)) {
    frame(unpack_frame(*cf));
  } else if (auto ev = std::get_if<EventSeqMarker>(&m)) {
    last_event_seq = ev->seq;
  } else if (auto pong = std::get_if<Pong>(&m)) {
    uint64_t now = now_ms();
    rtt_ms = now >= pong->sent_ms
                 ? uint32_t(std::min<uint64_t>(now - pong->sent_ms, UINT32_MAX))
                 : 0;
  } else if (auto tu = std::get_if<TranscriptUpdate>(&m)) {
    pending_transcript_updates.push_back(std::move(*tu));
  } else if (auto s = std::get_if<TerminalSignal>(&m)) {
    block_cache.erase(s->session_id);
    if (s->session_id != screen.session_id) {
      if (s->kind == SignalKind::Notification || s->kind == SignalKind::Bell)
        attention.insert(s->session_id);
    }
  } else if (auto u = std::get_if<BufferUpdated>(&m)) {
    if (auto it = buffers.find(u->buffer_id);
        it != buffers.end() && u->buffer_rev > it->second.buffer_rev &&
        u->buffer_rev.value == it->second.buffer_rev.value + 1 &&
        u->end_byte <= it->second.text.size() && u->start_byte <= u->end_byte) {
      it->second.text.replace(u->start_byte, u->end_byte - u->start_byte,
                              u->replacement_utf8);
      it->second.buffer_rev = u->buffer_rev;
      it->second.cursor_byte_offset = u->cursor_byte_offset;
      it->second.dirty = u->dirty;
    }
    if (u->buffer_id != buffer.buffer_id || u->buffer_rev <= buffer.buffer_rev)
      return;
    if (refresh_buffer || u->buffer_rev.value != buffer.buffer_rev.value + 1 ||
        u->end_byte > buffer.text.size() || u->start_byte > u->end_byte) {
      refresh_buffer = true;
      return;
    }
    buffer.text.replace(u->start_byte, u->end_byte - u->start_byte,
                        u->replacement_utf8);
    buffer.buffer_rev = u->buffer_rev;
    buffer.cursor_byte_offset = u->cursor_byte_offset;
    buffer.dirty = u->dirty;
    buffers[buffer.buffer_id] = buffer;
    // A save push omits the new path. Its empty range can also represent
    // a cursor move at byte zero. Apply the revision now for queued input.
    if (!u->dirty && !u->start_byte && !u->end_byte &&
        u->replacement_utf8.empty())
      refresh_buffer = true;
  } else if (auto l = std::get_if<LayoutUpdated>(&m))
    layout = l->layout;
  else if (auto e = std::get_if<TerminalExited>(&m)) {
    statuses[e->session_id].alive = false;
    statuses[e->session_id].exit_status =
        e->term_signal ? 128 + e->term_signal : e->exit_code;
    if (e->session_id == screen.session_id) {
      terminal_exited = true;
      notice = "Terminal exited (" + std::to_string(e->exit_code) + ")";
    }
  }
}
void Workspace::refresh_workspace() {
  space_state = std::get<WorkspaceState>(request(WorkspaceGet{}));
}
std::vector<TerminalSummary> Workspace::sessions() {
  // Zero-IPC snapshot served directly from daemon pushes & Welcome state!
  std::vector<TerminalSummary> out;
  out.reserve(statuses.size());
  for (const auto &[sid, st] : statuses) {
    TerminalSummary s{};
    s.session_id = sid;
    s.alive = st.alive;
    s.exit_status = st.exit_status;
    if (auto it = screens.find(sid); it != screens.end()) {
      s.cols = it->second.cols;
      s.rows = it->second.rows;
      s.generation = it->second.generation;
    }
    out.push_back(s);
  }
  return out;
}
void Workspace::terminal(SessionId id, bool visited) {
  TerminalFrame f;
  if (id.value)
    f = unpack_terminal_frame(request(TerminalAttach{id, {}}));
  else
    f = std::get<TerminalCreated>(request(TerminalCreate{})).frame;
  screen.session_id = f.session_id;
  frame(std::move(f));
  subscribed.insert(screen.session_id);

  auto listing = std::get<TerminalListing>(request(TerminalList{}));
  for (const auto &t : listing.terminals) {
    auto &st = statuses[t.session_id];
    st.session_id = t.session_id;
    st.alive = t.alive;
    st.exit_status = t.exit_status;
  }
  terminal_exited = std::none_of(
      listing.terminals.begin(), listing.terminals.end(), [&](const auto &t) {
        return t.session_id == screen.session_id && t.alive;
      });
  if (visited && !terminal_exited)
    clear_flags(screen.session_id);
  sync_active_history();
  last_cw = last_ch = 0;
}
SessionId Workspace::terminal_create(const std::string &cwd,
                                     const std::vector<std::string> &argv,
                                     uint16_t cols, uint16_t rows,
                                     bool select) {
  auto created = std::get<TerminalCreated>(
      request(TerminalCreate{cols, rows, cwd, argv}));
  auto sid = created.session_id;
  if (select)
    screen.session_id = sid;
  frame(std::move(created.frame));
  subscribed.insert(sid);
  observed_alive.insert(sid);
  unread.erase(sid);
  attention.erase(sid);
  statuses[sid] = {sid, false, false, true, -1};
  if (select) {
    terminal_exited = false;
    sync_active_history();
    last_cw = last_ch = 0;
  }
  return sid;
}
void Workspace::forget_terminal(SessionId sid) {
  scroll_caches.erase(sid);
  block_cache.erase(sid);
  waiting_for_exit.erase(sid);
  screens.erase(sid);
  statuses.erase(sid);
  agent_statuses.erase(sid);
  subscribed.erase(sid);
  unread.erase(sid);
  attention.erase(sid);
  last_sent_resize.erase(sid);
  if (screen.session_id == sid) {
    screen = {};
    history = {};
    scroll = last_cw = last_ch = 0;
    terminal_exited = true;
  }
}

void Workspace::remove_exited_terminal(SessionId sid) {
  try {
    std::get<Ack>(request(TerminalClose{sid, 0}));
  } catch (const Problem &p) {
    if (p.code != ErrorCode::Missing)
      throw;
  }
  forget_terminal(sid);
}

bool Workspace::kill_terminal(SessionId sid, int sig) {
  if (!sid.value)
    return false;
  try {
    std::get<Ack>(request(TerminalClose{sid, sig}));
    // The ACK covers both signalling a live child and removing an exited
    // session. Consult the daemon in case it exited before our request.
    auto list = std::get<TerminalListing>(request(TerminalList{}));
    auto it = std::find_if(list.terminals.begin(), list.terminals.end(),
                           [&](const auto &t) { return t.session_id == sid; });
    if (it == list.terminals.end())
      forget_terminal(sid);
    else if (!it->alive)
      remove_exited_terminal(sid);
    else
      waiting_for_exit.insert(sid);
    return true;
  } catch (const Problem &p) {
    if (p.code == ErrorCode::Missing)
      forget_terminal(sid);
    notice = p.what();
  } catch (const std::exception &e) {
    notice = e.what();
  }
  return false;
}

const TerminalFrame *Workspace::screen_for(SessionId id) {
  if (!id.value)
    return nullptr;
  auto it = screens.find(id);
  if (it != screens.end())
    return &it->second;
  try {
    auto f = unpack_terminal_frame(request(TerminalAttach{id, {}}));
    auto cur = screen.session_id;
    frame(std::move(f));
    if (cur.value && screens.contains(cur))
      screen = screens[cur];
    subscribed.insert(id);
    return &screens.at(id);
  } catch (...) {
    return nullptr;
  }
}
const BufferSnapshot *Workspace::buffer_for(BufferId id) {
  if (!id.value)
    return nullptr;
  auto it = buffers.find(id);
  if (it != buffers.end())
    return &it->second;
  try {
    auto b = std::get<BufferSnapshot>(request(BufferGet{id}));
    return &buffers.emplace(id, std::move(b)).first->second;
  } catch (...) {
    return nullptr;
  }
}
void Workspace::clear_flags(SessionId id) {
  unread.erase(id);
  attention.erase(id);
  if (statuses.contains(id)) {
    statuses[id].unread = false;
    statuses[id].attention = false;
  }
  try {
    request(TerminalClearFlags{id});
  } catch (...) {
  }
}
void Workspace::open(BufferId id, const std::string &path) {
  buffer = std::get<BufferSnapshot>(id.value ? request(BufferGet{id})
                                             : request(BufferOpen{path}));
  buffers[buffer.buffer_id] = buffer;
  annotations =
      std::get<AnnotationsUpdated>(request(AnnotationsRead{buffer.buffer_id}));
  diagnostics =
      std::get<BufferDiagnostics>(request(DiagnosticsRead{buffer.buffer_id}));
  proposals =
      std::get<ProposalListing>(request(BufferListProposals{buffer.buffer_id}));
  refresh_buffer = false;
}
void Workspace::edit(size_t start, size_t end, std::string text,
                     size_t cursor) {
  auto result = std::get<BufferEditResult>(
      request(BufferEdit{buffer.buffer_id, buffer.buffer_rev, start, end,
                         std::move(text), cursor}));
  if (refresh_buffer || !result.ok)
    open(buffer.buffer_id);
  if (!result.ok) {
    notice = "Buffer changed elsewhere. Edit again.";
  }
}
void Workspace::set_cursor(size_t cursor) {
  auto pos = std::get<BufferOffset>(
      request(BufferSetCursor{buffer.buffer_id, cursor}));
  buffer.cursor_byte_offset = pos.offset;
  buffers[buffer.buffer_id].cursor_byte_offset = pos.offset;
}
void Workspace::paste_terminal(SessionId sid, std::string utf8) {
  if (!sid.value || utf8.empty())
    return;
  request(TerminalPaste{sid, std::move(utf8)});
}
void Workspace::save(std::string path) {
  buffer = std::get<BufferSnapshot>(
      request(BufferSave{buffer.buffer_id, std::move(path)}));
  buffers[buffer.buffer_id] = buffer;
  refresh_buffer = false;
}
void Workspace::resize(int cols, int rows, int cw, int ch) {
  resize_session(screen.session_id, cols, rows, cw, ch);
}
void Workspace::claim_terminal_resize(SessionId id) {
  if (!id.value)
    last_sent_resize.clear();
  else
    last_sent_resize.erase(id);
}
void Workspace::resize_session(SessionId id, int cols, int rows, int cw,
                               int ch) {
  if (!id.value)
    return;
  if (id == screen.session_id && terminal_exited)
    return;
  if (auto st = statuses.find(id); st != statuses.end() && !st->second.alive)
    return;
  cols = std::clamp(cols, 1, 512);
  rows = std::clamp(rows, 1, std::min(512, 32768 / cols));
  SentResize want{uint16_t(cols), uint16_t(rows), uint16_t(cw), uint16_t(ch)};
  if (auto it = last_sent_resize.find(id);
      it != last_sent_resize.end() && it->second == want)
    return;
  auto *sc = screen_for(id);
  if (sc && sc->cols == want.cols && sc->rows == want.rows &&
      last_cw == want.cw && last_ch == want.ch) {
    last_sent_resize[id] = want;
    return;
  }
  try {
    request(TerminalResize{id, want.cols, want.rows, want.cw, want.ch});
  } catch (const Problem &) {
    return;
  }
  scroll_caches.erase(id);
  if (id == screen.session_id)
    sync_active_history();
  last_sent_resize[id] = want;
  if (id == screen.session_id) {
    last_cw = want.cw;
    last_ch = want.ch;
  }
}
bool Workspace::ScrollCache::covers(uint32_t offset, uint32_t height) const {
  if (!valid || offset > total)
    return false;
  auto first = total - offset;
  return first >= start &&
         size_t(first - start) + std::min(offset, height) <= rows.size();
}
uint32_t Workspace::scroll_for(SessionId sid) const {
  auto it = scroll_caches.find(sid);
  return it == scroll_caches.end() ? 0 : it->second.shown;
}
std::span<const Row> Workspace::history_for(SessionId sid) const {
  auto it = scroll_caches.find(sid);
  if (it == scroll_caches.end() || !it->second.shown)
    return {};
  const auto &c = it->second;
  auto first = c.total - c.shown;
  return std::span(c.rows).subspan(
      first - c.start, std::min<uint32_t>(c.shown, screens.at(sid).rows));
}
void Workspace::sync_active_history() {
  scroll = scroll_for(screen.session_id);
  history = history_for(screen.session_id);
}
void Workspace::reset_scroll(SessionId sid) {
  auto it = scroll_caches.find(sid);
  if (it == scroll_caches.end())
    return;
  auto &c = it->second;
  c.shown = c.wanted = 0;
  c.remainder = 0;
  c.pending = {}; // A late read must not reopen a viewport closed by typing.
  if (c.generation != screens.at(sid).generation) {
    c.valid = false;
    c.rows.clear(); // Keep the last total as a hint for the next tail read.
  }
  if (sid == screen.session_id)
    sync_active_history();
}
void Workspace::scroll_terminal(SessionId sid, double lines) {
  if (!screens.contains(sid) || !std::isfinite(lines) || lines == 0)
    return;
  auto &c = scroll_caches[sid];
  double delta =
      std::clamp(c.remainder + lines, -double(UINT32_MAX), double(UINT32_MAX));
  auto whole = int64_t(delta);
  c.remainder = delta - whole;
  if ((!c.wanted && delta < 0) || (c.valid && c.wanted == c.total && delta > 0))
    c.remainder = 0;
  if (!whole)
    return;
  c.wanted = uint32_t(std::clamp<int64_t>(int64_t(c.wanted) + whole, 0,
                                          c.valid ? c.total : UINT32_MAX));
  if (!c.wanted) {
    reset_scroll(sid);
    return;
  }
  update_scroll(sid, c, whole > 0 ? 1 : -1);
}
void Workspace::update_scroll(SessionId sid, ScrollCache &c, int direction) {
  const auto &frame = screens.at(sid);
  // The wire request can ask for 512, but the daemon also limits each reply
  // to 32768 cells. Plan the start so even a wide PTY gets the entire viewport.
  const auto chunk =
      std::min(scroll_chunk, 32768u / std::max<unsigned>(1, frame.cols));
  const auto want = std::min(c.wanted, c.total);
  const auto first = c.total - want;
  const auto end = first + std::min<unsigned>(frame.rows, want);
  const auto cached_end = c.start + c.rows.size();
  const bool hit = c.covers(want, frame.rows);
  if (hit) {
    c.shown = want;
    if (sid == screen.session_id)
      sync_active_history();
  }
  if (c.pending.value || !c.wanted)
    return;
  uint32_t start;
  bool older =
      hit && direction > 0 && c.start && first - c.start <= prefetch_margin;
  bool newer = hit && direction < 0 && cached_end < c.total &&
               cached_end - end <= prefetch_margin;
  if (hit && !older && !newer)
    return;
  if (!hit || c.generation != frame.generation) {
    auto before = (chunk - std::min<unsigned>(frame.rows, chunk)) / 2;
    start = std::min(first > before ? first - before : 0,
                     c.total > chunk ? c.total - chunk : 0);
  } else if (older) {
    start = c.start > chunk ? c.start - chunk : 0;
  } else {
    start = uint32_t(cached_end);
  }
  RequestId id{scroll_request_bit | ++serial};
  send_until({id, TerminalScrollbackRead{sid, start, scroll_chunk}},
             Clock::now() + rpc_timeout);
  ++scroll_rpc_count;
  c.pending = id;
  c.fetch_start = start;
  c.fetch_generation = frame.generation;
}
void Workspace::receive_scroll(Packet &packet) {
  auto it = std::find_if(scroll_caches.begin(), scroll_caches.end(),
                         [&](const auto &entry) {
                           return entry.second.pending == packet.request_id;
                         });
  if (it == scroll_caches.end())
    return; // Resized or retired while in flight.
  auto &[sid, c] = *it;
  c.pending = {};
  auto *reply = std::get_if<ScrollbackRows>(&packet.message);
  if (!reply || reply->session_id != sid) {
    if (auto *err = std::get_if<ErrorResponse>(&packet.message))
      notice = err->message;
    c.wanted = c.shown;
    return;
  }
  const auto &frame = screens.at(sid);
  auto start = c.fetch_start;
  auto end = start + reply->rows.size();
  auto cached_end = c.start + c.rows.size();
  auto total = uint32_t(std::min<uint64_t>(reply->total, UINT32_MAX));
  // While browsing history, pin the top row if additional output appended
  // since the last read. At the live edge a new scroll starts from the new
  // tail.
  auto anchored = c.wanted;
  if (c.valid && anchored && total > c.total)
    anchored += total - c.total;
  anchored = std::min(anchored, total);
  bool merge = c.valid && c.generation == c.fetch_generation &&
               c.fetch_generation == frame.generation && c.total == total &&
               start <= cached_end && end >= c.start;
  if (!merge && c.covers(c.wanted, frame.rows) &&
      (total - anchored < start ||
       total - anchored + std::min<uint32_t>(anchored, frame.rows) > end)) {
    // Output or a direction reversal overtook a speculative read. Keep the
    // displayed snapshot until a request can replace its whole viewport.
    return;
  }
  c.wanted = anchored;
  if (!merge) {
    c.start = start;
    c.rows = std::move(reply->rows);
    c.shown = 0;
  } else {
    auto incoming = std::make_move_iterator(reply->rows.begin());
    bool prepend = start < c.start;
    if (end > cached_end)
      c.rows.insert(c.rows.end(), incoming + (cached_end - start),
                    std::make_move_iterator(reply->rows.end()));
    if (prepend) {
      c.rows.insert(c.rows.begin(), incoming, incoming + (c.start - start));
      c.start = start;
    }
    // Bound both the row count and the number of cells kept for wide PTYs.
    auto limit = std::min(scroll_limit,
                          8 * (32768u / std::max<unsigned>(1, frame.cols)));
    if (c.rows.size() > limit) {
      if (prepend)
        c.rows.resize(limit);
      else {
        auto trim = c.rows.size() - limit;
        c.rows.erase(c.rows.begin(), c.rows.begin() + trim);
        c.start += trim;
      }
    }
  }
  c.total = total;
  c.generation = c.fetch_generation;
  c.valid = true;
  if (!c.covers(c.shown, frame.rows))
    c.shown = 0;
  if (sid == screen.session_id)
    sync_active_history();
  if (c.wanted)
    update_scroll(sid, c, 0);
  else
    reset_scroll(sid);
}
} // namespace side2::ui
