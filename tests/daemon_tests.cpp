#include "daemon/agent_status.hpp"
#include "daemon/log.hpp"
#include "daemon/self_exe.hpp"
#include "shared/io.hpp"
#ifdef SIDE2_TEST_DESKTOP
#include "client/panes.hpp"
#endif
#include <atomic>
#include <cctype>
#include <chrono>
#include <deque>
#include <fcntl.h>
#include <filesystem>
#include <fstream>
#include <ghostty/vt/key/event.h>
#include <iostream>
#include <mutex>
#include <poll.h>
#include <sstream>
#include <sys/file.h>
#include <sys/prctl.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <termios.h>
#include <thread>

namespace fs = std::filesystem;
using namespace side2;
using namespace std::chrono_literals;
namespace {
void check(bool b, const char *msg) {
  if (!b)
    throw std::runtime_error(msg);
}
struct Fixture {
  std::string root, socket, daemon;
  bool use_holders{false};
  bool isolate_home{false};
  std::vector<std::string> extra_args;
  pid_t pid{-1};
  explicit Fixture(std::string exe, bool holders = false,
                   bool home_isolated = false,
                   std::vector<std::string> args = {})
      : daemon(std::move(exe)), use_holders(holders),
        isolate_home(home_isolated), extra_args(std::move(args)) {
    std::string tmp = fs::absolute(".side2-test-XXXXXX");
    check(mkdtemp(tmp.data()), "mkdtemp");
    root = tmp;
    socket = root + "/run/side2.sock";
    try {
      start();
    } catch (...) {
      stop();
      fs::remove_all(root);
      throw;
    }
  }
  void start() {
    pid = fork();
    sys_check(pid >= 0, "fork daemon");
    if (pid == 0) {
      prctl(PR_SET_PDEATHSIG, SIGTERM);
      unsetenv("SIDE2_ACTIVITY");
      unsetenv("SIDE2_ACTIVITY_URL");
      unsetenv("SIDE2_ACTIVITY_CA_FILE");
      unsetenv("SIDE2_ACTIVITY_TOKEN_FILE");
      if (isolate_home) {
        setenv("HOME", root.c_str(), 1);
        unsetenv("XDG_CONFIG_HOME");
      }
      std::string state_dir = root + "/state";
      std::vector<const char *> argv_exec{
          daemon.c_str(), "--socket", socket.c_str(), "--state-dir",
          state_dir.c_str(), use_holders ? "--holders" : "--no-holders"};
      for (const auto &a : extra_args)
        argv_exec.push_back(a.c_str());
      argv_exec.push_back(nullptr);
      execv(daemon.c_str(), const_cast<char *const *>(argv_exec.data()));
      _exit(127);
    }
    for (int i = 0; i < 300; i++) {
      try {
        auto s = connect_local(socket);
        return;
      } catch (const std::system_error &) {
      }
      if (waitpid(pid, nullptr, WNOHANG) == pid) {
        pid = -1;
        throw std::runtime_error("daemon exited during startup");
      }
      std::this_thread::sleep_for(5ms);
    }
    throw std::runtime_error("daemon startup timed out");
  }
  void stop(int sig = SIGTERM) {
    if (pid > 0) {
      kill(pid, sig);
      while (waitpid(pid, nullptr, 0) < 0 && errno == EINTR) {
      }
      pid = -1;
    }
  }
  ~Fixture() {
    stop();
    fs::remove_all(root);
  }
};
struct Client {
  Fd fd;
  uint64_t seq{};
  Welcome welcome;
  std::deque<Message> pushes;
  explicit Client(const std::string &path, uint16_t version = protocol_version)
      : fd(connect_local(path)) {
    timeval timeout{4, 0};
    setsockopt(fd.fd, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof timeout);
    welcome = call<Welcome>(Hello{version, "test"});
  }
  Message request(Message m) {
    send_packet(fd.fd, {{++seq}, std::move(m)});
    for (;;) {
      auto p = receive_packet(fd.fd);
      if (!p.request_id.value) {
        pushes.push_back(std::move(p.message));
        continue;
      }
      check(p.request_id.value == seq, "request correlation");
      return std::move(p.message);
    }
  }
  template <class T> T call(Message m) {
    auto reply = request(std::move(m));
    if (auto e = std::get_if<ErrorResponse>(&reply))
      throw std::runtime_error("daemon error: " + e->message);
    return std::get<T>(std::move(reply));
  }
  template <class T, class Pred> T push(Pred match) {
    for (;;) {
      for (auto it = pushes.begin(); it != pushes.end(); ++it)
        if (auto p = std::get_if<T>(&*it); p && match(*p)) {
          auto found = std::move(*p);
          pushes.erase(it);
          return found;
        }
      auto p = receive_packet(fd.fd);
      check(!p.request_id.value, "push request ID");
      pushes.push_back(std::move(p.message));
    }
  }
};
std::string ascii(const Row &row) {
  std::string s;
  for (auto &c : row.cells)
    s += c.grapheme.empty()    ? ' '
         : c.grapheme[0] < 128 ? char(c.grapheme[0])
                               : '?';
  return s;
}
bool contains(const TerminalFrame &frame, const std::string &text) {
  for (auto &row : frame.changed)
    if (ascii(row).find(text) != std::string::npos)
      return true;
  return false;
}
TerminalFrame see(Client &c, const std::string &s) {
  return c.push<TerminalFrame>([&](auto &f) { return contains(f, s); });
}
void codec(Fixture &f) {
  Packet p{{42}, TerminalInputBytes{{9}, std::string("a\0b", 3)}};
  auto wire = encode(p);
  check(payload_size(wire) == wire.size() - 4, "prefix");
  auto copy = decode(std::span(wire).subspan(4));
  check(encode(copy) == wire, "round trip");
  auto fd = connect_local(f.socket);
  check(peer_is(fd.fd, geteuid()) && !peer_is(fd.fd, geteuid() + 1),
        "kernel uid");
  struct stat s{};
  stat(f.socket.c_str(), &s);
  check((s.st_mode & 0777) == 0600, "socket permissions");
  stat((f.root + "/run").c_str(), &s);
  check((s.st_mode & 0777) == 0700, "socket directory permissions");
  wire = encode({{2}, Hello{77, "bad"}});
  for (auto byte : wire)
    check(send(fd.fd, &byte, 1, MSG_NOSIGNAL) == 1, "fragment send");
  check(std::get<ErrorResponse>(receive_packet(fd.fd).message).code ==
            ErrorCode::Version,
        "version rejection");
  uint8_t huge[] = {1, 0, 0, 1};
  check(send(fd.fd, huge, 4, MSG_NOSIGNAL) == 4, "send oversized prefix");
  check(std::get<ErrorResponse>(receive_packet(fd.fd).message).code ==
            ErrorCode::Limit,
        "oversized frame");
  Client fresh(f.socket);
  check(fresh.welcome.version == lifecycle_server_revision,
        "v1 client receives advertised extension revision");
  for (auto revision :
       {fold_server_revision, transcript_server_revision,
        config_server_revision, wire_v5_server_revision,
        image_fetch_server_revision, terminal_rename_server_revision,
        lifecycle_server_revision}) {
    Client extended(f.socket, revision);
    check(extended.welcome.version == lifecycle_server_revision,
          "Hello accepts each additive revision");
  }

  // Thorough pack_frame / unpack_frame codec coverage.
  {
    Color def{};
    Color pal{ColorTag::Palette, 202, 0, 0, 0};
    Color rgb_fg{ColorTag::RGB, 0, 120, 220, 90};
    Color rgb_bg{ColorTag::RGB, 0, 18, 22, 30};

    TerminalFrame orig;
    orig.session_id = SessionId{7};
    orig.generation = Generation{42};
    orig.is_full_snapshot = true;
    orig.cols = 20;
    orig.rows = 2;
    orig.active_screen = 1;
    orig.cursor = Cursor{5, 1, true, 2};

    Row r0{0, {}};
    // Mode 0: empty cells run
    for (int i = 0; i < 3; ++i)
      r0.cells.push_back(Cell{{}, def, rgb_bg, 0, 0, 0});
    // Mode 1: ASCII space run
    for (int i = 0; i < 4; ++i)
      r0.cells.push_back(Cell{{0x20}, rgb_fg, rgb_bg, Bold, 0, 0});
    // Mode 2: ASCII run + UTF-8 multibyte
    for (uint32_t cp : {uint32_t('H'), uint32_t('i'), uint32_t('!'),
                        uint32_t(0xe9), uint32_t(0x2500)})
      r0.cells.push_back(Cell{{cp}, rgb_fg, def, Italic, 1, 0});
    // CJK wide lead + continuation cell
    r0.cells.push_back(Cell{{0x754c}, pal, def, 0, 0, 1});
    r0.cells.push_back(Cell{{}, pal, def, 0, 0, 2});
    // Mode 3: combining grapheme cluster + repeated multi-codepoint emoji ZWJ
    r0.cells.push_back(Cell{{0x65, 0x0301}, def, def, 0, 0, 0});
    r0.cells.push_back(
        Cell{{0x1f468, 0x200d, 0x1f4bb}, def, def, Inverse | Strike, 0, 1});
    r0.cells.push_back(
        Cell{{0x1f468, 0x200d, 0x1f4bb}, def, def, Inverse | Strike, 0, 1});
    r0.cells.push_back(Cell{{}, def, def, 0, 0, 2});
    r0.cells.push_back(Cell{{0x20}, def, def, Faint, 0, 0});

    Row r1{1, {}};
    for (int i = 0; i < 20; ++i) {
      if (i < 8)
        r1.cells.push_back(
            Cell{{uint32_t('a' + i)}, rgb_fg, rgb_bg, Bold | Italic, 2, 0});
      else if (i < 14)
        r1.cells.push_back(Cell{{0x20}, pal, rgb_bg, Inverse, 0, 0});
      else
        r1.cells.push_back(Cell{{}, def, def, 0, 0, 0});
    }
    orig.changed = {r0, r1};

    auto packed = pack_frame(orig);
    auto packed_wire = encode({{}, packed});
    auto decoded = decode(std::span(packed_wire).subspan(4));
    auto unpacked = unpack_frame(std::get<CompactTerminalFrame>(decoded.message));
    check(unpacked.session_id == orig.session_id &&
              unpacked.generation == orig.generation &&
              unpacked.is_full_snapshot == orig.is_full_snapshot &&
              unpacked.cols == orig.cols && unpacked.rows == orig.rows &&
              unpacked.active_screen == orig.active_screen &&
              unpacked.cursor == orig.cursor &&
              unpacked.changed == orig.changed,
          "pack_frame/unpack_frame bit-for-bit equality");

    // Realistic 160x48 screen compression ratio check (>= 5x smaller than raw).
    TerminalFrame screen160;
    screen160.session_id = SessionId{11};
    screen160.generation = Generation{100};
    screen160.is_full_snapshot = true;
    screen160.cols = 160;
    screen160.rows = 48;
    screen160.cursor = Cursor{12, 46, true, 1};
    screen160.changed.reserve(48);
    for (uint32_t y = 0; y < 48; ++y) {
      Row row{y, {}};
      row.cells.reserve(160);
      if (y == 47) {
        std::string status =
            " NORMAL | daemon/server.cpp | utf-8 | 160x48 | wire v5 ";
        for (uint16_t x = 0; x < 160; ++x) {
          uint32_t cp = x < status.size() ? uint8_t(status[x]) : 0x20;
          row.cells.push_back(Cell{{cp}, pal, rgb_bg, Inverse, 0, 0});
        }
      } else {
        std::string line =
            "  [" + std::to_string(y) + "] side2d: compact frame test line";
        for (uint16_t x = 0; x < 160; ++x) {
          if (x < 8 && x < line.size())
            row.cells.push_back(
                Cell{{uint8_t(line[x])}, rgb_fg, def, Bold, 0, 0});
          else if (x < line.size())
            row.cells.push_back(Cell{{uint8_t(line[x])}, def, def, 0, 0, 0});
          else if (x < 100)
            row.cells.push_back(Cell{{0x20}, def, def, 0, 0, 0});
          else
            row.cells.push_back(Cell{{}, def, def, 0, 0, 0});
        }
      }
      screen160.changed.push_back(std::move(row));
    }
    auto compact160 = pack_frame(screen160);
    auto unpacked160 = unpack_frame(compact160);
    check(unpacked160.changed == screen160.changed,
          "160x48 pack_frame/unpack_frame exact match");
    auto raw_bytes = encode({{}, screen160});
    auto compact_bytes = encode({{}, compact160});
    check(raw_bytes.size() >= compact_bytes.size() * 5,
          "compact 160x48 frame is at least 5x smaller than raw TerminalFrame");
  }
  {
    std::string run_priv = f.root + "/run-priv";
    std::string run_wide = f.root + "/run-wide";
    std::string run_link = f.root + "/run-link";
    std::string run_miss = f.root + "/run-missing";
    check(mkdir(run_priv.c_str(), 0700) == 0, "mkdir run_priv");
    check(mkdir(run_wide.c_str(), 0755) == 0, "mkdir run_wide");
    check(chmod(run_wide.c_str(), 0755) == 0, "chmod run_wide");
    check(symlink(run_priv.c_str(), run_link.c_str()) == 0, "symlink run_link");
    uid_t uid = geteuid();
    check(default_socket_for("/explicit.sock", "/xdg", run_priv, uid) ==
              "/explicit.sock",
          "default_socket_for prefers SIDE2_SOCKET");
    check(default_socket_for("", "/xdg", run_priv, uid) ==
              "/xdg/side2/side2d.sock",
          "default_socket_for uses XDG_RUNTIME_DIR");
    check(default_socket_for(nullptr, nullptr, run_priv, uid) ==
              run_priv + "/side2/side2d.sock",
          "default_socket_for falls back to private /run/user/<uid>");
    check(default_socket_for(nullptr, "", run_wide, uid) ==
              "/tmp/side2/side2d.sock",
          "default_socket_for rejects non-private runtime dir");
    check(default_socket_for(nullptr, nullptr, run_link, uid) ==
              "/tmp/side2/side2d.sock",
          "default_socket_for rejects symlink runtime dir");
    check(default_socket_for(nullptr, nullptr, run_miss, uid) ==
              "/tmp/side2/side2d.sock",
          "default_socket_for falls back to /tmp when /run/user/<uid> missing");
  }
}

void wire_v5(Fixture &f, const std::string &daemon_exe) {
  Client a(f.socket, lifecycle_server_revision);
  check(a.welcome.version == lifecycle_server_revision,
        "wire_v5 welcome advertises revision 8");

  constexpr uint64_t core_caps = WireCapCompactFrames | WireCapEventReplay |
                                 WireCapHeartbeat | WireCapImageFetch;
  auto caps = a.call<ServerCapabilities>(
      ClientNegotiate{core_caps | (uint64_t{1} << 60), 0, 0, 0});
  check((caps.capabilities & core_caps) == core_caps,
        "negotiated core v5 capabilities");
  check((caps.capabilities & (uint64_t{1} << 60)) == 0,
        "unknown capability bits masked out");
  check(!caps.replay_gap, "initial negotiate has no replay gap");

  // Attached client with WireCapCompactFrames receives CompactTerminalFrame.
  auto created = a.call<TerminalCreated>(TerminalCreate{
      80,
      24,
      f.root,
      {"/bin/sh", "-c",
       "stty -echo; printf 'V5_READY\\n'; read line; printf "
       "'COMPACT_V5:%s\\n' \"$line\"; read line"}});
  auto sid = created.session_id;
  if (!contains(created.frame, "V5_READY")) {
    a.push<CompactTerminalFrame>([&](const CompactTerminalFrame &c) {
      return c.session_id == sid && contains(unpack_frame(c), "V5_READY");
    });
  }
  a.call<Ack>(TerminalInputBytes{sid, "hello\n"});
  auto cf = a.push<CompactTerminalFrame>([&](const CompactTerminalFrame &c) {
    if (c.session_id != sid)
      return false;
    auto tf = unpack_frame(c);
    return contains(tf, "COMPACT_V5:hello");
  });
  auto unpacked = unpack_frame(cf);
  check(unpacked.session_id == sid && unpacked.cols == 80 &&
            unpacked.rows == 24 && contains(unpacked, "COMPACT_V5:hello"),
        "CompactTerminalFrame unpacked expected output");

  // Ping -> Pong returns matching nonce and valid event_seq.
  auto pong = a.call<Pong>(Ping{0x123456789abcULL, 987654ULL});
  check(pong.nonce == 0x123456789abcULL && pong.sent_ms == 987654ULL &&
            pong.server_ms > 0 && pong.event_seq >= caps.current_event_seq,
        "Ping/Pong nonce, timestamp and event_seq");

  // Event replay: emit a workspace change after old_seq and resume from Client B.
  uint64_t old_seq = pong.event_seq;
  auto sp = a.call<SpaceState>(SpaceCreate{"replay-space", f.root, {}, ""});
  auto marker = a.push<EventSeqMarker>(
      [&](const EventSeqMarker &m) { return m.seq > old_seq; });
  check(marker.seq > old_seq, "live EventSeqMarker advances after SpaceCreate");

  {
    Client b(f.socket, wire_v5_server_revision);
    auto b_caps = b.call<ServerCapabilities>(
        ClientNegotiate{core_caps, 16, 1024 * 1024, old_seq});
    check(!b_caps.replay_gap && b_caps.current_event_seq >= marker.seq,
          "Client B resumes cleanly without replay gap");
    auto ws_ev =
        b.push<WorkspaceStateUpdated>([&](const WorkspaceStateUpdated &ev) {
          for (const auto &s : ev.state.spaces)
            if (s.space_id == sp.space_id && s.name == "replay-space")
              return true;
          return false;
        });
    check(!ws_ev.state.spaces.empty(), "replayed WorkspaceStateUpdated");
    auto b_marker = b.push<EventSeqMarker>(
        [&](const EventSeqMarker &m) { return m.seq >= b_caps.current_event_seq; });
    check(b_marker.seq == b_caps.current_event_seq,
          "replayed EventSeqMarker reaches current_event_seq");
  }

  // Overflow the 512-entry replay ring and verify replay_gap == true for stale seq.
  uint64_t stale_seq = old_seq;
  for (uint64_t i = 1; i <= 520; ++i) {
    a.call<AgentStatusUpdate>(AgentReport{
        sid, AgentState::Working, "hook", "tick", "claude", "sess-v5", i});
    a.pushes.clear();
  }
  {
    Client c(f.socket, wire_v5_server_revision);
    auto c_caps = c.call<ServerCapabilities>(
        ClientNegotiate{core_caps, 16, 1024 * 1024, stale_seq});
    check(c_caps.replay_gap, "stale resume_event_seq after >512 events sets replay_gap");
    check(c_caps.oldest_event_seq > stale_seq + 1 &&
              c_caps.current_event_seq >= stale_seq + 520,
          "ring bounds advanced past stale_seq");

    // Boundary check: oldest_event_seq - 1 is still exact-resumable (no gap).
    Client d(f.socket, wire_v5_server_revision);
    auto d_caps = d.call<ServerCapabilities>(ClientNegotiate{
        core_caps, 16, 1024 * 1024, c_caps.oldest_event_seq - 1});
    check(!d_caps.replay_gap, "oldest_event_seq - 1 resumes without gap");

    // Future sequence number reports replay_gap.
    Client e(f.socket, wire_v5_server_revision);
    auto e_caps = e.call<ServerCapabilities>(ClientNegotiate{
        core_caps, 16, 1024 * 1024, c_caps.current_event_seq + 1});
    check(e_caps.replay_gap, "future resume_event_seq sets replay_gap");
  }

  // Wired TranscriptWatch push via inotify + path allowlist enforcement.
  {
    auto bad_tw = a.request(TranscriptWatch{"/tmp/nonexistent", 0, 1024});
    auto *tw_err = std::get_if<ErrorResponse>(&bad_tw);
    check(tw_err && tw_err->code == ErrorCode::Invalid,
          "TranscriptWatch rejects paths outside allowlist");

    fs::path tdir = fs::path(f.root) / ".claude/projects/demo";
    fs::create_directories(tdir);
    fs::path tfile = tdir / "sess.jsonl";
    {
      std::ofstream out(tfile);
      out << "{\"msg\":\"one\"}\n";
    }
    Client twc(f.socket, wire_v5_server_revision);
    (void)twc.call<ServerCapabilities>(ClientNegotiate{
        WireCapTranscriptPush | WireCapHeartbeat, 16, 1024 * 1024, 0});
    auto init_upd = twc.call<TranscriptUpdate>(
        TranscriptWatch{tfile.string(), 0, 65536});
    check(init_upd.data == "{\"msg\":\"one\"}\n" &&
              init_upd.next_offset == init_upd.data.size(),
          "TranscriptWatch returns initial data");
    {
      std::ofstream out(tfile, std::ios::app);
      out << "{\"msg\":\"two\"}\n";
    }
    auto pushed = twc.push<TranscriptUpdate>([&](const TranscriptUpdate &u) {
      return u.path == tfile.string() && u.data.find("\"two\"") != std::string::npos;
    });
    check(pushed.data == "{\"msg\":\"two\"}\n" &&
              pushed.next_offset == init_upd.next_offset + pushed.data.size(),
          "TranscriptWatch pushes appended bytes via inotify");
    twc.call<Ack>(TranscriptUnwatch{tfile.string()});
  }

  // Protocol v6 ImageFetch end-to-end tests.
  {
    static constexpr uint8_t tiny_png_raw[] = {
        0x89, 0x50, 0x4e, 0x47, 0x0d, 0x0a, 0x1a, 0x0a, 0x00, 0x00, 0x00, 0x0d,
        0x49, 0x48, 0x44, 0x52, 0x00, 0x00, 0x00, 0x01, 0x00, 0x00, 0x00, 0x01,
        0x08, 0x02, 0x00, 0x00, 0x00, 0x90, 0x77, 0x53, 0xde, 0x00, 0x00, 0x00,
        0x0c, 0x49, 0x44, 0x41, 0x54, 0x78, 0x9c, 0x63, 0xf8, 0xcf, 0xc0, 0x00,
        0x00, 0x03, 0x01, 0x01, 0x00, 0xc9, 0xfe, 0x92, 0xef, 0x00, 0x00, 0x00,
        0x00, 0x49, 0x45, 0x4e, 0x44, 0xae, 0x42, 0x60, 0x82};
    std::string png_bytes(reinterpret_cast<const char *>(tiny_png_raw),
                          sizeof tiny_png_raw);
    fs::path img_dir = fs::path(f.root) / "imgs";
    fs::create_directories(img_dir);
    fs::path img_path = img_dir / "pixel.png";
    {
      std::ofstream out(img_path, std::ios::binary);
      out.write(png_bytes.data(), std::streamsize(png_bytes.size()));
    }
    auto canon_img = fs::canonical(img_path).string();

    // Fetch by absolute path.
    auto abs_img = a.call<ImageData>(ImageFetch{img_path.string(), "", 0});
    check(abs_img.path == canon_img && abs_img.mime_type == "image/png" &&
              abs_img.bytes == png_bytes && abs_img.mtime_ms > 0,
          "ImageFetch by absolute path returns exact PNG");

    // Fetch by file:// URI.
    auto uri_img =
        a.call<ImageData>(ImageFetch{"file://" + img_path.string(), "", 0});
    check(uri_img.path == canon_img && uri_img.mime_type == "image/png" &&
              uri_img.bytes == png_bytes,
          "ImageFetch strips file:// prefix");

    // Fetch by relative path + cwd.
    auto rel_img =
        a.call<ImageData>(ImageFetch{"pixel.png", img_dir.string(), 0});
    check(rel_img.path == canon_img && rel_img.mime_type == "image/png" &&
              rel_img.bytes == png_bytes,
          "ImageFetch by relative path + cwd returns exact PNG");

    // Non-image text file rejected with Invalid.
    fs::path txt_path = img_dir / "note.txt";
    {
      std::ofstream out(txt_path);
      out << "not an image file\n";
    }
    auto bad_txt = a.request(ImageFetch{txt_path.string(), "", 0});
    auto *txt_err = std::get_if<ErrorResponse>(&bad_txt);
    check(txt_err && txt_err->code == ErrorCode::Invalid,
          "ImageFetch rejects non-image text file with Invalid");

    // Oversized file > max_bytes rejected with Limit.
    fs::path big_path = img_dir / "big.png";
    {
      std::ofstream out(big_path, std::ios::binary);
      out.write(png_bytes.data(), std::streamsize(png_bytes.size()));
      std::string pad(2048, '\0');
      out.write(pad.data(), std::streamsize(pad.size()));
    }
    auto bad_big = a.request(ImageFetch{big_path.string(), "", 1024});
    auto *big_err = std::get_if<ErrorResponse>(&bad_big);
    check(big_err && big_err->code == ErrorCode::Limit,
          "ImageFetch rejects oversized file with Limit");

    // Forbidden system path (/etc/passwd) rejected with Invalid.
    auto bad_etc = a.request(ImageFetch{"/etc/passwd", "", 0});
    auto *etc_err = std::get_if<ErrorResponse>(&bad_etc);
    check(etc_err && etc_err->code == ErrorCode::Invalid,
          "ImageFetch rejects /etc/passwd with Invalid");

    // Sensitive dotfile (~/.ssh/id_rsa) rejected with Invalid even if it holds PNG bytes.
    fs::path ssh_dir = fs::path(f.root) / ".ssh";
    fs::create_directories(ssh_dir);
    fs::path ssh_key = ssh_dir / "id_rsa";
    {
      std::ofstream out(ssh_key, std::ios::binary);
      out.write(png_bytes.data(), std::streamsize(png_bytes.size()));
    }
    auto bad_ssh_abs = a.request(ImageFetch{ssh_key.string(), "", 0});
    auto *ssh_abs_err = std::get_if<ErrorResponse>(&bad_ssh_abs);
    check(ssh_abs_err && ssh_abs_err->code == ErrorCode::Invalid,
          "ImageFetch rejects $HOME/.ssh/id_rsa with Invalid");

    auto bad_ssh_tilde = a.request(ImageFetch{"~/.ssh/id_rsa", "", 0});
    auto *ssh_tilde_err = std::get_if<ErrorResponse>(&bad_ssh_tilde);
    check(ssh_tilde_err && ssh_tilde_err->code == ErrorCode::Invalid,
          "ImageFetch rejects ~/.ssh/id_rsa with Invalid");
  }

  // Wired FleetMesh + FleetBind multiplexer between two real daemons.
  Fixture peer_f(daemon_exe, false, true);
  Client peer_direct(peer_f.socket, wire_v5_server_revision);
  auto peer_space = peer_direct.call<SpaceState>(
      SpaceCreate{"remote-space", "/tmp", {}, ""});
  {
    Client fc(f.socket, wire_v5_server_revision);
    auto fcaps = fc.call<ServerCapabilities>(ClientNegotiate{
        WireCapFleetMesh | WireCapCompactFrames | WireCapHeartbeat, 16,
        1024 * 1024, 0});
    check((fcaps.capabilities & WireCapFleetMesh) != 0,
          "FleetMesh capability negotiated");
    check(fc.call<FleetPeersListing>(FleetPeersList{}).peers.empty(),
          "initial fleet peer list is empty");
    FleetPeerSpec spec;
    spec.id = "peer1";
    spec.label = "Peer One";
    spec.cmd = {daemon_exe, "ctl", "--socket", peer_f.socket, "connect"};
    spec.auto_connect = true;
    fc.call<Ack>(FleetPeerUpsert{spec});

    bool connected = false;
    for (int i = 0; i < 80; ++i) {
      auto listing = fc.call<FleetPeersListing>(FleetPeersList{});
      for (const auto &p : listing.peers) {
        if (p.id == "peer1" && p.state == FleetPeerState::Connected &&
            p.daemon_id == peer_direct.welcome.daemon_id) {
          connected = true;
          break;
        }
      }
      if (connected)
        break;
      std::this_thread::sleep_for(50ms);
    }
    check(connected, "FleetMesh connected to peer1 via shared pipe");

    // Two independent FleetBind local clients share the single upstream peer pipe.
    auto open_bound = [&]() {
      Fd fd = connect_local(f.socket);
      send_packet(fd.fd, {{1}, FleetBind{"peer1"}});
      auto ack = receive_packet(fd.fd);
      check(ack.request_id.value == 1 &&
                std::holds_alternative<Ack>(ack.message),
            "FleetBind succeeds");
      send_packet(fd.fd, {{2}, Hello{wire_v5_server_revision, "bound-test"}});
      auto wel = receive_packet(fd.fd);
      check(wel.request_id.value == 2 &&
                std::holds_alternative<Welcome>(wel.message),
            "FleetBind synthesizes peer Welcome");
      auto &w = std::get<Welcome>(wel.message);
      check(w.daemon_id == peer_direct.welcome.daemon_id,
            "FleetBind Welcome carries remote daemon_id");
      return fd;
    };
    Fd b1 = open_bound();
    Fd b2 = open_bound();
    send_packet(b1.fd, {{3}, WorkspaceGet{}});
    send_packet(b2.fd, {{4}, WorkspaceGet{}});
    auto r1 = receive_packet(b1.fd);
    auto r2 = receive_packet(b2.fd);
    check(r1.request_id.value == 3 &&
              std::holds_alternative<WorkspaceState>(r1.message),
          "FleetBind client 1 gets remote WorkspaceState");
    check(r2.request_id.value == 4 &&
              std::holds_alternative<WorkspaceState>(r2.message),
          "FleetBind client 2 gets remote WorkspaceState");
    bool saw_remote_space = false;
    for (const auto &sp : std::get<WorkspaceState>(r1.message).spaces)
      if (sp.space_id == peer_space.space_id && sp.name == "remote-space")
        saw_remote_space = true;
    check(saw_remote_space, "FleetBind exposes remote daemon spaces");

    // Self-loop guard: a peer pointing back at this daemon's own daemon_id
    // must be rejected during handshake and disabled (never mounted as a peer).
    {
      FleetPeerSpec self_spec;
      self_spec.id = "self-loop";
      self_spec.label = "Self Loop";
      self_spec.cmd = {daemon_exe, "ctl", "--socket", f.socket, "connect"};
      self_spec.auto_connect = true;
      fc.call<Ack>(FleetPeerUpsert{self_spec});
      bool rejected_self = false;
      for (int i = 0; i < 80; ++i) {
        auto listing = fc.call<FleetPeersListing>(FleetPeersList{});
        for (const auto &p : listing.peers) {
          if (p.id == "self-loop" &&
              p.state == FleetPeerState::Disconnected &&
              p.daemon_id.value == 0 &&
              p.error.find("self-loop") != std::string::npos) {
            rejected_self = true;
            break;
          }
        }
        if (rejected_self)
          break;
        std::this_thread::sleep_for(50ms);
      }
      check(rejected_self,
            "FleetMesh rejects self-loop peer matching local daemon_id");
      fc.call<Ack>(FleetPeerRemove{"self-loop"});
    }

#ifdef SIDE2_TEST_DESKTOP
    {
      auto peer_term =
          peer_direct
              .call<TerminalCreated>(TerminalCreate{
                  80,
                  24,
                  "/tmp",
                  {"/bin/sh", "-c", "printf FLEET_PTY_OK; read x"}})
              .session_id;
      bool saw_output = false;
      for (int i = 0; i < 60; ++i) {
        auto tf =
            peer_direct.call<TerminalFrame>(TerminalAttach{peer_term, {}});
        if (contains(tf, "FLEET_PTY_OK")) {
          saw_output = true;
          break;
        }
        std::this_thread::sleep_for(50ms);
      }
      check(saw_output, "remote peer terminal produced initial output");

      auto fws = ui::Workspace::connect_fleet_peer(f.socket, "peer1", [] {});
      check(fws && fws->healthy() &&
                fws->welcome.daemon_id == peer_direct.welcome.daemon_id,
            "ui::Workspace::connect_fleet_peer binds cleanly to peer1");
      // Regression: FleetBind repacks TerminalAttach replies into
      // CompactTerminalFrame when WireCapCompactFrames is negotiated.
      const auto *sf = fws->screen_for(peer_term);
      check(sf != nullptr && sf->session_id == peer_term && sf->cols == 80 &&
                sf->rows == 24,
            "FleetBind Workspace::screen_for unpacks CompactTerminalFrame");
      check(sf != nullptr && contains(*sf, "FLEET_PTY_OK"),
            "FleetBind Workspace::screen_for preserves remote terminal cells");
      fws->terminal(peer_term, true);
      check(fws->screen.session_id == peer_term && fws->screen.cols == 80 &&
                fws->screen.rows == 24 && contains(fws->screen, "FLEET_PTY_OK"),
            "FleetBind Workspace::terminal unpacks CompactTerminalFrame");
      peer_direct.call<Ack>(TerminalClose{peer_term, SIGKILL});
    }
#endif
    fc.call<Ack>(FleetPeerRemove{"peer1"});
    check(fc.call<FleetPeersListing>(FleetPeersList{}).peers.empty(),
          "FleetPeerRemove cleans up peer1");
  }

#ifdef SIDE2_TEST_DESKTOP
  {
    ui::Workspace ws(f.socket, [] {});
    check(ws.local_socket_path == f.socket, "Workspace records local_socket_path");
    check(ws.welcome.version == lifecycle_server_revision,
          "Workspace negotiates rev 8");
    check((ws.server_capabilities & core_caps) == core_caps,
          "Workspace records negotiated server_capabilities");
    check(!ws.replay_gap && ws.last_event_seq >= stale_seq + 520,
          "Workspace records initial event_seq and replay_gap");
    ws.rtt_ms = 999999;
    ws.send_ping();
    ws.request(TerminalList{});
    check(ws.rtt_ms < 5000, "Workspace send_ping updates rtt_ms");
    check(ws.drain_transcript_updates().empty(),
          "Workspace drain_transcript_updates initially empty");
    bool fleet_missing = false;
    try {
      (void)ui::Workspace::connect_fleet_peer(f.socket, "unknown-peer", [] {});
    } catch (const Problem &p) {
      fleet_missing = p.code == ErrorCode::Missing;
    }
    check(fleet_missing, "connect_fleet_peer surfaces unknown peer Missing");
  }
#endif

  // Prompt V2 binary negotiation & dual v1/v2 client fanout check.
  {
    Client v2_cli(f.socket, lifecycle_server_revision);
    auto v2_caps = v2_cli.call<ServerCapabilities>(
        ClientNegotiate{WireCapPromptV2 | WireCapEventReplay, 0, 0, 0});
    check((v2_caps.capabilities & WireCapPromptV2) != 0,
          "ServerCapabilities advertises WireCapPromptV2");

    Client v1_cli(f.socket, lifecycle_server_revision);
    Client mcp_cli(f.socket, lifecycle_server_revision);
    send_packet(
        mcp_cli.fd.fd,
        {{++mcp_cli.seq},
         McpRequest{
             R"({"jsonrpc":"2.0","id":77,"method":"tools/call","params":{"name":"side2_ask_user","arguments":{"title":"Release check","question":"Pick targets","options":[{"label":"Linux","description":"x86_64","recommended":true},{"label":"ARM64","description":"aarch64"}],"multi_select":true,"allow_custom":true,"custom_placeholder":"Extra notes"}}})"}});

    auto p2 = v2_cli.push<PromptV2Opened>(
        [](const PromptV2Opened &p) { return p.title == "Release check"; });
    check(p2.questions.size() == 1 && p2.questions[0].multi_select &&
              p2.questions[0].allow_custom &&
              p2.questions[0].options.size() == 2 &&
              p2.questions[0].options[0].recommended &&
              p2.questions[0].options[0].description == "x86_64",
          "v2 client received full PromptV2Opened");

    auto p1 = v1_cli.push<PromptOpened>(
        [&](const PromptOpened &p) { return p.prompt_id == p2.prompt_id; });
    check(p1.question == "Pick targets" &&
              p1.options == std::vector<std::string>({"Linux", "ARM64"}),
          "v1 client received downgraded PromptOpened");

    auto list_v2 = v2_cli.call<PromptV2Listing>(PromptsV2Read{});
    check(list_v2.prompts.size() == 1 &&
              list_v2.prompts[0].prompt_id == p2.prompt_id,
          "PromptsV2Read returns pending PromptV2Opened");
    auto list_v1 = v1_cli.call<PromptListing>(PromptsRead{});
    check(list_v1.prompts.size() == 1 &&
              list_v1.prompts[0].prompt_id == p2.prompt_id,
          "PromptsRead returns downgraded PromptOpened");

    // Stale epoch returns already_resolved
    auto stale = v2_cli.call<PromptV2Result>(PromptV2Answer{
        p2.prompt_id, p2.prompt_epoch + 9, "req-stale", false,
        {PromptQuestionAnswer{"q1", 0, -1, {0}, ""}}});
    check(stale.status == "already_resolved" && stale.option_index == -1,
          "stale prompt_epoch returns already_resolved");

    // Multi-select + multiline custom text
    PromptV2Answer ans{
        p2.prompt_id,
        p2.prompt_epoch,
        "req-v2-multi",
        false,
        {PromptQuestionAnswer{"q1", 0, -1, {0, 1}, "ship now\nwith checksums"}}};
    auto r2 = v2_cli.call<PromptV2Result>(ans);
    check(r2.status == "answered" && r2.option_index == 0 &&
              r2.answers.size() == 1 &&
              r2.answers[0].selected_indices == std::vector<int32_t>({0, 1}) &&
              r2.answers[0].selected_labels ==
                  std::vector<std::string>({"Linux", "ARM64"}) &&
              r2.answers[0].custom_text == "ship now\nwith checksums" &&
              r2.answers[0].answer ==
                  "Linux, ARM64: ship now\nwith checksums",
          "PromptV2Answer multi-select + multiline custom_text result");

    // Idempotent retry with same request_id returns original result
    auto r2_retry = v2_cli.call<PromptV2Result>(ans);
    check(r2_retry.status == "answered" && r2_retry.option_index == 0 &&
              r2_retry.answers.size() == 1 &&
              r2_retry.answers[0].answer == r2.answers[0].answer,
          "PromptV2Answer idempotent retry returns identical result");

    // Push events match client capabilities (v2 gets PromptV2Result, v1 gets PromptResult)
    auto ev_r2 = v2_cli.push<PromptV2Result>(
        [&](const PromptV2Result &r) { return r.prompt_id == p2.prompt_id; });
    check(ev_r2.status == "answered" && ev_r2.answers.size() == 1,
          "v2 client received PromptV2Result push");
    auto ev_r1 = v1_cli.push<PromptResult>(
        [&](const PromptResult &r) { return r.prompt_id == p2.prompt_id; });
    check(ev_r1.status == "answered" && ev_r1.option_index == 0,
          "v1 client received downgraded PromptResult push");

    // MCP caller unblocked with v2 structuredContent
    Packet mcp_pkt;
    for (;;) {
      mcp_pkt = receive_packet(mcp_cli.fd.fd);
      if (mcp_pkt.request_id.value == mcp_cli.seq)
        break;
    }
    auto *mcp_resp = std::get_if<McpResponse>(&mcp_pkt.message);
    check(mcp_resp != nullptr &&
              mcp_resp->json.find("\"schema_version\":2") != std::string::npos &&
              mcp_resp->json.find("Linux, ARM64: ship now\\nwith checksums") !=
                  std::string::npos,
          "MCP side2_ask_user completed with v2 structuredContent");
  }

  a.call<Ack>(TerminalInputBytes{sid, "\n"});
  check(a.push<TerminalExited>([&](const TerminalExited &e) {
           return e.session_id == sid;
         }).exit_code == 0,
        "wire_v5 shell exited cleanly");
}

void config_sync(Fixture &f) {
  Client writer(f.socket, config_server_revision);
  Client peer(f.socket, config_server_revision);
  Client legacy(f.socket, transcript_server_revision);
  const auto root = fs::path(f.root) / ".config/side2";
  constexpr uint64_t time = 1700000000123;
  auto error = [&](Message m, ErrorCode code) {
    auto reply = writer.request(std::move(m));
    auto *err = std::get_if<ErrorResponse>(&reply);
    check(err && err->code == code, "config RPC error code");
  };
  auto rejected = [&](const std::string &path) {
    error(ConfigFileGet{path}, ErrorCode::Invalid);
    error(ConfigFilePut{path, time, "bad"}, ErrorCode::Invalid);
  };
  auto get = [&](const std::string &path) {
    return writer.call<ConfigFileData>(ConfigFileGet{path});
  };
  auto put = [&](const std::string &path, uint64_t ms, std::string data) {
    writer.call<Ack>(ConfigFilePut{path, ms, std::move(data)});
  };
  auto manifest = [&] {
    return writer.call<ConfigManifest>(ConfigManifestGet{}).files;
  };
  check(manifest().empty(), "empty config manifest");
  error(ConfigFileGet{"keybinds.lua"}, ErrorCode::Missing);
  for (const char *path :
       {"settings.lua", "hosts.lua", "../x", "/fleet.lua", "themes/.hidden.lua",
        "themes/a..b.lua", "themes/sub/a.lua", "themes/.lua", "themes/bad$.lua",
        "themes/a.txt"})
    rejected(path);
  rejected(std::string("keybinds.lua\0suffix", 19));
  check(!fs::exists(root), "reads and invalid paths never create config root");

  const std::string key = "keybinds.lua";
  put(key, time, "abc");
  for (auto *client : {&writer, &peer}) {
    auto event = client->push<ConfigChanged>([](auto &) { return true; });
    check(event.relpath == key && event.mtime_ms == time,
          "change broadcast to writer and peer");
  }
  legacy.call<TerminalListing>(TerminalList{});
  check(legacy.pushes.empty(), "legacy client receives no unknown config push");
  auto file = get(key);
  const std::string sha =
      "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad";
  check(file.relpath == key && file.mtime_ms == time && file.sha256 == sha &&
            file.content == "abc",
        "file metadata, SHA-256 and bytes");
  auto files = manifest();
  check(files.size() == 1 &&
            files[0].fields() == ConfigFileMeta{key, time, sha, 3}.fields(),
        "manifest matches disk");
  struct stat before {};
  struct stat after {};
  check(stat(root.c_str(), &before) == 0 && (before.st_mode & 0777) == 0700,
        "private config root");
  Fd original(open((root / key).c_str(), O_RDONLY));
  check(fstat(original.fd, &before) == 0 && (before.st_mode & 0777) == 0600 &&
            before.st_mtim.tv_sec == time / 1000 &&
            before.st_mtim.tv_nsec == (time % 1000) * 1000000,
        "on-disk private mode and exact timestamp");
  put(key, time - 1, "stale");
  put(key, time, "tie");
  put(key, time + 99, "abc");
  check(stat((root / key).c_str(), &after) == 0 &&
            after.st_ino == before.st_ino && get(key).mtime_ms == time &&
            get(key).content == "abc",
        "no-op preserves file and timestamp");
  peer.call<ConfigManifest>(
      ConfigManifestGet{}); // ordered barrier after all three puts
  check(peer.pushes.empty() && writer.pushes.empty(), "no-op never broadcasts");
  // Equal-timestamp tie-break: higher SHA-256 ("def" = cb83... > "abc" = ba78...) wins.
  put(key, time, "def");
  auto tie_win = get(key);
  check(tie_win.content == "def" && tie_win.mtime_ms == time,
        "equal-timestamp higher hash wins tie-break");
  auto tie_push = peer.push<ConfigChanged>([&](const ConfigChanged &e) {
    return e.relpath == key && e.mtime_ms == time;
  });
  check(tie_push.relpath == key, "tie-break replacement broadcasts");
  const std::string binary("abc\0\xff", 5);
  put(key, time + 1, binary);
  char old[3]{};
  check(stat((root / key).c_str(), &after) == 0 &&
            after.st_ino != before.st_ino &&
            read(original.fd, old, sizeof old) == 3 &&
            std::string_view(old, 3) == "abc",
        "replacement is atomic for open readers");
  file = get(key);
  check(file.content == binary && file.mtime_ms == time + 1 &&
            file.sha256 == "77cb6bea091ff250af304a09024b0c526be6a21014a91ab56e7"
                           "88c63a69e811f",
        "binary config round trip");

  auto outside = fs::path(f.root) / "outside";
  std::ofstream(outside) << "private";
  fs::create_symlink(outside, root / "fleet.lua");
  rejected("fleet.lua");
  fs::create_directory_symlink(f.root, root / "themes");
  rejected("themes/x.lua");
  fs::remove(root / "themes");
  fs::remove(root / "fleet.lua");
  put("themes/A_2-dark.v1.lua", time, "");
  fs::create_symlink(outside, root / "themes/link.lua");
  rejected("themes/link.lua");
  check(mkfifo((root / "themes/pipe.lua").c_str(), 0600) == 0, "create FIFO");
  rejected("themes/pipe.lua");
  std::ofstream(root / "settings.lua") << "local font";
  put("fleet.lua", time, "fleet");
  put("preferences.lua", time, std::string(262144, 'x'));
  check(get("preferences.lua").sha256 ==
            "d509bff642a353f88582e8a846ecae041c333b79c57a7a24ff310fbdb7e914e9",
        "exact limit and multi-block SHA-256");
  error(ConfigFilePut{"preferences.lua", time + 1, std::string(262145, 'x')},
        ErrorCode::Limit);
  std::ofstream(root / "themes/large.lua") << std::string(262145, 'y');
  error(ConfigFileGet{"themes/large.lua"}, ErrorCode::Limit);
  files = manifest();
  check(files.size() == 4 && files[0].relpath == "fleet.lua" &&
            files[1].relpath == key && files[2].relpath == "preferences.lua" &&
            files[3].relpath == "themes/A_2-dark.v1.lua" &&
            files[3].size == 0 &&
            files[3].sha256 == "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934"
                               "ca495991b7852b855",
        "sorted manifest includes only eligible regular files");
  check(stat((root / "themes").c_str(), &after) == 0 &&
            (after.st_mode & 0777) == 0700,
        "private themes directory");
#ifdef SIDE2_TEST_DESKTOP
  {
    ui::Workspace ws(f.socket, [] {});
    check(ws.config_manifest().files.size() == 4, "workspace manifest");
    ws.config_put("fleet.lua", time + 5, "updated");
    check(ws.config_get("fleet.lua").content == "updated" &&
              ws.pending_config_changes.size() == 1 &&
              ws.pending_config_changes.front().relpath == "fleet.lua" &&
              ws.pending_config_changes.front().mtime_ms == time + 5,
          "workspace receives change on its existing connection");
  }
#endif
  fs::rename(root, root.string() + "-saved");
  fs::create_directory_symlink(f.root, root);
  rejected(key);
  error(ConfigManifestGet{}, ErrorCode::Invalid);
}

void transcripts(Fixture &f) {
  Client c(f.socket);
  fs::path project = fs::path(f.root) / ".claude/projects/-work";
  fs::create_directories(project);
  auto path = project / "chat.jsonl";
  std::ofstream(path) << "abcdef";
  auto t = c.call<TerminalCreated>(TerminalCreate{
      80, 24, f.root, {"/bin/sh", "-c", "printf 'OpenAI Codex\\n'; read x"}});
  if (!contains(t.frame, "OpenAI Codex"))
    see(c, "OpenAI Codex");
  bool detected = false;
  for (auto &ag : c.call<AgentStatusListing>(AgentStatusList{}).items)
    if (ag.session_id == t.session_id)
      detected = ag.harness == "codex";
  check(detected, "detect agent banner in ordinary shell");
  c.call<AgentStatusUpdate>(AgentReport{t.session_id, AgentState::Idle, "hook",
                                        "ready", "claude", "chat", 1});
  auto found = c.call<TranscriptPath>(TranscriptFind{t.session_id, "", "", ""});
  check(found.path == fs::canonical(path) &&
            found.external_session_id == "chat",
        "resolve hook identity over visible banner");
  auto chunk = c.call<TranscriptChunk>(TranscriptTail{found.path, 99, 3});
  check(chunk.truncated && chunk.file_size == 6 && chunk.next_offset == 6 &&
            chunk.data == "def",
        "recover tail past EOF");
  fs::create_symlink(f.socket, project / "outside");
  auto reply = c.request(TranscriptTail{(project / "outside").string()});
  check(std::get<ErrorResponse>(reply).code == ErrorCode::Invalid,
        "reject escaping symlink");
  c.call<Ack>(TerminalInputBytes{t.session_id, "\n"});
}
void terminal(Fixture &f, const std::string &self) {
  Client c(f.socket);
  auto created = c.call<TerminalCreated>(
      TerminalCreate{32, 4, f.root, {self, "--pty-fixture", f.root}});
  auto id = created.session_id;
  auto initial = see(c, "READY");
  auto snap = c.call<TerminalFrame>(TerminalAttach{id, {}});
  auto &text = snap.changed.at(0).cells;
  check(text.at(0).grapheme == std::vector<uint32_t>{0xe9} &&
            text[1].grapheme == std::vector<uint32_t>{0x754c} &&
            text[1].wide == 1 && text[2].wide == 2,
        "wide UTF-8");
  auto &cell = text[0];
  check(cell.fg.tag == ColorTag::RGB && cell.fg.r == 1 && cell.fg.g == 2 &&
            cell.fg.b == 3 && cell.bg.tag == ColorTag::Palette &&
            cell.bg.index == 202,
        "colors");
  check(cell.attrs == (Bold | Italic | Strike | Faint | Inverse) &&
            cell.underline == 1,
        "attributes");
  check(text.at(8).bg.tag == ColorTag::Palette && text.at(8).bg.index == 202 &&
            text.at(8).grapheme.empty(),
        "erased background cell");
  c.call<Ack>(TerminalInputBytes{id, "x"});
  auto delta = see(c, "READY!");
  check(!delta.is_full_snapshot && delta.changed.size() == 1 &&
            delta.changed[0].y == 1,
        "one-row damage");
  auto replay = c.call<TerminalFrame>(TerminalAttach{id, initial.generation});
  check(replay.generation == delta.generation && !replay.is_full_snapshot &&
            contains(replay, "READY!"),
        "ring replay");
  c.call<Ack>(TerminalInputBytes{id, "s"});
  for (SignalKind k : {SignalKind::PromptStart, SignalKind::InputStart,
                       SignalKind::OutputStart, SignalKind::CommandEnd,
                       SignalKind::Notification, SignalKind::Bell}) {
    auto e = c.push<TerminalSignal>([](auto &) { return true; });
    check(e.kind == k && e.session_id == id && e.generation >= delta.generation,
          "signal order and ownership");
    if (k == SignalKind::CommandEnd)
      check(e.exit_code == 0, "command status");
    if (k == SignalKind::Notification)
      check(e.body == "notice", "notification body");
  }
  see(c, "line8");
  auto h = c.call<ScrollbackRows>(TerminalScrollbackRead{id, 0, 128});
  bool historic = false;
  for (auto &row : h.rows)
    historic |= ascii(row).starts_with("line1");
  check(h.total >= 5 && historic, "historical rows");
  for (auto key : {GHOSTTY_KEY_ENTER, GHOSTTY_KEY_ARROW_UP, GHOSTTY_KEY_C}) {
    c.call<Ack>(
        TerminalKeyEvent{id, uint32_t(key), 1,
                         uint16_t(key == GHOSTTY_KEY_C ? GHOSTTY_MODS_CTRL : 0),
                         key == GHOSTTY_KEY_C ? "c" : ""});
  }
  see(c, "KEYS:0d1b5b4103");
  c.call<Ack>(TerminalResize{id, 40, 6, 8, 16});
  auto resized = c.push<TerminalFrame>(
      [&](auto &f) { return f.cols == 40 && f.rows == 6; });
  check(resized.is_full_snapshot && resized.changed.size() == 6,
        "resize pushed full snapshot");
  for (uint32_t y = 0; y < 6; ++y)
    check(resized.changed[y].y == y && resized.changed[y].cells.size() == 40,
          "resize populated every row");
  snap = c.call<TerminalFrame>(TerminalAttach{id, {}});
  check(snap.cols == 40 && snap.changed.size() == 6, "resize");
  c.call<Ack>(TerminalClose{id, SIGTERM});
  auto exit = c.push<TerminalExited>([](auto &) { return true; });
  check(exit.term_signal == SIGTERM, "child signal");
  c.call<Ack>(TerminalClose{id, {}});
  check(c.call<TerminalListing>(TerminalList{}).terminals.empty(),
        "close retired session");

  // DEC Mode 2026 (Synchronized Output): hold intermediate frames until
  // CSI ? 2026 l, and release automatically after safety timeout if stuck.
  {
    auto sync_c = c.call<TerminalCreated>(TerminalCreate{
        80,
        10,
        f.root,
        {"/bin/sh", "-c",
         "printf 'SYNC_INIT\\n'; sleep 0.05; "
         "printf '\\033[?2026h\\033[2J\\033[HINTERMEDIATE_HIDDEN\\n'; "
         "sleep 0.06; "
         "printf '\\033[2J\\033[HFINAL_BOTTOM\\n\\033[?2026l'; "
         "sleep 5"}});
    auto sid2 = sync_c.session_id;
    bool saw_intermediate = false;
    bool saw_final = contains(sync_c.frame, "FINAL_BOTTOM");
    if (!saw_final) {
      for (int i = 0; i < 64 && !saw_final; ++i) {
        auto fr = c.push<TerminalFrame>([&](auto &x) { return x.session_id == sid2; });
        if (contains(fr, "INTERMEDIATE_HIDDEN"))
          saw_intermediate = true;
        if (contains(fr, "FINAL_BOTTOM"))
          saw_final = true;
      }
    }
    check(saw_final, "DEC 2026 final frame arrived");
    check(!saw_intermediate,
          "DEC 2026 suppressed intermediate frame during render hold");
    c.call<Ack>(TerminalClose{sid2, SIGHUP});
    c.push<TerminalExited>([&](auto &x) { return x.session_id == sid2; });
    c.call<Ack>(TerminalClose{sid2, 0});

    // Unterminated Mode 2026 must release via safety timeout (~350ms).
    auto stuck_c = c.call<TerminalCreated>(TerminalCreate{
        80,
        10,
        f.root,
        {"/bin/sh", "-c",
         "printf '\\033[?2026hSTUCK_SYNC_VISIBLE\\n'; sleep 5"}});
    auto sid3 = stuck_c.session_id;
    if (!contains(stuck_c.frame, "STUCK_SYNC_VISIBLE"))
      see(c, "STUCK_SYNC_VISIBLE");
    c.call<Ack>(TerminalClose{sid3, SIGHUP});
    c.push<TerminalExited>([&](auto &x) { return x.session_id == sid3; });
    c.call<Ack>(TerminalClose{sid3, 0});
  }
}
void buffers(Fixture &f) {
  BufferId id;
  BufferRev rev;
  DaemonId original;
  std::string path = f.root + "/file";
  {
    Client c(f.socket);
    original = c.welcome.daemon_id;
    std::ofstream(path) << "α";
    auto b = c.call<BufferSnapshot>(BufferOpen{path});
    id = b.buffer_id;
    check(c.call<BufferSnapshot>(BufferOpen{f.root + "/./file"}).buffer_id ==
              id,
          "canonical file");
    auto bad = c.request(BufferEdit{id, b.buffer_rev, 1, 1, "x", 2});
    check(std::get<ErrorResponse>(bad).code == ErrorCode::Invalid,
          "UTF-8 boundary");
    auto ok = c.call<BufferEditResult>(
        BufferEdit{id, b.buffer_rev, 2, 2, " beta", 4});
    check(ok.ok, "edit");
    auto conflict = c.call<BufferEditResult>(
        BufferEdit{id, b.buffer_rev, 0, 0, "wrong", 0});
    check(!conflict.ok && conflict.buffer_rev == ok.buffer_rev &&
              conflict.error == ErrorCode::RevisionConflict,
          "stale edit");
    auto saved = c.call<BufferSnapshot>(BufferSave{id, {}});
    check(!saved.dirty && saved.text == "α beta", "saved bytes");
    std::ifstream file(path);
    std::string line;
    getline(file, line);
    check(line == saved.text, "file on disk");
    auto change = c.call<BufferEditResult>(
        BufferEdit{id, saved.buffer_rev, 2, 7, "!", 2});
    rev = change.buffer_rev;
    c.call<LayoutSnapshot>(LayoutSet{"two panes"});
  }
  f.stop(SIGKILL);
  {
    std::ofstream tail(f.root + "/state/buffers.journal",
                       std::ios::binary | std::ios::app);
    tail.write("\0\0\0\0\0\0", 6);
  }
  f.start();
  {
    Client c(f.socket);
    check(c.welcome.daemon_id != original, "new incarnation");
    auto b = c.call<BufferSnapshot>(BufferGet{id});
    check(b.text == "α!" && b.dirty && b.cursor_byte_offset == 2 &&
              b.buffer_rev == rev,
          "crash recovery after zero-extended torn tail");
    check(c.welcome.layout.blob == "two panes" && c.welcome.buffers.size() == 1,
          "workspace recovery");
  }
  f.stop(SIGKILL);
  {
    std::ofstream tail(f.root + "/state/buffers.journal",
                       std::ios::binary | std::ios::app);
    tail.write("\x00\x00\x00\x01", 4);
  }
  f.start();
  Client c(f.socket);
  auto b = c.call<BufferSnapshot>(BufferGet{id});
  check(b.text == "α!" && b.dirty && b.cursor_byte_offset == 2 &&
            b.buffer_rev == rev,
        "crash recovery after 4-byte torn header");
  c.call<Ack>(BufferClose{id});
  check(c.call<BufferListing>(BufferList{}).buffers.empty(), "close buffer");
}
void lsp(Fixture &f) {
  Client c(f.socket), other(f.socket);
  auto path = f.root + "/delayed.cpp";
  std::ofstream(path) << "🌱bad\nαβhere";
  auto b = c.call<BufferSnapshot>(BufferOpen{path});
  auto id = b.buffer_id;
  auto diag = c.push<BufferDiagnostics>(
      [&](auto &d) { return d.buffer_id == id && !d.items.empty(); });
  check(diag.items.front().col == 2 &&
            diag.items.front().message == "mock diagnostic",
        "diagnostic UTF-16 conversion");
  send_packet(c.fd.fd, {{++c.seq}, LspHover{id, 1, 2}});
  for (int i = 0; i < 100 && !fs::exists(f.root + "/delayed.waiting"); ++i)
    std::this_thread::sleep_for(5ms);
  check(fs::exists(f.root + "/delayed.waiting"), "hover in flight");
  auto start = std::chrono::steady_clock::now();
  other.call<BufferListing>(BufferList{});
  check(std::chrono::steady_clock::now() - start < 500ms, "LSP stalled daemon");
  std::ofstream(f.root + "/delayed.release");
  Packet response;
  do {
    response = receive_packet(c.fd.fd);
  } while (!response.request_id.value);
  check(std::get<LspHoverResult>(response.message).markdown == "mock hover",
        "hover");
  auto loc = c.call<LspLocations>(LspDefinition{id, 1, 1}).locations.at(0);
  check(loc.path == path && loc.line == 2 && loc.col == 3, "definition");
  check(c.call<LspCompletions>(LspComplete{id, 1, 1}).items.at(0).insert_text ==
            "Result",
        "completion");

  // Finding #15: killing the language server must recover with bounded backoff
  // and re-sync open documents + serve new files without restarting side2d.
  std::vector<pid_t> lsp_pids;
  {
    std::ifstream kids("/proc/" + std::to_string(f.pid) + "/task/" +
                       std::to_string(f.pid) + "/children");
    for (pid_t kid; kids >> kid;)
      lsp_pids.push_back(kid);
  }
  check(!lsp_pids.empty(), "found spawned LSP child");
  for (pid_t kid : lsp_pids)
    kill(kid, SIGKILL);
  auto cleared = c.push<BufferDiagnostics>(
      [&](auto &d) { return d.buffer_id == id && d.items.empty(); });
  check(cleared.items.empty(), "LSP crash cleared diagnostics");
  auto path2 = f.root + "/second.cpp";
  std::ofstream(path2) << "int recovered = 1;\n";
  auto b2 = c.call<BufferSnapshot>(BufferOpen{path2});
  // Wait past the initial 200ms restart backoff and verify both documents
  // receive diagnostics and hover responses from the restarted LSP.
  auto diag2 = c.push<BufferDiagnostics>(
      [&](auto &d) { return d.buffer_id == b2.buffer_id && !d.items.empty(); });
  check(diag2.items.front().message == "mock diagnostic",
        "restarted LSP published diagnostics for second buffer");
  check(c.call<LspHoverResult>(LspHover{b2.buffer_id, 1, 1}).markdown ==
            "mock hover",
        "restarted LSP hover on second buffer");
  check(c.call<LspHoverResult>(LspHover{id, 1, 2}).markdown == "mock hover",
        "restarted LSP hover on original buffer");
}
void proposals_and_disk(Fixture &f) {
  Client c(f.socket);
  auto path = f.root + "/review.txt";
  std::ofstream(path) << "abc\ndef\nghi\n";
  auto b = c.call<BufferSnapshot>(BufferOpen{path});
  auto id = b.buffer_id;
  auto list = [&]() {
    return c.call<ProposalListing>(BufferListProposals{id}).proposals;
  };
  auto get = [&]() { return c.call<BufferSnapshot>(BufferGet{id}); };
  auto p = c.call<ProposalCreated>(BufferProposeDiff{
      id, b.buffer_rev, "agent", {{0, 3, "long"}, {8, 11, "last"}}});
  c.call<Ack>(BufferResolveHunk{id, p.proposal_id, 0, true});
  check(list()[0].hunks[0].start_byte == 9, "shift remaining hunk");
  c.call<Ack>(BufferResolveHunk{id, p.proposal_id, 1, false});
  check(get().text == "long\ndef\nghi\n" && list().empty(),
        "partial acceptance");
  for (uint64_t pos : {0, 7})
    check(std::get<ErrorResponse>(
              c.request(BufferProposeDiff{
                  id, b.buffer_rev, "stale", {{pos, pos, "!"}}}))
                  .code == ErrorCode::RevisionConflict,
          "strict stale rule");
  b = c.call<BufferSnapshot>(BufferUndo{id, get().buffer_rev});
  check(!b.dirty && b.text.starts_with("abc"), "undo accepted hunk");
  std::ofstream(path + ".tmp") << "disk\ndef\nghi\n";
  fs::rename(path + ".tmp", path);
  for (int i = 0; i < 100 && !(b = get()).text.starts_with("disk"); ++i)
    std::this_thread::sleep_for(5ms);
  check(!b.dirty && b.text.starts_with("disk"), "clean rename reload");
  c.call<BufferEditResult>(BufferEdit{id, b.buffer_rev, 0, 4, "local", 0});
  std::ofstream(path) << "external\ndef\nother\n";
  std::vector<ProposalCreated> ps;
  for (int i = 0; i < 100 && (ps = list()).empty(); ++i)
    std::this_thread::sleep_for(5ms);
  check(get().text == "local\ndef\nghi\n" && ps.size() == 1 &&
            ps[0].label == "disk-change" && ps[0].hunks.size() == 2,
        "dirty disk reconciliation");
  c.call<Ack>(BufferResolveHunk{id, ps[0].proposal_id, 0, false});
  c.call<Ack>(BufferResolveHunk{id, ps[0].proposal_id, 1, true});
  check(get().text == "local\ndef\nother\n",
        "kept local edit and accepted disk hunk");
}
void search(Fixture &f) {
  Client c(f.socket);
  fs::create_directories(f.root + "/src");
  std::ofstream(f.root + "/.gitignore") << "ignored*\n";
  auto path = f.root + "/src/render.cpp";
  std::ofstream(path) << "// é target\nint render_scene(){return 1;}";
  std::ofstream(f.root + "/ignored_render") << "target";
  std::ofstream(f.root + "/renderer_extra.cpp") << "";
  c.call<BufferSnapshot>(BufferOpen{path});
  auto find = [&](SearchMode m, std::string q) {
    return c.call<WorkspaceSearchResult>(WorkspaceSearch{f.root, m, q, 30})
        .items;
  };
  auto files = find(SearchMode::Files, "src/rend");
  check(files.size() == 1 && files[0].path == path, "fuzzy ranking");
  check(find(SearchMode::Files, "ignored_render").empty(), "gitignore");
  auto grep = find(SearchMode::Grep, "target");
  check(grep.size() == 1 && grep[0].path == path && grep[0].line == 1 &&
            grep[0].col == 6,
        "grep Unicode column");
  auto syms = find(SearchMode::Symbols, "rscene");
  check(syms.size() == 1 && syms[0].label == "render_scene" &&
            syms[0].line == 2,
        "AST symbols");

  // Use a local rg stand-in that delays its first byte, closes stdout,
  // then hangs. Neither step can block other clients or hold the worker.
  f.stop();
  std::ofstream(f.root + "/rg")
      << "#!/bin/sh\n: > \"$0.started\"\nsleep 0.18\nexec 1>&-\nexec sleep 4\n";
  check(chmod((f.root + "/rg").c_str(), 0700) == 0, "make fixture executable");
  std::string saved_path = getenv("PATH");
  setenv("PATH", (f.root + ":" + saved_path).c_str(), 1);
  f.start();
  setenv("PATH", saved_path.c_str(), 1);
  Client healthy(f.socket);
  auto begin_search = [&](Client &client) {
    send_packet(client.fd.fd,
                {{++client.seq}, WorkspaceSearch{f.root, SearchMode::Grep,
                                                "delayed", 20}});
    for (int i = 0; i < 100 && !fs::exists(f.root + "/rg.started"); ++i)
      std::this_thread::sleep_for(3ms);
    check(fs::exists(f.root + "/rg.started"), "slow search began");
  };
  Client slow(f.socket);
  begin_search(slow);
  auto started = std::chrono::steady_clock::now();
  healthy.call<BufferListing>(BufferList{});
  check(std::chrono::steady_clock::now() - started < 100ms,
        "unrelated IPC while file search is waiting");
  auto response = receive_packet(slow.fd.fd);
  while (!response.request_id.value)
    response = receive_packet(slow.fd.fd);
  check(response.request_id.value == slow.seq &&
            std::holds_alternative<WorkspaceSearchResult>(response.message) &&
            std::chrono::steady_clock::now() - started < 600ms,
        "early EOF does not cause unbounded child wait");
  fs::remove(f.root + "/rg.started");
  {
    Client canceled(f.socket);
    begin_search(canceled);
  }
  started = std::chrono::steady_clock::now();
  auto next = healthy.call<WorkspaceSearchResult>(
      WorkspaceSearch{f.root, SearchMode::Files, "src/rend", 30});
  check(next.items.size() == 1 && std::chrono::steady_clock::now() - started < 150ms,
        "disconnect cancels the worker before its deadline");
}
void folding(Client &c, const std::string &root) {
  using K = FoldKind;
  auto verify = [&](const char *name, const char *src,
                    std::initializer_list<FoldRange> expected) {
    auto path = root + "/" + name;
    std::ofstream(path) << src;
    auto b = c.call<BufferSnapshot>(BufferOpen{path});
    auto result = c.call<BufferFolds>(BufferFoldsRead{b.buffer_id});
    check(result.buffer_id == b.buffer_id && result.buffer_rev == b.buffer_rev,
          "fold RPC snapshot identity");
    check(result.ranges.size() == expected.size(), name);
    size_t n = 0;
    for (auto range : expected)
      check(result.ranges[n++].fields() == range.fields(), name);
    return b;
  };
  verify("fold.cpp",
         "#include <a>\n#include <b>\nclass A {\n"
         "  void f() {\n    int x[] = {\n      1, 2\n    };\n  }\n};\n",
         {{0, 1, K::Import},
          {2, 8, K::Type},
          {3, 7, K::Function},
          {4, 6, K::Collection}});
  verify("fold.c", "struct S {\n  int x;\n};\nenum E {\n  X\n};",
         {{0, 2, K::Type}, {3, 5, K::Type}});
  verify("fold.lua", "local function f()\n  return {\n    key = 1\n  }\nend\n",
         {{0, 4, K::Function}, {1, 3, K::Collection}});
  auto json = verify("fold.json", "{\n  \"nested\": [\n    1\n  ]\n}",
                     {{0, 4, K::Collection}, {1, 3, K::Collection}});
  auto inserted = c.call<BufferEditResult>(
      BufferEdit{json.buffer_id, json.buffer_rev, 0, 0, "\n", 0});
  auto shifted = c.call<BufferFolds>(BufferFoldsRead{json.buffer_id});
  check(inserted.ok && shifted.buffer_rev == inserted.buffer_rev &&
            shifted.ranges.size() == 2 && shifted.ranges[0].start_line == 1 &&
            shifted.ranges[0].end_line == 5 &&
            shifted.ranges[1].start_line == 2,
        "incremental syntax tree moves nested folds after an edit");
  verify("fold.md",
         "Intro\n# A\n## B\n### C\n```\n# fake\n```\n"
         "## D\nbody\n# E\nlast",
         {{1, 8, K::Heading},
          {2, 6, K::Heading},
          {3, 6, K::Heading},
          {4, 6, K::Block},
          {7, 8, K::Heading},
          {9, 10, K::Heading}});
  verify("fold.py", "def f():\r\n\tif x:\r\n\t\tpass\r\n\r\n\tpass\r\nx = 0",
         {{0, 4, K::Indent}, {1, 2, K::Indent}});
  auto b = verify("fold.yaml", "items:\n  one:\n    - x\n\nother: 1\n",
                  {{0, 2, K::Indent}, {1, 2, K::Indent}});
  verify("fold.txt", "\nflat\ntext\n", {});
  auto edit = c.call<BufferEditResult>(
      BufferEdit{b.buffer_id, b.buffer_rev, 0, b.text.size(), "flat", 0});
  auto after = c.call<BufferFolds>(BufferFoldsRead{b.buffer_id});
  check(edit.ok && after.buffer_rev == edit.buffer_rev && after.ranges.empty(),
        "folds track unsaved buffer edits");
}
void syntax(Fixture &f) {
  Client c(f.socket);
  folding(c, f.root);
  using K = HighlightKind;
  {
    std::string path = f.root + "/notes.md";
    std::string text = "# Title\n> - `x` **bold** *em* [doc](path)\n```cpp\ncode\n```\n";
    std::ofstream(path) << text;
    auto id = c.call<BufferSnapshot>(BufferOpen{path}).buffer_id;
    auto spans = c.call<BufferHighlights>(BufferHighlightsRead{id, 0, 5}).spans;
    auto contains = [&](std::string_view token, K kind) {
      auto offset = text.find(token);
      for (auto span : spans)
        if (span.kind == kind && span.start_byte <= offset &&
            span.end_byte >= offset + token.size()) return true;
      return false;
    };
    check(contains("# Title", K::Function) && contains(">", K::Comment) &&
          contains("- ", K::Operator) && contains("`x`", K::String) &&
          contains("**bold**", K::Keyword) && contains("*em*", K::Type) &&
          contains("[doc](path)", K::Property), "Markdown block and inline styles");
    auto inside = c.call<BufferHighlights>(BufferHighlightsRead{id, 3, 1}).spans;
    check(inside.size() == 1 && inside[0].kind == K::String &&
          text.substr(inside[0].start_byte, inside[0].end_byte-inside[0].start_byte) == "code\n",
          "fence still colors viewport starting inside a code block");
  }
  for (bool lua : {false, true}) {
    std::string path = f.root + (lua ? "/a.lua" : "/a.cpp");
    std::string src =
        lua ? "-- doc\nfunction one() return \"text\" end\nfunction two() end"
            : "// doc\nconst char* one(){ return \"text\"; }\nint two(){}";
    std::ofstream(path) << src;
    auto b = c.call<BufferSnapshot>(BufferOpen{path});
    auto id = b.buffer_id;
    auto verify = [&](BufferRev rev, std::string_view word) {
      auto h = c.call<BufferHighlights>(BufferHighlightsRead{id, 0, 3});
      check(h.buffer_rev == rev, "highlight revision");
      auto has = [&](K kind, std::string_view label) {
        for (auto &v : h.spans)
          if (v.kind == kind &&
              src.substr(v.start_byte, v.end_byte - v.start_byte) == label)
            return true;
        return false;
      };
      check(has(K::Keyword, "return") && has(K::Function, word) &&
                has(K::String, "\"text\"") &&
                has(K::Comment, lua ? "-- doc" : "// doc"),
            "expected syntax colors");
    };
    verify(b.buffer_rev, "one");
    auto first =
        c.call<BufferOffset>(BufferAstMove{id, 0, AstOp::NextDef}).offset;
    auto second =
        c.call<BufferOffset>(BufferAstMove{id, first, AstOp::NextDef}).offset;
    check(first == 7 && second == src.rfind('\n') + 1 &&
              c.call<BufferOffset>(BufferAstMove{id, second, AstOp::PrevDef})
                      .offset == first,
          "definition motion");
    auto at = src.find("one");
    auto r = c.call<BufferEditResult>(
        BufferEdit{id, b.buffer_rev, at, at + 3, "three", at});
    src.replace(at, 3, "three");
    verify(r.buffer_rev, "three");
    b = c.call<BufferSnapshot>(BufferUndo{id, r.buffer_rev});
    src = b.text;
    verify(b.buffer_rev, "one");
    b = c.call<BufferSnapshot>(BufferRedo{id, b.buffer_rev});
    src = b.text;
    verify(b.buffer_rev, "three");
  }
}
void undo_redo(Fixture &f) {
  BufferId id;
  BufferRev rev;
  std::string path = f.root + "/undo.txt";
  {
    Client c(f.socket);
    auto b = c.call<BufferSnapshot>(BufferOpen{path});
    id = b.buffer_id;
    auto edit = [&](size_t a, size_t z, std::string value, size_t p) {
      rev = c.call<BufferEditResult>(BufferEdit{id, rev, a, z, value, p})
                .buffer_rev;
    };
    rev = b.buffer_rev;
    edit(0, 0, "a\nβ界\nend", 4);
    auto offset = [&](size_t line, size_t column) {
      auto result = c.call<BufferOffset>(BufferPosition{id, line, column});
      check(result.buffer_rev == rev, "index revision");
      return result.offset;
    };
    check(offset(2, 3) == 7 && offset(8, 1) == 11, "UTF-8 line index");
    rev = c.call<BufferSnapshot>(BufferSave{id, {}}).buffer_rev;
    edit(1, 8, "!", 2);
    check(offset(2, 1) == 5, "index after multiline removal");
    check(std::get<ErrorResponse>(c.request(BufferUndo{id, {1}})).code ==
              ErrorCode::RevisionConflict,
          "stale undo");
    auto restored = c.call<BufferSnapshot>(BufferUndo{id, rev});
    check(restored.buffer_rev > rev && !restored.dirty &&
              restored.text == "a\nβ界\nend" &&
              restored.cursor_byte_offset == 4,
          "undo to save");
    rev = restored.buffer_rev;
    check(offset(3, 1) == 8, "undo restored index");
    edit(0, 0, "", 0);
    // Force compaction with both an undo and a redo entry.
    rev = c.call<BufferSnapshot>(BufferSave{id, {}}).buffer_rev;
  }
  f.stop(SIGKILL);
  f.start();
  {
    Client c(f.socket);
    auto r = c.call<BufferSnapshot>(BufferRedo{id, rev});
    check(r.buffer_rev > rev && r.text == "a!end" && r.dirty &&
              r.cursor_byte_offset == 2,
          "compacted redo");
    rev = r.buffer_rev;
  }
  f.stop(SIGKILL);
  f.start();
  Client c(f.socket);
  auto restored = c.call<BufferSnapshot>(BufferUndo{id, rev});
  check(!restored.dirty && restored.text == "a\nβ界\nend" &&
            restored.cursor_byte_offset == 0,
        "replayed redo and saved marker");
  auto original = c.call<BufferSnapshot>(BufferUndo{id, restored.buffer_rev});
  check(original.text.empty() && original.dirty, "undo across save");
  rev = c.call<BufferEditResult>(
             BufferEdit{id, original.buffer_rev, 0, 0, "new", 3})
            .buffer_rev;
  check(std::get<ErrorResponse>(c.request(BufferRedo{id, rev})).code ==
            ErrorCode::Missing,
        "new content clears redo");
}
uint64_t hash_bytes(std::string_view data) {
  uint64_t value = 14695981039346656037ull;
  for (unsigned char b : data)
    value = (value ^ b) * 1099511628211ull;
  return value;
}
#ifdef SIDE2_TEST_DESKTOP
void terminal_kill(Fixture &f) {
  ui::Workspace ws(f.socket, [] {});
  Client observer(f.socket);
  auto other = ws.terminal_create(f.root, {"/bin/sleep", "60"});
  for (int sig : {0, SIGTERM}) {
    auto sid = ws.terminal_create(f.root, {"/bin/sleep", "60"});
    observer.call<TerminalFrame>(TerminalAttach{sid, {}});
    if (sig)
      ws.terminal(other); // Killing a background pane preserves the active one.
    check(!ws.kill_terminal(sid, -1) && ws.statuses.at(sid).alive,
          "invalid signal leaves terminal alive");
    check(sig ? ws.kill_terminal(sid, sig) : ws.kill_terminal(sid),
          "live terminal kill accepted");
    auto exited = observer.push<TerminalExited>(
        [&](auto &e) { return e.session_id == sid; });
    check(exited.term_signal == (sig ? sig : SIGHUP),
          "child received requested signal");
    auto deadline = std::chrono::steady_clock::now() + 2s;
    do {
      ws.drain();
      if (!ws.statuses.contains(sid))
        break;
      std::this_thread::sleep_for(1ms);
    } while (std::chrono::steady_clock::now() < deadline);
    auto list = observer.call<TerminalListing>(TerminalList{});
    check(list.terminals.size() == 1 &&
              list.terminals.front().session_id == other,
          "live PTY removed from daemon after exit");
    check(!ws.statuses.contains(sid) && !ws.screens.contains(sid) &&
              !ws.subscribed.contains(sid) && !ws.agent_statuses.contains(sid) &&
              !ws.unread.contains(sid) && !ws.attention.contains(sid),
          "retired terminal caches cleared");
    check(ws.screen.session_id == (sig ? other : SessionId{}),
          "only the killed active screen is cleared");
    check(!ws.kill_terminal(sid), "missing terminal returns false");
  }
  auto finished = ws.terminal_create(f.root, {"/bin/true"});
  observer.push<TerminalStatusUpdate>(
      [&](auto &st) { return st.session_id == finished && !st.alive; });
  check(ws.kill_terminal(finished) && !ws.statuses.contains(finished),
        "already exited session removed immediately");
}

void terminal_scroll_cache(Fixture &f) {
  ui::Workspace ws(f.socket, [] {});
  auto sid = ws.terminal_create(
      f.root,
      {"/bin/sh", "-c",
       "i=0; while [ $i -lt 1500 ]; do printf 'line-%04d\\n' $i; "
       "i=$((i+1)); done; echo READY; read extra; echo APPENDED; sleep 60"},
      40, 12);
  auto wait = [&](auto ready, const char *why) {
    auto deadline = std::chrono::steady_clock::now() + 4s;
    do {
      ws.drain();
      if (ready())
        return;
      std::this_thread::sleep_for(1ms);
    } while (std::chrono::steady_clock::now() < deadline);
    check(false, why);
  };
  wait([&] { return contains(ws.screen, "READY"); },
       "numbered scrollback ready");
  Client observer(f.socket);
  auto read = [&](uint32_t first, uint32_t count) {
    return observer.call<ScrollbackRows>(
        TerminalScrollbackRead{sid, first, count});
  };
  auto total = uint32_t(read(0, 1).total);
  check(total > 1000, "history spans several chunks");
  auto verify = [&](uint32_t offset) {
    auto view = ws.history_for(sid);
    auto expected =
        read(total - offset, std::min<uint32_t>(offset, ws.screen.rows));
    check(view.size() == expected.rows.size(), "visible history height");
    for (size_t i = 0; i < view.size(); ++i)
      check(view[i].y == expected.rows[i].y &&
                ascii(view[i]) == ascii(expected.rows[i]),
            "visible scrollback rows match daemon");
  };

  for (int i = 0; i < 4; ++i)
    ws.scroll_terminal(sid, .25);
  // Do not drain yet. More wheel input coalesces behind the one pending read.
  ws.scroll_terminal(100);
  ws.scroll_terminal(-100);
  check(!ws.scroll && ws.scroll_rpc_count == 1,
        "cold wheel never waits for a reply");
  wait([&] { return ws.scroll == 1; }, "fractional wheel scroll");
  auto warm = ws.scroll_rpc_count;
  check(warm <= 2, "cold read discovers total and fetches tail");
  for (int i = 0; i < 20; ++i)
    ws.scroll_terminal(10);
  verify(201);
  for (int i = 0; i < 20; ++i)
    ws.scroll_terminal(-9);
  verify(21);
  check(ws.scroll_rpc_count == warm, "cached steps perform zero scroll RPCs");
  ws.scroll_terminal(440); // Within 64 rows of the top of the 512-row tail.
  check(ws.scroll == 461 && ws.scroll_rpc_count == warm + 1,
        "prefetch before edge");
  ws.request(
      TerminalList{}); // Interleave an ordinary RPC with the async prefetch.
  ws.scroll_terminal(160);
  check(ws.scroll == 621 && ws.scroll_rpc_count == warm + 1,
        "prefetch covers next page");
  verify(621);

  auto second = ws.terminal_create(f.root, {"/bin/sleep", "60"});
  ws.scroll_terminal(sid, -10);
  check(!ws.scroll && ws.history.empty() && ws.scroll_for(sid) == 611 &&
            ws.screen.session_id == second,
        "background scrolling preserves focus");
  ws.terminal(sid);
  check(ws.scroll == 611 && ws.history.size() == 12,
        "switch restores viewport");
  ws.request(TerminalInputBytes{sid, "go\n"});
  check(!ws.scroll && ws.history.empty(), "terminal input snaps to bottom");
  wait([&] { return contains(ws.screen, "APPENDED"); }, "new output observed");
  auto old_total = total;
  total = uint32_t(read(0, 1).total);
  check(total > old_total, "new output extends history");
  ws.scroll_terminal(50);
  wait([&] { return ws.scroll == 50; }, "tail refreshed after new output");
  verify(50);
  ws.resize_session(sid, 160, 10, 8, 16);
  check(ws.scroll_for(sid) == 0 && ws.history.empty(),
        "resize drops stale rows");
  wait([&] { return ws.screen.cols == 160; }, "wide terminal frame ready");
  total = uint32_t(read(0, 1).total);
  warm = ws.scroll_rpc_count;
  ws.scroll_terminal(45);
  wait([&] { return ws.scroll == 45; }, "tail fits a cell-limited reply");
  verify(45);
  check(ws.scroll_rpc_count <= warm + 2,
        "wide terminal fetches the tail directly");
  ws.scroll_terminal(600);
  ws.request(TerminalInputBytes{sid, "x"});
  check(!ws.scroll && ws.history.empty(),
        "late reply cannot reopen a canceled scroll");
}
void terminal_selection_grid() {
  TerminalFrame frame;
  frame.cols = 80;
  frame.rows = 2;
  frame.changed.resize(4);
  std::vector<Row> history(1);
  // Lower-right split after growing the pane, before the dimensions catch up.
  ui::TerminalGrid grid(frame, history, {200, 100, 50, 50}, 5, 10);
  check(grid.size() == 5 && &grid[0] == &history[0] && &grid[4] == &frame.changed[3],
        "visible history and screen rows include the resized bottom line");
  check(grid.cell_at(205, 111) == std::pair{1, 1} &&
            grid.cell_at(270, 165) == std::pair{9, 4},
        "hit testing uses the clicked pane and clamps a drag past its bottom");
  // A shorter duplicate view clips a partially visible row at its own bounds.
  frame.rows = 24;
  ui::TerminalGrid smaller(frame, history, {0, 0, 80, 25}, 5, 10);
  check(smaller.size() == 3 && &smaller[2] == &frame.changed[1] &&
            smaller.cell_at(-5, 40) == std::pair{0, 2},
        "a smaller terminal view cannot select hidden rows");
  ui::TerminalGrid sparse(frame, {}, {0, 0, 400, 240}, 5, 10);
  check(sparse.size() == 4 && sparse.cell_at(400, 239) == std::pair{79, 3},
        "selection ends on the last supplied row of a sparse frame");
}

void multi_client_resize_no_pingpong(Fixture &f) {
  ui::Workspace a(f.socket, [] {});
  ui::Workspace b(f.socket, [] {});
  auto sid = a.terminal_create(f.root, {"/bin/sleep", "60"});
  b.terminal(sid);
  a.resize_session(sid, 143, 36, 9, 18);
  b.resize_session(sid, 138, 36, 9, 18);
  // Wait for Client A to observe Client B's 138x36 frame.
  auto deadline = std::chrono::steady_clock::now() + 2s;
  while (std::chrono::steady_clock::now() < deadline) {
    a.drain();
    if (auto *sc = a.screen_for(sid); sc && sc->cols == 138)
      break;
    std::this_thread::sleep_for(1ms);
  }
  check(a.screen_for(sid) && a.screen_for(sid)->cols == 138,
        "client A received client B resize");
  // Passive repaint on Client A at 143x36 must NOT ping-pong back!
  a.resize_session(sid, 143, 36, 9, 18);
  std::this_thread::sleep_for(30ms);
  a.drain();
  b.drain();
  check(b.screen_for(sid) && b.screen_for(sid)->cols == 138,
        "passive repaint must not fight over PTY size");
  // Explicit user interaction / focus claim on Client A cleanly reclaims 143x36 once.
  a.claim_terminal_resize(sid);
  a.resize_session(sid, 143, 36, 9, 18);
  deadline = std::chrono::steady_clock::now() + 2s;
  while (std::chrono::steady_clock::now() < deadline) {
    b.drain();
    if (auto *sc = b.screen_for(sid); sc && sc->cols == 143)
      break;
    std::this_thread::sleep_for(1ms);
  }
  check(b.screen_for(sid) && b.screen_for(sid)->cols == 143,
        "active client claims PTY size after interaction");
  // Passive repaint on Client B at 138x36 must NOT fight back either!
  b.resize_session(sid, 138, 36, 9, 18);
  std::this_thread::sleep_for(30ms);
  a.drain();
  check(a.screen_for(sid) && a.screen_for(sid)->cols == 143,
        "other client stays passive after losing ownership");
}

void rapid_editor_input(Fixture &f) {
  ui::Workspace ws(f.socket, [] {});
  ws.open({});
  ws.edit(0, 0, "draft", 5);
  auto path = f.root + "/note";
  ws.save(path);
  // Input can already be in SDL's queue before the socket wake is handled.
  // Deliberately move twice and type without calling drain between events.
  ws.edit(5, 5, "", 0);
  ws.edit(0, 0, "", 2);
  check(ws.buffer.cursor_byte_offset == 2 && !ws.buffer.dirty,
        "clean cursor move acknowledged");
  auto cursor = ws.buffer.cursor_byte_offset;
  ws.edit(cursor, cursor, "!", cursor + 1);
  ws.save({});
  std::ifstream file(path);
  std::string text;
  std::getline(file, text);
  check(text == "dr!aft" && ws.notice.empty(), "rapid move, type and save");
}
#endif
void verify_desktop(Fixture &f, const char *binary, const char *ui,
                    const TerminalFrame &frame, const BufferSnapshot &b,
                    const std::string &layout) {
  std::string output = f.root + "/hydration";
  pid_t child = fork();
  sys_check(child >= 0, "fork desktop");
  if (!child) {
    prctl(PR_SET_PDEATHSIG, SIGTERM);
    int fd = open(output.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0600);
    if (fd < 0 || dup2(fd, STDOUT_FILENO) < 0)
      _exit(126);
    close(fd);
    execl(binary, binary, "--socket", f.socket.c_str(), "--ui", ui,
          "--hydrate-check", nullptr);
    _exit(127);
  }
  int status{};
  pid_t done;
  do {
    done = waitpid(child, &status, 0);
  } while (done < 0 && errno == EINTR);
  check(done == child && WIFEXITED(status) && WEXITSTATUS(status) == 0,
        "desktop hydration process");
  std::ifstream file(output);
  std::string timing, field;
  std::getline(file, timing);
  check(timing.starts_with("hydrate_ms=") && std::stod(timing.substr(11)) < 200,
        "desktop hydration exceeded 200 ms");
  std::cout << timing << '\n';
  std::string grid;
  for (auto &row : frame.changed) {
    for (auto &cell : row.cells)
      for (auto cp : cell.grapheme)
        for (int shift : {24, 16, 8, 0})
          grid += static_cast<char>(cp >> shift);
    grid += '\n';
  }
  std::ostringstream want;
  want << "terminal=" << frame.session_id.value
       << " buffer=" << b.buffer_id.value
       << " dirty=1 cursor=" << b.cursor_byte_offset
       << " revision=" << b.buffer_rev.value
       << " text_hash=" << hash_bytes(b.text)
       << " layout_hash=" << hash_bytes(layout)
       << " grid_hash=" << hash_bytes(grid) << " focus=terminal";
  std::getline(file, field);
  check(field == want.str(),
        "desktop restored exact screen, buffer, cursor and layout");
}
void reconnect(Fixture &f, const char *desktop = nullptr,
               const char *ui = nullptr) {
  std::string layout =
      desktop ? "side2/1 terminal 1 1" : "split: editor | terminal";
  SessionId id;
  BufferId buf;
  DaemonId daemon;
  {
    Client c(f.socket);
    daemon = c.welcome.daemon_id;
    id = c.call<TerminalCreated>(
              TerminalCreate{40,
                             6,
                             "",
                             {"/bin/sh", "-c",
                              "printf 'WAIT_PROMPT> '; read -r ans; printf "
                              "'ANSWERED:%s\\n' \"$ans\""}})
             .session_id;
    see(c, "WAIT_PROMPT> ");
    auto b = c.call<BufferSnapshot>(BufferOpen{});
    buf = b.buffer_id;
    check(c.call<BufferEditResult>(
               BufferEdit{buf, b.buffer_rev, 0, 0, "unsaved ✓", 3})
              .ok,
          "scratch edit");
    c.call<LayoutSnapshot>(LayoutSet{layout});
  }
  Client c(f.socket);
  check(c.welcome.daemon_id == daemon && c.welcome.terminals.at(0).alive &&
            c.welcome.layout.blob == layout,
        "welcome hydration");
  auto b = c.call<BufferSnapshot>(BufferGet{buf});
  check(b.dirty && b.text == "unsaved ✓" && b.cursor_byte_offset == 3,
        "buffer hydration");
  auto screen = c.call<TerminalFrame>(TerminalAttach{id, {}});
  check(screen.is_full_snapshot && contains(screen, "WAIT_PROMPT> "),
        "terminal hydration");
  if (desktop)
    verify_desktop(f, desktop, ui, screen, b, layout);
  c.call<Ack>(TerminalInputBytes{id, "approved\n"});
  see(c, "ANSWERED:approved");
  check(c.push<TerminalExited>([](auto &) { return true; }).exit_code == 0,
        "prompt subprocess completed");
}
void lag(Fixture &f) {
  Client c(f.socket), viewer(f.socket);
  auto id = c.call<TerminalCreated>(
                 TerminalCreate{40,
                                5,
                                "",
                                {"/bin/sh", "-c",
                                 "stty -echo; echo READY; while read -r v; do "
                                 "echo got-$v; done"}})
                .session_id;
  see(c, "READY");
  auto baseline = viewer.call<TerminalFrame>(TerminalAttach{id, {}});
  viewer.call<Ack>(TerminalDetach{id});
  for (int i = 0; i < 36; i++) {
    auto s = std::to_string(i);
    c.call<Ack>(TerminalInputBytes{id, s + "\n"});
    see(c, "got-" + s);
  }
  auto frame =
      viewer.call<TerminalFrame>(TerminalAttach{id, baseline.generation});
  check(frame.is_full_snapshot && frame.changed.size() == 5 &&
            contains(frame, "got-35"),
        "fallback after 32 generations");
  // This client never drains its layout notifications. Flood beyond the
  // server's queue cap.
  auto slow = connect_local(f.socket);
  send_packet(slow.fd, {{1}, Hello{protocol_version, "slow"}});
  receive_packet(slow.fd);
  std::string blob(1024 * 1024, 'w');
  for (int i = 0; i < 26; i++) {
    c.call<LayoutSnapshot>(LayoutSet{blob});
    c.pushes.clear();
  }
  char drained[65536];
  ssize_t count;
  do {
    count = recv(slow.fd, drained, sizeof drained, MSG_DONTWAIT);
  } while (count > 0 || (count < 0 && errno == EINTR));
  check(count == 0, "slow client evicted upon reaching queue bound");
  check(c.call<TerminalListing>(TerminalList{}).terminals.at(0).alive,
        "responsive peer during slow-client overflow");
}
void spaces(Fixture &f) {
  SpaceId s1_id, s2_id;
  TabId t1_id, t2_id;
  {
    Client c(f.socket);
    auto init = c.call<WorkspaceState>(WorkspaceGet{});
    check(init.spaces.empty() && init.tabs.empty(), "initial workspace empty");

    auto s1 = c.call<SpaceState>(
        SpaceCreate{"side2", f.root, {{"env", "dev"}}, "{\"color\":1}"});
    auto s2 = c.call<SpaceState>(SpaceCreate{"notes", "/tmp", {}, ""});
    s1_id = s1.space_id;
    s2_id = s2.space_id;
    check(s1.space_id.value > 0 && s2.space_id.value > s1.space_id.value,
          "space ids monotonic");

    auto term1 =
        c.call<TerminalCreated>(
             TerminalCreate{80, 24, f.root, {"/bin/sh", "-c", "printf '\\a'; sleep 30"}})
            .session_id;
    auto term2 =
        c.call<TerminalCreated>(
             TerminalCreate{80, 24, f.root, {"/bin/sh", "-c", "echo hi; sleep 30"}})
            .session_id;

    // Build a 3-node split tree: root split (vertical) -> [term1, term2]
    SplitNode root_split;
    root_split.is_split = true;
    root_split.vertical = true;
    root_split.ratio_milli = 550;
    root_split.first = 1;
    root_split.second = 2;
    SplitNode leaf1;
    leaf1.kind = PaneKind::Terminal;
    leaf1.session_id = term1;
    leaf1.pane_name = "ClaudeMain";
    leaf1.keep = KeepSpec{true, "claude", f.root, {"claude"}, "claude", ""};
    SplitNode leaf2;
    leaf2.kind = PaneKind::Terminal;
    leaf2.session_id = term2;
    leaf2.pane_name = "AuxShell";

    auto t1 = c.call<TabState>(TabCreate{
        s1.space_id, "Agent Split", true, {root_split, leaf1, leaf2}, {{"role", "agent"}}, ""});
    auto t2 = c.call<TabState>(
        TabCreate{s1.space_id, "Shell", false, {leaf2}, {}, ""});
    t1_id = t1.tab_id;
    t2_id = t2.tab_id;
    check(t1.nodes.size() == 2 && !t1.nodes[0].is_split && !t1.nodes[1].is_split &&
              t1.nodes[0].session_id == term1 && t1.nodes[1].session_id == term2 &&
              t1.nodes[0].pane_name == "ClaudeMain" && t1.nodes[1].pane_name == "AuxShell" &&
              t2.tab_id.value != t1.tab_id.value,
          "legacy split tree auto-flattened on TabCreate");

    // Two clients editing from the same snapshot. The owner must reject the
    // late writer before modifying any panes or advancing the revision.
    Client peer(f.socket);
    auto rev = peer.call<WorkspaceState>(WorkspaceGet{}).workspace_rev;
    TabUpdateIfRevision edit{
        rev, TabUpdate{t1_id, "winner", true, 0, t1.nodes, t1.labels, t1.meta_json}};
    check(c.call<TabState>(edit).title == "winner", "fresh tab edit applied");
    auto winner = c.call<WorkspaceState>(WorkspaceGet{});
    edit.update.title = "stale";
    edit.update.nodes.pop_back();
    auto stale = peer.request(edit);
    auto unchanged = peer.call<WorkspaceState>(WorkspaceGet{});
    check(std::holds_alternative<ErrorResponse>(stale) &&
              std::get<ErrorResponse>(stale).code == ErrorCode::RevisionConflict &&
              unchanged.workspace_rev == winner.workspace_rev &&
              unchanged.tabs.at(0).title == "winner" && unchanged.tabs.at(0).nodes.size() == 2,
          "late tab edit rejected by workspace owner");

    auto count = peer.call<TerminalListing>(TerminalList{}).terminals.size();
    auto add = peer.request(TabAddShellIfRevision{rev, t1_id, 80, 24, "late", {}});
    auto close = peer.request(TabCloseIfRevision{rev, t1_id});
    check(std::get<ErrorResponse>(add).code == ErrorCode::RevisionConflict &&
              std::get<ErrorResponse>(close).code == ErrorCode::RevisionConflict &&
              peer.call<TerminalListing>(TerminalList{}).terminals.size() == count &&
              peer.call<WorkspaceState>(WorkspaceGet{}).workspace_rev == winner.workspace_rev,
          "stale shell add starts no process and stale last-shell close preserves the tab");

    // Verify TabUpdate with legacy split tree auto-flattens and remaps active_leaf (2 -> 1).
    auto t1_upd = c.call<TabState>(TabUpdate{
        t1.tab_id, t1.title, t1.pinned, 2, {root_split, leaf1, leaf2}, t1.labels, t1.meta_json});
    check(t1_upd.nodes.size() == 2 && !t1_upd.nodes[0].is_split && !t1_upd.nodes[1].is_split &&
              t1_upd.active_leaf == 1 && t1_upd.nodes[t1_upd.active_leaf].session_id == term2 &&
              t1_upd.nodes[0].pane_name == "ClaudeMain",
          "legacy split tree auto-flattened on TabUpdate with active_leaf remapped");

    c.call<SpaceState>(TabReorder{s1.space_id, {t2.tab_id, t1.tab_id}});
    c.call<SpaceState>(TabSelect{s1.space_id, t1.tab_id});
    c.call<WorkspaceState>(SpaceSelect{s1.space_id});

    // Register official harness external session ID
    c.call<Ack>(TerminalSessionRegister{term1, "claude", "sess-abc-123", f.root});

    // Wait for BEL attention status push on term1
    auto st = c.push<TerminalStatusUpdate>(
        [&](const TerminalStatusUpdate &u) {
          return u.session_id == term1 && u.attention;
        });
    check(st.attention && st.alive, "attention broadcast on BEL");
    c.call<Ack>(TerminalClearFlags{term1});

    // Verify SpaceUpdate & TabUpdate
    c.call<SpaceState>(SpaceUpdate{s1.space_id, "side2-main", f.root, t1.tab_id,
                                   {{"env", "prod"}}, "{\"color\":2}"});
    auto ws_before = c.call<WorkspaceState>(WorkspaceGet{});
    check(ws_before.active_space_id == s1.space_id, "active space set");
    check(ws_before.spaces.size() == 2 && ws_before.tabs.size() == 2,
          "workspace counts");
    check(ws_before.spaces[0].name == "side2-main" &&
              ws_before.spaces[0].tab_order.size() == 2 &&
              ws_before.spaces[0].tab_order[0] == t2.tab_id,
          "reordered tab order preserved");
  }

  // Hard crash (SIGKILL) and restart side2d: Spaces, Tabs, SplitNodes & KeepSpec must survive!
  f.stop(SIGKILL);
  f.start();

  Client c2(f.socket);
  auto ws_after = c2.call<WorkspaceState>(WorkspaceGet{});
  check(ws_after.active_space_id == s1_id, "active space survived SIGKILL");
  check(ws_after.spaces.size() == 2 && ws_after.tabs.size() == 2,
        "spaces and tabs survived SIGKILL");
  check(ws_after.spaces[0].name == "side2-main" &&
            ws_after.spaces[0].tab_order[0] == t2_id,
        "tab order survived SIGKILL");
  bool found_keep = false;
  for (const auto &t : ws_after.tabs) {
    if (t.tab_id == t1_id) {
      check(t.nodes.size() == 2 && !t.nodes[0].is_split && !t.nodes[1].is_split &&
                t.active_leaf == 1 && t.nodes[0].pane_name == "ClaudeMain" &&
                t.nodes[1].pane_name == "AuxShell",
            "flattened shells survived SIGKILL");
      const auto &keep = t.nodes[0].keep;
      check(keep.harness == "claude", "KeepSpec harness survived SIGKILL");
      check(keep.external_session_id == "sess-abc-123",
            "KeepSpec resume ID survived SIGKILL");
      if (keep.cwd != f.root)
        std::cerr << "Expected registered cwd " << f.root << ", recovered " << keep.cwd << '\n';
      check(keep.cwd == f.root, "KeepSpec registered cwd survived SIGKILL");
      found_keep = true;
    }
  }
  check(found_keep, "found recovered agent tab");

  // Verify human-readable workspace.json mirror exists and contains space/tab names
  std::string state_dir = f.root + "/state";
  {
    std::ifstream jf(state_dir + "/workspace.json");
    check(bool(jf), "workspace.json mirror written");
    std::string raw((std::istreambuf_iterator<char>(jf)), {});
    check(raw.find("\"side2-main\"") != std::string::npos &&
              raw.find("\"Agent Split\"") != std::string::npos &&
              raw.find("\"sess-abc-123\"") != std::string::npos,
          "workspace.json contains readable space, tab and harness metadata");
  }

  // Corrupt binary workspace blob -> daemon must automatically recover from workspace.json
  f.stop(SIGKILL);
  {
    std::ofstream bad(state_dir + "/workspace", std::ios::binary | std::ios::trunc);
    bad << "CORRUPT_BINARY_BLOB";
  }
  f.start();
  {
    Client c3(f.socket);
    auto ws_rec = c3.call<WorkspaceState>(WorkspaceGet{});
    check(ws_rec.spaces.size() == 2 && ws_rec.tabs.size() == 2 &&
              ws_rec.spaces[0].name == "side2-main" &&
              ws_rec.active_space_id == s1_id,
          "recovered workspace from workspace.json when binary blob corrupted");
    bool rec_keep = false;
    for (const auto &t : ws_rec.tabs) {
      if (t.tab_id == t1_id && t.nodes.size() == 2 && !t.nodes[0].is_split &&
          !t.nodes[1].is_split &&
          t.nodes[0].keep.external_session_id == "sess-abc-123")
        rec_keep = true;
    }
    check(rec_keep, "flattened shells and KeepSpec recovered from workspace.json");
  }

  // Corrupt BOTH binary workspace and workspace.json -> fall back to workspace.json.bak
  f.stop(SIGKILL);
  {
    std::ofstream bad1(state_dir + "/workspace", std::ios::binary | std::ios::trunc);
    bad1 << "CORRUPT_AGAIN";
    std::ofstream bad2(state_dir + "/workspace.json", std::ios::trunc);
    bad2 << "{broken json";
  }
  f.start();
  {
    Client c4(f.socket);
    auto ws_bak = c4.call<WorkspaceState>(WorkspaceGet{});
    check(!ws_bak.spaces.empty() && !ws_bak.tabs.empty(),
          "recovered workspace from workspace.json.bak when both primary files corrupted");
  }

  // Legacy binary workspace checkpoint with 5-node binary split tree must auto-flatten on load,
  // preserving active_leaf (4 -> 2), session_id, pane_name, and KeepSpec.
  {
    WorkspaceState legacy_ws = ws_after;
    for (auto &t : legacy_ws.tabs) {
      if (t.tab_id == t1_id) {
        SplitNode sp0{true, true, 500, 1, 2, PaneKind::Terminal, {}, {}, "", {}};
        SplitNode la = t.nodes[0];
        SplitNode sp2{true, false, 600, 3, 4, PaneKind::Terminal, {}, {}, "", {}};
        SplitNode lb = t.nodes[1];
        SplitNode lc;
        lc.is_split = false;
        lc.kind = PaneKind::Terminal;
        lc.session_id = SessionId{999};
        lc.pane_name = "ThirdShell";
        lc.keep = KeepSpec{true, "codex", f.root, {"codex"}, "codex", "sess-legacy-3"};
        t.nodes = {sp0, la, sp2, lb, lc};
        t.active_leaf = 4; // points to lc
      }
    }
    f.stop(SIGKILL);
    auto encoded = encode({{}, legacy_ws});
    std::ofstream wf(state_dir + "/workspace", std::ios::binary | std::ios::trunc);
    wf.write(reinterpret_cast<const char *>(encoded.data()), encoded.size());
    wf.close();
    f.start();
    Client c_leg(f.socket);
    auto ws_flat = c_leg.call<WorkspaceState>(WorkspaceGet{});
    bool checked_leg = false;
    for (const auto &t : ws_flat.tabs) {
      if (t.tab_id == t1_id) {
        check(t.nodes.size() == 3 && !t.nodes[0].is_split &&
                  !t.nodes[1].is_split && !t.nodes[2].is_split,
              "legacy binary checkpoint auto-flattened to 3 flat shells");
        check(t.active_leaf == 2 && t.nodes[2].session_id.value == 999 &&
                  t.nodes[2].pane_name == "ThirdShell" &&
                  t.nodes[2].keep.harness == "codex" &&
                  t.nodes[2].keep.external_session_id == "sess-legacy-3",
              "legacy binary checkpoint preserved active_leaf and metadata");
        check(t.nodes[0].keep.harness == "claude" &&
                  t.nodes[0].keep.external_session_id == "sess-abc-123" &&
                  t.nodes[0].pane_name == "ClaudeMain",
              "legacy binary checkpoint preserved first leaf metadata");
        checked_leg = true;
      }
    }
    check(checked_leg, "verified legacy binary checkpoint auto-flattening");
  }

  // Test TabClose & SpaceDelete
  Client c5(f.socket);
  c5.call<Ack>(TabClose{t2_id});
  c5.call<Ack>(SpaceDelete{s2_id});
  auto ws_closed = c5.call<WorkspaceState>(WorkspaceGet{});
  check(ws_closed.spaces.size() == 1 && ws_closed.tabs.size() == 1,
        "tab close and space delete");

  // Legacy workspace.json checkpoint with is_split=true nodes must also auto-flatten on load.
  {
    f.stop(SIGKILL);
    fs::remove(state_dir + "/workspace");
    std::ofstream jf(state_dir + "/workspace.json", std::ios::trunc);
    jf << R"({
      "version": 1,
      "workspace_rev": 99,
      "active_space_id": 1,
      "spaces": [{"space_id": 1, "name": "LegacyJson", "cwd": "/tmp", "active_tab_id": 10, "tab_order": [10]}],
      "tabs": [{
        "tab_id": 10, "space_id": 1, "title": "LegacySplitJson", "pinned": false, "active_leaf": 2,
        "nodes": [
          {"is_split": true, "vertical": true, "ratio_milli": 500, "first": 1, "second": 2},
          {"is_split": false, "kind": "terminal", "session_id": 41, "buffer_id": 0, "pane_name": "JsonA",
           "keep": {"enabled": true, "template_name": "shell", "cwd": "/tmp", "argv": [], "harness": "", "external_session_id": ""}},
          {"is_split": false, "kind": "terminal", "session_id": 42, "buffer_id": 0, "pane_name": "JsonB",
           "keep": {"enabled": true, "template_name": "claude", "cwd": "/tmp", "argv": ["claude"], "harness": "claude", "external_session_id": "ext-json-42"}}
        ]
      }]
    })";
    jf.close();
    f.start();
    Client c_jleg(f.socket);
    auto ws_jflat = c_jleg.call<WorkspaceState>(WorkspaceGet{});
    check(ws_jflat.tabs.size() == 1 && ws_jflat.tabs[0].nodes.size() == 2 &&
              !ws_jflat.tabs[0].nodes[0].is_split &&
              !ws_jflat.tabs[0].nodes[1].is_split &&
              ws_jflat.tabs[0].active_leaf == 1 &&
              ws_jflat.tabs[0].nodes[0].pane_name == "JsonA" &&
              ws_jflat.tabs[0].nodes[1].session_id.value == 42 &&
              ws_jflat.tabs[0].nodes[1].pane_name == "JsonB" &&
              ws_jflat.tabs[0].nodes[1].keep.external_session_id == "ext-json-42",
          "legacy workspace.json split tree auto-flattened on load");
  }
}
void pass_a(Fixture &f) {
  // 1. Codex's acceptance test: agent reads a buffer, user moves cursor 50 times,
  //    buffer_rev MUST NOT change and agent's proposal against original rev succeeds!
  {
    Client c(f.socket);
    std::string file_path = f.root + "/sample.txt";
    {
      std::ofstream out(file_path);
      out << "int alpha() { return 1; }\nint beta() { return 2; }\n";
    }
    auto b = c.call<BufferSnapshot>(BufferOpen{file_path});
    auto initial_rev = b.buffer_rev;
    for (uint64_t pos = 0; pos < 50; ++pos) {
      auto off = c.call<BufferOffset>(BufferSetCursor{b.buffer_id, pos % b.text.size()});
      check(off.buffer_rev == initial_rev, "BufferSetCursor must not advance buffer_rev");
    }
    auto prop = c.call<ProposalCreated>(BufferProposeDiff{
        b.buffer_id, initial_rev, "agent-edit", {{0, 3, "void"}}});
    check(prop.hunks.size() == 1, "agent proposal survives user cursor navigation");

    // 2. Bracketed paste mode test: enable mode 2004 in shell, verify \x1b[200~...\x1b[201~ framing
    auto sid = c.call<TerminalCreated>(
                    TerminalCreate{
                        80,
                        10,
                        f.root,
                        {"/bin/sh", "-c",
                         "stty raw -echo; printf '\\033[?2004hREADY\\r\\n'; "
                         "dd bs=1 count=20 2>/dev/null | od -An -tx1 | tr -d ' \\n'; printf '\\r\\n'; sleep 5"}})
                   .session_id;
    see(c, "READY");
    c.call<Ack>(TerminalPaste{sid, "hi\nthere"});
    // Expected: \x1b[200~ (1b5b3230307e) + hi\nthere (68690a7468657265) + \x1b[201~ (1b5b3230317e)
    see(c, "1b5b3230307e68690a74686572651b5b3230317e");
  }

  // 3. Corrupt journal quarantine on daemon restart (must NOT crash side2d!)
  f.stop();
  {
    std::ofstream bad(f.root + "/state/buffers.journal", std::ios::binary | std::ios::trunc);
    bad << "CORRUPT_GARBAGE_BYTES_NOT_A_VALID_PACKET";
  }
  f.start();
  Client c2(f.socket);
  check(c2.call<BufferListing>(BufferList{}).buffers.empty(),
        "daemon recovered cleanly from quarantined corrupt journal");
  bool found_quarantine = false;
  for (auto &entry : fs::directory_iterator(f.root + "/state"))
    if (entry.path().filename().string().starts_with("buffers.journal.corrupt-"))
      found_quarantine = true;
  check(found_quarantine, "corrupt journal quarantined on disk");
}

