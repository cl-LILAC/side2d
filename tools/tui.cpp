#include "tools/tui.hpp"
#include "daemon/agent_status.hpp"
#include "shared/io.hpp"
#include "shared/workspace_util.hpp"
#include <algorithm>
#include <array>
#include <cerrno>
#include <chrono>
#include <cmath>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <fcntl.h>
#include <iostream>
#include <map>
#include <optional>
#include <poll.h>
#include <set>
#include <sstream>
#include <stdexcept>
#include <string>
#include <string_view>
#include <sys/ioctl.h>
#include <sys/signalfd.h>
#include <sys/socket.h>
#include <termios.h>
#include <unistd.h>
#include <vector>

namespace side2 {
namespace {

enum class ColorMode { Ansi16, Color256, TrueColor };

struct TuiOptions {
  std::string socket_path;
  std::string host;
  uint64_t initial_session{};
  bool no_resize{};
  bool readonly{};
  bool no_sidebar{};
  bool force_ascii{};
};

void print_tui_help() {
  std::cout
      << "SIDE2 Console TUI — attach to SIDE2 spaces, tabs, and PTYs from any TTY\n\n"
      << "Usage:\n"
      << "  side2d tui [options] [session_id]\n"
      << "  side2d ui --tui [options] [session_id]\n\n"
      << "Options:\n"
      << "  --socket PATH       Connect to a specific side2d socket\n"
      << "  --host NAME         Attach to a connected Fleet peer host\n"
      << "  --session ID        Attach full-screen directly to terminal session ID\n"
      << "  --no-resize         Do not resize remote PTYs to match this TTY\n"
      << "  --readonly          Read-only observer mode (do not forward input)\n"
      << "  --no-sidebar        Start with the Spaces/Tabs sidebar hidden\n"
      << "  --ascii             Force ASCII borders/icons (auto on TERM=linux)\n"
      << "  -h, --help          Show this help\n\n"
      << "Keys (prefix Ctrl+] / 0x1d):\n"
      << "  Ctrl+] b            Toggle & focus Spaces/Tabs sidebar\n"
      << "  Ctrl+] s            Focus sidebar (j/k move, Enter attach, Space fold, n new, x close)\n"
      << "  Ctrl+] n / p        Next / previous terminal tab\n"
      << "  Ctrl+] o            Cycle split panes in active tab\n"
      << "  Ctrl+] [            Scrollback viewer (j/k, PgUp/PgDn, g/G, q/Esc live)\n"
      << "  Ctrl+] c            New shell tab in current space\n"
      << "  Ctrl+] h            Switch Fleet host (local / connected peers)\n"
      << "  Ctrl+] R            Toggle PTY resize (no-resize mode)\n"
      << "  Ctrl+] l            Force full screen redraw\n"
      << "  Ctrl+] ?            Toggle keybind help overlay\n"
      << "  Ctrl+] Ctrl+]       Send literal Ctrl+] to PTY\n"
      << "  Ctrl+] d / q        Detach cleanly (leaves daemon and PTYs running)\n";
}

ColorMode detect_color_mode() {
  const char *ct = std::getenv("COLORTERM");
  if (ct && (std::string_view(ct).find("truecolor") != std::string_view::npos ||
             std::string_view(ct).find("24bit") != std::string_view::npos))
    return ColorMode::TrueColor;
  const char *term = std::getenv("TERM");
  std::string_view tv = term ? term : "";
  if (tv == "linux" || tv == "vt100" || tv == "vt220" || tv == "dumb")
    return ColorMode::Ansi16;
  if (tv.find("256color") != std::string_view::npos ||
      tv.find("direct") != std::string_view::npos ||
      tv.find("ghostty") != std::string_view::npos ||
      tv.find("kitty") != std::string_view::npos ||
      tv.find("wezterm") != std::string_view::npos ||
      tv.find("foot") != std::string_view::npos ||
      tv.find("alacritty") != std::string_view::npos)
    return ColorMode::Color256;
  return ColorMode::Ansi16;
}

bool detect_ascii(bool forced) {
  if (forced)
    return true;
  const char *term = std::getenv("TERM");
  if (term && (std::string_view(term) == "linux" ||
               std::string_view(term) == "vt100" ||
               std::string_view(term) == "dumb"))
    return true;
  const char *lc = std::getenv("LC_ALL");
  if (!lc || !*lc)
    lc = std::getenv("LC_CTYPE");
  if (!lc || !*lc)
    lc = std::getenv("LANG");
  if (lc && *lc) {
    std::string s(lc);
    for (char &c : s)
      c = char(std::tolower(static_cast<unsigned char>(c)));
    if (s.find("utf-8") == std::string::npos &&
        s.find("utf8") == std::string::npos)
      return true;
  }
  return false;
}

uint8_t rgb_to_256(uint8_t r, uint8_t g, uint8_t b) {
  if (r == g && g == b) {
    if (r < 8)
      return 16;
    if (r > 248)
      return 231;
    return uint8_t(232 + ((int(r) - 8) * 24) / 247);
  }
  auto cube = [](uint8_t v) -> int {
    return v < 48 ? 0 : (v < 115 ? 1 : (v - 35) / 40);
  };
  return uint8_t(16 + 36 * cube(r) + 6 * cube(g) + cube(b));
}

uint8_t rgb_to_ansi16(uint8_t r, uint8_t g, uint8_t b) {
  int maxv = std::max({int(r), int(g), int(b)});
  int minv = std::min({int(r), int(g), int(b)});
  if (maxv < 45)
    return 0;
  if (maxv - minv < 28) {
    if (maxv < 110)
      return 8;
    if (maxv < 200)
      return 7;
    return 15;
  }
  uint8_t idx = (r >= 120 ? 1 : 0) | (g >= 120 ? 2 : 0) | (b >= 120 ? 4 : 0);
  if (maxv >= 190)
    idx |= 8;
  return idx;
}

uint8_t pal256_to_ansi16(uint8_t idx) {
  if (idx < 16)
    return idx;
  if (idx >= 232) {
    int gray = 8 + (idx - 232) * 10;
    return gray < 50 ? 0 : (gray < 120 ? 8 : (gray < 200 ? 7 : 15));
  }
  int c = idx - 16;
  static constexpr uint8_t kLevels[6] = {0, 95, 135, 175, 215, 255};
  return rgb_to_ansi16(kLevels[c / 36], kLevels[(c / 6) % 6], kLevels[c % 6]);
}

void append_sgr_color(std::string &out, const Color &c, bool is_bg,
                      ColorMode mode) {
  if (c.tag == ColorTag::Default) {
    out += is_bg ? ";49" : ";39";
    return;
  }
  if (mode == ColorMode::TrueColor) {
    if (c.tag == ColorTag::RGB) {
      out += is_bg ? ";48;2;" : ";38;2;";
      out += std::to_string(c.r) + ";" + std::to_string(c.g) + ";" +
             std::to_string(c.b);
      return;
    }
    out += is_bg ? ";48;5;" : ";38;5;";
    out += std::to_string(c.index);
    return;
  }
  if (mode == ColorMode::Color256) {
    uint8_t idx =
        c.tag == ColorTag::RGB ? rgb_to_256(c.r, c.g, c.b) : c.index;
    out += is_bg ? ";48;5;" : ";38;5;";
    out += std::to_string(idx);
    return;
  }
  uint8_t idx = c.tag == ColorTag::RGB ? rgb_to_ansi16(c.r, c.g, c.b)
                                       : pal256_to_ansi16(c.index);
  int base = is_bg ? (idx < 8 ? 40 : 100) : (idx < 8 ? 30 : 90);
  out += ";";
  out += std::to_string(base + (idx & 7));
}

void append_cp_utf8(std::string &out, uint32_t cp) {
  if (cp < 0x80) {
    out.push_back(char(cp));
  } else if (cp < 0x800) {
    out.push_back(char(0xC0 | (cp >> 6)));
    out.push_back(char(0x80 | (cp & 0x3F)));
  } else if (cp < 0x10000) {
    out.push_back(char(0xE0 | (cp >> 12)));
    out.push_back(char(0x80 | ((cp >> 6) & 0x3F)));
    out.push_back(char(0x80 | (cp & 0x3F)));
  } else if (cp <= 0x10FFFF) {
    out.push_back(char(0xF0 | (cp >> 18)));
    out.push_back(char(0x80 | ((cp >> 12) & 0x3F)));
    out.push_back(char(0x80 | ((cp >> 6) & 0x3F)));
    out.push_back(char(0x80 | (cp & 0x3F)));
  }
}

std::string cell_text(const Cell &c) {
  if (c.grapheme.empty())
    return " ";
  std::string out;
  for (uint32_t cp : c.grapheme) {
    if (cp < 0x20 || cp == 0x7f)
      continue;
    append_cp_utf8(out, cp);
  }
  return out.empty() ? " " : out;
}

std::string trunc_cols(std::string_view s, int max_cols) {
  if (max_cols <= 0)
    return {};
  std::string out;
  int cols = 0;
  size_t i = 0;
  while (i < s.size() && cols < max_cols) {
    unsigned char ch = static_cast<unsigned char>(s[i]);
    size_t len = 1;
    if ((ch & 0x80) == 0)
      len = 1;
    else if ((ch & 0xE0) == 0xC0)
      len = 2;
    else if ((ch & 0xF0) == 0xE0)
      len = 3;
    else if ((ch & 0xF8) == 0xF0)
      len = 4;
    if (i + len > s.size())
      break;
    out.append(s.substr(i, len));
    i += len;
    ++cols;
  }
  return out;
}

std::string pad_cols(std::string_view s, int width) {
  if (width <= 0)
    return {};
  std::string t = trunc_cols(s, width);
  int used = 0;
  for (size_t i = 0; i < t.size();) {
    unsigned char ch = static_cast<unsigned char>(t[i]);
    size_t len = (ch & 0x80) == 0   ? 1
                 : (ch & 0xE0) == 0xC0 ? 2
                 : (ch & 0xF0) == 0xE0 ? 3
                                       : 4;
    i += std::min(len, t.size() - i);
    ++used;
  }
  if (used < width)
    t.append(size_t(width - used), ' ');
  return t;
}

void write_all_fd(int fd, std::string_view data) {
  while (!data.empty()) {
    ssize_t n = ::write(fd, data.data(), data.size());
    if (n < 0 && errno == EINTR)
      continue;
    if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
      pollfd p{fd, POLLOUT, 0};
      ::poll(&p, 1, 50);
      continue;
    }
    if (n <= 0)
      return;
    data.remove_prefix(size_t(n));
  }
}

void set_nonblock(int fd) {
  int flags = fcntl(fd, F_GETFL, 0);
  if (flags >= 0)
    fcntl(fd, F_SETFL, flags | O_NONBLOCK);
}

struct RawTtyGuard {
  int in_fd{STDIN_FILENO};
  int out_fd{STDOUT_FILENO};
  termios orig{};
  int orig_in_flags{-1};
  bool raw_active{};
  bool alt_active{};

