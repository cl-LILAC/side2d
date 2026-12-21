#include "daemon/holder.hpp"
#include "daemon/log.hpp"
#include "daemon/self_exe.hpp"
#include <algorithm>
#include <array>
#include <chrono>
#include <cstring>
#include <fcntl.h>
#include <filesystem>
#include <map>
#include <poll.h>
#include <signal.h>
#include <sys/epoll.h>
#include <sys/file.h>
#include <sys/signalfd.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <sys/wait.h>
#include <unistd.h>

namespace side2 {
namespace {

uint64_t holder_now_ms() {
  using namespace std::chrono;
  return uint64_t(
      duration_cast<milliseconds>(steady_clock::now().time_since_epoch())
          .count());
}

constexpr size_t kPtyDrainBudget = 512 * 1024;
constexpr uint64_t kHolderFrameIntervalMs = 16;
constexpr uint64_t kResizeSettleMs = 45;
constexpr uint64_t kConnectRetryDeadlineMs = 250;
constexpr uint64_t kLegacyRefusedRetryMs = 25;
constexpr uint64_t kHandshakeTimeoutMs = 500;
constexpr uint64_t kSpawnHandshakeTimeoutMs = 2000;

void set_socket_timeouts(int fd, uint64_t timeout_ms) {
  timeval tv{};
  tv.tv_sec = time_t(timeout_ms / 1000);
  tv.tv_usec = suseconds_t((timeout_ms % 1000) * 1000);
  (void)setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof tv);
  (void)setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof tv);
}

enum class LockProbe {
  LockedByLiveHolder,
  NotPresent,
  UnlockedStale,
  Error,
};

LockProbe probe_and_lock_holder_lock(const std::string &lock_path,
                                     Fd &held_lock) {
  int raw = -1;
  do {
    raw = open(lock_path.c_str(), O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
  } while (raw < 0 && errno == EINTR);
  if (raw < 0) {
    if (errno == ENOENT)
      return LockProbe::NotPresent;
    return LockProbe::Error;
  }
  Fd f(raw);
  int r = -1;
  do {
    r = flock(f.fd, LOCK_EX | LOCK_NB);
  } while (r < 0 && errno == EINTR);
  if (r < 0) {
    if (errno == EWOULDBLOCK || errno == EAGAIN)
      return LockProbe::LockedByLiveHolder;
    return LockProbe::Error;
  }
  struct stat fst {}, lst {};
  if (fstat(f.fd, &fst) != 0 || lstat(lock_path.c_str(), &lst) != 0 ||
      fst.st_dev != lst.st_dev || fst.st_ino != lst.st_ino) {
    return LockProbe::Error;
  }
  held_lock = std::move(f);
  return LockProbe::UnlockedStale;
}

enum class ConnectOutcome {
  Connected,
  TransientFailure,
  ConfirmedDead,
};

ConnectOutcome connect_holder_socket(const std::string &sock_path, Fd &out_fd,
                                     std::string *reason = nullptr) {
  auto set_reason = [&](std::string msg) {
    if (reason)
      *reason = std::move(msg);
  };
  auto addr = address(sock_path);
  const std::string lock_path = sock_path + ".lock";
  const uint64_t deadline = holder_now_ms() + kConnectRetryDeadlineMs;
  bool retried_legacy_refused = false;

  for (;;) {
    // A paused owner can fill its listen queue. Keep connect within the
    // retry deadline too, including subsequent attempts on that same socket.
    Fd s(socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0));
    if (s.fd < 0) {
      set_reason(std::string("socket failed: ") + std::strerror(errno));
      return ConnectOutcome::TransientFailure;
    }
    if (connect(s.fd, (sockaddr *)&addr, sizeof addr) == 0) {
      out_fd = std::move(s);
      return ConnectOutcome::Connected;
    }
    int err = errno;
    if (err == EINTR || err == EAGAIN || err == EWOULDBLOCK) {
      uint64_t now = holder_now_ms();
      if (now >= deadline) {
        set_reason(std::string("connect transient timeout: ") +
                   std::strerror(err));
        return ConnectOutcome::TransientFailure;
      }
      if (err != EINTR) {
        uint64_t sleep_ms = std::min<uint64_t>(10, deadline - now);
        usleep(useconds_t(sleep_ms * 1000));
      }
      continue;
    }
    if (err == ECONNREFUSED || err == ENOENT) {
      Fd held_lock;
      LockProbe probe = probe_and_lock_holder_lock(lock_path, held_lock);
      if (probe == LockProbe::LockedByLiveHolder) {
        set_reason(std::string("connect failed: ") + std::strerror(err) +
                   " (holder lock active)");
        return ConnectOutcome::TransientFailure;
      }
      if (probe == LockProbe::Error) {
        set_reason(std::string("connect failed: ") + std::strerror(err) +
                   " (holder lock check indeterminate)");
        return ConnectOutcome::TransientFailure;
      }
      if (probe == LockProbe::UnlockedStale) {
        if (err == ECONNREFUSED)
          unlink(sock_path.c_str());
        unlink(lock_path.c_str());
        set_reason(std::string("stale holder removed: ") + std::strerror(err));
        return ConnectOutcome::ConfirmedDead;
      }
      if (err == ENOENT) {
        set_reason("holder socket gone (ENOENT)");
        return ConnectOutcome::ConfirmedDead;
      }
      // Legacy holder without .lock file: confirm persistent ECONNREFUSED
      // after a brief retry before unlinking.
      if (!retried_legacy_refused) {
        retried_legacy_refused = true;
        uint64_t now = holder_now_ms();
        if (now < deadline) {
          uint64_t sleep_ms =
              std::min<uint64_t>(kLegacyRefusedRetryMs, deadline - now);
          usleep(useconds_t(sleep_ms * 1000));
          continue;
        }
      }
      unlink(sock_path.c_str());
      set_reason("stale legacy holder removed (ECONNREFUSED)");
      return ConnectOutcome::ConfirmedDead;
    }
    // Never unlink sock_path on non-stale / transient errors (EACCES, EPERM,
    // ENOMEM, EMFILE, ENFILE, etc.).
    set_reason(std::string("connect failed: ") + std::strerror(err));
    return ConnectOutcome::TransientFailure;
  }
}