void indicators_and_resume(Fixture &f) {
  Client c(f.socket);
  auto space = c.call<SpaceState>(SpaceCreate{"agents", f.root, {}, ""});
  auto pane = [&](std::vector<std::string> argv) {
    SplitNode leaf;
    leaf.session_id =
        c.call<TerminalCreated>(TerminalCreate{60, 8, f.root, std::move(argv)})
            .session_id;
    return c.call<TabState>(
        TabCreate{space.space_id, "Agent", false, {leaf}, {}, ""});
  };
  auto hook_tab = pane({"/bin/cat"});
  auto sid = hook_tab.nodes.front().session_id;
  auto report = [&](AgentState state) {
    c.call<AgentStatusUpdate>(
        AgentReport{sid, state, "hook", "", "claude", "hook-id"});
  };
  auto unread_push = [&](bool unread) {
    c.push<TerminalStatusUpdate>(
        [&](auto &st) { return st.session_id == sid && st.unread == unread; });
  };
  report(AgentState::Working);
  c.pushes.clear();
  c.call<Ack>(TerminalInputBytes{sid, "redraw\n"});
  see(c, "redraw");
  c.call<AgentStatusListing>(AgentStatusList{});
  for (auto &push : c.pushes)
    if (auto *st = std::get_if<TerminalStatusUpdate>(&push))
      check(!st->unread, "working redraw marked unread");
  report(AgentState::Idle);
  unread_push(true);
  c.pushes.clear();
  c.call<Ack>(TerminalClearFlags{sid});
  unread_push(false);
  report(AgentState::Working);
  report(AgentState::Unknown);
  unread_push(true);
  report(AgentState::Working);
  unread_push(false);

  // A layout edit from a client with a stale copy of the node preserves keep.
  auto partial = c.call<TabState>(
      TabUpdate{hook_tab.tab_id, "renamed", false, 0, hook_tab.nodes, {}, ""});
  check(partial.nodes[0].keep.enabled &&
            partial.nodes[0].keep.external_session_id == "hook-id",
        "partial tab update erased hook identity");
  auto rev = c.call<WorkspaceState>(WorkspaceGet{}).workspace_rev;
  report(AgentState::Working);
  check(c.call<WorkspaceState>(WorkspaceGet{}).workspace_rev == rev,
        "duplicate identity rewrote workspace");

  // Fresh harness invocation with no resume flag. Only its live cwd matches.
  auto cwd = fs::path(f.root) / "work";
  fs::create_directory(cwd);
  std::string key = cwd.string();
  for (auto &ch : key)
    if (!std::isalnum(static_cast<unsigned char>(ch)))
      ch = '-';
  auto project = fs::path(f.root) / ".claude/projects" / key;
  fs::create_directories(project);
  auto old = project / "old.jsonl";
  std::ofstream(old) << "{}\n";
  fs::last_write_time(old, fs::file_time_type::clock::now() - 1h);
  auto fresh = pane({"/bin/bash", "-c", "cd work && exec -a claude /bin/cat"});
  auto fresh_sid = fresh.nodes[0].session_id;
  // Wait for the foreground probe, without supplying an ID or registering.
  c.push<AgentStatusUpdate>([&](auto &ag) {
    return ag.session_id == fresh_sid && ag.harness == "claude";
  });
  auto lookup = [&] {
    return c.call<TranscriptPath>(TranscriptFind{fresh_sid, "", "", ""});
  };
  check(lookup().path.empty(), "stale transcript was eligible for auto-bind");
  std::ofstream(project / "hook-id.jsonl") << "{}\n";
  check(lookup().path.empty(),
        "another pane's transcript was eligible for auto-bind");
  auto peer = pane({"/bin/bash", "-c", "cd work && exec -a claude /bin/cat"});
  auto peer_sid = peer.nodes[0].session_id;
  c.push<AgentStatusUpdate>([&](auto &ag) {
    return ag.session_id == peer_sid && ag.harness == "claude";
  });
  fs::remove(project / "hook-id.jsonl");
  std::ofstream(project / "ambiguous.jsonl") << "{}\n";
  check(lookup().path.empty(),
        "two unidentified agents in the same cwd are ambiguous");
  fs::remove(project / "ambiguous.jsonl");
  c.call<AgentStatusUpdate>(
      AgentReport{peer_sid, AgentState::Idle, "hook", "", "claude", "peer-id"});
  std::ofstream(project / "fresh-id.jsonl") << "{}\n";

  auto persisted = [&](const WorkspaceState &ws, TabId id,
                       const std::string &external, const std::string &dir) {
    for (const auto &tab : ws.tabs)
      if (tab.tab_id == id) {
        const auto &keep = tab.nodes.at(0).keep;
        return keep.enabled && keep.harness == "claude" &&
               keep.external_session_id == external && keep.cwd == dir;
      }
    return false;
  };
  bool found = false;
  for (int i = 0; i < 90 && !found; ++i) {
    found = persisted(c.call<WorkspaceState>(WorkspaceGet{}), fresh.tab_id,
                      "fresh-id", cwd.string());
    if (!found)
      std::this_thread::sleep_for(100ms);
  }
  check(found, "background transcript discovery did not persist the foreground "
               "cwd and ID");

  auto resumed =
      pane({"/bin/bash", "-c",
            "exec -a claude /bin/sh -c 'read line' --resume proc-id"});
  c.push<AgentStatusUpdate>([&](auto &ag) {
    return ag.session_id == resumed.nodes[0].session_id &&
           ag.external_session_id == "proc-id";
  });
  // A probe may run before the tab is created.
  bool saved_proc = false;
  for (int i = 0; i < 30 && !saved_proc; ++i) {
    saved_proc = persisted(c.call<WorkspaceState>(WorkspaceGet{}),
                           resumed.tab_id, "proc-id", f.root);
    if (!saved_proc)
      std::this_thread::sleep_for(100ms);
  }
  check(saved_proc, "foreground resume argv was not journaled");

  auto rpc_tab = pane({"/bin/cat"});
  auto rpc_sid = rpc_tab.nodes[0].session_id;
  std::ofstream(project / "rpc-id.jsonl") << "{}\n";
  auto path =
      c.call<TranscriptPath>(TranscriptFind{rpc_sid, "claude", "", "rpc-id"});
  check(path.external_session_id == "rpc-id", "explicit transcript lookup");
  // All sessions are unbacked after restarting this no-holder fixture.
  f.stop(SIGKILL);
  f.start();
  Client restarted(f.socket);
  auto workspace = restarted.call<WorkspaceState>(WorkspaceGet{});
  check(persisted(workspace, hook_tab.tab_id, "hook-id", f.root),
        "hook binding survived restart");
  check(persisted(workspace, fresh.tab_id, "fresh-id", cwd.string()),
        "discovery binding survived restart");
  check(persisted(workspace, resumed.tab_id, "proc-id", f.root),
        "foreground binding survived restart");
  check(persisted(workspace, rpc_tab.tab_id, "rpc-id", f.root),
        "TranscriptFind binding survived restart");
}