  RawTtyGuard() {
    if (isatty(in_fd) && tcgetattr(in_fd, &orig) == 0) {
      termios raw = orig;
      cfmakeraw(&raw);
      raw.c_cc[VMIN] = 0;
      raw.c_cc[VTIME] = 0;
      if (tcsetattr(in_fd, TCSANOW, &raw) == 0)
        raw_active = true;
    }
    orig_in_flags = fcntl(in_fd, F_GETFL, 0);
    if (orig_in_flags >= 0)
      fcntl(in_fd, F_SETFL, orig_in_flags | O_NONBLOCK);
    // Enter alt screen, enable bracketed paste, clear screen
    write_all_fd(out_fd, "\x1b[?1049h\x1b[?2004h\x1b[2J\x1b[H");
    alt_active = true;
  }

  ~RawTtyGuard() { restore(); }

  void restore() {
    if (alt_active) {
      const char *term = std::getenv("TERM");
      bool no_alt = term && std::string_view(term) == "linux";
      write_all_fd(out_fd, no_alt
                               ? "\x1b[0m\x1b[?25h\x1b[?2004l\x1b[?1049l\x1b[2J\x1b[H"
                               : "\x1b[0m\x1b[?25h\x1b[?2004l\x1b[?1049l");
      alt_active = false;
    }
    if (orig_in_flags >= 0) {
      fcntl(in_fd, F_SETFL, orig_in_flags);
      orig_in_flags = -1;
    }
    if (raw_active) {
      tcsetattr(in_fd, TCSANOW, &orig);
      raw_active = false;
    }
  }
};

struct CellStyle {
  Color fg{}, bg{};
  uint8_t attrs{}, underline{};
  bool operator==(const CellStyle &) const = default;
};

struct TuiClient {
  TuiOptions opts;
  ColorMode color_mode{ColorMode::Color256};
  bool ascii{};
  int tty_cols{80}, tty_rows{24};

  // Daemon connection
  Fd sock;
  Bytes rx_buf;
  std::deque<Bytes> tx_queue;
  size_t tx_offset{};
  uint64_t next_req{1};
  std::string active_host{"local"};
  uint64_t server_caps{};
  uint64_t confirm_close_rev{};
  std::vector<FleetPeerInfo> fleet_peers;

  // Workspace & terminal state
  WorkspaceState ws;
  std::map<SessionId, TerminalSummary> terms;
  std::map<SessionId, TerminalStatusUpdate> statuses;
  std::map<SessionId, AgentStatusUpdate> agents;

  SessionId attached_sid{};
  SpaceId current_space_id{};
  TabId current_tab_id{};
  uint16_t screen_cols{}, screen_rows{};
  std::vector<Row> screen_rows_buf;
  Cursor cursor{};
  bool has_screen{};
  Generation last_gen{};
  uint16_t last_sent_cols{}, last_sent_rows{};

  // Scrollback state
  bool scroll_mode{};
  uint32_t scroll_offset{};
  uint32_t scroll_total{};
  std::vector<Row> scroll_rows;

  // Sidebar & UI modes
  enum class Focus { Pty, Sidebar, HostPicker, Help, ConfirmClose };
  Focus focus{Focus::Pty};
  bool sidebar_open{true};
  bool prefix_armed{};
  std::map<SpaceId, bool> space_expanded;
  int sb_cursor{};
  int sb_scroll{};
  int host_cursor{};
  TabId confirm_close_tab{};
  std::string confirm_close_title;
  std::string notice;
  uint64_t notice_until_ms{};
  bool dirty_render{true};
  bool running{true};

  struct SidebarRow {
    enum class Kind { Space, Tab, Shell } kind{Kind::Space};
    SpaceId space_id;
    TabId tab_id;
    SessionId session_id;
    uint32_t shell_index{};
    std::string label;
    bool expanded{};
    bool active{};
    char status_ch{' '};
    int status_color{0}; // 0=dim, 1=green(work), 2=yellow(blocked), 3=cyan(unread), 4=red(exited)
  };
  std::vector<SidebarRow> sb_rows;

  static uint64_t now_ms() {
    using namespace std::chrono;
    return uint64_t(
        duration_cast<milliseconds>(steady_clock::now().time_since_epoch())
            .count());
  }

  void set_notice(std::string msg, uint64_t ttl_ms = 2500) {
    notice = std::move(msg);
    notice_until_ms = now_ms() + ttl_ms;
    dirty_render = true;
  }

  void query_tty_size() {
    winsize w{};
    if (ioctl(STDOUT_FILENO, TIOCGWINSZ, &w) == 0 && w.ws_col > 0 &&
        w.ws_row > 0) {
      tty_cols = w.ws_col;
      tty_rows = w.ws_row;
    }
  }

  int sidebar_width() const {
    if (!sidebar_open || tty_cols < 56)
      return 0;
    return std::clamp(tty_cols / 4, 22, 30);
  }

  int view_x() const {
    int sw = sidebar_width();
    return sw > 0 ? sw + 1 : 0;
  }

  int view_cols() const { return std::max(1, tty_cols - view_x()); }
  int view_rows() const { return std::max(1, tty_rows - 1); }

  void send_async(Message m) {
    RequestId rid{++next_req};
    auto bytes = encode(Packet{rid, std::move(m)});
    tx_queue.push_back(std::move(bytes));
    flush_tx();
  }