void write_all_blocking(int fd, std::span<const uint8_t> data,
                        uint64_t deadline_ms = 0) {
  while (!data.empty()) {
    auto n = send(fd, data.data(), data.size(), MSG_NOSIGNAL);
    if (n < 0 && errno == EINTR) {
      if (deadline_ms && holder_now_ms() >= deadline_ms)
        throw Problem(ErrorCode::Io, "holder write timeout");
      continue;
    }
    if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
      int wait_ms = 2000;
      if (deadline_ms) {
        uint64_t now = holder_now_ms();
        if (now >= deadline_ms)
          throw Problem(ErrorCode::Io, "holder write timeout");
        wait_ms = int(std::min<uint64_t>(deadline_ms - now, 2000));
      }
      pollfd p{fd, POLLOUT, 0};
      int r = poll(&p, 1, wait_ms);
      if (r < 0 && errno == EINTR)
        continue;
      if (r <= 0)
        throw Problem(ErrorCode::Io, "holder write timeout");
      continue;
    }
    if (n <= 0)
      throw Problem(ErrorCode::Io, "holder write failed");
    data = data.subspan(size_t(n));
  }
}

void read_exact_blocking(int fd, std::span<uint8_t> dst,
                         uint64_t deadline_ms = 0) {
  while (!dst.empty()) {
    auto n = recv(fd, dst.data(), dst.size(), 0);
    if (n < 0 && errno == EINTR) {
      if (deadline_ms && holder_now_ms() >= deadline_ms)
        throw Problem(ErrorCode::Io, "holder read timeout");
      continue;
    }
    if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
      int wait_ms = 2500;
      if (deadline_ms) {
        uint64_t now = holder_now_ms();
        if (now >= deadline_ms)
          throw Problem(ErrorCode::Io, "holder read timeout");
        wait_ms = int(std::min<uint64_t>(deadline_ms - now, 2500));
      }
      pollfd p{fd, POLLIN, 0};
      int r = poll(&p, 1, wait_ms);
      if (r < 0 && errno == EINTR)
        continue;
      if (r <= 0)
        throw Problem(ErrorCode::Io, "holder read timeout");
      continue;
    }
    if (n <= 0)
      throw Problem(ErrorCode::Io, "holder disconnected");
    dst = dst.subspan(size_t(n));
  }
}

Packet read_packet_blocking(int fd, uint64_t deadline_ms = 0) {
  uint8_t prefix[4];
  read_exact_blocking(fd, prefix, deadline_ms);
  Bytes payload(payload_size(prefix));
  read_exact_blocking(fd, payload, deadline_ms);
  return decode(payload);
}

// ---------- Detached holder process (`side2d hold`) ----------

class HolderServer {
  std::string sock_path;
  std::string lock_path;
  Fd lock_fd, listener, loop, signals;
  std::unique_ptr<Terminal> term;
  bool bound{}, running{true};
  std::optional<TerminalExited> exited;

  Fd client;
  Bytes incoming;
  std::deque<Bytes> outgoing;
  size_t out_offset{};
  bool dirty_{};
  uint64_t last_publish_ms_{};
  uint64_t next_publish_ms_{};
  uint64_t resize_settle_until_ms_{};

  void watch(int fd, uint32_t events, int op = EPOLL_CTL_MOD) {
    epoll_event e{};
    e.events = events;
    e.data.fd = fd;
    sys_check(epoll_ctl(loop.fd, op, fd, &e) == 0, "holder epoll_ctl");
  }

  void arm_client() {
    if (client.fd >= 0)
      watch(client.fd,
            EPOLLIN | EPOLLRDHUP | (!outgoing.empty() ? EPOLLOUT : 0u));
  }

  void arm_pty() {
    if (term && term->master.fd >= 0)
      watch(term->master.fd, EPOLLIN | (term->wants_write() ? EPOLLOUT : 0u));
  }

  void enqueue(Packet pkt) {
    if (client.fd < 0)
      return;
    // Keep holder outbound queue bounded (16 MiB)
    size_t queued = 0;
    for (auto &b : outgoing)
      queued += b.size();
    auto bytes = encode(pkt);
    if (queued + bytes.size() > 16 * 1024 * 1024) {
      drop_client();
      return;
    }
    bool first = outgoing.empty();
    outgoing.push_back(std::move(bytes));
    if (first)
      arm_client();
  }

  void drop_client() {
    if (client.fd >= 0) {
      epoll_ctl(loop.fd, EPOLL_CTL_DEL, client.fd, nullptr);
      client = Fd{};
    }
    incoming.clear();
    outgoing.clear();
    out_offset = 0;
  }

  void publish_signals_only() {
    for (auto &update : term->take_osc_updates())
      enqueue({{}, std::move(update)});
    for (auto &s : term->take_signals()) {
      enqueue({{}, std::move(s)});
    }
  }

  void publish_term(bool force = false) {
    if (auto frame = term->capture(force)) {
      enqueue({{}, std::move(*frame)});
      dirty_ = false;
      last_publish_ms_ = holder_now_ms();
      next_publish_ms_ = 0;
    } else if (!term->is_render_held(holder_now_ms())) {
      dirty_ = false;
      next_publish_ms_ = 0;
    }
    publish_signals_only();
    if (term->take_agent_status_changed()) {
      enqueue({{}, term->current_agent_status()});
    }
  }

  void finish_if_ready() {
    if (term->master.fd >= 0 || !exited)
      return;
    term->summary.alive = false;
    term->summary.exit_status =
        exited->term_signal ? 128 + exited->term_signal : exited->exit_code;
    term->mark_exited();
    enqueue({{}, *exited});
    if (term->take_agent_status_changed())
      enqueue({{}, term->current_agent_status()});
  }