void agent_status(Fixture &f) {
  // 0. /proc/<pid>/fd session ID extraction for multi-agent disambiguation
  {
    check(session_id_from_fd_path(
              "agy",
              "/home/u/.gemini/antigravity-cli/presence/00f84388-e079-4898-aec5-0fd06ee25122.lock") ==
              "00f84388-e079-4898-aec5-0fd06ee25122",
          "agy presence lock fd extraction");
    check(session_id_from_fd_path(
              "agy",
              "/home/u/.gemini/antigravity-cli/brain/b60f6408-1713-439f-84e1-0f9e2939b783/.system_generated/logs/transcript.jsonl") ==
              "b60f6408-1713-439f-84e1-0f9e2939b783",
          "agy brain transcript fd extraction");
    check(session_id_from_fd_path(
              "codex",
              "/home/u/.codex/thread-writer-locks/01a26a9f-25a6-7e30-90ac-81b7d6af9631.lock") ==
              "01a26a9f-25a6-7e30-90ac-81b7d6af9631",
          "codex thread-writer-lock fd extraction");
    check(session_id_from_fd_path(
              "codex",
              "/home/u/.codex/sessions/2026/12/12/rollout-2026-12-12T09-19-09-01a26a9f-3767-7543-ac0f-327c4eb617ea.jsonl (deleted)") ==
              "01a26a9f-3767-7543-ac0f-327c4eb617ea",
          "codex rollout jsonl fd extraction");
    check(session_id_from_fd_path(
              "claude",
              "/tmp/claude-1000/-home-u-repo/548e3edd-9d74-414a-8543-5e7af733e13b/tasks") ==
              "548e3edd-9d74-414a-8543-5e7af733e13b",
          "claude tmp tasks fd extraction");
    check(session_id_from_fd_path(
              "claude",
              "/home/u/.claude/projects/-home-u-repo/72fe1dcd-6069-4c46-932e-e4f5cf716ec2.jsonl") ==
              "72fe1dcd-6069-4c46-932e-e4f5cf716ec2",
          "claude project jsonl fd extraction");
    check(session_id_from_fd_path("codex", "/home/u/.codex/logs_2.sqlite").empty(),
          "ignore unrelated codex sqlite fd");
    check(session_id_from_fd_path("agy", "/home/u/.gemini/antigravity-cli/presence/../escape.lock").empty(),
          "reject traversal in fd path");
  }
  // 1. Pure state-machine precedence checks
  {
    AgentStatusTracker tr(SessionId{7});
    check(tr.status().state == AgentState::Unknown,
          "default state must be explicit Unknown, never Idle");
    tr.observe_screen({"$ ls -la", "README.md"});
    check(tr.status().state == AgentState::Unknown,
          "arbitrary shell output must remain Unknown, never collapsed to Idle");

    // Hook sets working
    tr.set_identity("claude", "ext-1");
    tr.apply_report({SessionId{7}, AgentState::Working, "hook", "Running tool",
                     "claude", "ext-1", 1});
    check(tr.status().state == AgentState::Working, "hook working applied");

    // Mismatched external_session_id hook must be ignored
    tr.apply_report({SessionId{7}, AgentState::Idle, "hook", "Wrong session",
                     "claude", "ext-OTHER", 2});
    check(tr.status().state == AgentState::Working,
          "mismatched hook external_session_id ignored");

    // Visible approval prompt beats stale hook working!
    tr.observe_screen({"Tool call: bash", "Do you want to proceed? [Y/n]"});
    check(tr.status().state == AgentState::Blocked,
          "visible approval prompt beats hook working");

    // Match the newest prompt case-insensitively but keep the displayed text.
    tr.observe_screen({"Allow once", "  λ ApPrOvE ToOl BuildDocs?  ", ""});
    check(tr.status().state == AgentState::Blocked &&
              tr.status().source == "screen:approval" &&
              tr.status().detail == "λ ApPrOvE ToOl BuildDocs?",
          "approval detection preserves original case and UTF-8 detail");

    for (auto harness : {"claude", "agy"}) {
      AgentStatusTracker footer(SessionId{8});
      footer.set_identity(harness, "footer-test");
      footer.apply_report({SessionId{8}, AgentState::Idle, "hook", "", harness,
                           "footer-test", 1});
      footer.observe_screen({"Allow once", "esc to cancel  accept-edits · ..."});
      check(footer.status().state == AgentState::Blocked, "real approval with footer");
      footer.observe_screen({"esc to cancel  accept-edits · ..."});
      check(footer.status().state == AgentState::Idle, "footer releases old blocked state");
    }

    // Explicit OSC 7501 with monotonic seq beats all
    Osc7501Scanner scan;
    std::string raw =
        "hello\x1b]7501;{\"state\":\"working\",\"detail\":\"Editing\","
        "\"seq\":5}\x07world";
    auto reps = scan.feed(
        SessionId{7},
        {reinterpret_cast<const uint8_t *>(raw.data()), raw.size()});
    check(reps.size() == 1 && reps[0].state == AgentState::Working &&
              reps[0].seq == 5,
          "OSC 7501 JSON parsed");
    tr.apply_report(reps[0]);
    check(tr.status().state == AgentState::Working &&
              tr.status().detail == "Editing",
          "explicit OSC 7501 applied");
    // Out-of-order stale seq=3 rejected
    tr.apply_report({SessionId{7}, AgentState::Idle, "osc7501", "stale", "", "",
                     3});
    check(tr.status().state == AgentState::Working, "stale seq rejected");

    // Screen classifier: Braille glyphs in reply prose must NOT pin Working,
    // and Antigravity (`agy`) plain `>` prompt + `? for shortcuts` must resolve Idle.
    {
      AgentStatusTracker agy(SessionId{9});
      agy.set_identity("agy", "agy-1");
      agy.observe_screen({
          "Implemented animated Braille spinner (⠋..⠏) and thinking... preview.",
          "────────────────────────────────────────────────────────",
          "> ",
          "────────────────────────────────────────────────────────",
          "? for shortcuts   gemini-4",
      });
      check(agy.status().state == AgentState::Idle &&
                agy.status().source == "screen:prompt",
            "agy idle prompt beats Braille glyphs in reply prose");

      agy.observe_screen({
          "Previous reply text",
          "⠋ Running Bash · ./gradlew test (esc to interrupt)",
          "────────────────────────────────────────────────────────",
          "> ",
          "────────────────────────────────────────────────────────",
          "? for shortcuts",
      });
      check(agy.status().state == AgentState::Working &&
                agy.status().source == "screen:working",
            "real leading Braille spinner + esc to interrupt sets Working");

      // Live working agy screen: keeps framed `>` prompt visible with `esc to cancel`
      // in the bottom footer and the live Braille spinner above the upper rule.
      agy.observe_screen({
          "⠋  Reading file daemon/agent_status.cpp...",
          "└ Tip: Use /compact to summarize older context",
          "────────────────────────────────────────────────────────",
          ">",
          "────────────────────────────────────────────────────────",
          "esc to cancel                               auto · Gemini 4 Neon · high",
      });
      check(agy.status().state == AgentState::Working &&
                agy.status().source == "screen:working" &&
                agy.status().detail ==
                    "⠋  Reading file daemon/agent_status.cpp...",
            "working agy screen with esc to cancel footer + spinner above rule sets Working");

      // Live working Codex screen: `esc to interrupt` lands at recent[6] above
      // `└ Tip:` + upper rule + `›` prompt + lower rule + 2-line footer.
      AgentStatusTracker codex_work(SessionId{105});
      codex_work.set_identity("codex", "ext-cx-work");
      codex_work.observe_screen({
          "◦ Verifying image digest (11m 22s • esc to interrupt)",
          "└ Tip: Use /title to choose what appears in your terminal’s title.",
          "────────────────────────────────────────────────────────",
          "› Ask Codex to do anything",
          "────────────────────────────────────────────────────────",
          "GPT-6.3-Astra xhigh · ~ · Explore Cardputer and M5Stack ideas",
          "← for agents · ? for shortcuts",
      });
      check(codex_work.status().state == AgentState::Working &&
                codex_work.status().source == "screen:working" &&
                codex_work.status().detail ==
                    "◦ Verifying image digest (11m 22s • esc to interrupt)",
            "working Codex screen with esc to interrupt at recent[6] sets Working");

      // Prose above the upper rule starting with Braille or quoting `esc to interrupt`
      // / `esc to cancel` must NOT pin Working when idle (`? for shortcuts` footer).
      agy.observe_screen({
          "• 107 familiar -> working (screen:working, '• Verifying image digest (13m 12s • esc to interrupt)')",
          "⠋ example spinner line in docs (esc to cancel)",
          "────────────────────────────────────────────────────────",
          ">",
          "────────────────────────────────────────────────────────",
          "? for shortcuts   auto · Gemini 4 Neon · high",
      });
      check(agy.status().state == AgentState::Idle &&
                agy.status().source == "screen:prompt",
            "quoted esc to interrupt and Braille prose above upper input rule ignored when idle");

      // Even Codex quoting `esc to interrupt` in prose must stay Idle when at prompt
      codex_work.observe_screen({
          "• 107 familiar -> working ('• Verifying image digest (13m 12s • esc to interrupt)')",
          "────────────────────────────────────────────────────────",
          "› Ask Codex to do anything",
          "────────────────────────────────────────────────────────",
          "← for agents · ? for shortcuts",
      });
      check(codex_work.status().state == AgentState::Idle &&
                codex_work.status().source == "screen:prompt",
            "Codex quoting esc to interrupt in reply prose stays Idle");

      // Live Codex waiting on a background terminal appends ` · ...` after `esc to interrupt)`
      // and stacks multiple `└` detail rows above the input rule.
      codex_work.observe_screen({
          "• Waiting for background terminal (8m 43s • esc to interrupt) · 1 background terminal running · /ps to view · /stop to close",
          "  └ switchyard compute run --scope \"Build and verify Workbench desktop\"",
          "  └ Tip: Press f3 to search this conversation.",
          "────────────────────────────────────────────────────────",
          "› Ask Codex to do anything",
          "────────────────────────────────────────────────────────",
          "GPT-6.3-Astra xhigh · ~/Repos/lilac/generix · Read workbench QoL brief",
          "← for agents · ? for shortcuts",
      });
      check(codex_work.status().state == AgentState::Working &&
                codex_work.status().source == "screen:working",
            "Codex background-terminal status line with trailing chrome suffix sets Working");

      // Multiple stacked `└` lines must not push the working status line out of the scan window.
      codex_work.observe_screen({
          "• Waiting for background terminal (12m 01s • esc to interrupt) · 3 background terminals running · /ps to view · /stop to close",
          "  └ job 1",
          "  └ job 2",
          "  └ job 3",
          "  └ Tip: Press f3 to search this conversation.",
          "────────────────────────────────────────────────────────",
          "› Ask Codex to do anything",
          "────────────────────────────────────────────────────────",
          "GPT-6.3-Astra xhigh · ~/Repos/lilac/generix · Read workbench QoL brief",
          "← for agents · ? for shortcuts",
      });
      check(codex_work.status().state == AgentState::Working &&
                codex_work.status().source == "screen:working",
            "Codex background-terminal status line above 4 detail rows sets Working");

      // Quoted prose mentioning the background-terminal suffix still stays Idle.
      codex_work.observe_screen({
          "• note: '• Waiting for background terminal (8m 43s • esc to interrupt) · 1 background terminal running'",
          "────────────────────────────────────────────────────────",
          "› Ask Codex to do anything",
          "────────────────────────────────────────────────────────",
          "← for agents · ? for shortcuts",
      });
      check(codex_work.status().state == AgentState::Idle &&
                codex_work.status().source == "screen:prompt",
            "quoted background-terminal status prose stays Idle");

      // Interactive question TUIs: agy ask_question (beats prior hook Working!)
      agy.apply_report({SessionId{101}, AgentState::Working, "hook", "Running",
                        "agy", "ext-agy", 1});
      agy.observe_screen({
          "Question",
          "────────────────────────────────────────────────────────────────────────────",
          "",
          "Question 1/5: How would you like to handle 3D models for his Fakemon?",
          "",
          "> 1. (Recommended) External image-to-3D API (JIT + cached .glb) with 2.5D cutout fallback",
          "  2. External image-to-3D API only (hologram loading screen on first battle)",
          "  3. Local GPU image-to-3D on this host (if you have a beefy GPU you want to use)",
          "  4. 2.5D art cutouts in a full 3D stadium (no external 3D API needed)",
          "  5. Write-in...",
          "",
          "  ↑/↓ Navigate · → Next · enter Select · esc Skip",
          "esc to cancel                                              auto · Gemini 4 Neon · high",
      });
      check(agy.status().state == AgentState::Blocked &&
                agy.status().source == "screen:question" &&
                agy.status().detail ==
                    "Question 1/5: How would you like to handle 3D models for his Fakemon?",
            "agy ask_question TUI detected as Blocked with extracted question");

      // Claude Code AskUserQuestion TUI
      AgentStatusTracker claude_q(SessionId{102});
      claude_q.set_identity("claude", "ext-cl");
      claude_q.observe_screen({
          "☐ Storage",
          "How should we persist sessions?",
          "",
          "❯ 1. SQLite database",
          "  2. JSON files on disk",
          "  3. Type something.",
          "",
          "Enter to select · ↑/↓ to navigate · Esc to cancel",
      });
      check(claude_q.status().state == AgentState::Blocked &&
                claude_q.status().source == "screen:question" &&
                claude_q.status().detail == "How should we persist sessions?",
            "Claude AskUserQuestion TUI detected as Blocked with prompt text");

      // Codex interactive request_user_input TUI
      AgentStatusTracker codex_q(SessionId{103});
      codex_q.set_identity("codex", "ext-cx");
      codex_q.observe_screen({
          "Question 1/2",
          "Which backend should we target?",
          "› 1. PostgreSQL (Recommended)",
          "  2. SQLite",
          "  3. Type your own answer",
          "tab to add notes | enter to submit answer | esc to interrupt",
      });
      check(codex_q.status().state == AgentState::Blocked &&
                codex_q.status().source == "screen:question" &&
                codex_q.status().detail ==
                    "Question 1/2: Which backend should we target?",
            "Codex request_user_input TUI detected as Blocked with prompt text");

      // Non-matching prose quoting question chrome above an idle prompt must stay Idle
      AgentStatusTracker agy_prose(SessionId{104});
      agy_prose.set_identity("agy", "ext-prose");
      agy_prose.observe_screen({
          "Question",
          "────────────────────────────────────────────────────────",
          "Question 1/5: Example quoted in reply prose",
          "> 1. Option A",
          "  2. Option B",
          "  ↑/↓ Navigate · enter Select · esc Skip",
          "────────────────────────────────────────────────────────",
          "> ",
          "────────────────────────────────────────────────────────",
          "? for shortcuts   auto · Gemini 4 Neon",
      });
      check(agy_prose.status().state == AgentState::Idle &&
                agy_prose.status().source == "screen:prompt",
            "quoted question TUI prose above idle prompt must not false-trigger Blocked");

      // agy command-approval TUI ("Run this command?") beats prior hook Working
      // and must NOT be swallowed as Working by its `esc to cancel` footer.
      AgentStatusTracker agy_cmd(SessionId{106});
      agy_cmd.set_identity("agy", "ext-agy-cmd");
      agy_cmd.apply_report({SessionId{106}, AgentState::Working, "hook", "",
                            "agy", "ext-agy-cmd", 1});
      agy_cmd.observe_screen({
          "Run this command?",
          "────────────────────────────────────────────────────────────────────────────",
          "  rm -rf /tmp/example-build",
          "",
          "> 1. Yes, proceed",
          "  2. Yes, and always allow for commands that start with 'rm' (Persist to workspace)",
          "  3. No, and tell Antigravity what to do differently",
          "esc to cancel   edit/expand command                           auto · Gemini 4 Neon",
      });
      check(agy_cmd.status().state == AgentState::Blocked &&
                agy_cmd.status().source == "screen:approval" &&
                agy_cmd.status().detail == "Run this command?",
            "agy Run this command? approval prompt beats hook Working and esc to cancel footer");

      // Tall multi-line command pushing "Run this command?" above the bottom 16
      // lines still matches via bottom options and recovers the header detail.
      std::vector<std::string> tall_cmd = {
          "Run this command?",
          "────────────────────────────────────────────────────────────────────────────",
      };
      for (int i = 1; i <= 16; ++i)
        tall_cmd.push_back("  echo step " + std::to_string(i));
      tall_cmd.push_back("> 1. Yes, proceed");
      tall_cmd.push_back("  2. Yes, and always allow 'echo' in this conversation");
      tall_cmd.push_back("  3. No, and tell Antigravity what to do differently");
      tall_cmd.push_back("esc to cancel                                          auto · Gemini 4 Neon");
      agy_cmd.observe_screen(tall_cmd);
      check(agy_cmd.status().state == AgentState::Blocked &&
                agy_cmd.status().source == "screen:approval" &&
                agy_cmd.status().detail == "Run this command?",
            "agy tall command approval still triggers Blocked and recovers header");

      // Other agy confirmation dialogs (file edit, tool call, sandbox bypass)
      for (const char *hdr : {"Accept this file edit?",
                              "Allow calling this tool?",
                              "Allow sandbox bypass for command execution?"}) {
        agy_cmd.observe_screen({
            hdr,
            "> 1. Yes, accept this change",
            "  2. No, reject this change",
            "esc to cancel                                        auto · Gemini 4 Neon",
        });
        check(agy_cmd.status().state == AgentState::Blocked &&
                  agy_cmd.status().source == "screen:approval" &&
                  agy_cmd.status().detail == hdr,
              (std::string("agy approval dialog detected: ") + hdr).c_str());
      }

      // Clearing the approval modal back to working spinner restores Working.
      agy_cmd.observe_screen({
          "⠋  Running command...",
          "────────────────────────────────────────────────────────────────────────────",
          ">",
          "────────────────────────────────────────────────────────────────────────────",
          "esc to cancel                                          auto · Gemini 4 Neon",
      });
      check(agy_cmd.status().state == AgentState::Working,
            "clearing agy approval modal returns cleanly to Working");

      // Reply prose quoting agy approval phrases above an idle prompt stays Idle.
      AgentStatusTracker agy_approval_prose(SessionId{107});
      agy_approval_prose.set_identity("agy", "ext-agy-prose");
      agy_approval_prose.observe_screen({
          "Summary: side2d now detects Run this command? / Yes, proceed / Yes, and always allow.",
          "────────────────────────────────────────────────────────────────────────────",
          "> ",
          "────────────────────────────────────────────────────────────────────────────",
          "? for shortcuts                                        auto · Gemini 4 Neon",
      });
      check(agy_approval_prose.status().state == AgentState::Idle &&
                agy_approval_prose.status().source == "screen:prompt",
            "quoted agy approval wording above idle prompt must not false-trigger Blocked");
    }
  }

  // 2. End-to-end daemon OSC 7501 + AgentReport + side2ctl --safe & hook-install
  Client c(f.socket);
  auto sid = c.call<TerminalCreated>(
                  TerminalCreate{
                      80,
                      12,
                      f.root,
                      {"/bin/sh", "-c",
                       "printf '\\033]7501;{\"state\":\"blocked\",\"detail\":"
                       "\"Approve edit?\",\"harness\":\"claude\",\"seq\":1}\\007READY\\n'; "
                       "sleep 10"}})
                 .session_id;
  see(c, "READY");
  auto agents = c.call<AgentStatusListing>(AgentStatusList{});
  bool found = false;
  for (const auto &a : agents.items) {
    if (a.session_id == sid) {
      check(a.state == AgentState::Blocked && a.detail == "Approve edit?" &&
                a.harness == "claude",
            "daemon parsed OSC 7501 blocked state");
      found = true;
    }
  }
  check(found, "session present in AgentStatusList");

  // side2ctl send --safe must refuse Blocked with exit code 2!
  auto run_cmd = [](const std::string &cmd) {
    int rc = system(cmd.c_str());
    return WIFEXITED(rc) ? WEXITSTATUS(rc) : -1;
  };
  std::string ctl = "\"" + f.daemon + "\" ctl --socket \"" + f.socket + "\"";
  check(run_cmd(ctl + " send --safe " + std::to_string(sid.value) +
                " hi >/dev/null 2>&1") == 2,
        "send --safe refused blocked session");

  // Update via AgentReport to Idle (seq 2), stale seq 1 ignored, send --safe succeeds!
  auto updated = c.call<AgentStatusUpdate>(
      AgentReport{sid, AgentState::Idle, "report", "Done", "claude", "", 2});
  check(updated.state == AgentState::Idle, "AgentReport moved to Idle");
  auto stale = c.call<AgentStatusUpdate>(
      AgentReport{sid, AgentState::Blocked, "report", "Old", "claude", "", 1});
  check(stale.state == AgentState::Idle, "stale AgentReport seq ignored");
  check(run_cmd(ctl + " send --safe " + std::to_string(sid.value) +
                " hi >/dev/null 2>&1") == 0,
        "send --safe allowed idle session");

  // hook-install idempotency + preserve existing user hooks
  std::string cfg = f.root + "/claude_settings.json";
  {
    std::ofstream out(cfg);
    out << "{\"customKey\": 42, \"hooks\": {\"Stop\": [{\"matcher\": \"\", "
           "\"hooks\": [{\"type\": \"command\", \"command\": \"echo user\"}]}]}}";
  }
  check(run_cmd("\"" + f.daemon + "\" ctl hook-install claude --config-path \"" +
                cfg + "\" >/dev/null 2>&1") == 0,
        "hook-install first run");
  std::string first_content;
  {
    std::ifstream in(cfg);
    std::ostringstream ss;
    ss << in.rdbuf();
    first_content = ss.str();
  }
  check(first_content.find("customKey") != std::string::npos &&
            first_content.find("echo user") != std::string::npos &&
            first_content.find("report-agent") != std::string::npos,
        "hook-install preserved user config and added fail-open hooks");
  check(run_cmd("\"" + f.daemon + "\" ctl hook-install claude --config-path \"" +
                cfg + "\" >/dev/null 2>&1") == 0,
        "hook-install second run (idempotent)");
  std::string second_content;
  {
    std::ifstream in(cfg);
    std::ostringstream ss;
    ss << in.rdbuf();
    second_content = ss.str();
  }
  check(first_content == second_content, "hook-install is strictly idempotent");

  // 3. Kitty Keyboard Protocol + Legacy Ctrl+O/W/U encoding test (Claude Code / Agy / readline!)
  {
    auto ksid = c.call<TerminalCreated>(
                     TerminalCreate{
                         80,
                         10,
                         f.root,
                         {"/bin/sh", "-c",
                          "stty raw -echo; printf '\\033[>5uKITTY_READY\\r\\n'; "
                          "dd bs=1 count=24 2>/dev/null | od -An -tx1 | tr -d ' \\n'; printf '\\r\\n'; "
                          "printf '\\033[<uLEGACY_READY\\r\\n'; "
                          "dd bs=1 count=3 2>/dev/null | od -An -tx1 | tr -d ' \\n'; printf '\\r\\n'; sleep 5"}})
                    .session_id;
    see(c, "KITTY_READY");
    c.call<Ack>(TerminalKeyEvent{ksid, GHOSTTY_KEY_O, 1, GHOSTTY_MODS_CTRL, "o"});
    c.call<Ack>(TerminalKeyEvent{ksid, GHOSTTY_KEY_W, 1, GHOSTTY_MODS_CTRL, "w"});
    c.call<Ack>(TerminalKeyEvent{ksid, GHOSTTY_KEY_U, 1, GHOSTTY_MODS_CTRL, "u"});
    // Kitty CSI 111;5u + CSI 119;5u + CSI 117;5u
    // The PTY may coalesce the byte dump and the mode change. see()
    // consumes the whole frame, including any later rows in that repaint.
    auto encoded = see(c, "1b5b3131313b35751b5b3131393b35751b5b3131373b3575");
    if (!contains(encoded, "LEGACY_READY"))
      see(c, "LEGACY_READY");
    c.call<Ack>(TerminalKeyEvent{ksid, GHOSTTY_KEY_O, 1, GHOSTTY_MODS_CTRL, "o"});
    c.call<Ack>(TerminalKeyEvent{ksid, GHOSTTY_KEY_W, 1, GHOSTTY_MODS_CTRL, "w"});
    c.call<Ack>(TerminalKeyEvent{ksid, GHOSTTY_KEY_U, 1, GHOSTTY_MODS_CTRL, "u"});
    // Legacy Ctrl+O (0f), Ctrl+W (17), Ctrl+U (15)
    see(c, "0f1715");
  }

  // 4. Fallback syntax highlighting for non-Tree-sitter languages (.py)
  {
    std::string py_path = f.root + "/demo.py";
    {
      std::ofstream out(py_path);
      out << "def greet(name):\n    # comment\n    return \"hello\"\n";
    }
    auto pyb = c.call<BufferSnapshot>(BufferOpen{py_path});
    auto hl = c.call<BufferHighlights>(BufferHighlightsRead{pyb.buffer_id, 0, 10});
    bool has_kw = false, has_fn = false, has_cm = false, has_str = false;
    for (const auto &sp : hl.spans) {
      if (sp.kind == HighlightKind::Keyword) has_kw = true;
      if (sp.kind == HighlightKind::Function) has_fn = true;
      if (sp.kind == HighlightKind::Comment) has_cm = true;
      if (sp.kind == HighlightKind::String) has_str = true;
    }
    check(has_kw && has_fn && has_cm && has_str,
          "fallback lexer highlights Python keywords/functions/comments/strings");
  }

  // 5. mcp-install idempotency for claude, codex and agy
  {
    std::string m_claude = f.root + "/claude.json";
    std::string m_codex = f.root + "/codex.toml";
    std::string m_agy = f.root + "/agy.json";
    check(run_cmd("\"" + f.daemon + "\" ctl mcp-install claude --config-path \"" +
                  m_claude + "\" >/dev/null 2>&1") == 0,
          "mcp-install claude");
    check(run_cmd("\"" + f.daemon + "\" ctl mcp-install codex --config-path \"" +
                  m_codex + "\" >/dev/null 2>&1") == 0,
          "mcp-install codex");
    check(run_cmd("\"" + f.daemon + "\" ctl mcp-install agy --config-path \"" +
                  m_agy + "\" >/dev/null 2>&1") == 0,
          "mcp-install agy");
    std::ifstream in_c(m_claude), in_x(m_codex), in_a(m_agy);
    std::ostringstream sc, sx, sa;
    sc << in_c.rdbuf();
    sx << in_x.rdbuf();
    sa << in_a.rdbuf();
    check(sc.str().find("\"side2\"") != std::string::npos &&
              sx.str().find("[mcp_servers.side2]") != std::string::npos &&
              sx.str().find("env_vars = [\"XDG_RUNTIME_DIR\"") != std::string::npos &&
              sx.str().find("\"SIDE2_MCP_PROFILE\"") != std::string::npos &&
              sa.str().find("\"side2\"") != std::string::npos,
          "mcp-install wrote valid claude, codex & agy entries");
  }
}