  void flush_tx() {
    while (!tx_queue.empty() && sock.fd >= 0) {
      const auto &b = tx_queue.front();
      ssize_t n = send(sock.fd, b.data() + tx_offset, b.size() - tx_offset,
                       MSG_NOSIGNAL);
      if (n < 0 && errno == EINTR)
        continue;
      if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK))
        break;
      if (n <= 0) {
        sock = Fd{};
        return;
      }
      tx_offset += size_t(n);
      if (tx_offset == b.size()) {
        tx_offset = 0;
        tx_queue.pop_front();
      }
    }
  }

  // Send a request and wait for its reply while buffering/applying any pushes.
  std::optional<Message> sync_call(Message m, int timeout_ms = 4000) {
    if (sock.fd < 0)
      return std::nullopt;
    RequestId rid{++next_req};
    tx_queue.push_back(encode(Packet{rid, std::move(m)}));
    auto deadline = now_ms() + uint64_t(timeout_ms);
    for (;;) {
      flush_tx();
      if (sock.fd < 0)
        return std::nullopt;
      // Check if response already in rx_buf
      std::optional<Message> reply;
      if (drain_rx(&rid, &reply)) {
        if (reply)
          return reply;
      }
      uint64_t cur = now_ms();
      if (cur >= deadline)
        return std::nullopt;
      pollfd p{sock.fd, short(POLLIN | (!tx_queue.empty() ? POLLOUT : 0)), 0};
      int r = ::poll(&p, 1, int(std::min<uint64_t>(deadline - cur, 250)));
      if (r < 0 && errno == EINTR)
        continue;
      if (r <= 0)
        continue;
      if (p.revents & POLLOUT)
        flush_tx();
      if (p.revents & (POLLIN | POLLHUP | POLLERR)) {
        if (!read_sock())
          return std::nullopt;
      }
    }
  }

  bool read_sock() {
    if (sock.fd < 0)
      return false;
    uint8_t buf[65536];
    for (;;) {
      ssize_t n = recv(sock.fd, buf, sizeof buf, 0);
      if (n < 0 && errno == EINTR)
        continue;
      if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK))
        break;
      if (n <= 0) {
        sock = Fd{};
        return false;
      }
      rx_buf.insert(rx_buf.end(), buf, buf + n);
    }
    return true;
  }

  bool drain_rx(const RequestId *want_id = nullptr,
                std::optional<Message> *out_reply = nullptr) {
    size_t off = 0;
    bool got_any = false;
    while (rx_buf.size() - off >= 4) {
      uint32_t sz = payload_size({rx_buf.data() + off, 4});
      if (rx_buf.size() - off - 4 < sz)
        break;
      Packet pkt = decode({rx_buf.data() + off + 4, sz});
      off += 4 + sz;
      got_any = true;
      if (want_id && pkt.request_id == *want_id) {
        if (out_reply)
          *out_reply = std::move(pkt.message);
      } else if (pkt.request_id.value == 0) {
        handle_push(std::move(pkt.message));
      } else {
        if (auto *err = std::get_if<ErrorResponse>(&pkt.message);
            err && err->code == ErrorCode::RevisionConflict)
          set_notice("workspace changed elsewhere, selection not saved");
        // Unawaited async reply: still absorb useful state if any
        if (std::holds_alternative<TerminalFrame>(pkt.message) ||
            std::holds_alternative<CompactTerminalFrame>(pkt.message))
          handle_push(std::move(pkt.message));
      }
    }
    if (off > 0)
      rx_buf.erase(rx_buf.begin(), rx_buf.begin() + ptrdiff_t(off));
    return got_any;
  }

  void apply_frame(const TerminalFrame &f) {
    if (f.session_id != attached_sid)
      return;
    if (f.is_full_snapshot || f.cols != screen_cols || f.rows != screen_rows ||
        screen_rows_buf.size() != f.rows) {
      screen_cols = f.cols;
      screen_rows = f.rows;
      screen_rows_buf.assign(f.rows, Row{});
      for (uint32_t y = 0; y < f.rows; ++y)
        screen_rows_buf[y].y = y;
    }
    for (const auto &row : f.changed) {
      if (row.y < screen_rows_buf.size())
        screen_rows_buf[row.y] = row;
    }
    cursor = f.cursor;
    last_gen = f.generation;
    has_screen = true;
    dirty_render = true;
  }

  void handle_push(Message m) {
    if (auto *cf = std::get_if<CompactTerminalFrame>(&m)) {
      apply_frame(unpack_frame(*cf));
    } else if (auto *tf = std::get_if<TerminalFrame>(&m)) {
      apply_frame(*tf);
    } else if (auto *wsu = std::get_if<WorkspaceStateUpdated>(&m)) {
      ws = std::move(wsu->state);
      rebuild_sidebar_rows();
      dirty_render = true;
    } else if (auto *st = std::get_if<TerminalStatusUpdate>(&m)) {
      statuses[st->session_id] = *st;
      if (auto it = terms.find(st->session_id); it != terms.end()) {
        it->second.alive = st->alive;
        it->second.exit_status = st->exit_status;
      }
      rebuild_sidebar_rows();
      dirty_render = true;
    } else if (auto *ag = std::get_if<AgentStatusUpdate>(&m)) {
      agents[ag->session_id] = *ag;
      rebuild_sidebar_rows();
      dirty_render = true;
    } else if (auto *ex = std::get_if<TerminalExited>(&m)) {
      int32_t code = ex->term_signal ? 128 + ex->term_signal : ex->exit_code;
      if (auto it = terms.find(ex->session_id); it != terms.end()) {
        it->second.alive = false;
        it->second.exit_status = code;
      }
      statuses[ex->session_id].alive = false;
      statuses[ex->session_id].exit_status = code;
      rebuild_sidebar_rows();
      dirty_render = true;
    } else if (auto *fu = std::get_if<FleetPeerUpdated>(&m)) {
      bool found = false;
      for (auto &cur : fleet_peers) {
        if (cur.id == fu->peer.id) {
          cur = fu->peer;
          found = true;
          break;
        }
      }
      if (!found)
        fleet_peers.push_back(fu->peer);
      dirty_render = true;
    }
  }

  void refresh_fleet_peers_local() {
    try {
      Fd lfd = connect_local(opts.socket_path);
      send_packet(lfd.fd, {{1}, Hello{protocol_version, "side2-tui-probe"}});
      (void)receive_packet(lfd.fd);
      send_packet(lfd.fd, {{2}, FleetPeersList{}});
      auto r = receive_packet(lfd.fd);
      if (auto *fl = std::get_if<FleetPeersListing>(&r.message))
        fleet_peers = std::move(fl->peers);
    } catch (const std::exception &) {
    }
  }

  bool connect_host(const std::string &target_host) {
    refresh_fleet_peers_local();
    std::string resolved = target_host.empty() ? "local" : target_host;
    if (resolved != "local") {
      std::string low = resolved;
      for (char &c : low)
        c = char(std::tolower(static_cast<unsigned char>(c)));
      for (const auto &p : fleet_peers) {
        std::string pid_l = p.id, lbl_l = p.label;
        for (char &c : pid_l)
          c = char(std::tolower(static_cast<unsigned char>(c)));
        for (char &c : lbl_l)
          c = char(std::tolower(static_cast<unsigned char>(c)));
        if (pid_l == low || lbl_l == low) {
          resolved = p.id;
          break;
        }
      }
    }

    Fd ns = connect_local(opts.socket_path);
    set_nonblock(ns.fd);
    sock = std::move(ns);
    rx_buf.clear();
    tx_queue.clear();
    tx_offset = 0;
    next_req = 1;
    attached_sid = {};
    has_screen = false;
    screen_rows_buf.clear();
    last_sent_cols = last_sent_rows = 0;
    scroll_mode = false;
    scroll_offset = 0;
    terms.clear();
    statuses.clear();
    agents.clear();
    ws = {};

    if (resolved != "local") {
      auto br = sync_call(FleetBind{resolved});
      if (!br || !std::holds_alternative<Ack>(*br)) {
        std::string msg = "failed to bind host " + resolved;
        if (br)
          if (auto *e = std::get_if<ErrorResponse>(&*br))
            msg = e->message;
        // Session IDs are host-local. Never retry the requested ID on this daemon.
        throw std::runtime_error(msg);
      }
    }

    auto wr = sync_call(Hello{wire_v5_server_revision, "side2-tui"});
    if (!wr || std::holds_alternative<ErrorResponse>(*wr)) {
      wr = sync_call(Hello{protocol_version, "side2-tui"});
      if (!wr || std::holds_alternative<ErrorResponse>(*wr))
        return false;
    }
    server_caps = 0;
    if (auto *w = std::get_if<Welcome>(&*wr)) {
      if (w->version >= wire_v5_server_revision) {
        auto reply = sync_call(ClientNegotiate{
            WireCapCompactFrames | WireCapFleetMesh | WireCapTabUpdateIfRevision |
                WireCapWorkspaceEdits, 16, 1024 * 1024, 0});
        if (reply && std::holds_alternative<ServerCapabilities>(*reply))
          server_caps = std::get<ServerCapabilities>(*reply).capabilities;
      }
    }
    active_host = resolved;

    if (auto r = sync_call(WorkspaceGet{}))
      if (auto *w = std::get_if<WorkspaceState>(&*r))
        ws = std::move(*w);
    if (auto r = sync_call(TerminalList{}))
      if (auto *tl = std::get_if<TerminalListing>(&*r))
        for (const auto &t : tl->terminals)
          terms[t.session_id] = t;
    if (auto r = sync_call(AgentStatusList{}))
      if (auto *al = std::get_if<AgentStatusListing>(&*r))
        for (const auto &a : al->items)
          agents[a.session_id] = a;
    if (resolved == "local") {
      if (auto r = sync_call(FleetPeersList{}))
        if (auto *fl = std::get_if<FleetPeersListing>(&*r))
          fleet_peers = std::move(fl->peers);
    }
    rebuild_sidebar_rows();
    return true;
  }

  std::pair<char, int> session_indicator(SessionId sid) const {
    auto it = terms.find(sid);
    if (it != terms.end() && !it->second.alive)
      return {'x', 4};
    if (auto sit = statuses.find(sid); sit != statuses.end() && !sit->second.alive)
      return {'x', 4};
    if (auto ait = agents.find(sid); ait != agents.end()) {
      switch (ait->second.state) {
      case AgentState::Blocked:
        return {'!', 2};
      case AgentState::Working:
        return {'*', 1};
      case AgentState::Exited:
        return {'x', 4};
      default:
        break;
      }
    }
    if (auto sit = statuses.find(sid); sit != statuses.end()) {
      if (sit->second.attention)
        return {'!', 2};
      if (sit->second.unread)
        return {'+', 3};
    }
    return {ascii ? '-' : '.', 0};
  }

  std::pair<char, int> tab_indicator(const TabState &t) const {
    int best_prio = -1;
    std::pair<char, int> best{' ', 0};
    auto prio = [](int col) {
      if (col == 2) return 4; // blocked/attention
      if (col == 1) return 3; // working
      if (col == 3) return 2; // unread
      if (col == 4) return 1; // exited
      return 0;
    };
    for (const auto &n : t.nodes) {
      if (!n.is_split && n.kind == PaneKind::Terminal && n.session_id.value) {
        auto ind = session_indicator(n.session_id);
        int p = prio(ind.second);
        if (p > best_prio) {
          best_prio = p;
          best = ind;
        }
      }
    }
    return best;
  }

  bool is_expanded(const SpaceState &sp) const {
    if (auto it = space_expanded.find(sp.space_id); it != space_expanded.end())
      return it->second;
    return sp.space_id == current_space_id || sp.space_id == ws.active_space_id;
  }

  void rebuild_sidebar_rows() {
    sb_rows.clear();
    std::map<TabId, const TabState *> tab_map;
    for (const auto &t : ws.tabs)
      tab_map[t.tab_id] = &t;

    for (const auto &sp : ws.spaces) {
      bool exp = is_expanded(sp);
      SidebarRow srow;
      srow.kind = SidebarRow::Kind::Space;
      srow.space_id = sp.space_id;
      srow.label = sp.name;
      srow.expanded = exp;
      srow.active = (sp.space_id == current_space_id);
      // Aggregate space indicator
      int best_p = -1;
      for (const auto &tid : sp.tab_order) {
        if (auto tit = tab_map.find(tid); tit != tab_map.end()) {
          auto ind = tab_indicator(*tit->second);
          int p = ind.second == 2 ? 4 : ind.second == 1 ? 3 : ind.second == 3 ? 2 : ind.second == 4 ? 1 : 0;
          if (p > best_p) {
            best_p = p;
            srow.status_ch = ind.first;
            srow.status_color = ind.second;
          }
        }
      }
      sb_rows.push_back(std::move(srow));

      if (!exp)
        continue;
      std::set<TabId> seen;
      auto push_tab = [&](const TabState &orig_t) {
        TabState t = orig_t;
        flatten_tab_nodes(t);
        std::vector<std::pair<uint32_t, SessionId>> term_shells;
        for (uint32_t i = 0; i < t.nodes.size(); ++i) {
          const auto &n = t.nodes[i];
          if (n.kind == PaneKind::Terminal && n.session_id.value)
            term_shells.emplace_back(i, n.session_id);
        }
        SessionId primary_sid{};
        if (t.active_leaf < t.nodes.size() &&
            t.nodes[t.active_leaf].kind == PaneKind::Terminal)
          primary_sid = t.nodes[t.active_leaf].session_id;
        else if (!term_shells.empty())
          primary_sid = term_shells.front().second;

        auto ind = tab_indicator(t);
        SidebarRow trow;
        trow.kind = SidebarRow::Kind::Tab;
        trow.space_id = sp.space_id;
        trow.tab_id = t.tab_id;
        trow.session_id = primary_sid;
        trow.label = t.title;
        trow.active = (t.tab_id == current_tab_id);
        trow.status_ch = ind.first;
        trow.status_color = ind.second;
        sb_rows.push_back(std::move(trow));

        if (term_shells.size() > 1) {
          for (size_t k = 0; k < term_shells.size(); ++k) {
            auto [si, lsid] = term_shells[k];
            auto lind = session_indicator(lsid);
            SidebarRow srow_item;
            srow_item.kind = SidebarRow::Kind::Shell;
            srow_item.space_id = sp.space_id;
            srow_item.tab_id = t.tab_id;
            srow_item.session_id = lsid;
            srow_item.shell_index = si;
            const auto &node = t.nodes[si];
            if (!node.pane_name.empty()) {
              srow_item.label = node.pane_name;
            } else {
              std::string h = node.keep.harness;
              srow_item.label = "shell " + std::to_string(k + 1) +
                                (h.empty() ? "" : (" (" + h + ")"));
            }
            srow_item.active = (lsid == attached_sid);
            srow_item.status_ch = lind.first;
            srow_item.status_color = lind.second;
            sb_rows.push_back(std::move(srow_item));
          }
        }
      };
      for (const auto &tid : sp.tab_order) {
        if (auto tit = tab_map.find(tid); tit != tab_map.end()) {
          seen.insert(tid);
          push_tab(*tit->second);
        }
      }
      for (const auto &t : ws.tabs) {
        if (t.space_id == sp.space_id && !seen.contains(t.tab_id))
          push_tab(t);
      }
    }

    // Add orphan live terminals not placed in any tab
    std::set<SessionId> in_tabs;
    for (const auto &t : ws.tabs)
      for (const auto &n : t.nodes)
        if (!n.is_split && n.kind == PaneKind::Terminal && n.session_id.value)
          in_tabs.insert(n.session_id);
    for (const auto &[sid, ts] : terms) {
      if (in_tabs.contains(sid))
        continue;
      auto ind = session_indicator(sid);
      SidebarRow r;
      r.kind = SidebarRow::Kind::Tab;
      r.session_id = sid;
      r.label = "pty #" + std::to_string(sid.value);
      r.active = (sid == attached_sid);
      r.status_ch = ind.first;
      r.status_color = ind.second;
      sb_rows.push_back(std::move(r));
    }

    if (sb_rows.empty())
      sb_cursor = 0;
    else
      sb_cursor = std::clamp(sb_cursor, 0, int(sb_rows.size()) - 1);
  }

  void sync_sidebar_cursor_to_active() {
    for (int i = 0; i < int(sb_rows.size()); ++i) {
      if (attached_sid.value && sb_rows[i].session_id == attached_sid &&
          sb_rows[i].kind != SidebarRow::Kind::Space) {
        sb_cursor = i;
        return;
      }
      if (current_tab_id.value && sb_rows[i].tab_id == current_tab_id &&
          sb_rows[i].kind == SidebarRow::Kind::Tab) {
        sb_cursor = i;
      }
    }
  }

  void maybe_resize_attached() {
    if (!attached_sid.value || opts.no_resize || opts.readonly)
      return;
    auto it = terms.find(attached_sid);
    if (it != terms.end() && !it->second.alive)
      return;
    uint16_t cols = uint16_t(std::clamp(view_cols(), 2, 512));
    uint16_t rows = uint16_t(std::clamp(view_rows(), 2, std::min(512, 32768 / int(cols))));
    if (cols == last_sent_cols && rows == last_sent_rows)
      return;
    if (has_screen && cols == screen_cols && rows == screen_rows) {
      last_sent_cols = cols;
      last_sent_rows = rows;
      return;
    }
    last_sent_cols = cols;
    last_sent_rows = rows;
    send_async(TerminalResize{attached_sid, cols, rows, 8, 16});
  }

  void attach_session(SessionId sid, SpaceId sp_id = {}, TabId tab_id = {}) {
    if (attached_sid.value && attached_sid != sid)
      send_async(TerminalDetach{attached_sid});
    scroll_mode = false;
    scroll_offset = 0;
    scroll_rows.clear();
    has_screen = false;
    screen_rows_buf.clear();
    last_sent_cols = last_sent_rows = 0;
    attached_sid = sid;
    if (sp_id.value)
      current_space_id = sp_id;
    if (tab_id.value)
      current_tab_id = tab_id;

    // Locate space/tab metadata if not explicitly passed
    if (sid.value && (!current_tab_id.value || !current_space_id.value)) {
      for (const auto &t : ws.tabs) {
        for (const auto &n : t.nodes) {
          if (!n.is_split && n.kind == PaneKind::Terminal && n.session_id == sid) {
            current_space_id = t.space_id;
            current_tab_id = t.tab_id;
            break;
          }
        }
      }
    }

    rebuild_sidebar_rows();
    sync_sidebar_cursor_to_active();

    if (!sid.value) {
      dirty_render = true;
      return;
    }

    auto rep = sync_call(TerminalAttach{sid, {}});
    if (rep) {
      if (auto *cf = std::get_if<CompactTerminalFrame>(&*rep))
        apply_frame(unpack_frame(*cf));
      else if (auto *tf = std::get_if<TerminalFrame>(&*rep))
        apply_frame(*tf);
      else if (auto *err = std::get_if<ErrorResponse>(&*rep)) {
        set_notice("attach #" + std::to_string(sid.value) + ": " + err->message);
        attached_sid = {};
        dirty_render = true;
        return;
      }
    }
    send_async(TerminalClearFlags{sid});
    maybe_resize_attached();
    dirty_render = true;
  }

  void select_initial_session() {
    const SpaceState *sp = nullptr;
    for (const auto &s : ws.spaces)
      if (s.space_id == ws.active_space_id) {
        sp = &s;
        break;
      }
    if (!sp && !ws.spaces.empty())
      sp = &ws.spaces.front();
    if (sp) {
      current_space_id = sp->space_id;
      const TabState *tab = nullptr;
      for (const auto &t : ws.tabs)
        if (t.tab_id == sp->active_tab_id) {
          tab = &t;
          break;
        }
      if (!tab && !sp->tab_order.empty()) {
        for (const auto &t : ws.tabs)
          if (t.tab_id == sp->tab_order.front()) {
            tab = &t;
            break;
          }
      }
      if (tab) {
        current_tab_id = tab->tab_id;
        SessionId sid{};
        if (tab->active_leaf < tab->nodes.size() &&
            !tab->nodes[tab->active_leaf].is_split &&
            tab->nodes[tab->active_leaf].kind == PaneKind::Terminal)
          sid = tab->nodes[tab->active_leaf].session_id;
        if (!sid.value) {
          for (const auto &n : tab->nodes)
            if (!n.is_split && n.kind == PaneKind::Terminal && n.session_id.value) {
              sid = n.session_id;
              break;
            }
        }
        if (sid.value) {
          attach_session(sid, sp->space_id, tab->tab_id);
          return;
        }
      }
    }
    if (!terms.empty()) {
      attach_session(terms.begin()->first);
      return;
    }
    rebuild_sidebar_rows();
    dirty_render = true;
  }

  void cycle_tab(int delta) {
    struct Target {
      SpaceId sp;
      TabId tab;
      SessionId sid;
    };
    std::vector<Target> targets;
    std::map<TabId, const TabState *> tab_map;
    for (const auto &t : ws.tabs)
      tab_map[t.tab_id] = &t;
    for (const auto &sp : ws.spaces) {
      for (const auto &tid : sp.tab_order) {
        auto it = tab_map.find(tid);
        if (it == tab_map.end())
          continue;
        const auto &t = *it->second;
        SessionId sid{};
        if (t.active_leaf < t.nodes.size() && !t.nodes[t.active_leaf].is_split &&
            t.nodes[t.active_leaf].kind == PaneKind::Terminal)
          sid = t.nodes[t.active_leaf].session_id;
        if (!sid.value) {
          for (const auto &n : t.nodes)
            if (!n.is_split && n.kind == PaneKind::Terminal && n.session_id.value) {
              sid = n.session_id;
              break;
            }
        }
        if (sid.value)
          targets.push_back({sp.space_id, t.tab_id, sid});
      }
    }
    if (targets.empty()) {
      for (const auto &[sid, _] : terms)
        targets.push_back({{}, {}, sid});
    }
    if (targets.empty())
      return;
    int cur = 0;
    for (int i = 0; i < int(targets.size()); ++i) {
      if (targets[i].tab == current_tab_id && current_tab_id.value) {
        cur = i;
        break;
      }
      if (targets[i].sid == attached_sid)
        cur = i;
    }
    int next = (cur + delta + int(targets.size())) % int(targets.size());
    attach_session(targets[next].sid, targets[next].sp, targets[next].tab);
  }

  void cycle_split_pane() {
    if (!current_tab_id.value)
      return;
    for (const auto &t : ws.tabs) {
      if (t.tab_id != current_tab_id)
        continue;
      std::vector<SessionId> sids;
      for (const auto &n : t.nodes)
        if (!n.is_split && n.kind == PaneKind::Terminal && n.session_id.value)
          sids.push_back(n.session_id);
      if (sids.size() <= 1) {
        set_notice("tab has a single terminal pane");
        return;
      }
      size_t cur = 0;
      for (size_t i = 0; i < sids.size(); ++i)
        if (sids[i] == attached_sid) {
          cur = i;
          break;
        }
      SessionId next = sids[(cur + 1) % sids.size()];
      attach_session(next, t.space_id, t.tab_id);
      return;
    }
  }

  void spawn_shell_tab(SpaceId target_sp = {}) {
    if (opts.readonly) {
      set_notice("read-only mode");
      return;
    }
    SpaceId sid = target_sp.value ? target_sp : current_space_id;
    std::string cwd;
    if (!sid.value) {
      if (ws.active_space_id.value)
        sid = ws.active_space_id;
      else if (!ws.spaces.empty())
        sid = ws.spaces.front().space_id;
    }
    for (const auto &sp : ws.spaces)
      if (sp.space_id == sid) {
        cwd = sp.cwd;
        break;
      }
    if (!sid.value) {
      auto sr = sync_call(SpaceCreate{"default", cwd, {}, ""});
      if (!sr || !std::holds_alternative<SpaceState>(*sr)) {
        set_notice("failed to create space");
        return;
      }
      sid = std::get<SpaceState>(*sr).space_id;
    }
    uint16_t cols = uint16_t(std::clamp(view_cols(), 20, 512));
    uint16_t rows = uint16_t(std::clamp(view_rows(), 5, 200));
    auto tr = sync_call(TerminalCreate{cols, rows, cwd, {}});
    if (!tr || !std::holds_alternative<TerminalCreated>(*tr)) {
      set_notice("failed to create terminal");
      return;
    }
    auto created = std::get<TerminalCreated>(*tr);
    SplitNode leaf;
    leaf.kind = PaneKind::Terminal;
    leaf.session_id = created.session_id;
    leaf.keep = KeepSpec{true, "shell", cwd, {}, "", ""};
    auto tabr =
        sync_call(TabCreate{sid, "Shell", false, {leaf}, {{"template", "shell"}}, ""});
    if (!tabr || !std::holds_alternative<TabState>(*tabr)) {
      send_async(TerminalClose{created.session_id, SIGHUP});
      set_notice("failed to create tab");
      return;
    }
    auto tab = std::get<TabState>(*tabr);
    terms[created.session_id] = {created.session_id, cols, rows, true, -1,
                                 created.frame.generation};
    space_expanded[sid] = true;
    attach_session(created.session_id, sid, tab.tab_id);
    focus = Focus::Pty;
    set_notice("created Shell #" + std::to_string(created.session_id.value));
  }

  void load_scrollback() {
    if (!attached_sid.value)
      return;
    auto probe = sync_call(TerminalScrollbackRead{attached_sid, 0, 1});
    if (!probe || !std::holds_alternative<ScrollbackRows>(*probe))
      return;
    scroll_total = std::get<ScrollbackRows>(*probe).total;
    if (scroll_total == 0) {
      scroll_offset = 0;
      scroll_rows.clear();
      return;
    }
    scroll_offset = std::min(scroll_offset, scroll_total);
    uint32_t vr = uint32_t(view_rows());
    uint32_t start = scroll_total > scroll_offset ? scroll_total - scroll_offset : 0;
    uint32_t want = std::min<uint32_t>(vr, scroll_total - start);
    if (want == 0) {
      scroll_rows.clear();
      return;
    }
    auto r = sync_call(TerminalScrollbackRead{attached_sid, start, want});
    if (r && std::holds_alternative<ScrollbackRows>(*r))
      scroll_rows = std::move(std::get<ScrollbackRows>(*r).rows);
    dirty_render = true;
  }

  void enter_scroll_mode() {
    if (!attached_sid.value)
      return;
    scroll_mode = true;
    scroll_offset = uint32_t(std::max(1, view_rows() / 2));
    load_scrollback();
    if (scroll_total == 0) {
      scroll_mode = false;
      set_notice("no scrollback history yet");
    }
    dirty_render = true;
  }

  void render_row_cells(std::string &out, const Row &row, int max_cols) {
    CellStyle cur{};
    bool styled = false;
    int col = 0;
    for (size_t x = 0; x < row.cells.size() && col < max_cols; ++x) {
      const auto &c = row.cells[x];
      if (c.wide >= 2)
        continue;
      int w = (c.wide == 1) ? 2 : 1;
      if (col + w > max_cols) {
        out.push_back(' ');
        ++col;
        break;
      }
      CellStyle want{c.fg, c.bg, c.attrs, c.underline};
      if (!styled || want != cur) {
        out += "\x1b[0";
        if (want.attrs & Bold)
          out += ";1";
        if (want.attrs & Faint)
          out += ";2";
        if (want.attrs & Italic)
          out += ";3";
        if (want.underline)
          out += ";4";
        if (want.attrs & Inverse)
          out += ";7";
        if (want.attrs & Strike)
          out += ";9";
        append_sgr_color(out, want.fg, false, color_mode);
        append_sgr_color(out, want.bg, true, color_mode);
        out += "m";
        cur = want;
        styled = true;
      }
      out += cell_text(c);
      col += w;
    }
    if (styled)
      out += "\x1b[0m";
    if (col < max_cols)
      out.append(size_t(max_cols - col), ' ');
  }

  void render_sidebar(std::string &out, int sw, int vr) {
    // Keep sb_cursor visible inside [sb_scroll, sb_scroll + body_h - 1]
    int body_h = std::max(1, vr - 1);
    if (sb_cursor < sb_scroll)
      sb_scroll = sb_cursor;
    if (sb_cursor >= sb_scroll + body_h)
      sb_scroll = sb_cursor - body_h + 1;
    sb_scroll = std::max(0, sb_scroll);

    const char *vbar = ascii ? "|" : "│";
    bool sb_focused = (focus == Focus::Sidebar);

    // Header row (y = 0)
    out += "\x1b[1;1H";
    out += sb_focused ? "\x1b[1;36;44m" : "\x1b[1;37;100m";
    std::string hdr = " SPACES @" + active_host;
    out += pad_cols(hdr, sw);
    out += "\x1b[0m\x1b[90m";
    out += vbar;
    out += "\x1b[0m";

    for (int row = 0; row < body_h; ++row) {
      int idx = sb_scroll + row;
      out += "\x1b[" + std::to_string(row + 2) + ";1H";
      if (idx >= int(sb_rows.size())) {
        out.append(size_t(sw), ' ');
      } else {
        const auto &item = sb_rows[idx];
        bool selected = (sb_focused && idx == sb_cursor);
        std::string prefix;
        if (item.kind == SidebarRow::Kind::Space) {
          prefix = item.expanded ? (ascii ? "v " : "▾ ") : (ascii ? "> " : "▸ ");
        } else if (item.kind == SidebarRow::Kind::Tab) {
          prefix = ascii ? "  " : "  ";
        } else {
          prefix = ascii ? "    " : "    ";
        }
        std::string badge;
        if (item.status_ch != ' ') {
          badge.push_back(item.status_ch);
          badge.push_back(' ');
        }
        std::string text = prefix + badge + item.label;
        if (selected) {
          out += "\x1b[1;30;46m";
        } else if (item.active) {
          out += "\x1b[1;97;44m";
        } else if (item.status_color == 2) {
          out += "\x1b[33m";
        } else if (item.status_color == 1) {
          out += "\x1b[32m";
        } else if (item.status_color == 3) {
          out += "\x1b[36m";
        } else if (item.status_color == 4) {
          out += "\x1b[31m";
        } else if (item.kind == SidebarRow::Kind::Space) {
          out += "\x1b[1;37m";
        } else {
          out += "\x1b[37m";
        }
        out += pad_cols(text, sw);
        out += "\x1b[0m";
      }
      out += "\x1b[90m";
      out += vbar;
      out += "\x1b[0m";
    }
  }

  void render_overlay_box(std::string &out, const std::string &title,
                          const std::vector<std::string> &lines) {
    int max_w = int(title.size()) + 4;
    for (const auto &l : lines)
      max_w = std::max(max_w, int(l.size()) + 4);
    int bw = std::min(tty_cols - 4, std::max(34, max_w));
    int bh = std::min(tty_rows - 3, int(lines.size()) + 2);
    int x0 = std::max(1, (tty_cols - bw) / 2 + 1);
    int y0 = std::max(1, (tty_rows - bh) / 2 + 1);

    const char *tl = ascii ? "+" : "┌";
    const char *tr = ascii ? "+" : "┐";
    const char *bl = ascii ? "+" : "└";
    const char *br = ascii ? "+" : "┘";
    const char *hz = ascii ? "-" : "─";
    const char *vt = ascii ? "|" : "│";

    out += "\x1b[" + std::to_string(y0) + ";" + std::to_string(x0) + "H\x1b[1;36;40m";
    out += tl;
    std::string top_lbl = " " + title + " ";
    int inner = std::max(0, bw - 2);
    out += trunc_cols(top_lbl, inner);
    int rem = std::max(0, inner - int(top_lbl.size()));
    for (int i = 0; i < rem; ++i)
      out += hz;
    out += tr;

    for (int i = 0; i < bh - 2; ++i) {
      out += "\x1b[" + std::to_string(y0 + 1 + i) + ";" + std::to_string(x0) +
             "H\x1b[37;40m";
      out += vt;
      out += pad_cols(i < int(lines.size()) ? (" " + lines[i]) : "", inner);
      out += vt;
    }

    out += "\x1b[" + std::to_string(y0 + bh - 1) + ";" + std::to_string(x0) +
           "H\x1b[1;36;40m";
    out += bl;
    for (int i = 0; i < inner; ++i)
      out += hz;
    out += br;
    out += "\x1b[0m";
  }

  void render() {
    dirty_render = false;
    std::string out;
    out.reserve(size_t(tty_cols) * size_t(tty_rows) * 4);
    out += "\x1b[?2026h\x1b[?25l";

    int sw = sidebar_width();
    int vx = view_x();
    int vc = view_cols();
    int vr = view_rows();

    if (sw > 0)
      render_sidebar(out, sw, vr);

    // Main PTY viewport
    for (int y = 0; y < vr; ++y) {
      out += "\x1b[" + std::to_string(y + 1) + ";" + std::to_string(vx + 1) + "H";
      if (!attached_sid.value || !has_screen) {
        if (y == vr / 2) {
          std::string msg =
              attached_sid.value
                  ? "Connecting to session #" + std::to_string(attached_sid.value) + "..."
                  : "No active terminal — press Ctrl+] b (sidebar) or Ctrl+] c (new shell)";
          out += "\x1b[90m" + pad_cols(msg, vc) + "\x1b[0m";
        } else {
          out.append(size_t(vc), ' ');
        }
        continue;
      }

      if (scroll_mode && scroll_offset > 0) {
        int hist_lines = int(scroll_rows.size());
        if (y < hist_lines) {
          render_row_cells(out, scroll_rows[size_t(y)], vc);
        } else {
          int live_y = y - hist_lines;
          if (live_y < int(screen_rows_buf.size()))
            render_row_cells(out, screen_rows_buf[size_t(live_y)], vc);
          else
            out.append(size_t(vc), ' ');
        }
      } else {
        if (y < int(screen_rows_buf.size()))
          render_row_cells(out, screen_rows_buf[size_t(y)], vc);
        else
          out.append(size_t(vc), ' ');
      }
    }

    // Overlays
    if (focus == Focus::Help) {
      render_overlay_box(
          out, "SIDE2 TUI Shortcuts (Prefix: Ctrl+])",
          {"Ctrl+] b        Toggle & focus Spaces/Tabs sidebar",
           "Ctrl+] s        Focus sidebar (j/k, Enter, Space, n=new, x=close)",
           "Ctrl+] n / p    Next / previous terminal tab",
           "Ctrl+] o        Cycle split panes in current tab",
           "Ctrl+] [        Scrollback mode (j/k, PgUp/PgDn, g/G, q=live)",
           "Ctrl+] c        Create new Shell tab in current Space",
           "Ctrl+] h        Switch Fleet host (local / connected peers)",
           "Ctrl+] R        Toggle PTY resize (--no-resize)",
           "Ctrl+] l        Force full screen redraw",
           "Ctrl+] Ctrl+]   Send literal Ctrl+] to PTY",
           "Ctrl+] d / q    Detach cleanly (daemon & PTYs keep running)",
           "",
           "Press any key to close this help"});
    } else if (focus == Focus::HostPicker) {
      std::vector<std::string> lines;
      lines.push_back((host_cursor == 0 ? "> " : "  ") +
                      std::string("local") +
                      (active_host == "local" ? "  [active]" : ""));
      for (int i = 0; i < int(fleet_peers.size()); ++i) {
        const auto &p = fleet_peers[i];
        std::string st = p.state == FleetPeerState::Connected
                             ? ("connected " + std::to_string(p.rtt_ms) + "ms")
                             : (p.state == FleetPeerState::Reconnecting
                                    ? "reconnecting"
                                    : "disconnected");
        lines.push_back((host_cursor == i + 1 ? "> " : "  ") + p.id + " (" +
                        st + ")" + (active_host == p.id ? "  [active]" : ""));
      }
      lines.push_back("");
      lines.push_back("j/k select  Enter switch  Esc cancel");
      render_overlay_box(out, "Switch Fleet Host", lines);
    }

    // Bottom 1-line status bar
    out += "\x1b[" + std::to_string(tty_rows) + ";1H";
    if (prefix_armed)
      out += "\x1b[1;30;43m";
    else if (scroll_mode)
      out += "\x1b[1;30;46m";
    else if (focus == Focus::ConfirmClose)
      out += "\x1b[1;37;41m";
    else
      out += "\x1b[37;100m";

    std::string sp_name = "-";
    for (const auto &sp : ws.spaces)
      if (sp.space_id == current_space_id) {
        sp_name = sp.name;
        break;
      }
    std::string tab_name = "-";
    for (const auto &t : ws.tabs)
      if (t.tab_id == current_tab_id) {
        tab_name = t.title;
        break;
      }

    std::string left;
    if (focus == Focus::ConfirmClose) {
      left = " Close tab \"" + confirm_close_title + "\"? [y/N]";
    } else if (!notice.empty() && now_ms() < notice_until_ms) {
      left = " " + notice;
    } else {
      left = " [SIDE2] " + active_host + " > " + sp_name + " > " + tab_name;
      if (attached_sid.value)
        left += " (#" + std::to_string(attached_sid.value) + ")";
      if (prefix_armed)
        left += "  [PREFIX ^]]";
      else if (scroll_mode)
        left += "  [SCROLL +" + std::to_string(scroll_offset) + "/" +
                std::to_string(scroll_total) + " q=live]";
      else if (focus == Focus::Sidebar)
        left += "  [SIDEBAR j/k Enter Space n x Esc]";
      if (opts.no_resize)
        left += " [NO-RESIZE]";
      if (opts.readonly)
        left += " [RO]";
    }
    std::string right = " ^]b sb  ^]n/p tab  ^][ scr  ^]h host  ^]d det  ^]? ";
    auto count_cols = [](std::string_view s) {
      int c = 0;
      for (size_t i = 0; i < s.size();) {
        unsigned char ch = static_cast<unsigned char>(s[i]);
        size_t len = (ch & 0x80) == 0   ? 1
                     : (ch & 0xE0) == 0xC0 ? 2
                     : (ch & 0xF0) == 0xE0 ? 3
                                           : 4;
        i += std::min(len, s.size() - i);
        ++c;
      }
      return c;
    };
    int lcols = count_cols(left);
    int rcols = count_cols(right);
    int avail = tty_cols;
    if (lcols + rcols + 1 <= avail) {
      out += left;
      out.append(size_t(avail - lcols - rcols), ' ');
      out += right;
    } else {
      out += pad_cols(left, avail);
    }
    out += "\x1b[0m";

    // Restore live PTY cursor when focused on PTY and not in scrollback/overlay
    if (focus == Focus::Pty && !scroll_mode && has_screen && cursor.visible &&
        cursor.x < uint32_t(vc) && cursor.y < uint32_t(vr)) {
      out += "\x1b[" + std::to_string(cursor.y + 1) + ";" +
             std::to_string(vx + int(cursor.x) + 1) + "H\x1b[?25h";
    }
    out += "\x1b[?2026l";
    write_all_fd(STDOUT_FILENO, out);
  }

  void handle_prefix_byte(uint8_t b) {
    prefix_armed = false;
    dirty_render = true;
    switch (b) {
    case 0x1d: // literal Ctrl+]
      if (!opts.readonly && attached_sid.value) {
        std::string s(1, char(0x1d));
        send_async(TerminalInputBytes{attached_sid, s});
      }
      return;
    case 'd':
    case 'q':
      running = false;
      return;
    case 'b':
      sidebar_open = !sidebar_open;
      focus = sidebar_open ? Focus::Sidebar : Focus::Pty;
      if (sidebar_open)
        sync_sidebar_cursor_to_active();
      maybe_resize_attached();
      return;
    case 's':
      sidebar_open = true;
      focus = Focus::Sidebar;
      sync_sidebar_cursor_to_active();
      maybe_resize_attached();
      return;
    case 'n':
      cycle_tab(+1);
      return;
    case 'p':
      cycle_tab(-1);
      return;
    case 'o':
      cycle_split_pane();
      return;
    case '[':
      enter_scroll_mode();
      return;
    case 'c':
      spawn_shell_tab();
      return;
    case 'h':
      refresh_fleet_peers_local();
      host_cursor = 0;
      for (int i = 0; i < int(fleet_peers.size()); ++i)
        if (fleet_peers[i].id == active_host)
          host_cursor = i + 1;
      focus = Focus::HostPicker;
      return;
    case 'R':
      opts.no_resize = !opts.no_resize;
      set_notice(opts.no_resize ? "PTY resize disabled (NO-RESIZE)"
                                : "PTY resize enabled");
      if (!opts.no_resize)
        maybe_resize_attached();
      return;
    case 'l':
    case 0x0c:
      write_all_fd(STDOUT_FILENO, "\x1b[2J\x1b[H");
      dirty_render = true;
      return;
    case '?':
      focus = Focus::Help;
      return;
    default:
      set_notice("unknown prefix command (press Ctrl+] ? for help)");
      return;
    }
  }

  void handle_sidebar_input(std::string_view bytes) {
    for (size_t i = 0; i < bytes.size(); ++i) {
      uint8_t b = static_cast<uint8_t>(bytes[i]);
      if (b == 0x1d) {
        prefix_armed = true;
        dirty_render = true;
        continue;
      }
      if (prefix_armed) {
        handle_prefix_byte(b);
        continue;
      }
      if (b == 0x1b) {
        if (i + 2 < bytes.size() && bytes[i + 1] == '[') {
          char code = bytes[i + 2];
          i += 2;
          if (code == 'A' && sb_cursor > 0)
            --sb_cursor;
          else if (code == 'B' && sb_cursor + 1 < int(sb_rows.size()))
            ++sb_cursor;
          else if (code == 'C' && !sb_rows.empty() &&
                   sb_rows[sb_cursor].kind == SidebarRow::Kind::Space) {
            space_expanded[sb_rows[sb_cursor].space_id] = true;
            rebuild_sidebar_rows();
          } else if (code == 'D' && !sb_rows.empty() &&
                     sb_rows[sb_cursor].kind == SidebarRow::Kind::Space) {
            space_expanded[sb_rows[sb_cursor].space_id] = false;
            rebuild_sidebar_rows();
          }
          dirty_render = true;
          continue;
        }
        focus = Focus::Pty;
        dirty_render = true;
        continue;
      }
      if (b == '\t') {
        focus = Focus::Pty;
        dirty_render = true;
      } else if (b == 'k') {
        if (sb_cursor > 0)
          --sb_cursor;
        dirty_render = true;
      } else if (b == 'j') {
        if (sb_cursor + 1 < int(sb_rows.size()))
          ++sb_cursor;
        dirty_render = true;
      } else if (b == ' ') {
        if (!sb_rows.empty() &&
            sb_rows[sb_cursor].kind == SidebarRow::Kind::Space) {
          auto sp = sb_rows[sb_cursor].space_id;
          space_expanded[sp] = !sb_rows[sb_cursor].expanded;
          rebuild_sidebar_rows();
          dirty_render = true;
        }
      } else if (b == '\r' || b == '\n') {
        if (sb_rows.empty())
          continue;
        auto item = sb_rows[sb_cursor];
        if (item.kind == SidebarRow::Kind::Space) {
          space_expanded[item.space_id] = !item.expanded;
          rebuild_sidebar_rows();
          dirty_render = true;
        } else if (item.session_id.value) {
          if (item.kind == SidebarRow::Kind::Shell && !opts.readonly &&
              item.tab_id.value) {
            for (const auto &t : ws.tabs) {
              if (t.tab_id == item.tab_id) {
                TabState flat = t;
                flatten_tab_nodes(flat);
                if (item.shell_index < flat.nodes.size() &&
                    flat.active_leaf != item.shell_index) {
                  if (!(server_caps & WireCapTabUpdateIfRevision)) {
                    set_notice("server lacks revision-checked tab edits");
                  } else {
                    send_async(TabUpdateIfRevision{ws.workspace_rev,
                        TabUpdate{flat.tab_id, flat.title, flat.pinned, item.shell_index,
                                  flat.nodes, flat.labels, flat.meta_json}});
                  }
                }
                break;
              }
            }
          }
          attach_session(item.session_id, item.space_id, item.tab_id);
          focus = Focus::Pty;
        } else {
          set_notice("tab has no live terminal session");
        }
      } else if (b == 'n') {
        SpaceId sp = !sb_rows.empty() ? sb_rows[sb_cursor].space_id : current_space_id;
        spawn_shell_tab(sp);
      } else if (b == 'x') {
        if (!opts.readonly && !sb_rows.empty() &&
            sb_rows[sb_cursor].tab_id.value) {
          confirm_close_tab = sb_rows[sb_cursor].tab_id;
          confirm_close_rev = ws.workspace_rev;
          confirm_close_title = sb_rows[sb_cursor].label;
          focus = Focus::ConfirmClose;
          dirty_render = true;
        }
      } else if (b == 'q') {
        running = false;
      }
    }
  }

  void handle_scroll_input(std::string_view bytes) {
    int vr = std::max(1, view_rows());
    for (size_t i = 0; i < bytes.size(); ++i) {
      uint8_t b = static_cast<uint8_t>(bytes[i]);
      if (b == 'q' || b == 0x03) {
        scroll_mode = false;
        scroll_offset = 0;
        dirty_render = true;
        return;
      }
      if (b == 0x1b) {
        if (i + 2 < bytes.size() && bytes[i + 1] == '[') {
          char code = bytes[i + 2];
          if (code == 'A') { // Up
            scroll_offset = std::min(scroll_total, scroll_offset + 1);
            i += 2;
            load_scrollback();
            continue;
          }
          if (code == 'B') { // Down
            scroll_offset = scroll_offset > 0 ? scroll_offset - 1 : 0;
            i += 2;
            if (scroll_offset == 0)
              scroll_mode = false;
            else
              load_scrollback();
            dirty_render = true;
            continue;
          }
          if (i + 3 < bytes.size() && bytes[i + 3] == '~' &&
              (code == '5' || code == '6')) {
            uint32_t step = uint32_t(std::max(1, vr - 2));
            if (code == '5')
              scroll_offset = std::min(scroll_total, scroll_offset + step);
            else
              scroll_offset = scroll_offset > step ? scroll_offset - step : 0;
            i += 3;
            if (scroll_offset == 0)
              scroll_mode = false;
            else
              load_scrollback();
            dirty_render = true;
            continue;
          }
        }
        scroll_mode = false;
        scroll_offset = 0;
        dirty_render = true;
        return;
      }
      if (b == 'k') {
        scroll_offset = std::min(scroll_total, scroll_offset + 1);
        load_scrollback();
      } else if (b == 'j') {
        scroll_offset = scroll_offset > 0 ? scroll_offset - 1 : 0;
        if (scroll_offset == 0)
          scroll_mode = false;
        else
          load_scrollback();
        dirty_render = true;
      } else if (b == 'u' || b == 0x15) {
        uint32_t step = uint32_t(std::max(1, vr / 2));
        scroll_offset = std::min(scroll_total, scroll_offset + step);
        load_scrollback();
      } else if (b == 'd' || b == 0x04) {
        uint32_t step = uint32_t(std::max(1, vr / 2));
        scroll_offset = scroll_offset > step ? scroll_offset - step : 0;
        if (scroll_offset == 0)
          scroll_mode = false;
        else
          load_scrollback();
        dirty_render = true;
      } else if (b == 'g') {
        scroll_offset = scroll_total;
        load_scrollback();
      } else if (b == 'G') {
        scroll_mode = false;
        scroll_offset = 0;
        dirty_render = true;
      }
    }
  }

  void handle_host_picker_input(std::string_view bytes) {
    int total = 1 + int(fleet_peers.size());
    for (size_t i = 0; i < bytes.size(); ++i) {
      uint8_t b = static_cast<uint8_t>(bytes[i]);
      if (b == 0x1b) {
        if (i + 2 < bytes.size() && bytes[i + 1] == '[') {
          char code = bytes[i + 2];
          i += 2;
          if (code == 'A' && host_cursor > 0)
            --host_cursor;
          else if (code == 'B' && host_cursor + 1 < total)
            ++host_cursor;
          dirty_render = true;
          continue;
        }
        focus = Focus::Pty;
        dirty_render = true;
        return;
      }
      if (b == 'k' && host_cursor > 0) {
        --host_cursor;
        dirty_render = true;
      } else if (b == 'j' && host_cursor + 1 < total) {
        ++host_cursor;
        dirty_render = true;
      } else if (b == '\r' || b == '\n') {
        std::string target =
            host_cursor == 0 ? "local" : fleet_peers[host_cursor - 1].id;
        focus = Focus::Pty;
        if (target != active_host) {
          if (connect_host(target)) {
            select_initial_session();
            set_notice("switched to host " + active_host);
          }
        }
        dirty_render = true;
        return;
      } else if (b == 'q') {
        focus = Focus::Pty;
        dirty_render = true;
        return;
      }
    }
  }

  void handle_stdin(std::string_view bytes) {
    while (!bytes.empty() && running) {
      if (focus == Focus::Help) {
        focus = Focus::Pty;
        dirty_render = true;
        bytes.remove_prefix(1);
        continue;
      }
      if (focus == Focus::ConfirmClose) {
        uint8_t b = static_cast<uint8_t>(bytes[0]);
        bytes.remove_prefix(1);
        if (b == 'y' || b == 'Y') {
          std::vector<SessionId> to_close;
          for (const auto &t : ws.tabs)
            if (t.tab_id == confirm_close_tab)
              for (const auto &n : t.nodes)
                if (!n.is_split && n.kind == PaneKind::Terminal &&
                    n.session_id.value)
                  to_close.push_back(n.session_id);
          if (!(server_caps & WireCapWorkspaceEdits)) {
            set_notice("server lacks revision-checked tab close");
          } else {
            auto reply = sync_call(TabCloseIfRevision{confirm_close_rev, confirm_close_tab});
            if (reply && std::holds_alternative<Ack>(*reply)) {
              for (auto sid : to_close)
                send_async(TerminalClose{sid, SIGHUP});
              if (current_tab_id == confirm_close_tab) {
                attached_sid = {};
                current_tab_id = {};
                has_screen = false;
              }
              set_notice("closed tab \"" + confirm_close_title + "\"");
            } else if (reply && std::holds_alternative<ErrorResponse>(*reply)) {
              set_notice("tab close failed: " + std::get<ErrorResponse>(*reply).message);
            } else {
              set_notice("tab close not confirmed, check workspace before retrying");
            }
          }
        }
        confirm_close_tab = {};
        focus = Focus::Sidebar;
        dirty_render = true;
        continue;
      }
      if (focus == Focus::HostPicker) {
        handle_host_picker_input(bytes);
        return;
      }
      if (scroll_mode) {
        handle_scroll_input(bytes);
        return;
      }
      if (focus == Focus::Sidebar) {
        handle_sidebar_input(bytes);
        return;
      }

      // Focus == Pty: forward raw bytes except prefix Ctrl+] (0x1d)
      std::string forward;
      size_t consumed = bytes.size();
      for (size_t i = 0; i < bytes.size(); ++i) {
        uint8_t b = static_cast<uint8_t>(bytes[i]);
        if (prefix_armed) {
          if (!forward.empty() && !opts.readonly && attached_sid.value) {
            send_async(TerminalInputBytes{attached_sid, forward});
            forward.clear();
          }
          handle_prefix_byte(b);
          if (!running || focus != Focus::Pty || scroll_mode) {
            consumed = i + 1;
            break;
          }
          continue;
        }
        if (b == 0x1d) {
          if (!forward.empty() && !opts.readonly && attached_sid.value) {
            send_async(TerminalInputBytes{attached_sid, forward});
            forward.clear();
          }
          prefix_armed = true;
          dirty_render = true;
          continue;
        }
        forward.push_back(char(b));
      }
      if (!forward.empty() && !opts.readonly && attached_sid.value)
        send_async(TerminalInputBytes{attached_sid, forward});
      bytes.remove_prefix(consumed);
    }
  }

  int run() {
    color_mode = detect_color_mode();
    ascii = detect_ascii(opts.force_ascii);
    if (opts.no_sidebar || opts.initial_session)
      sidebar_open = false;

    query_tty_size();
    if (!connect_host(opts.host)) {
      std::cerr << "side2d tui: unable to connect to " << opts.socket_path
                << "\n";
      return 1;
    }

    // Block SIGWINCH/SIGINT/SIGTERM and receive them cleanly via signalfd
    sigset_t mask, old_mask;
    sigemptyset(&mask);
    sigaddset(&mask, SIGWINCH);
    sigaddset(&mask, SIGTERM);
    sigaddset(&mask, SIGINT);
    sigprocmask(SIG_BLOCK, &mask, &old_mask);
    signal(SIGPIPE, SIG_IGN);
    Fd sigfd(signalfd(-1, &mask, SFD_NONBLOCK | SFD_CLOEXEC));

    RawTtyGuard tty;
    // --session belongs only to the initial host, never a later picker choice.
    if (opts.initial_session)
      attach_session({opts.initial_session});
    else
      select_initial_session();
    render();

    while (running && sock.fd >= 0) {
      int timeout = -1;
      if (!notice.empty()) {
        uint64_t now = now_ms();
        if (now >= notice_until_ms) {
          notice.clear();
          dirty_render = true;
        } else {
          timeout = int(std::min<uint64_t>(notice_until_ms - now, 250));
        }
      }
      if (dirty_render)
        render();

      pollfd pfds[3]{};
      pfds[0] = {STDIN_FILENO, POLLIN, 0};
      pfds[1] = {sock.fd, short(POLLIN | (!tx_queue.empty() ? POLLOUT : 0)), 0};
      pfds[2] = {sigfd.fd, POLLIN, 0};

      int rc = ::poll(pfds, 3, timeout);
      if (rc < 0) {
        if (errno == EINTR)
          continue;
        break;
      }

      if (pfds[2].revents & POLLIN) {
        signalfd_siginfo si{};
        while (::read(sigfd.fd, &si, sizeof si) == sizeof si) {
          if (si.ssi_signo == SIGWINCH) {
            query_tty_size();
            maybe_resize_attached();
            dirty_render = true;
          } else if (si.ssi_signo == SIGTERM || si.ssi_signo == SIGINT) {
            running = false;
          }
        }
      }

      if (pfds[0].revents & (POLLIN | POLLHUP)) {
        char buf[4096];
        ssize_t n = ::read(STDIN_FILENO, buf, sizeof buf);
        if (n > 0)
          handle_stdin({buf, size_t(n)});
        else if (n == 0)
          running = false;
      }

      if (sock.fd >= 0 && (pfds[1].revents & POLLOUT))
        flush_tx();
      if (sock.fd >= 0 && (pfds[1].revents & (POLLIN | POLLHUP | POLLERR))) {
        if (!read_sock()) {
          running = false;
          break;
        }
        drain_rx();
      }
    }

    tty.restore();
    sigprocmask(SIG_SETMASK, &old_mask, nullptr);
    if (sock.fd < 0 && running) {
      std::cerr << "side2d tui: daemon disconnected\n";
      return 1;
    }
    return 0;
  }
};

} // namespace