  void handle_packet(Packet &pkt) {
    bool wants_reply = pkt.request_id.value != 0;
    Message reply = Ack{};
    try {
      reply = std::visit(
          [&]<class T>(T &m) -> Message {
            if constexpr (std::is_same_v<T, TerminalList>) {
              return TerminalListing{{term->summary}};
            } else if constexpr (std::is_same_v<T, TerminalAttach>) {
              if (dirty_ && !term->is_render_held(holder_now_ms())) {
                if (term->capture(false)) {
                  last_publish_ms_ = holder_now_ms();
                }
                dirty_ = false;
                next_publish_ms_ = 0;
              }
              // Send a known push before the attach reply. A restarted daemon
              // never sends an unknown submit opcode to a legacy holder.
              enqueue({{}, ServerCapabilities{WireCapAgentSubmit | WireCapAgentPromptV2,
                                               0, 0, false}});
              auto frame = term->attach(m.last_seen_generation);
              return frame;
            } else if constexpr (std::is_same_v<T, AgentSubmit>) {
              if (dirty_ && !term->is_render_held(holder_now_ms()))
                publish_term(false);
              if (dirty_)
                throw Problem(ErrorCode::Invalid, "pending terminal update");
              term->submit_agent(m);
              return Ack{};
            } else if constexpr (std::is_same_v<T, TerminalInputBytes>) {
              term->queue(m.bytes);
              term->flush();
              arm_pty();
              return Ack{};
            } else if constexpr (std::is_same_v<T, TerminalKeyEvent>) {
              term->key(m);
              term->flush();
              arm_pty();
              return Ack{};
            } else if constexpr (std::is_same_v<T, TerminalPaste>) {
              term->paste(m.utf8);
              term->flush();
              arm_pty();
              return Ack{};
            } else if constexpr (std::is_same_v<T, TerminalResize>) {
              term->resize(m);
              publish_term(true);
              resize_settle_until_ms_ = holder_now_ms() + kResizeSettleMs;
              return Ack{};
            } else if constexpr (std::is_same_v<T, TerminalBlocksRead>) {
              return term->blocks(m.max_blocks);
            } else if constexpr (std::is_same_v<T, TerminalScrollbackRead>) {
              return term->history(m);
            } else if constexpr (std::is_same_v<T, AgentReport>) {
              term->apply_agent_report(m);
              if (term->take_agent_status_changed())
                enqueue({{}, term->current_agent_status()});
              return term->current_agent_status();
            } else if constexpr (std::is_same_v<T, TerminalSessionRegister>) {
              term->set_agent_identity(m.harness, m.external_session_id);
              if (term->take_agent_status_changed())
                enqueue({{}, term->current_agent_status()});
              return Ack{};
            } else if constexpr (std::is_same_v<T, TerminalClose>) {
              if (m.signal == -1) {
                running = false;
                return Ack{};
              }
              if (term->summary.alive) {
                term->send_signal(m.signal ? m.signal : SIGHUP);
              } else {
                running = false;
              }
              return Ack{};
            } else {
              throw Problem(ErrorCode::Invalid, "unsupported holder request");
            }
          },
          pkt.message);
    } catch (const Problem &e) {
      reply = ErrorResponse{e.code, e.what()};
    } catch (const std::exception &e) {
      reply = ErrorResponse{ErrorCode::Io, e.what()};
    }
    if (wants_reply) {
      enqueue({pkt.request_id, std::move(reply)});
    }
    // After an attach, immediately push current agent status and exit state
    if (std::holds_alternative<TerminalAttach>(pkt.message)) {
      enqueue({{}, term->current_agent_status()});
      if (!term->summary.alive && exited)
        enqueue({{}, *exited});
    }
  }

  void read_client() {
    uint8_t buf[16384];
    bool eof = false;
    for (;;) {
      auto n = recv(client.fd, buf, sizeof buf, 0);
      if (n < 0 && errno == EINTR)
        continue;
      if (n < 0 && errno == EAGAIN)
        break;
      if (n <= 0) {
        eof = true;
        break;
      }
      incoming.insert(incoming.end(), buf, buf + n);
    }
    size_t offset = 0;
    try {
      while (running && incoming.size() - offset >= 4) {
        uint32_t size = payload_size({incoming.data() + offset, 4});
        if (incoming.size() - offset - 4 < size)
          break;
        auto pkt = decode({incoming.data() + offset + 4, size});
        offset += 4 + size;
        handle_packet(pkt);
      }
    } catch (...) {
      drop_client();
      return;
    }
    if (offset)
      incoming.erase(incoming.begin(), incoming.begin() + offset);
    if (eof)
      drop_client();
  }

  void write_client() {
    while (!outgoing.empty()) {
      auto &b = outgoing.front();
      auto n = send(client.fd, b.data() + out_offset, b.size() - out_offset,
                    MSG_NOSIGNAL);
      if (n < 0 && errno == EINTR)
        continue;
      if (n < 0 && errno == EAGAIN)
        break;
      if (n <= 0) {
        drop_client();
        return;
      }
      out_offset += size_t(n);
      if (out_offset == b.size()) {
        out_offset = 0;
        outgoing.pop_front();
      }
    }
    arm_client();
  }

  void accept_client() {
    Fd s(accept4(listener.fd, nullptr, nullptr, SOCK_NONBLOCK | SOCK_CLOEXEC));
    if (s.fd < 0)
      return;
    if (!peer_is(s.fd, geteuid()))
      return;
    drop_client();
    client = std::move(s);
    watch(client.fd, EPOLLIN | EPOLLRDHUP, EPOLL_CTL_ADD);
  }

  void handle_pty(uint32_t events) {
    if (events & (EPOLLIN | EPOLLHUP | EPOLLERR)) {
      uint8_t buf[65536];
      size_t total_read = 0;
      bool hit_eof = false;
      while (total_read < kPtyDrainBudget) {
        auto n = read(term->master.fd, buf, sizeof buf);
        if (n > 0) {
          term->feed({buf, size_t(n)});
          total_read += size_t(n);
          continue;
        }
        if (n < 0 && errno == EINTR)
          continue;
        if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK))
          break;
        hit_eof = true;
        break;
      }
      if (hit_eof) {
        if (total_read > 0 || dirty_)
          publish_term(true);
        epoll_ctl(loop.fd, EPOLL_CTL_DEL, term->master.fd, nullptr);
        term->master = Fd{};
        finish_if_ready();
        return;
      }
      if (total_read > 0) {
        dirty_ = true;
        publish_signals_only();
        uint64_t now = holder_now_ms();
        if (term->is_render_held(now)) {
          next_publish_ms_ = term->render_hold_deadline_ms();
        } else if (now < resize_settle_until_ms_) {
          next_publish_ms_ = total_read >= kPtyDrainBudget
                                 ? resize_settle_until_ms_
                                 : std::min(resize_settle_until_ms_,
                                            now + kHolderFrameIntervalMs);
        } else if (last_publish_ms_ > 0 &&
                   now < last_publish_ms_ + kHolderFrameIntervalMs) {
          next_publish_ms_ = last_publish_ms_ + kHolderFrameIntervalMs;
        } else {
          publish_term(false);
        }
      }
    }
    if (events & EPOLLOUT)
      term->flush();
    arm_pty();
  }

  void handle_signal() {
    signalfd_siginfo s{};
    if (read(signals.fd, &s, sizeof s) != sizeof s)
      return;
    if (s.ssi_signo != SIGCHLD) {
      running = false;
      return;
    }
    int status{};
    pid_t pid;
    while ((pid = waitpid(-1, &status, WNOHANG)) > 0) {
      if (term && term->pid == pid) {
        term->pid = -1;
        exited = TerminalExited{term->summary.session_id,
                                WIFEXITED(status) ? WEXITSTATUS(status) : -1,
                                WIFSIGNALED(status) ? WTERMSIG(status) : 0};
        finish_if_ready();
      }
    }
  }