void holder_survives_restart(Fixture &f) {
  std::string pid_file = f.root + "/shell.pid";
  SessionId sid{};
  pid_t shell_pid = -1;
  {
    Client c(f.socket);
    auto created = c.call<TerminalCreated>(
        TerminalCreate{
            80,
            14,
            f.root,
            {"/bin/sh", "-c",
             "echo $$ > \"" + pid_file +
                 "\"; export MARKER=SURVIVED_99; echo HOLDER_READY; "
                 "while IFS= read -r line; do eval \"$line\"; done"}});
    sid = created.session_id;
    if (!contains(created.frame, "HOLDER_READY"))
      see(c, "HOLDER_READY");
  }
  for (int i = 0; i < 100 && shell_pid <= 0; ++i) {
    std::ifstream in(pid_file);
    if (in >> shell_pid && shell_pid > 0)
      break;
    std::this_thread::sleep_for(10ms);
  }
  check(shell_pid > 0 && kill(shell_pid, 0) == 0, "held shell running");

  // 1. Crash side2d with SIGKILL — shell & holder MUST survive!
  f.stop(SIGKILL);
  std::this_thread::sleep_for(50ms);
  check(kill(shell_pid, 0) == 0, "held PTY child survived daemon SIGKILL!");

  auto has_text = [](const TerminalFrame &fr, std::string_view needle) {
    for (const auto &ln : frame_plain_lines(fr))
      if (ln.find(needle) != std::string::npos)
        return true;
    return false;
  };
  // 2. Restart side2d and verify seamless rediscovery & preserved screen
  f.start();
  {
    Client c2(f.socket);
    auto terms = c2.call<TerminalListing>(TerminalList{}).terminals;
    check(terms.size() == 1 && terms[0].session_id == sid && terms[0].alive,
          "restarted daemon rediscovered held session");
    auto frame = c2.call<TerminalFrame>(TerminalAttach{sid, {0}});
    check(has_text(frame, "HOLDER_READY"),
          "screen content survived daemon SIGKILL");
  }

  // 3. Graceful SIGTERM restart — shell & holder MUST STILL survive!
  f.stop(SIGTERM);
  std::this_thread::sleep_for(50ms);
  check(kill(shell_pid, 0) == 0, "held PTY child survived daemon SIGTERM!");

  f.start();
  {
    Client c3(f.socket);
    auto frame = c3.call<TerminalFrame>(TerminalAttach{sid, {0}});
    check(has_text(frame, "HOLDER_READY"),
          "screen content survived daemon SIGTERM");
    c3.call<Ack>(TerminalInputBytes{sid, "echo $MARKER\n"});
    see(c3, "SURVIVED_99");
    // Cleanly close held terminal
    c3.call<Ack>(TerminalClose{sid, SIGHUP});
    c3.push<TerminalExited>([](auto &) { return true; });
    c3.call<Ack>(TerminalClose{sid, 0});
  }
  for (int i = 0; i < 100 && kill(shell_pid, 0) == 0; ++i)
    std::this_thread::sleep_for(10ms);
  check(kill(shell_pid, 0) < 0 && errno == ESRCH,
        "TerminalClose cleanly terminated held shell");

  // Detached holder: verify DEC Mode 2026 atomic redraw & fast burst coalescing
  // after SIGWINCH resize (simulating zoom/unzoom on a large TUI chat log).
  {
    Client c4(f.socket);
    auto bc = c4.call<TerminalCreated>(TerminalCreate{
        80,
        12,
        f.root,
        {"/bin/sh", "-c",
         "trap 'printf \"\\033[?2026h\\033[2J\\033[H\"; "
         "i=0; while [ $i -lt 2500 ]; do "
         "printf \"HIST_LINE_%04d xxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxxx\\n\" $i; "
         "i=$((i+1)); done; "
         "printf \"RESIZE_BOTTOM_DONE\\n\\033[?2026l\"' WINCH; "
         "printf 'READY_WINCH\\n'; while true; do sleep 1; done"}});
    auto bsid = bc.session_id;
    if (!contains(bc.frame, "READY_WINCH"))
      see(c4, "READY_WINCH");
    auto t0 = std::chrono::steady_clock::now();
    c4.call<Ack>(TerminalResize{bsid, 120, 24, 8, 16});
    int frames = 0;
    bool saw_top_flash = false;
    bool saw_bottom = false;
    while (!saw_bottom) {
      auto fr =
          c4.push<TerminalFrame>([&](auto &x) { return x.session_id == bsid; });
      ++frames;
      if (contains(fr, "HIST_LINE_0000"))
        saw_top_flash = true;
      if (contains(fr, "RESIZE_BOTTOM_DONE"))
        saw_bottom = true;
      check(frames <= 32, "too many intermediate frames during SIGWINCH burst");
    }
    auto elapsed_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                          std::chrono::steady_clock::now() - t0)
                          .count();
    check(!saw_top_flash,
          "held terminal suppressed top-of-history flash during SIGWINCH sync redraw");
    check(elapsed_ms < 2000,
          "SIGWINCH 2500-line redraw finished rapidly");
    c4.call<Ack>(TerminalClose{bsid, SIGHUP});
    c4.push<TerminalExited>([&](auto &x) { return x.session_id == bsid; });
    c4.call<Ack>(TerminalClose{bsid, 0});
  }
}
// Regression: after `mv -f` replaces the daemon binary in place, the running
// side2d's /proc/self/exe reads "<path> (deleted)". New held terminals
// (pane.split_down, new tabs) must still spawn, using the fresh binary.
void holder_self_rebuild(Fixture &f, const std::string &exe_dir) {
  // Pure resolver checks first.
  std::string fresh = exe_dir + "/side2d";
  check(resolve_self_exe(fresh + " (deleted)") == fresh,
        "deleted suffix stripped when clean path is executable");
  check(resolve_self_exe(exe_dir + "/missing (deleted)") == "/proc/self/exe",
        "falls back to /proc/self/exe when clean path is gone");
  check(resolve_self_exe(fresh) == fresh, "normal path untouched");
  check(resolve_self_exe("") == "/proc/self/exe", "empty link falls back");

  // Replace the running daemon's executable exactly like a dist/ rebuild.
  std::string staged = exe_dir + "/side2d.new";
  fs::copy_file(fresh, staged, fs::copy_options::overwrite_existing);
  check(std::rename(staged.c_str(), fresh.c_str()) == 0, "mv -f over side2d");
  auto link = fs::read_symlink("/proc/" + std::to_string(f.pid) + "/exe");
  check(link.string().ends_with(" (deleted)"),
        "running daemon now sees its exe as (deleted)");

  Client c(f.socket);
  auto created = c.call<TerminalCreated>(TerminalCreate{
      80, 10, f.root,
      {"/bin/sh", "-c",
       "echo REBUILD_OK; while IFS= read -r line; do eval \"$line\"; done"}});
  if (!contains(created.frame, "REBUILD_OK"))
    see(c, "REBUILD_OK");
  c.call<Ack>(TerminalClose{created.session_id, SIGHUP});
  c.push<TerminalExited>([](auto &) { return true; });
  c.call<Ack>(TerminalClose{created.session_id, 0});
}
// Regression: if a detached holder drops its daemon client connection (e.g.
// outbound backpressure or transient socket drop), side2d must automatically
// reconnect rather than leaving the terminal wedged at fd=-1 ("holder write
// failed"). If the holder itself dies, side2d must mark the session exited.
void holder_auto_reconnect(Fixture &f) {
  Client c(f.socket);
  auto created = c.call<TerminalCreated>(TerminalCreate{
      80,
      14,
      f.root,
      {"/bin/sh", "-c",
       "echo RECONN_BOOT; while IFS= read -r line; do eval \"$line\"; done"}});
  auto sid = created.session_id;
  if (!contains(created.frame, "RECONN_BOOT"))
    see(c, "RECONN_BOOT");

  std::string holder_sock =
      f.root + "/state/holders/term-" + std::to_string(sid.value) + ".sock";
  check(fs::exists(holder_sock), "holder socket exists");

  // 1. Displace side2d's connection to the holder by connecting a throwaway
  // client and closing it immediately; HolderServer::accept_client() drops the
  // previous client (side2d).
  pid_t holder_pid = -1;
  {
    Fd probe = connect_local(holder_sock);
    ucred cred{};
    socklen_t len = sizeof cred;
    check(getsockopt(probe.fd, SOL_SOCKET, SO_PEERCRED, &cred, &len) == 0 &&
              cred.pid > 0,
          "read holder peer pid");
    holder_pid = cred.pid;
  }
  std::this_thread::sleep_for(50ms);

  // Sync RPC and input must transparently recover without "holder write failed".
  (void)c.call<TerminalBlocks>(TerminalBlocksRead{sid, 16});
  c.call<Ack>(TerminalInputBytes{sid, "echo RECONN_ALIVE\n"});
  see(c, "RECONN_ALIVE");

  // Finding #8: oversized resize on held terminal must be rejected without
  // optimistically corrupting summary dimensions.
  auto bad_resize = c.request(TerminalResize{sid, 400, 100, 8, 16});
  check(std::holds_alternative<ErrorResponse>(bad_resize),
        "held terminal rejects oversized resize");
  {
    auto terms = c.call<TerminalListing>(TerminalList{}).terminals;
    check(terms.size() == 1 && terms[0].cols == 80 && terms[0].rows == 14,
          "rejected resize kept actual dimensions");
  }

  // Finding #9 (daemon half): pausing one holder during scrollback read must
  // not stall unrelated clients on the daemon event loop.
  check(kill(holder_pid, SIGSTOP) == 0, "pause holder process");
  send_packet(c.fd.fd, {{++c.seq}, TerminalScrollbackRead{sid, 0, 32}});
  uint64_t scroll_seq = c.seq;
  std::this_thread::sleep_for(30ms);
  Client other(f.socket);
  auto t0 = std::chrono::steady_clock::now();
  (void)other.call<BufferListing>(BufferList{});
  auto elapsed = std::chrono::steady_clock::now() - t0;
  check(kill(holder_pid, SIGCONT) == 0, "resume holder process");
  check(elapsed < 100ms, "paused holder did not stall unrelated client");
  Packet scroll_resp;
  do {
    scroll_resp = receive_packet(c.fd.fd);
  } while (scroll_resp.request_id.value != scroll_seq);
  check(std::holds_alternative<ScrollbackRows>(scroll_resp.message),
        "paused holder scrollback completed after resume");

  // On one IPC connection a request following an MCP terminal read can
  // finish while the holder is stopped. The read itself resumes normally.
  {
    Client bridge(f.socket);
    auto request =
        R"({"jsonrpc":"2.0","id":71,"method":"tools/call","params":{"name":"side2_terminal_read","arguments":{"session_id":)" +
        std::to_string(sid.value) + "}}}";
    check(kill(holder_pid, SIGSTOP) == 0, "pause MCP target");
    struct Resume {
      pid_t pid;
      ~Resume() { kill(pid, SIGCONT); }
    } resume{holder_pid};
    auto read_seq = ++bridge.seq;
    send_packet(bridge.fd.fd, {{read_seq}, McpRequest{request}});
    auto next_seq = ++bridge.seq;
    send_packet(bridge.fd.fd, {{next_seq}, BufferList{}});
    auto receive_reply = [&] {
      Packet packet;
      do {
        packet = receive_packet(bridge.fd.fd);
      } while (!packet.request_id.value);
      return packet;
    };
    auto first = receive_reply();
    auto cancel_request = request;
    cancel_request.replace(request.find("71"), 2, "72");
    auto cancelled_seq = ++bridge.seq;
    send_packet(bridge.fd.fd, {{cancelled_seq}, McpRequest{cancel_request}});
    auto notify_seq = ++bridge.seq;
    send_packet(
        bridge.fd.fd,
        {{notify_seq},
         McpRequest{
             R"({"jsonrpc":"2.0","method":"notifications/cancelled","params":{"requestId":72}})"}});
    auto cancelled = receive_reply();
    auto *cancelled_read = std::get_if<McpResponse>(&cancelled.message);
    check(cancelled.request_id.value == cancelled_seq && cancelled_read &&
              cancelled_read->json.find("cancelled") != std::string::npos,
          "cancelled read settled before the paused holder resumed");
    check(receive_reply().request_id.value == notify_seq,
          "cancellation acknowledged");
    check(kill(holder_pid, SIGCONT) == 0, "unpause MCP target");
    check(first.request_id.value == next_seq &&
              std::holds_alternative<BufferListing>(first.message),
          "buffer listing overtook paused MCP read");
    auto next = receive_reply();
    auto *mcp = std::get_if<McpResponse>(&next.message);
    check(next.request_id.value == read_seq && mcp &&
              mcp->json.find("\"isError\":false") != std::string::npos &&
              mcp->json.find("RECONN_ALIVE") != std::string::npos,
          "MCP read returned the screen after the holder resumed");
  }

  // A busy socket lock makes just the next detached launch miss its bind.
  // A client and a live session must continue making progress during the wait.
  {
    auto reserved = f.root + "/state/holders/term-" +
                    std::to_string(sid.value + 1) + ".sock.lock";
    Fd reservation = lock_file(reserved);
    Client blocked(f.socket);
    send_packet(blocked.fd.fd, {{++blocked.seq}, TerminalCreate{
        80, 14, f.root, {"/bin/true"}}});
    std::this_thread::sleep_for(60ms);
    t0 = std::chrono::steady_clock::now();
    (void)other.call<BufferListing>(BufferList{});
    c.call<Ack>(TerminalInputBytes{sid, "printf 'DURING_%s\\n' CREATE\n"});
    see(c, "DURING_CREATE");
    auto duration = std::chrono::steady_clock::now() - t0;
    check(duration < 200ms, "client and PTY responsive during failed creation");
    std::cerr << "Independent IPC and PTY during stalled holder creation: "
              << std::chrono::duration_cast<std::chrono::milliseconds>(duration).count()
              << " ms\n";
    Packet answer;
    do {
      answer = receive_packet(blocked.fd.fd);
    } while (answer.request_id.value == 0);
    check(answer.request_id.value == blocked.seq &&
          std::holds_alternative<ErrorResponse>(answer.message),
          "failed creation must not be acknowledged");
  }

  // 2. Kill the holder process itself; side2d must transition the session to
  // exited instead of reporting it alive with failing holder RPCs, and reject
  // input on the exited terminal.
  check(kill(holder_pid, SIGKILL) == 0, "kill holder process");
  c.push<TerminalExited>([&](const TerminalExited &e) {
    return e.session_id == sid;
  });
  auto terms = c.call<TerminalListing>(TerminalList{}).terminals;
  check(terms.size() == 1 && terms[0].session_id == sid && !terms[0].alive,
        "dead holder marked exited");
  auto dead_input = c.request(TerminalInputBytes{sid, "nope\n"});
  check(std::holds_alternative<ErrorResponse>(dead_input),
        "input rejected on exited held terminal");
  c.call<Ack>(TerminalClose{sid, 0});
  check(c.call<TerminalListing>(TerminalList{}).terminals.empty(),
        "dead holder removed after TerminalClose");
}