int side2_tui_main(int argc, char **argv) {
  try {
    TuiOptions opts;
    opts.socket_path = default_socket();
    for (int i = 1; i < argc; ++i) {
      std::string_view a = argv[i];
      if (a == "-h" || a == "--help") {
        print_tui_help();
        return 0;
      } else if (a == "--socket" && i + 1 < argc) {
        opts.socket_path = argv[++i];
      } else if (a == "--host" && i + 1 < argc) {
        opts.host = argv[++i];
      } else if (a == "--session" && i + 1 < argc) {
        opts.initial_session = std::stoull(argv[++i]);
      } else if (a == "--no-resize") {
        opts.no_resize = true;
      } else if (a == "--readonly" || a == "--read-only") {
        opts.readonly = true;
      } else if (a == "--no-sidebar") {
        opts.no_sidebar = true;
      } else if (a == "--ascii") {
        opts.force_ascii = true;
      } else if (!a.empty() && a[0] != '-' && !opts.initial_session) {
        opts.initial_session = std::stoull(std::string(a));
      } else {
        std::cerr << "side2d tui: unknown option: " << a << "\n";
        return 2;
      }
    }
    TuiClient client;
    client.opts = std::move(opts);
    return client.run();
  } catch (const std::exception &e) {
    std::cerr << "side2d tui: " << e.what() << "\n";
    return 1;
  }
}

} // namespace side2