public:
  HolderServer(std::string path, SessionId id, const TerminalCreate &args,
               DaemonId did, const std::string &daemon_sock)
      : sock_path(std::move(path)) {
    sigset_t mask;
    sigemptyset(&mask);
    for (int sig : {SIGTERM, SIGINT, SIGCHLD, SIGPIPE})
      sigaddset(&mask, sig);
    sys_check(sigprocmask(SIG_BLOCK, &mask, nullptr) == 0, "holder sigmask");
    signals = Fd(signalfd(-1, &mask, SFD_CLOEXEC | SFD_NONBLOCK));
    loop = Fd(epoll_create1(EPOLL_CLOEXEC));
    sys_check(signals.fd >= 0 && loop.fd >= 0, "holder epoll/signalfd");

    auto addr = address(sock_path);
    private_directory(std::filesystem::path(sock_path).parent_path().string());
    lock_path = sock_path + ".lock";
    lock_fd = lock_file(lock_path);
    try {
      unlink(sock_path.c_str());

      term = std::make_unique<Terminal>(id, args, did, daemon_sock);

      listener =
          Fd(socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0));
      sys_check(listener.fd >= 0, "holder socket");
      sys_check(bind(listener.fd, (sockaddr *)&addr, sizeof addr) == 0,
                "holder bind");
      bound = true;
      sys_check(chmod(sock_path.c_str(), 0600) == 0 &&
                    listen(listener.fd, 4) == 0,
                "holder listen");

      watch(listener.fd, EPOLLIN, EPOLL_CTL_ADD);
      watch(signals.fd, EPOLLIN, EPOLL_CTL_ADD);
      watch(term->master.fd, EPOLLIN, EPOLL_CTL_ADD);
    } catch (...) {
      if (bound)
        unlink(sock_path.c_str());
      if (lock_fd.fd >= 0)
        unlink(lock_path.c_str());
      throw;
    }
  }

  ~HolderServer() {
    if (bound)
      unlink(sock_path.c_str());
    if (lock_fd.fd >= 0)
      unlink(lock_path.c_str());
  }

  int next_timeout_ms() const {
    uint64_t soonest = UINT64_MAX;
    if (dirty_ && next_publish_ms_ > 0)
      soonest = std::min(soonest, next_publish_ms_);
    if (term) {
      if (uint64_t hold_dl = term->render_hold_deadline_ms(); hold_dl > 0)
        soonest = std::min(soonest, hold_dl);
    }
    if (soonest == UINT64_MAX)
      return -1;
    uint64_t now = holder_now_ms();
    if (soonest <= now)
      return 0;
    return int(std::min<uint64_t>(soonest - now, 1000));
  }

  void run() {
    std::array<epoll_event, 16> events;
    while (running) {
      int n = epoll_wait(loop.fd, events.data(), events.size(),
                         next_timeout_ms());
      if (n < 0 && errno == EINTR)
        continue;
      if (n < 0)
        break;
      for (int i = 0; i < n && running; ++i) {
        int efd = events[i].data.fd;
        auto flags = events[i].events;
        if (efd == listener.fd)
          accept_client();
        else if (efd == signals.fd)
          handle_signal();
        else if (term && term->master.fd >= 0 && efd == term->master.fd)
          handle_pty(flags);
        else if (client.fd >= 0 && efd == client.fd) {
          if (flags & (EPOLLIN | EPOLLRDHUP))
            read_client();
          if (client.fd >= 0 && (flags & EPOLLOUT))
            write_client();
          if (client.fd >= 0 && (flags & (EPOLLHUP | EPOLLERR)))
            drop_client();
        }
      }
      if (running && term && dirty_) {
        uint64_t now = holder_now_ms();
        if (!term->is_render_held(now) &&
            (next_publish_ms_ == 0 || now >= next_publish_ms_)) {
          publish_term(false);
        } else if (term->is_render_held(now)) {
          next_publish_ms_ = term->render_hold_deadline_ms();
        }
      }
    }
  }
};

} // namespace

int side2_hold_main(int argc, char **argv) {
  try {
    std::string sock_path, cwd, daemon_sock;
    SessionId sid{1};
    DaemonId did{1};
    uint16_t cols = 80, rows = 24;
    std::vector<std::string> cmd;
    for (int i = 1; i < argc; ++i) {
      std::string_view opt = argv[i];
      if (opt == "--") {
        for (int j = i + 1; j < argc; ++j)
          cmd.emplace_back(argv[j]);
        break;
      }
      if (i + 1 >= argc)
        throw std::runtime_error("missing value for " + std::string(opt));
      if (opt == "--socket")
        sock_path = argv[++i];
      else if (opt == "--id")
        sid.value = std::stoull(argv[++i]);
      else if (opt == "--cols")
        cols = uint16_t(std::stoul(argv[++i]));
      else if (opt == "--rows")
        rows = uint16_t(std::stoul(argv[++i]));
      else if (opt == "--cwd")
        cwd = argv[++i];
      else if (opt == "--daemon-id")
        did.value = std::stoull(argv[++i]);
      else if (opt == "--daemon-sock")
        daemon_sock = argv[++i];
      else
        throw std::runtime_error("unknown hold option: " + std::string(opt));
    }
    if (sock_path.empty())
      throw std::runtime_error("side2d hold requires --socket");
    TerminalCreate create{cols, rows, cwd, std::move(cmd)};
    HolderServer srv(sock_path, sid, create, did, daemon_sock);
    srv.run();
    return 0;
  } catch (const std::exception &e) {
    SIDE2_LOG_ERROR("holder", "side2d hold: " << e.what());
    return 1;
  }
}

// ---------- Daemon-side HeldTerminal proxy ----------

HeldTerminal::HeldTerminal(std::unique_ptr<Terminal> local)
    : local_(std::move(local)) {
  summary = local_->summary;
  created_at_ms = local_->created_at_ms;
  last_activity_ms = local_->last_activity_ms;
  agent_status_ = local_->current_agent_status();
  fd = Fd(local_->master.fd);
}

namespace {
constexpr size_t kHolderOutLimit = 16 * 1024 * 1024;
void validate_dimensions(uint16_t cols, uint16_t rows) {
  if (!cols || !rows || cols > 512 || rows > 512 ||
      uint32_t(cols) * rows > 32768)
    throw Problem(ErrorCode::Limit, "invalid terminal dimensions");
}
} // namespace