void holder_recovery_nondestructive(Fixture &f) {
  auto holders_dir = f.root + "/state/holders";
  auto make_dead_unix_socket = [](const std::string &path) {
    unlink(path.c_str());
    auto addr = address(path);
    Fd s(socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0));
    sys_check(s.fd >= 0, "test socket");
    sys_check(bind(s.fd, (sockaddr *)&addr, sizeof addr) == 0, "test bind");
  };

  // 1. Socket guarded by an active .lock flock must NOT be unlinked on
  //    ECONNREFUSED, and its session ID must be reserved; genuinely dead
  //    sockets (released .lock or legacy without .lock) MUST be cleaned up;
  //    EACCES sockets must NOT be unlinked.
  f.stop();
  private_directory(holders_dir);

  std::string locked_sock = holders_dir + "/term-77.sock";
  std::string locked_lock = locked_sock + ".lock";
  make_dead_unix_socket(locked_sock);
  Fd active_lock = lock_file(locked_lock);

  std::string dead_locked_sock = holders_dir + "/term-78.sock";
  std::string dead_locked_lock = dead_locked_sock + ".lock";
  make_dead_unix_socket(dead_locked_sock);
  {
    Fd released = lock_file(dead_locked_lock);
  } // flock released; simulates SIGKILLed holder

  std::string dead_legacy_sock = holders_dir + "/term-79.sock";
  make_dead_unix_socket(dead_legacy_sock);

  std::string eacces_sock = holders_dir + "/term-80.sock";
  bool test_eacces = (geteuid() != 0);
  if (test_eacces) {
    make_dead_unix_socket(eacces_sock);
    sys_check(chmod(eacces_sock.c_str(), 0000) == 0, "chmod 0000 eacces sock");
  }

  f.start();
  {
    Client c(f.socket);
    check(fs::exists(locked_sock),
          "ECONNREFUSED socket with active .lock must NOT be unlinked");
    check(fs::exists(locked_lock),
          "active .lock file must NOT be unlinked");
    check(!fs::exists(dead_locked_sock) && !fs::exists(dead_locked_lock),
          "dead socket with released .lock must be cleaned up");
    check(!fs::exists(dead_legacy_sock),
          "dead legacy socket without .lock must be cleaned up");
    if (test_eacces) {
      check(fs::exists(eacces_sock),
            "EACCES socket must NOT be unlinked");
    }
    auto created = c.call<TerminalCreated>(
        TerminalCreate{80, 12, f.root, {"/bin/sh", "-c", "sleep 30"}});
    uint64_t expected_min = test_eacces ? 80 : 77;
    check(created.session_id.value > expected_min,
          "recover_holders must reserve session IDs for unrecovered sockets");
    c.call<Ack>(TerminalClose{created.session_id, SIGHUP});
    c.push<TerminalExited>(
        [&](const TerminalExited &e) { return e.session_id == created.session_id; });
    c.call<Ack>(TerminalClose{created.session_id, 0});
  }

  if (test_eacces) {
    (void)chmod(eacces_sock.c_str(), 0600);
    (void)unlink(eacces_sock.c_str());
  }

  // 2. Once the .lock flock is released, restart cleans up the now-dead socket.
  f.stop();
  active_lock = Fd{};
  f.start();
  {
    Client c(f.socket);
    (void)c.call<TerminalListing>(TerminalList{});
    check(!fs::exists(locked_sock) && !fs::exists(locked_lock),
          "released .lock + ECONNREFUSED socket must be cleaned up on restart");
  }

  // 3. Real live holder temporarily hung (SIGSTOP) during restart:
  //    daemon startup completes within bounded handshake timeout, preserves the
  //    holder socket & .lock, reserves its session ID, and recovers it cleanly
  //    after SIGCONT.
  SessionId live_sid{};
  std::string live_sock, live_lock;
  pid_t holder_pid = -1;
  {
    Client c(f.socket);
    auto created = c.call<TerminalCreated>(TerminalCreate{
        80,
        14,
        f.root,
        {"/bin/sh", "-c",
         "echo REAL_HOLDER_ALIVE; while IFS= read -r line; do eval \"$line\"; done"}});
    live_sid = created.session_id;
    if (!contains(created.frame, "REAL_HOLDER_ALIVE"))
      see(c, "REAL_HOLDER_ALIVE");
    live_sock = holders_dir + "/term-" + std::to_string(live_sid.value) + ".sock";
    live_lock = live_sock + ".lock";
    check(fs::exists(live_sock), "real holder socket exists");
    check(fs::exists(live_lock), "real holder .lock exists");
    Fd probe = connect_local(live_sock);
    ucred cred{};
    socklen_t len = sizeof cred;
    check(getsockopt(probe.fd, SOL_SOCKET, SO_PEERCRED, &cred, &len) == 0 &&
              cred.pid > 0,
          "read live holder pid");
    holder_pid = cred.pid;
  }

  f.stop(SIGTERM);
  check(kill(holder_pid, SIGSTOP) == 0, "pause live holder before restart");
  auto t0 = std::chrono::steady_clock::now();
  f.start();
  {
    Client c(f.socket);
    auto terms = c.call<TerminalListing>(TerminalList{}).terminals;
    auto elapsed = std::chrono::steady_clock::now() - t0;
    check(elapsed < 3000ms,
          "hung holder must not stall daemon startup indefinitely");
    check(terms.empty(), "paused holder skipped during timed-out recovery");
    check(fs::exists(live_sock) && fs::exists(live_lock),
          "hung live holder socket and .lock preserved on disk");
    auto fresh = c.call<TerminalCreated>(
        TerminalCreate{80, 12, f.root, {"/bin/sh", "-c", "sleep 30"}});
    check(fresh.session_id.value > live_sid.value,
          "paused live holder session ID reserved across startup");
    c.call<Ack>(TerminalClose{fresh.session_id, SIGHUP});
    c.push<TerminalExited>(
        [&](const TerminalExited &e) { return e.session_id == fresh.session_id; });
    c.call<Ack>(TerminalClose{fresh.session_id, 0});
  }
  check(kill(holder_pid, SIGCONT) == 0, "resume live holder");

  // Also test temporary EACCES on a real live holder socket during restart.
  if (test_eacces) {
    f.stop(SIGTERM);
    sys_check(chmod(live_sock.c_str(), 0000) == 0, "chmod 0000 live holder");
    f.start();
    {
      Client c(f.socket);
      check(c.call<TerminalListing>(TerminalList{}).terminals.empty(),
            "inaccessible live holder skipped during recovery");
      check(fs::exists(live_sock) && fs::exists(live_lock),
            "inaccessible live holder socket preserved");
    }
    sys_check(chmod(live_sock.c_str(), 0600) == 0, "restore live holder mode");
  }

  f.stop(SIGTERM);
  f.start();
  {
    Client c(f.socket);
    auto terms = c.call<TerminalListing>(TerminalList{}).terminals;
    check(terms.size() == 1 && terms[0].session_id == live_sid && terms[0].alive,
          "live holder recovered cleanly after pause/EACCES");
    auto fr = c.call<TerminalFrame>(TerminalAttach{live_sid, {0}});
    bool saw_alive = false;
    for (const auto &ln : frame_plain_lines(fr))
      if (ln.find("REAL_HOLDER_ALIVE") != std::string::npos)
        saw_alive = true;
    check(saw_alive, "recovered live holder preserved screen contents");
    c.call<Ack>(TerminalInputBytes{live_sid, "echo AFTER_RECOVERY_OK\n"});
    see(c, "AFTER_RECOVERY_OK");
    c.call<Ack>(TerminalClose{live_sid, SIGHUP});
    c.push<TerminalExited>(
        [&](const TerminalExited &e) { return e.session_id == live_sid; });
    c.call<Ack>(TerminalClose{live_sid, 0});
  }
  for (int i = 0; i < 100 && (fs::exists(live_sock) || fs::exists(live_lock));
       ++i)
    std::this_thread::sleep_for(10ms);
  check(!fs::exists(live_sock) && !fs::exists(live_lock),
        "closed holder cleaned up both socket and .lock");
}