void HeldTerminal::init_connected_holder(Fd conn,
                                         uint64_t handshake_timeout_ms) {
  fd = std::move(conn);
  incoming_.clear();
  outgoing_.clear();
  out_offset_ = 0;
  out_bytes_ = 0;
  pushes_.clear();
  deferred_replies_.clear();

  // Bound initial sync handshake with SO_RCVTIMEO/SO_SNDTIMEO and an overall
  // deadline so a hung holder cannot stall daemon startup indefinitely.
  set_socket_timeouts(fd.fd, handshake_timeout_ms);
  const uint64_t deadline = holder_now_ms() + handshake_timeout_ms;
  auto listing = std::get<TerminalListing>(sync_rpc(TerminalList{}, deadline));
  if (listing.terminals.size() != 1 ||
      listing.terminals.front().session_id != summary.session_id)
    throw Problem(ErrorCode::Io, "holder session identity mismatch");
  summary = listing.terminals.front();
  screen_ = std::get<TerminalFrame>(
      sync_rpc(TerminalAttach{summary.session_id, {0}}, deadline));
  if (screen_.session_id != summary.session_id)
    throw Problem(ErrorCode::Io, "holder snapshot identity mismatch");
  summary.generation = screen_.generation;
  ring_.clear();
  ring_.push_back(screen_);
  set_socket_timeouts(fd.fd, 0);
  // Drain any immediately queued pushes (e.g. initial AgentStatusUpdate)
  sys_check(fcntl(fd.fd, F_SETFL, O_NONBLOCK) == 0, "holder nonblock");
  auto res = pump_read();
  if (res.eof || fd.fd < 0)
    throw Problem(ErrorCode::Io, "holder disconnected during handshake");
}

HeldTerminal::HeldTerminal(SessionId id, Fd conn, std::string sock_path,
                           uint64_t handshake_timeout_ms)
    : sock_path_(std::move(sock_path)) {
  summary.session_id = id;
  created_at_ms = wall_clock_epoch_ms();
  last_activity_ms = created_at_ms;
  agent_status_.session_id = id;
  agent_status_.state = AgentState::Unknown;
  agent_status_.source = "unknown";
  init_connected_holder(std::move(conn), handshake_timeout_ms);
}

void HeldTerminal::resume_from(HeldTerminal &old) {
  // The new channel already has a matching list and a fresh snapshot. Only
  // carry over UI metadata and independently retryable RPCs, never bytes
  // from the old send queue or a partially received packet.
  if (old.created_at_ms > 0)
    created_at_ms = old.created_at_ms;
  if (old.last_activity_ms > 0)
    last_activity_ms = old.last_activity_ms;
  if (created_at_ms > 0 && last_activity_ms < created_at_ms)
    last_activity_ms = created_at_ms;
  attention = old.attention;
  unread = old.unread;
  pending_rpcs_ = std::move(old.pending_rpcs_);
  if (agent_status_.source == "unknown")
    agent_status_ = std::move(old.agent_status_);
}

HeldTerminal::~HeldTerminal() {
  if (local_) {
    // Release borrowed fd without double-closing local_->master!
    fd.fd = -1;
  }
}

std::unique_ptr<HeldTerminal>
HeldTerminal::spawn_held(SessionId id, const TerminalCreate &args, DaemonId did,
                         const std::string &daemon_sock,
                         const std::string &holders_dir) {
  return await_holder(id, launch_holder(id, args, did, daemon_sock, holders_dir));
}

std::string HeldTerminal::launch_holder(
    SessionId id, const TerminalCreate &args, DaemonId did,
    const std::string &daemon_sock, const std::string &holders_dir) {
  private_directory(holders_dir);
  std::string sock_path =
      holders_dir + "/term-" + std::to_string(id.value) + ".sock";
  unlink(sock_path.c_str());

  // Survives in-place rebuilds (`mv -f` over dist/side2d): see self_exe.hpp.
  std::string exe = self_exe_path();
  std::vector<std::string> argv_str{
      exe,           "hold",
      "--socket",    sock_path,
      "--id",        std::to_string(id.value),
      "--cols",      std::to_string(args.cols),
      "--rows",      std::to_string(args.rows),
      "--cwd",       args.cwd,
      "--daemon-id", std::to_string(did.value),
      "--daemon-sock", daemon_sock,
      "--",
  };
  for (const auto &a : args.argv)
    argv_str.push_back(a);
  std::vector<char *> argv_ptr;
  argv_ptr.reserve(argv_str.size() + 1);
  for (auto &s : argv_str)
    argv_ptr.push_back(s.data());
  argv_ptr.push_back(nullptr);

  pid_t child = fork();
  sys_check(child >= 0, "fork holder");
  if (child == 0) {
    // Detach into its own session — NO PR_SET_PDEATHSIG!
    (void)setsid();
    // Double-fork so side2d does NOT own the holder as a direct child!
    pid_t grand = fork();
    if (grand < 0)
      _exit(127);
    if (grand > 0)
      _exit(0);
    // Grandchild: redirect stdin/stdout/stderr to /dev/null and exec side2d hold
    int devnull = open("/dev/null", O_RDWR);
    if (devnull >= 0) {
      dup2(devnull, STDIN_FILENO);
      dup2(devnull, STDOUT_FILENO);
      dup2(devnull, STDERR_FILENO);
      if (devnull > 2)
        close(devnull);
    }
    sigset_t empty;
    sigemptyset(&empty);
    sigprocmask(SIG_SETMASK, &empty, nullptr);
    execv(exe.c_str(), argv_ptr.data());
    _exit(127);
  }
  // Reap immediate child (exits instantly after double-fork)
  while (waitpid(child, nullptr, 0) < 0 && errno == EINTR) {
  }

  return sock_path;
}

std::unique_ptr<HeldTerminal>
HeldTerminal::await_holder(SessionId id, const std::string &sock_path) {
  // Wait up to 2.5s for holder socket to bind & listen
  auto addr = address(sock_path);
  for (int attempt = 0; attempt < 500; ++attempt) {
    Fd s(socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0));
    if (s.fd >= 0 && connect(s.fd, (sockaddr *)&addr, sizeof addr) == 0) {
      return std::make_unique<HeldTerminal>(id, std::move(s), sock_path,
                                            kSpawnHandshakeTimeoutMs);
    }
    usleep(5000);
  }
  throw Problem(ErrorCode::Io, "timed out waiting for side2d hold socket");
}

std::unique_ptr<HeldTerminal>
HeldTerminal::reconnect_held(SessionId id, const std::string &sock_path,
                             std::string *reason, bool *gone) {
  Fd s;
  auto outcome = connect_holder_socket(sock_path, s, reason);
  if (gone)
    *gone = outcome == ConnectOutcome::ConfirmedDead;
  if (outcome != ConnectOutcome::Connected)
    return {};
  try {
    return std::make_unique<HeldTerminal>(id, std::move(s), sock_path,
                                          kHandshakeTimeoutMs);
  } catch (const std::exception &e) {
    if (reason)
      *reason = std::string("handshake failed: ") + e.what();
    return {};
  } catch (...) {
    if (reason)
      *reason = "handshake failed";
    return {};
  }
}

Message HeldTerminal::sync_rpc(const Message &req, uint64_t deadline_ms) {
  if (fd.fd < 0)
    throw Problem(ErrorCode::Io, "holder disconnected");
  // A missing transcript cwd or nested workspace edit can reach this fallback.
  // Share one short budget across the entire exchange, including pushes.
  if (!deadline_ms)
    deadline_ms = holder_now_ms() + 40;
  // Flush any pending async outgoing writes first so ordering is preserved!
  while (!outgoing_.empty()) {
    auto &b = outgoing_.front();
    size_t rem = b.size() - out_offset_;
    write_all_blocking(fd.fd, {b.data() + out_offset_, rem}, deadline_ms);
    out_bytes_ = out_bytes_ >= rem ? out_bytes_ - rem : 0;
    out_offset_ = 0;
    outgoing_.pop_front();
  }
  RequestId rid{next_req_++};
  auto encoded = encode({rid, req});
  write_all_blocking(fd.fd, encoded, deadline_ms);

  // First check if any packets are already buffered in incoming_
  auto take_buffered = [&]() -> std::optional<Packet> {
    if (incoming_.size() < 4)
      return {};
    uint32_t sz = payload_size({incoming_.data(), 4});
    if (incoming_.size() - 4 < sz)
      return {};
    auto pkt = decode({incoming_.data() + 4, sz});
    incoming_.erase(incoming_.begin(), incoming_.begin() + 4 + sz);
    return pkt;
  };

  for (;;) {
    if (deadline_ms && holder_now_ms() >= deadline_ms)
      throw Problem(ErrorCode::Io, "holder rpc timeout");
    Packet pkt;
    if (auto b = take_buffered()) {
      pkt = std::move(*b);
    } else {
      // If incoming_ had a partial packet, read the rest into incoming_ first
      if (!incoming_.empty()) {
        uint8_t buf[4096];
        auto n = recv(fd.fd, buf, sizeof buf, 0);
        if (n < 0 && errno == EINTR)
          continue;
        if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
          int wait_ms = 2500;
          if (deadline_ms) {
            uint64_t now = holder_now_ms();
            if (now >= deadline_ms)
              throw Problem(ErrorCode::Io, "holder rpc timeout");
            wait_ms = int(std::min<uint64_t>(deadline_ms - now, 2500));
          }
          pollfd p{fd.fd, POLLIN, 0};
          int r = poll(&p, 1, wait_ms);
          if (r < 0 && errno == EINTR)
            continue;
          if (r <= 0)
            throw Problem(ErrorCode::Io, "holder rpc timeout");
          continue;
        }
        if (n <= 0)
          throw Problem(ErrorCode::Io, "holder disconnected");
        incoming_.insert(incoming_.end(), buf, buf + n);
        continue;
      }
      pkt = read_packet_blocking(fd.fd, deadline_ms);
    }
    if (pkt.request_id.value == 0) {
      pushes_.push_back(std::move(pkt.message));
      continue;
    }
    if (pkt.request_id == rid) {
      if (auto *err = std::get_if<ErrorResponse>(&pkt.message))
        throw Problem(err->code, err->message);
      return std::move(pkt.message);
    }
    deferred_replies_.push_back(std::move(pkt));
  }
}

void HeldTerminal::enqueue_frame(Bytes encoded) {
  if (fd.fd < 0)
    throw Problem(ErrorCode::Io, "holder disconnected");
  if (encoded.size() > kHolderOutLimit - out_bytes_)
    throw Problem(ErrorCode::Limit, "holder output queue full");
  out_bytes_ += encoded.size();
  outgoing_.push_back(std::move(encoded));
  if (!pump_write())
    throw Problem(ErrorCode::Io, "holder write failed");
}

void HeldTerminal::enqueue_async(const Message &m) {
  enqueue_frame(encode({{}, m}));
}

void HeldTerminal::start_rpc(Message req, uint64_t due_ms, RpcReply reply) {
  if (fd.fd < 0)
    throw Problem(ErrorCode::Io, "holder disconnected");
  if (auto *resize = std::get_if<TerminalResize>(&req)) {
    validate_dimensions(resize->cols, resize->rows);
    if (!summary.alive)
      throw Problem(ErrorCode::Invalid, "terminal closed");
  }
  if (pending_rpcs_.size() >= 128)
    throw Problem(ErrorCode::Limit, "too many pending holder requests");
  RequestId rid{next_req_++};
  // Existing holders already know how to order, filter and acknowledge a
  // report. Retain the round annotation here until that exact reply.
  auto *turn = std::get_if<AgentTurnReport>(&req);
  auto encoded = turn ? encode({rid, turn->report}) : encode({rid, req});
  pending_rpcs_.emplace(
      rid.value, PendingRpc{due_ms, std::move(reply),
                            !turn && !std::holds_alternative<AgentSubmit>(req),
                            std::move(req)});
  try {
    enqueue_frame(std::move(encoded));
  } catch (const Problem &e) {
    // The event loop reconnects a failed channel. A submit is retained
    // solely to notify its caller of an uncertain outcome, never to replay.
    if (fd.fd < 0 && e.code == ErrorCode::Io)
      return;
    pending_rpcs_.erase(rid.value);
    throw;
  } catch (...) {
    pending_rpcs_.erase(rid.value);
    throw;
  }
}

void HeldTerminal::fail_pending_rpcs(ErrorCode code, const std::string &msg) {
  auto doomed = std::exchange(pending_rpcs_, {});
  for (auto &[_, p] : doomed)
    if (p.reply)
      p.reply(ErrorResponse{code, msg});
}

void HeldTerminal::expire_rpcs(uint64_t now_ms) {
  std::vector<RpcReply> timed_out;
  for (auto it = pending_rpcs_.begin(); it != pending_rpcs_.end();) {
    if (it->second.due_ms <= now_ms) {
      timed_out.push_back(std::move(it->second.reply));
      it = pending_rpcs_.erase(it);
    } else {
      ++it;
    }
  }
  for (auto &reply : timed_out)
    if (reply)
      reply(ErrorResponse{ErrorCode::Io, "holder rpc timeout"});
}

void HeldTerminal::replay_pending_rpcs(uint64_t now_ms) {
  if (pending_rpcs_.empty())
    return;
  auto old = std::exchange(pending_rpcs_, {});
  for (auto &[_, p] : old) {
    if (p.due_ms <= now_ms) {
      if (p.reply)
        p.reply(ErrorResponse{ErrorCode::Io, "holder rpc timeout"});
      continue;
    }
    if (!p.retry_on_io || fd.fd < 0) {
      if (p.reply)
        p.reply(ErrorResponse{ErrorCode::Io, "holder disconnected"});
      continue;
    }
    RequestId rid{next_req_++};
    auto encoded = encode({rid, p.req});
    p.retry_on_io = false;
    auto [it, inserted] = pending_rpcs_.emplace(rid.value, std::move(p));
    try {
      enqueue_frame(std::move(encoded));
    } catch (const Problem &e) {
      auto reply = std::move(it->second.reply);
      pending_rpcs_.erase(it);
      if (reply)
        reply(ErrorResponse{e.code, e.what()});
    }
  }
}