void holder_write_no_replay(Fixture &f) {
  f.stop();
  std::string holders_dir = f.root + "/state/holders";
  private_directory(holders_dir);
  constexpr SessionId kSid{42};
  std::string mock_sock = holders_dir + "/term-42.sock";
  std::string mock_lock = mock_sock + ".lock";
  unlink(mock_sock.c_str());

  Fd mock_lock_fd = lock_file(mock_lock);
  auto addr = address(mock_sock);
  Fd listener(socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0));
  sys_check(listener.fd >= 0, "mock holder socket");
  sys_check(bind(listener.fd, (sockaddr *)&addr, sizeof addr) == 0,
            "mock holder bind");
  sys_check(chmod(mock_sock.c_str(), 0600) == 0 && listen(listener.fd, 8) == 0,
            "mock holder listen");

  std::mutex mu;
  std::vector<std::string> inputs;
  std::vector<TerminalKeyEvent> keys;
  std::vector<std::string> pastes;
  std::vector<int> signals;
  std::vector<TerminalResize> resizes;
  std::atomic<int> connections{0};
  std::atomic<bool> drop_on_next_blocks{false};
  std::atomic<bool> stop_mock{false};

  std::thread mock_thread([&] {
    TerminalSummary sum{kSid, 80, 24, true, -1, {1}};
    while (!stop_mock.load()) {
      pollfd lp{listener.fd, POLLIN, 0};
      int r = poll(&lp, 1, 20);
      if (r <= 0)
        continue;
      Fd conn(accept4(listener.fd, nullptr, nullptr, SOCK_CLOEXEC));
      if (conn.fd < 0)
        continue;
      if (connections.fetch_add(1) == 1)
        std::this_thread::sleep_for(320ms);
      while (!stop_mock.load()) {
        pollfd cp{conn.fd, POLLIN, 0};
        int cr = poll(&cp, 1, 20);
        if (cr == 0)
          continue;
        if (cr < 0)
          break;
        Packet pkt;
        try {
          pkt = receive_packet(conn.fd);
        } catch (...) {
          break;
        }
        bool drop_now = false;
        Message reply = Ack{};
        bool send_reply = pkt.request_id.value != 0;
        std::visit(
            [&]<class T>(const T &m) {
              if constexpr (std::is_same_v<T, TerminalList>) {
                reply = TerminalListing{{sum}};
              } else if constexpr (std::is_same_v<T, TerminalAttach>) {
                TerminalFrame fr;
                fr.session_id = kSid;
                fr.generation = {1};
                fr.cols = sum.cols;
                fr.rows = sum.rows;
                fr.is_full_snapshot = true;
                fr.changed.resize(sum.rows);
                for (uint32_t y = 0; y < sum.rows; ++y)
                  fr.changed[y].y = y;
                reply = std::move(fr);
              } else if constexpr (std::is_same_v<T, TerminalBlocksRead>) {
                if (drop_on_next_blocks.exchange(false)) {
                  // Shut down our read half BEFORE sending the reply so the
                  // daemon's very next pipelined write on this fd is guaranteed
                  // to fail with EPIPE!
                  shutdown(conn.fd, SHUT_RD);
                  drop_now = true;
                }
                reply = TerminalBlocks{kSid, {}, ""};
              } else if constexpr (std::is_same_v<T, TerminalInputBytes>) {
                std::lock_guard lk(mu);
                inputs.push_back(m.bytes);
              } else if constexpr (std::is_same_v<T, TerminalKeyEvent>) {
                std::lock_guard lk(mu);
                keys.push_back(m);
              } else if constexpr (std::is_same_v<T, TerminalPaste>) {
                std::lock_guard lk(mu);
                pastes.push_back(m.utf8);
              } else if constexpr (std::is_same_v<T, TerminalResize>) {
                std::lock_guard lk(mu);
                resizes.push_back(m);
                sum.cols = m.cols;
                sum.rows = m.rows;
              } else if constexpr (std::is_same_v<T, TerminalClose>) {
                if (m.signal == -1) {
                  drop_now = true;
                } else {
                  std::lock_guard lk(mu);
                  signals.push_back(m.signal);
                }
              }
            },
            pkt.message);
        if (send_reply) {
          try {
            send_packet(conn.fd, {pkt.request_id, std::move(reply)});
          } catch (...) {
            break;
          }
        }
        if (drop_now)
          break;
      }
    }
  });

  struct MockCleanup {
    Fixture &f;
    std::atomic<bool> &stop;
    std::thread &th;
    Fd &listener;
    Fd &lock_fd;
    std::string sock;
    std::string lock;
    bool active{true};
    ~MockCleanup() {
      if (!active)
        return;
      f.stop();
      stop.store(true);
      if (th.joinable())
        th.join();
      listener = Fd{};
      unlink(sock.c_str());
      unlink(lock.c_str());
      lock_fd = Fd{};
    }
  } mock_cleanup{f, stop_mock, mock_thread, listener, mock_lock_fd, mock_sock,
                 mock_lock};

  f.start();
  {
    Client c(f.socket);
    auto terms = c.call<TerminalListing>(TerminalList{}).terminals;
    check(terms.size() == 1 && terms[0].session_id == kSid && terms[0].alive,
          "daemon recovered mock holder");
    check(connections.load() == 1, "initial holder connection count is 1");

    auto wait_input_seen = [&](const std::string &needle) {
      for (int i = 0; i < 100; ++i) {
        {
          std::lock_guard lk(mu);
          for (const auto &s : inputs)
            if (s == needle)
              return;
        }
        std::this_thread::sleep_for(10ms);
      }
      throw std::runtime_error("timed out waiting for mock holder input: " +
                               needle);
    };

    auto send_pipelined = [&](Message first,
                              Message second) -> std::pair<Message, Message> {
      uint64_t id1 = ++c.seq;
      uint64_t id2 = ++c.seq;
      Bytes b1 = encode({{id1}, std::move(first)});
      Bytes b2 = encode({{id2}, std::move(second)});
      Bytes combined;
      combined.reserve(b1.size() + b2.size());
      combined.insert(combined.end(), b1.begin(), b1.end());
      combined.insert(combined.end(), b2.begin(), b2.end());
      size_t pos = 0;
      while (pos < combined.size()) {
        auto n = send(c.fd.fd, combined.data() + pos, combined.size() - pos,
                      MSG_NOSIGNAL);
        if (n < 0 && errno == EINTR)
          continue;
        sys_check(n > 0, "pipelined send");
        pos += size_t(n);
      }
      std::optional<Message> r1, r2;
      while (!r1 || !r2) {
        auto pkt = receive_packet(c.fd.fd);
        if (!pkt.request_id.value) {
          c.pushes.push_back(std::move(pkt.message));
          continue;
        }
        if (pkt.request_id.value == id1)
          r1 = std::move(pkt.message);
        else if (pkt.request_id.value == id2)
          r2 = std::move(pkt.message);
        else
          check(false, "unexpected request id in pipelined response");
      }
      return {std::move(*r1), std::move(*r2)};
    };

    auto assert_outcome_unknown = [](const Message &resp, const char *label) {
      auto *err = std::get_if<ErrorResponse>(&resp);
      check(err != nullptr, label);
      check(err->code == ErrorCode::Io,
            "non-idempotent write disconnect must return ErrorCode::Io");
      check(err->message.find("outcome unknown") != std::string::npos,
            "error message must report unknown write outcome");
    };

    auto wait_connected = [&] {
      for (int i = 0; i < 150; ++i) {
        auto reply = c.request(TerminalAttach{kSid, {}});
        if (std::holds_alternative<TerminalFrame>(reply))
          return;
        auto *err = std::get_if<ErrorResponse>(&reply);
        check(err && err->code == ErrorCode::Io, "waiting for reconnect");
        std::this_thread::sleep_for(10ms);
      }
      throw std::runtime_error("mock holder failed to reconnect");
    };
    Client other(f.socket);
    auto good = other.call<TerminalCreated>(TerminalCreate{
        80, 14, f.root, {"/bin/sh", "-c",
          "stty -echo; echo PTY_READY; read line; echo HEALTHY_$line"}});
    if (!contains(good.frame, "PTY_READY"))
      see(other, "PTY_READY");
    // Baseline healthy write succeeds once.
    c.call<Ack>(TerminalInputBytes{kSid, "BASELINE\n"});
    wait_input_seen("BASELINE\n");

    // 1. TerminalInputBytes mid-write disconnect: MUST NOT replay!
    drop_on_next_blocks.store(true);
    auto [tf1, inp_resp] = send_pipelined(
        TranscriptFind{kSid, "", "", ""},
        TerminalInputBytes{kSid, "NEVER_DOUBLE_SEND\n"});
    check(std::holds_alternative<TranscriptPath>(tf1),
          "pipelined TranscriptFind completed");
    assert_outcome_unknown(
        inp_resp, "TerminalInputBytes mid-write drop must return Io error");

    for (int i = 0; i < 100 && connections.load() == 1; ++i)
      std::this_thread::sleep_for(2ms);
    check(connections.load() == 2, "second handshake started");
    auto t0 = std::chrono::steady_clock::now();
    (void)other.call<BufferListing>(BufferList{});
    other.call<Ack>(TerminalInputBytes{good.session_id, "PTY\n"});
    see(other, "HEALTHY_PTY");
    auto elapsed = std::chrono::steady_clock::now() - t0;
    std::cerr << "IPC and independent PTY while reconnecting: "
              << std::chrono::duration_cast<std::chrono::milliseconds>(elapsed).count()
              << " ms\n";
    check(elapsed < 150ms, "unrelated IPC and PTY during slow handshake");
    check(std::holds_alternative<ErrorResponse>(
              c.request(TerminalInputBytes{kSid, "DISCONNECTED\n"})),
          "input while disconnected must not be queued");
    wait_connected();
    // Subsequent fresh write must succeed on the reconnected holder, and
    // ordering proves NEVER_DOUBLE_SEND was never replayed onto the new conn.
    c.call<Ack>(TerminalInputBytes{kSid, "AFTER_INPUT_DROP\n"});
    wait_input_seen("AFTER_INPUT_DROP\n");
    {
      std::lock_guard lk(mu);
      for (const auto &s : inputs)
        check(s != "NEVER_DOUBLE_SEND\n" && s != "DISCONNECTED\n",
              "TerminalInputBytes must NOT be silently replayed after I/O drop");
    }
    check(connections.load() >= 2,
          "daemon reconnected to holder after disconnect");

    // 2. TerminalKeyEvent mid-write disconnect: MUST NOT replay!
    drop_on_next_blocks.store(true);
    auto [tf2, key_resp] = send_pipelined(
        TranscriptFind{kSid, "", "", ""},
        TerminalKeyEvent{kSid, GHOSTTY_KEY_ENTER, 1, 0, "\r"});
    check(std::holds_alternative<TranscriptPath>(tf2),
          "pipelined TranscriptFind #2 completed");
    assert_outcome_unknown(
        key_resp, "TerminalKeyEvent mid-write drop must return Io error");

    wait_connected();
    // 3. TerminalPaste mid-write disconnect: MUST NOT replay!
    drop_on_next_blocks.store(true);
    auto [tf3, paste_resp] = send_pipelined(
        TranscriptFind{kSid, "", "", ""},
        TerminalPaste{kSid, "NEVER_REPLAY_PASTE"});
    check(std::holds_alternative<TranscriptPath>(tf3),
          "pipelined TranscriptFind #3 completed");
    assert_outcome_unknown(
        paste_resp, "TerminalPaste mid-write drop must return Io error");

    wait_connected();
    // 4. TerminalClose (signal) mid-write disconnect: MUST NOT replay!
    drop_on_next_blocks.store(true);
    auto [tf4, sig_resp] = send_pipelined(
        TranscriptFind{kSid, "", "", ""}, TerminalClose{kSid, SIGINT});
    check(std::holds_alternative<TranscriptPath>(tf4),
          "pipelined TranscriptFind #4 completed");
    assert_outcome_unknown(
        sig_resp, "TerminalClose signal mid-write drop must return Io error");

    wait_connected();
    // Flush a marker on the reconnected socket to synchronize before checking
    // that none of key/paste/signal were replayed.
    c.call<Ack>(TerminalInputBytes{kSid, "SYNC_MARKER\n"});
    wait_input_seen("SYNC_MARKER\n");
    {
      std::lock_guard lk(mu);
      check(keys.empty(), "TerminalKeyEvent must NOT be replayed");
      check(pastes.empty(), "TerminalPaste must NOT be replayed");
      check(signals.empty(), "TerminalClose signal must NOT be replayed");
    }

    // 5. Idempotent TerminalResize MAY retry after reconnect and succeed!
    drop_on_next_blocks.store(true);
    auto [tf5, resize_resp] = send_pipelined(
        TranscriptFind{kSid, "", "", ""}, TerminalResize{kSid, 100, 30, 8, 16});
    check(std::holds_alternative<TranscriptPath>(tf5),
          "pipelined TranscriptFind #5 completed");
    check(std::holds_alternative<Ack>(resize_resp),
          "idempotent TerminalResize should retry and succeed on reconnect");
    c.call<Ack>(TerminalInputBytes{kSid, "AFTER_RESIZE\n"});
    wait_input_seen("AFTER_RESIZE\n");
    {
      std::lock_guard lk(mu);
      check(resizes.size() == 1 && resizes[0].cols == 100 &&
                resizes[0].rows == 30,
            "idempotent TerminalResize delivered once on reconnected holder");
    }
  }

  // Tear down mock cleanly and leave daemon running for main() epilogue.
  f.stop();
  stop_mock.store(true);
  if (mock_thread.joinable())
    mock_thread.join();
  listener = Fd{};
  unlink(mock_sock.c_str());
  unlink(mock_lock.c_str());
  mock_lock_fd = Fd{};
  mock_cleanup.active = false;
  f.start();
}
int pty_fixture(const char *expected_cwd) {
  if (fs::current_path() != expected_cwd || !getenv("SIDE2_SESSION_ID") ||
      !getenv("SIDE2_DAEMON_ID") || !getenv("SIDE2_SOCKET") ||
      fs::path(getenv("SIDE2_SOCKET")) !=
          fs::path(expected_cwd) / "run/side2.sock" ||
      !getenv("TERM") || std::string_view(getenv("TERM")) != "xterm-256color")
    return 6;
  termios t{};
  if (tcgetattr(0, &t))
    return 2;
  cfmakeraw(&t);
  if (tcsetattr(0, TCSANOW, &t))
    return 2;
  auto out = [](std::string_view s) { std::cout << s << std::flush; };
  out("\033[1;2;3;4;7;9;38;2;1;2;3;48;5;202mé界\033[K\033[0m\033[2;1HREADY");
  char ch;
  if (read(0, &ch, 1) != 1 || ch != 'x')
    return 3;
  out("!");
  if (read(0, &ch, 1) != 1 || ch != 's')
    return 4;
  out("\033]133;A\a$\033]133;B\ax\033]133;C\aok\033]133;D;0\a\033]9;"
      "notice\a\a");
  for (int i = 0; i <= 8; i++)
    out("\r\nline" + std::to_string(i));
  std::string hex = "\r\nKEYS:";
  for (int i = 0; i < 5; i++) {
    if (read(0, &ch, 1) != 1)
      return 5;
    char buf[3];
    snprintf(buf, 3, "%02x", uint8_t(ch));
    hex += buf;
  }
  out(hex);
  pause();
  return 0;
}
void dead_terminal_reap(const std::string &daemon_exe) {
  auto find_term = [](Client &c, SessionId sid) -> std::optional<TerminalSummary> {
    auto list = c.call<TerminalListing>(TerminalList{});
    for (const auto &t : list.terminals)
      if (t.session_id == sid)
        return t;
    return std::nullopt;
  };
  auto wait_exited = [&](Client &c, SessionId sid) {
    for (int i = 0; i < 100; ++i) {
      if (auto t = find_term(c, sid); t && !t->alive)
        return;
      std::this_thread::sleep_for(50ms);
    }
    throw std::runtime_error("terminal did not exit in time");
  };
  auto wait_reaped = [&](Client &c, SessionId sid) {
    for (int i = 0; i < 100; ++i) {
      if (!find_term(c, sid))
        return;
      std::this_thread::sleep_for(50ms);
    }
    throw std::runtime_error("dead terminal was not reaped in time");
  };

  // 1. Dead orphans auto-reap after orphan TTL; referenced kept panes stay
  //    until TabClose orphans them.
  {
    Fixture f(daemon_exe, false, false,
              {"--dead-orphan-ttl", "1", "--dead-kept-ttl", "3600",
               "--auto-close-exited=off"});
    Client c(f.socket);
    auto sp = c.call<SpaceState>(SpaceCreate{"ReapSpace", "/tmp", {}, ""});

    auto orphan = c.call<TerminalCreated>(
                       TerminalCreate{80, 24, "/tmp", {"/bin/sh", "-c", "true"}})
                      .session_id;
    auto kept = c.call<TerminalCreated>(
                     TerminalCreate{80, 24, "/tmp", {"/bin/sh", "-c", "true"}})
                    .session_id;
    SplitNode leaf;
    leaf.kind = PaneKind::Terminal;
    leaf.session_id = kept;
    leaf.keep.enabled = true;
    auto tab = c.call<TabState>(
        TabCreate{sp.space_id, "KeptTab", false, {leaf}, {}, ""});

    wait_exited(c, orphan);
    wait_exited(c, kept);
    // Orphan gets reaped after ~1s.
    wait_reaped(c, orphan);
    // Kept terminal in open tab is still retained (TTL = 3600s).
    auto kept_sum = find_term(c, kept);
    check(kept_sum && !kept_sum->alive,
          "referenced dead terminal should stay before dead-kept-ttl");

    // Closing the tab turns the dead kept terminal into an orphan; since it
    // already exited >1s ago, it should be reaped promptly.
    c.call<Ack>(TabClose{tab.tab_id});
    wait_reaped(c, kept);
  }

  // 2. Dead kept pane auto-reaps after kept TTL while preserving tab, pane,
  //    pane_name, and KeepSpec (clearing session_id to 0 for recovery).
  {
    Fixture f(daemon_exe, false, false,
              {"--dead-orphan-ttl", "3600", "--dead-kept-ttl", "1",
               "--auto-close-exited=off"});
    Client c(f.socket);
    auto sp = c.call<SpaceState>(SpaceCreate{"KeepSpace", "/tmp", {}, ""});
    auto kept = c.call<TerminalCreated>(
                     TerminalCreate{80, 24, "/tmp", {"/bin/sh", "-c", "true"}})
                    .session_id;
    SplitNode leaf;
    leaf.kind = PaneKind::Terminal;
    leaf.session_id = kept;
    leaf.pane_name = "Worker A";
    leaf.keep.enabled = true;
    leaf.keep.harness = "codex";
    leaf.keep.external_session_id = "sess-keep-reap";
    leaf.keep.cwd = "/tmp";
    auto tab = c.call<TabState>(
        TabCreate{sp.space_id, "KeepTab", false, {leaf}, {}, ""});

    wait_exited(c, kept);
    wait_reaped(c, kept);

    auto ws = c.call<WorkspaceState>(WorkspaceGet{});
    bool found_tab = false;
    for (const auto &t : ws.tabs) {
      if (t.tab_id != tab.tab_id)
        continue;
      found_tab = true;
      check(t.nodes.size() == 1, "kept tab pane count preserved");
      const auto &n = t.nodes[0];
      check(n.session_id.value == 0,
            "reaped kept pane session_id cleared to 0");
      check(n.pane_name == "Worker A", "reaped kept pane_name preserved");
      check(n.keep.enabled && n.keep.harness == "codex" &&
                n.keep.external_session_id == "sess-keep-reap",
            "reaped kept pane KeepSpec preserved");
    }
    check(found_tab, "kept tab preserved after dead terminal reap");
  }

  // 3. Held terminal (--holders) persists dead_terminals across side2d restart
  //    and reaps + unlinks holder socket cleanly.
  {
    Fixture f(daemon_exe, true, false,
              {"--dead-orphan-ttl", "3600", "--dead-kept-ttl", "3600"});
    SessionId held_sid;
    std::string holder_sock;
    {
      Client c(f.socket);
      held_sid =
          c.call<TerminalCreated>(
               TerminalCreate{80, 24, "/tmp", {"/bin/sh", "-c", "true"}})
              .session_id;
      wait_exited(c, held_sid);
      holder_sock = f.root + "/state/holders/term-" +
                    std::to_string(held_sid.value) + ".sock";
      check(fs::exists(holder_sock), "holder socket exists before reap");
      check(fs::exists(f.root + "/state/dead_terminals"),
            "dead_terminals persisted on exit");
    }
    // Wait briefly so persisted timestamp ages past 1s, then restart with 1s TTL.
    std::this_thread::sleep_for(1100ms);
    f.stop();
    f.extra_args = {"--dead-orphan-ttl", "1", "--dead-kept-ttl", "3600"};
    f.start();
    {
      Client c(f.socket);
      wait_reaped(c, held_sid);
      check(!fs::exists(holder_sock), "holder socket unlinked on reap");
      check(!fs::exists(f.root + "/state/dead_terminals"),
            "dead_terminals cleaned when empty");
    }
  }

  // 4. --auto-close-exited=clean: exit 0 & SIGHUP auto-close after grace (even
  //    keep.enabled panes), compacting split trees and closing single-leaf tabs;
  //    non-zero crash (exit 1) stays open for inspection.
  {
    Fixture f(daemon_exe, false, false,
              {"--auto-close-exited=clean", "--auto-close-grace-s=1",
               "--dead-orphan-ttl=3600", "--dead-kept-ttl=3600"});
    Client c(f.socket);
    auto sp = c.call<SpaceState>(SpaceCreate{"CleanSpace", "/tmp", {}, ""});

    // 4a. Single-pane kept tab exiting cleanly (exit 0) -> tab closes after grace
    auto sid_ok = c.call<TerminalCreated>(
                       TerminalCreate{80, 24, "/tmp", {"/bin/sh", "-c", "true"}})
                      .session_id;
    SplitNode ok_leaf;
    ok_leaf.kind = PaneKind::Terminal;
    ok_leaf.session_id = sid_ok;
    ok_leaf.keep.enabled = true;
    ok_leaf.keep.harness = "agy";
    ok_leaf.keep.external_session_id = "ext-clean-exit";
    auto tab_ok = c.call<TabState>(
        TabCreate{sp.space_id, "CleanExitTab", false, {ok_leaf}, {}, ""});

    // 4b. Single-pane tab exiting via SIGHUP (129) -> tab closes after grace
    auto sid_hup = c.call<TerminalCreated>(
                        TerminalCreate{80, 24, "/tmp", {"/bin/cat"}})
                       .session_id;
    SplitNode hup_leaf;
    hup_leaf.kind = PaneKind::Terminal;
    hup_leaf.session_id = sid_hup;
    auto tab_hup = c.call<TabState>(
        TabCreate{sp.space_id, "SighupTab", false, {hup_leaf}, {}, ""});
    c.call<Ack>(TerminalClose{sid_hup, SIGHUP});

    // 4c. Single-pane tab crashing with exit 1 -> stays open for inspection
    auto sid_crash =
        c.call<TerminalCreated>(
             TerminalCreate{80, 24, "/tmp", {"/bin/sh", "-c", "exit 1"}})
            .session_id;
    SplitNode crash_leaf;
    crash_leaf.kind = PaneKind::Terminal;
    crash_leaf.session_id = sid_crash;
    auto tab_crash = c.call<TabState>(
        TabCreate{sp.space_id, "CrashTab", false, {crash_leaf}, {}, ""});

    // 4d. 3-shell tab (submitted via legacy 5-node split tree, auto-flattened to [A, B, C]
    //     with active_leaf remapped from 4 -> 2 = C).
    //     When B exits cleanly, flat shell reap erases B leaving [A, C] and focus stays on C!
    auto sid_a = c.call<TerminalCreated>(
                      TerminalCreate{80, 24, "/tmp", {"/bin/cat"}})
                     .session_id;
    auto sid_b = c.call<TerminalCreated>(
                      TerminalCreate{80, 24, "/tmp", {"/bin/sh", "-c", "true"}})
                     .session_id;
    auto sid_c = c.call<TerminalCreated>(
                      TerminalCreate{80, 24, "/tmp", {"/bin/cat"}})
                     .session_id;
    SplitNode sp_root;
    sp_root.is_split = true;
    sp_root.vertical = true;
    sp_root.ratio_milli = 500;
    sp_root.first = 1;
    sp_root.second = 2;
    SplitNode leaf_a;
    leaf_a.kind = PaneKind::Terminal;
    leaf_a.session_id = sid_a;
    SplitNode sp_right;
    sp_right.is_split = true;
    sp_right.vertical = false;
    sp_right.ratio_milli = 500;
    sp_right.first = 3;
    sp_right.second = 4;
    SplitNode leaf_b;
    leaf_b.kind = PaneKind::Terminal;
    leaf_b.session_id = sid_b;
    SplitNode leaf_c;
    leaf_c.kind = PaneKind::Terminal;
    leaf_c.session_id = sid_c;
    std::vector<SplitNode> legacy_tree{sp_root, leaf_a, sp_right, leaf_b, leaf_c};
    auto tab_split = c.call<TabState>(TabCreate{
        sp.space_id,
        "SplitTab",
        false,
        legacy_tree,
        {},
        ""});
    check(tab_split.nodes.size() == 3 && !tab_split.nodes[0].is_split &&
              !tab_split.nodes[1].is_split && !tab_split.nodes[2].is_split,
          "legacy split tree flattened on TabCreate");
    tab_split = c.call<TabState>(
        TabUpdate{tab_split.tab_id, tab_split.title, false, 4, legacy_tree,
                  tab_split.labels, tab_split.meta_json});
    check(tab_split.nodes.size() == 3 && tab_split.active_leaf == 2 &&
              tab_split.nodes[2].session_id == sid_c,
          "legacy split tree TabUpdate remapped active_leaf 4 -> 2");

    wait_exited(c, sid_ok);
    wait_exited(c, sid_hup);
    wait_exited(c, sid_crash);
    wait_exited(c, sid_b);

    wait_reaped(c, sid_ok);
    wait_reaped(c, sid_hup);
    wait_reaped(c, sid_b);

    auto ws = c.call<WorkspaceState>(WorkspaceGet{});
    auto find_tab = [&](TabId tid) -> const TabState * {
      for (const auto &t : ws.tabs)
        if (t.tab_id == tid)
          return &t;
      return nullptr;
    };
    check(!find_tab(tab_ok.tab_id),
          "clean exit 0 single-leaf tab should auto-close");
    check(!find_tab(tab_hup.tab_id),
          "SIGHUP single-leaf tab should auto-close");
    check(find_tab(tab_crash.tab_id) != nullptr,
          "non-zero exit 1 tab should remain open under clean mode");
    auto crash_sum = find_term(c, sid_crash);
    check(crash_sum && !crash_sum->alive && crash_sum->exit_status == 1,
          "non-zero exit 1 terminal should remain inspectable under clean mode");

    const TabState *st = find_tab(tab_split.tab_id);
    check(st != nullptr && st->nodes.size() == 2 && !st->nodes[0].is_split &&
              !st->nodes[1].is_split,
          "3-shell tab should reap dead shell cleanly to 2 flat shells");
    check(st->active_leaf == 1 && st->nodes[st->active_leaf].session_id == sid_c,
          "active_leaf focus should stay on surviving shell C after flat reap");
  }

  // 5. --auto-close-exited=all closes non-zero crashes after grace too, and
  //    closing the last tab in a space clears active_tab_id cleanly.
  {
    Fixture f(daemon_exe, false, false,
              {"--auto-close-exited=all", "--auto-close-grace-s=1",
               "--dead-orphan-ttl=3600", "--dead-kept-ttl=3600"});
    Client c(f.socket);
    auto sp = c.call<SpaceState>(SpaceCreate{"AllSpace", "/tmp", {}, ""});
    auto sid_err =
        c.call<TerminalCreated>(
             TerminalCreate{80, 24, "/tmp", {"/bin/sh", "-c", "exit 2"}})
            .session_id;
    SplitNode leaf;
    leaf.kind = PaneKind::Terminal;
    leaf.session_id = sid_err;
    auto tab = c.call<TabState>(
        TabCreate{sp.space_id, "ErrTab", false, {leaf}, {}, ""});
    wait_exited(c, sid_err);
    wait_reaped(c, sid_err);
    auto ws = c.call<WorkspaceState>(WorkspaceGet{});
    check(ws.tabs.empty(), "all mode should auto-close non-zero crash tab");
    check(ws.spaces.size() == 1 && ws.spaces[0].tab_order.empty() &&
              !ws.spaces[0].active_tab_id.value,
          "closing last tab leaves space intact with empty tab_order & active_tab_id");
  }

  // 6. keep.enabled reboot/crash recovery is preserved under default clean mode
  //    (interrupted sessions have no dead terminal in daemon after restart).
  {
    Fixture f(daemon_exe, false, false,
              {"--auto-close-exited=clean", "--auto-close-grace-s=1"});
    TabId keep_tab_id;
    {
      Client c(f.socket);
      auto sp = c.call<SpaceState>(SpaceCreate{"RebootSpace", "/tmp", {}, ""});
      auto sid_live = c.call<TerminalCreated>(
                           TerminalCreate{80, 24, "/tmp", {"/bin/cat"}})
                          .session_id;
      SplitNode leaf;
      leaf.kind = PaneKind::Terminal;
      leaf.session_id = sid_live;
      leaf.keep.enabled = true;
      leaf.keep.harness = "codex";
      leaf.keep.external_session_id = "sess-reboot-preserve";
      leaf.keep.cwd = "/tmp";
      keep_tab_id =
          c.call<TabState>(
               TabCreate{sp.space_id, "RebootTab", false, {leaf}, {}, ""})
              .tab_id;
    }
    f.stop(SIGKILL);
    f.start();
    std::this_thread::sleep_for(1300ms);
    {
      Client c(f.socket);
      auto ws = c.call<WorkspaceState>(WorkspaceGet{});
      bool found = false;
      for (const auto &t : ws.tabs) {
        if (t.tab_id == keep_tab_id) {
          found = true;
          check(t.nodes.size() == 1 && t.nodes[0].keep.enabled &&
                    t.nodes[0].keep.external_session_id ==
                        "sess-reboot-preserve",
                "keep spec survived crash/reboot under clean auto-close mode");
        }
      }
      check(found, "keep tab preserved after reboot/SIGKILL under clean mode");
    }
  }
}