uint64_t HeldTerminal::next_rpc_deadline_ms() const {
  uint64_t soonest = UINT64_MAX;
  for (const auto &[_, p] : pending_rpcs_)
    soonest = std::min(soonest, p.due_ms);
  return soonest;
}

void HeldTerminal::ingest_push(Message m, std::vector<TerminalSignal> &sigs,
                               std::optional<TerminalExited> &exited,
                               bool &frame_updated, bool &agent_updated,
                               std::vector<AgentTransition> &transitions) {
  if (auto *c = std::get_if<ServerCapabilities>(&m)) {
    holder_capabilities_ = c->capabilities;
  } else if (auto *f = std::get_if<TerminalFrame>(&m)) {
    summary.cols = f->cols;
    summary.rows = f->rows;
    summary.generation = f->generation;
    if (f->is_full_snapshot || screen_.cols != f->cols ||
        screen_.rows != f->rows || screen_.changed.size() != f->rows) {
      screen_ = *f;
      screen_.is_full_snapshot = true;
      screen_.changed.resize(f->rows);
    } else {
      screen_.generation = f->generation;
      screen_.active_screen = f->active_screen;
      screen_.cursor = f->cursor;
      for (const auto &row : f->changed) {
        if (row.y < screen_.changed.size())
          screen_.changed[row.y] = row;
      }
    }
    ring_.push_back(std::move(*f));
    if (ring_.size() > 32)
      ring_.pop_front();
    frame_updated = true;
  } else if (auto *s = std::get_if<TerminalSignal>(&m)) {
    sigs.push_back(std::move(*s));
  } else if (auto *ex = std::get_if<TerminalExited>(&m)) {
    summary.alive = false;
    summary.exit_status =
        ex->term_signal ? 128 + ex->term_signal : ex->exit_code;
    exited = *ex;
  } else if (auto *ag = std::get_if<AgentStatusUpdate>(&m)) {
    agent_status_ = std::move(*ag);
    transitions.push_back({agent_status_});
    agent_updated = true;
  }
}

TerminalFrame HeldTerminal::attach(Generation seen) const {
  if (local_)
    return local_->attach(seen);
  if (!seen.value || seen > summary.generation || ring_.empty() ||
      seen.value + 1 < ring_.front().generation.value)
    return screen_;
  std::map<uint32_t, const Row *> latest;
  for (const auto &frame : ring_) {
    if (frame.generation <= seen)
      continue;
    if (frame.is_full_snapshot)
      return screen_;
    for (const auto &row : frame.changed)
      latest[row.y] = &row;
  }
  TerminalFrame delta = screen_;
  delta.is_full_snapshot = false;
  delta.changed.clear();
  for (auto &[y, row] : latest)
    delta.changed.push_back(*row);
  return delta;
}

TerminalBlocks HeldTerminal::blocks(uint32_t limit) {
  if (local_)
    return local_->blocks(limit);
  return std::get<TerminalBlocks>(
      sync_rpc(TerminalBlocksRead{summary.session_id, limit}));
}

ScrollbackRows HeldTerminal::history(const TerminalScrollbackRead &req) {
  if (local_)
    return local_->history(req);
  return std::get<ScrollbackRows>(sync_rpc(req));
}

bool HeldTerminal::resize(const TerminalResize &req) {
  if (local_) {
    local_->resize(req);
    bool changed = local_->capture().has_value();
    summary = local_->summary;
    return changed;
  }
  validate_dimensions(req.cols, req.rows);
  if (!summary.alive)
    throw Problem(ErrorCode::Invalid, "terminal closed");
  enqueue_async(req);
  return false;
}

void HeldTerminal::queue(std::string_view bytes) {
  if (local_) {
    local_->queue(bytes);
    local_->flush();
    if (!bytes.empty())
      touch_activity(local_->last_activity_ms);
    return;
  }
  if (!summary.alive)
    throw Problem(ErrorCode::Invalid, "terminal closed");
  if (bytes.size() > 1024 * 1024)
    throw Problem(ErrorCode::Limit, "terminal input queue full");
  enqueue_async(TerminalInputBytes{summary.session_id, std::string(bytes)});
  if (!bytes.empty())
    touch_activity();
}

void HeldTerminal::paste(std::string utf8) {
  if (local_) {
    local_->paste(std::move(utf8));
    local_->flush();
    touch_activity(local_->last_activity_ms);
    return;
  }
  if (!summary.alive)
    throw Problem(ErrorCode::Invalid, "terminal closed");
  if (utf8.empty())
    return;
  if (utf8.size() > 1024 * 1024 || !valid_utf8(utf8))
    throw Problem(ErrorCode::Invalid, "invalid paste text");
  enqueue_async(TerminalPaste{summary.session_id, std::move(utf8)});
  touch_activity();
}

void HeldTerminal::key(const TerminalKeyEvent &ev) {
  if (local_) {
    local_->key(ev);
    local_->flush();
    touch_activity(local_->last_activity_ms);
    return;
  }
  if (!summary.alive)
    throw Problem(ErrorCode::Invalid, "terminal closed");
  if (ev.key > GHOSTTY_KEY_PASTE || ev.action > 2 || !valid_utf8(ev.utf8) ||
      ev.utf8.size() > 4096)
    throw Problem(ErrorCode::Invalid, "invalid key event");
  enqueue_async(ev);
  touch_activity();
}

void HeldTerminal::send_signal(int sig) {
  if (local_) {
    local_->send_signal(sig);
    return;
  }
  enqueue_async(TerminalClose{summary.session_id, sig});
}

void HeldTerminal::close_holder() {
  fail_pending_rpcs(ErrorCode::Io, "terminal closed");
  if (local_)
    return;
  if (fd.fd >= 0) {
    auto encoded = encode({{}, TerminalClose{summary.session_id, -1}});
    (void)send(fd.fd, encoded.data(), encoded.size(),
               MSG_NOSIGNAL | MSG_DONTWAIT);
    fd = Fd{};
  }
  outgoing_.clear();
  out_offset_ = 0;
  out_bytes_ = 0;
  if (!sock_path_.empty()) {
    unlink(sock_path_.c_str());
    Fd held_lock;
    if (probe_and_lock_holder_lock(sock_path_ + ".lock", held_lock) ==
        LockProbe::UnlockedStale) {
      unlink((sock_path_ + ".lock").c_str());
    }
  }
}

void HeldTerminal::apply_agent_report(const AgentReport &r) {
  if (local_) {
    local_->apply_agent_report(r);
    agent_status_ = local_->current_agent_status();
    touch_activity(local_->last_activity_ms);
    return;
  }
  agent_status_ = std::get<AgentStatusUpdate>(sync_rpc(r));
  touch_activity();
}