void log_structured_tests(const std::string &daemon_exe) {
  // 1. Secret redaction (Bearer, token=, phone_token, secret).
  check(side2::log::redact("Authorization: Bearer eyJabc.def.ghi") ==
            "Authorization: Bearer [REDACTED]",
        "redact bearer header");
  check(side2::log::redact("ws://host:8080/ws?token=supersecret123&role=ro") ==
            "ws://host:8080/ws?token=[REDACTED]&role=ro",
        "redact query token param");
  check(side2::log::redact(R"({"phone_token": "pt-999", "ok": true})") ==
            R"({"phone_token": "[REDACTED]", "ok": true})",
        "redact json phone_token");
  check(side2::log::redact("phone_token=abc123 secret=xyz789 keep=ok") ==
            "phone_token=[REDACTED] secret=[REDACTED] keep=ok",
        "redact kv phone_token and secret");
  check(side2::log::redact(R"({"secret":"s3cr3t\"esc"})") ==
            R"({"secret":"[REDACTED]"})",
        "redact json escaped secret");
  check(side2::log::redact("side2d: recovered workspace (2 spaces)") ==
            "side2d: recovered workspace (2 spaces)",
        "preserve non-secret message");

  // 2. JSON & text formatting + debug-level redaction.
  auto json_line = side2::log::format_line(
      side2::log::Level::Debug, "ws",
      "connect Bearer tok123\n\"quoted\" \\slash", side2::log::Format::Json,
      1700000000123ULL);
  check(json_line.find("\"ts_ms\":1700000000123") != std::string::npos,
        "json ts_ms");
  check(json_line.find("\"level\":\"debug\"") != std::string::npos,
        "json level");
  check(json_line.find("\"component\":\"ws\"") != std::string::npos,
        "json component");
  check(json_line.find("tok123") == std::string::npos,
        "json debug redacts secret");
  check(json_line.find("Bearer [REDACTED]\\n\\\"quoted\\\" \\\\slash") !=
            std::string::npos,
        "json escapes msg");
  check(json_line.back() == '\n' &&
            json_line.find('\n') == json_line.size() - 1,
        "json single line");

  auto text_line = side2::log::format_line(
      side2::log::Level::Warn, "server", "phone_token=abc\nline2",
      side2::log::Format::Text, 1700000000000ULL);
  check(text_line.find("[warn] [server] phone_token=[REDACTED]\\nline2\n") !=
            std::string::npos,
        "text format single line + redacted");

  // 3. Level / format parsing and configure().
  check(side2::log::parse_level("DEBUG") == side2::log::Level::Debug,
        "parse debug");
  check(side2::log::parse_level("warn") == side2::log::Level::Warn,
        "parse warn");
  check(side2::log::parse_format("JSON") == side2::log::Format::Json,
        "parse json");
  auto saved_level = side2::log::current_level();
  auto saved_fmt = side2::log::current_format();
  side2::log::configure(side2::log::Level::Warn, side2::log::Format::Json);
  check(!side2::log::enabled(side2::log::Level::Info), "info filtered");
  check(side2::log::enabled(side2::log::Level::Warn), "warn enabled");
  check(side2::log::enabled(side2::log::Level::Error), "error enabled");
  side2::log::configure(saved_level, saved_fmt);

  // 4. Live daemon startup logs structured JSON info on stderr.
  std::string tmp = fs::absolute(".side2-logtest-XXXXXX");
  check(mkdtemp(tmp.data()), "mkdtemp logtest");
  struct Cleanup {
    std::string dir;
    ~Cleanup() { fs::remove_all(dir); }
  } cleanup{tmp};
  std::string sock = tmp + "/run/side2.sock";
  std::string state = tmp + "/state";
  std::string stderr_file = tmp + "/stderr.log";
  pid_t child = fork();
  check(child >= 0, "fork logtest daemon");
  if (child == 0) {
    int errfd = open(stderr_file.c_str(), O_WRONLY | O_CREAT | O_TRUNC, 0600);
    if (errfd >= 0) {
      dup2(errfd, STDERR_FILENO);
      close(errfd);
    }
    std::vector<const char *> argv{daemon_exe.c_str(),
                                   "--socket",
                                   sock.c_str(),
                                   "--state-dir",
                                   state.c_str(),
                                   "--no-holders",
                                   "--log-format=json",
                                   "--log-level=info",
                                   nullptr};
    execv(daemon_exe.c_str(), const_cast<char *const *>(argv.data()));
    _exit(127);
  }
  // Wait for socket to come up, then stop cleanly.
  bool up = false;
  for (int i = 0; i < 200; ++i) {
    if (fs::exists(sock)) {
      up = true;
      break;
    }
    std::this_thread::sleep_for(20ms);
  }
  kill(child, SIGTERM);
  int st = 0;
  waitpid(child, &st, 0);
  check(up, "logtest daemon started");
  std::ifstream err_in(stderr_file);
  std::string log_out((std::istreambuf_iterator<char>(err_in)), {});
  check(log_out.find("\"level\":\"info\"") != std::string::npos,
        "daemon json info log emitted");
  check(log_out.find("\"component\":\"server\"") != std::string::npos,
        "daemon json server component");
  check(log_out.find("side2d starting") != std::string::npos,
        "daemon startup info logged");
}

} // namespace
int main(int argc, char **argv) {
  try {
    if (argc == 3 && std::string_view(argv[1]) == "--pty-fixture")
      return pty_fixture(argv[2]);
    check(
        argc == 3 ||
            (argc == 5 && std::string_view(argv[1]) == "client_hydration"),
        "usage: side2_daemon_tests suite daemon-path [desktop-path ui-script]");
    std::string suite = argv[1];
    std::string daemon_exe = fs::absolute(argv[2]);
    std::string exe_dir;
    if (suite == "holder_self_rebuild") {
      // Run a private copy so the test can replace it in place.
      std::string tmp = fs::absolute(".side2-exe-XXXXXX");
      check(mkdtemp(tmp.data()), "mkdtemp exe dir");
      exe_dir = tmp;
      fs::copy_file(daemon_exe, exe_dir + "/side2d");
      daemon_exe = exe_dir + "/side2d";
    }
    struct ExeDirCleanup {
      std::string dir;
      ~ExeDirCleanup() {
        if (!dir.empty())
          fs::remove_all(dir);
      }
    } exe_cleanup{exe_dir};
    Fixture f(daemon_exe,
              suite == "holder_survives_restart" ||
                  suite == "holder_self_rebuild" ||
                  suite == "holder_auto_reconnect" ||
                  suite == "holder_recovery_nondestructive" ||
                  suite == "holder_write_no_replay",
              suite == "config_sync" || suite == "codec" ||
                  suite == "indicators_and_resume" || suite == "wire_v5",
              suite == "holder_auto_reconnect"
                  ? std::vector<std::string>{"--allow-mcp-terminal-read"}
                  : std::vector<std::string>{});
    if (suite == "lsp")
      lsp(f);
    else if (suite == "proposals_and_disk")
      proposals_and_disk(f);
    else if (suite == "search")
      search(f);
    else if (suite == "codec") {
      codec(f);
      config_sync(f);
      log_structured_tests(daemon_exe);
    } else if (suite == "wire_v5")
      wire_v5(f, daemon_exe);
    else if (suite == "config_sync")
      config_sync(f);
    else if (suite == "terminal")
      terminal(f, fs::canonical("/proc/self/exe"));
    else if (suite == "syntax")
      syntax(f);
    else if (suite == "undo_redo")
      undo_redo(f);
    else if (suite == "buffers")
      buffers(f);
    else if (suite == "reconnect")
      reconnect(f);
    else if (suite == "client_hydration")
      reconnect(f, argv[3], argv[4]);
#ifdef SIDE2_TEST_DESKTOP
    else if (suite == "client_input") {
      rapid_editor_input(f);
      terminal_kill(f);
      terminal_scroll_cache(f);
      terminal_selection_grid();
      multi_client_resize_no_pingpong(f);
    }
#endif
    else if (suite == "lag")
      lag(f);
    else if (suite == "spaces")
      spaces(f);
    else if (suite == "pass_a")
      pass_a(f);
    else if (suite == "indicators_and_resume")
      indicators_and_resume(f);
    else if (suite == "agent_status") {
      agent_status(f);
      Fixture tf(argv[2], false, true);
      transcripts(tf);
    }
    else if (suite == "holder_survives_restart")
      holder_survives_restart(f);
    else if (suite == "holder_self_rebuild")
      holder_self_rebuild(f, exe_dir);
    else if (suite == "holder_auto_reconnect")
      holder_auto_reconnect(f);
    else if (suite == "holder_recovery_nondestructive")
      holder_recovery_nondestructive(f);
    else if (suite == "holder_write_no_replay")
      holder_write_no_replay(f);
    else if (suite == "dead_terminal_reap")
      dead_terminal_reap(daemon_exe);
    else
      throw std::runtime_error("unknown suite");
    auto pid = std::to_string(f.pid);
    std::ifstream children("/proc/" + pid + "/task/" + pid + "/children");
    std::vector<pid_t> owned;
    for (pid_t child; children >> child;)
      owned.push_back(child);
    f.stop();
    for (auto child : owned)
      check(kill(child, 0) < 0 && errno == ESRCH,
            "PTY child survived daemon shutdown");
    check(!fs::exists(f.socket), "socket cleaned");
    std::cout << "PASS " << suite << "\n";
    return 0;
  } catch (const std::exception &e) {
    std::cerr << "FAIL: " << e.what() << '\n';
    return 1;
  }
}