void HeldTerminal::set_agent_identity(std::string harness, std::string ext_id) {
  if (local_) {
    local_->set_agent_identity(std::move(harness), std::move(ext_id));
    agent_status_ = local_->current_agent_status();
    return;
  }
  enqueue_async(TerminalSessionRegister{summary.session_id, std::move(harness),
                                        std::move(ext_id), ""});
}

const AgentStatusUpdate &HeldTerminal::current_agent_status() const {
  return local_ ? local_->current_agent_status() : agent_status_;
}

const TerminalFrame &HeldTerminal::current_screen() const {
  return local_ ? local_->current_screen() : screen_;
}

HeldTerminal::PumpResult HeldTerminal::drain_pushes() {
  PumpResult res;
  if (local_)
    return res;
  auto deliver_reply = [&](Packet &&pkt) {
    auto it = pending_rpcs_.find(pkt.request_id.value);
    if (it == pending_rpcs_.end())
      return;
    auto reply = std::move(it->second.reply);
    if (auto *ag = std::get_if<AgentStatusUpdate>(&pkt.message)) {
      agent_status_ = *ag;
      res.agent_updated = true;
      if (auto *turn = std::get_if<AgentTurnReport>(&it->second.req);
          turn && matches_report(*ag, turn->report)) {
        // An old holder sends an ordinary status push before the reply.
        // Enrich only that adjacent, as-yet unpublished transition.
        if (!res.transitions.empty() && res.transitions.back().round_id.empty() &&
            matches_report(res.transitions.back().status, turn->report))
          res.transitions.pop_back();
        res.transitions.push_back({*ag, turn->round_id, turn->outcome});
      }
    }
    pending_rpcs_.erase(it);
    if (reply)
      res.rpc_replies.emplace_back(std::move(reply), std::move(pkt.message));
  };
  while (!pushes_.empty()) {
    ingest_push(std::move(pushes_.front()), res.signals, res.exited,
                res.frame_updated, res.agent_updated, res.transitions);
    pushes_.pop_front();
  }
  while (!deferred_replies_.empty()) {
    deliver_reply(std::move(deferred_replies_.front()));
    deferred_replies_.pop_front();
  }
  size_t offset = 0;
  while (incoming_.size() - offset >= 4) {
    uint32_t sz = payload_size({incoming_.data() + offset, 4});
    if (incoming_.size() - offset - 4 < sz)
      break;
    auto pkt = decode({incoming_.data() + offset + 4, sz});
    offset += 4 + sz;
    if (pkt.request_id.value == 0) {
      ingest_push(std::move(pkt.message), res.signals, res.exited,
                  res.frame_updated, res.agent_updated, res.transitions);
    } else {
      deliver_reply(std::move(pkt));
    }
  }
  if (offset)
    incoming_.erase(incoming_.begin(), incoming_.begin() + offset);
  if (res.frame_updated || res.agent_updated || !res.signals.empty() ||
      res.exited.has_value())
    touch_activity();
  return res;
}

HeldTerminal::PumpResult HeldTerminal::pump_read() {
  PumpResult res;
  if (local_) {
    uint8_t data[65536];
    size_t total_read = 0;
    bool hit_eof = false;
    while (total_read < kPtyDrainBudget) {
      auto n = read(local_->master.fd, data, sizeof data);
      if (n > 0) {
        local_->feed({data, size_t(n)});
        total_read += size_t(n);
        continue;
      }
      if (n < 0 && errno == EINTR)
        continue;
      if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK))
        break;
      hit_eof = true;
      break;
    }
    if (total_read > 0 || hit_eof) {
      if (total_read > 0)
        touch_activity(local_->last_activity_ms);
      if (auto frame = local_->capture(hit_eof)) {
        summary = local_->summary;
        res.frame_updated = true;
      }
      res.signals = local_->take_signals();
      for (auto &a : local_->take_osc_updates())
        res.transitions.push_back({std::move(a)});
      if (local_->take_agent_status_changed() || !res.transitions.empty()) {
        agent_status_ = local_->current_agent_status();
        res.agent_updated = true;
      }
      if (res.frame_updated || res.agent_updated || !res.signals.empty())
        touch_activity();
    }
    if (hit_eof) {
      local_->master = Fd{};
      fd.fd = -1;
      res.eof = true;
    }
    return res;
  }

  uint8_t buf[16384];
  size_t budget = kPtyDrainBudget;
  while (budget) {
    auto n = recv(fd.fd, buf, std::min(budget, sizeof buf), 0);
    if (n < 0 && errno == EINTR)
      continue;
    if (n < 0 && errno == EAGAIN)
      break;
    if (n <= 0) {
      res.eof = true;
      fd = Fd{};
      break;
    }
    incoming_.insert(incoming_.end(), buf, buf + n);
    budget -= size_t(n);
  }
  auto drained = drain_pushes();
  drained.eof = res.eof;
  return drained;
}

HeldTerminal::PumpResult
HeldTerminal::flush_local_hold_if_expired(uint64_t now_ms) {
  PumpResult res;
  if (!local_)
    return res;
  uint64_t dl = local_->render_hold_deadline_ms();
  if (dl == 0 || now_ms < dl)
    return res;
  if (auto frame = local_->capture(true)) {
    summary = local_->summary;
    res.frame_updated = true;
  }
  res.signals = local_->take_signals();
  if (local_->take_agent_status_changed()) {
    agent_status_ = local_->current_agent_status();
    res.agent_updated = true;
  }
  if (res.frame_updated || res.agent_updated || !res.signals.empty())
    touch_activity();
  return res;
}

bool HeldTerminal::pump_write() {
  if (local_) {
    local_->flush();
    return true;
  }
  while (!outgoing_.empty()) {
    auto &b = outgoing_.front();
    auto n = send(fd.fd, b.data() + out_offset_, b.size() - out_offset_,
                  MSG_NOSIGNAL);
    if (n < 0 && errno == EINTR)
      continue;
    if (n < 0 && errno == EAGAIN)
      break;
    if (n <= 0) {
      fd = Fd{};
      outgoing_.clear();
      out_offset_ = 0;
      out_bytes_ = 0;
      return false;
    }
    out_offset_ += size_t(n);
    out_bytes_ = out_bytes_ >= size_t(n) ? out_bytes_ - size_t(n) : 0;
    if (out_offset_ == b.size()) {
      out_offset_ = 0;
      outgoing_.pop_front();
    }
  }
  return true;
}

void HeldTerminal::mark_local_exited(int32_t exit_status) {
  summary.alive = false;
  summary.exit_status = exit_status;
  if (local_) {
    local_->summary.alive = false;
    local_->summary.exit_status = exit_status;
    local_->mark_exited();
    agent_status_ = local_->current_agent_status();
  }
  touch_activity();
}

} // namespace side2
