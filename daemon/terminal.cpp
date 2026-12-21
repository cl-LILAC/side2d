#include "daemon/terminal.hpp"
#include "daemon/agent_text.hpp"
#include <algorithm>
#include <array>
#include <chrono>
#include <fcntl.h>
#include <map>
#include <pty.h>
#include <signal.h>
#include <sys/ioctl.h>
#include <sys/prctl.h>
#include <sys/wait.h>

namespace side2 {
namespace {
uint64_t steady_now_ms() {
  using namespace std::chrono;
  return uint64_t(
      duration_cast<milliseconds>(steady_clock::now().time_since_epoch())
          .count());
}
void ok(GhosttyResult result) {
  if (result != GHOSTTY_SUCCESS)
    throw Problem(ErrorCode::Io,
                  "Ghostty operation failed: " + std::to_string(result));
}
void dimensions(uint16_t cols, uint16_t rows) {
  if (!cols || !rows || cols > 512 || rows > 512 ||
      uint32_t(cols) * rows > 32768)
    throw Problem(ErrorCode::Limit, "invalid terminal dimensions");
}
Color color(GhosttyStyleColor c) {
  if (c.tag == GHOSTTY_STYLE_COLOR_RGB)
    return {ColorTag::RGB, 0, c.value.rgb.r, c.value.rgb.g, c.value.rgb.b};
  if (c.tag == GHOSTTY_STYLE_COLOR_PALETTE)
    return {ColorTag::Palette, c.value.palette};
  return {};
}
std::string display_string(GhosttyString s) {
  return s.len ? std::string((const char *)s.ptr, std::min<size_t>(s.len, 4096))
               : "";
}
} // namespace
Terminal::Terminal(SessionId id, const TerminalCreate &args, DaemonId daemon,
                   const std::string &socket)
    : agent_status(id) {
  dimensions(args.cols, args.rows);
  auto argv = args.argv;
  if (argv.empty()) {
    const char *shell = getenv("SHELL");
    argv.emplace_back(shell && *shell ? shell : "/bin/sh");
  }
  if (argv.size() > 256 || argv.front().empty() ||
      args.cwd.find('\0') != std::string::npos)
    throw Problem(ErrorCode::Invalid, "invalid terminal command");
  std::vector<char *> command;
  for (auto &s : argv) {
    if (s.find('\0') != s.npos)
      throw Problem(ErrorCode::Invalid, "NUL in argument");
    command.push_back(s.data());
  }
  command.push_back(nullptr);
  summary = {id, args.cols, args.rows, true, -1, {0}};
  created_at_ms = wall_clock_epoch_ms();
  last_activity_ms = created_at_ms;
  {
    std::string exe = argv.front();
    auto slash = exe.rfind('/');
    if (slash != std::string::npos)
      exe = exe.substr(slash + 1);
    if (exe.find("claude") != std::string::npos)
      agent_status.set_identity("claude", "");
    else if (exe.find("codex") != std::string::npos)
      agent_status.set_identity("codex", "");
    else if (exe == "agy" || exe.find("antigravity") != std::string::npos)
      agent_status.set_identity("agy", "");
  }
  try {
    ok(ghostty_terminal_new(nullptr, &vt, args.cols, args.rows));
    ok(ghostty_render_state_new(nullptr, &render));
    ok(ghostty_render_state_row_iterator_new(nullptr, &iter));
    ok(ghostty_render_state_row_cells_new(nullptr, &row_cells));
    ok(ghostty_key_encoder_new(nullptr, &encoder));
    ok(ghostty_key_event_new(nullptr, &event));
    ok(ghostty_terminal_set(vt, GHOSTTY_TERMINAL_OPT_USERDATA, this));
    GhosttyTerminalBellFn bell = [](GhosttyTerminal, void *p) {
      static_cast<Terminal *>(p)->add_signal(SignalKind::Bell);
    };
    GhosttyTerminalDesktopNotificationFn notification =
        [](GhosttyTerminal, void *p,
           const GhosttyTerminalDesktopNotification *e) {
          static_cast<Terminal *>(p)->add_signal(SignalKind::Notification, {},
                                                 display_string(e->title),
                                                 display_string(e->body));
        };
    GhosttyTerminalSemanticPromptFn prompt =
        [](GhosttyTerminal, void *p, const GhosttyTerminalSemanticPrompt *e) {
          auto t = static_cast<Terminal *>(p);
          switch (e->kind) {
          case GHOSTTY_SEMANTIC_PROMPT_PROMPT_START:
            t->add_signal(SignalKind::PromptStart);
            break;
          case GHOSTTY_SEMANTIC_PROMPT_INPUT_START:
            t->add_signal(SignalKind::InputStart);
            break;
          case GHOSTTY_SEMANTIC_PROMPT_OUTPUT_START:
            t->add_signal(SignalKind::OutputStart);
            break;
          case GHOSTTY_SEMANTIC_PROMPT_COMMAND_END:
            t->add_signal(SignalKind::CommandEnd,
                          e->has_exit_code ? std::optional(e->exit_code)
                                           : std::nullopt);
            break;
          default:
            break;
          }
        };
    GhosttyTerminalWritePtyFn reply = [](GhosttyTerminal, void *p,
                                         const uint8_t *b, size_t n) {
      auto t = static_cast<Terminal *>(p);
      if (n <= 1024 * 1024 - t->input.size())
        t->input.append((const char *)b, n);
    };
    GhosttyTerminalRenderHoldFn render_hold = [](GhosttyTerminal, void *p,
                                                 bool held) {
      auto t = static_cast<Terminal *>(p);
      t->render_held_ = held;
      t->render_hold_started_ms_ = held ? steady_now_ms() : 0;
    };
    ok(ghostty_terminal_set(vt, GHOSTTY_TERMINAL_OPT_BELL, (const void *)bell));
    ok(ghostty_terminal_set(vt, GHOSTTY_TERMINAL_OPT_DESKTOP_NOTIFICATION,
                            (const void *)notification));
    ok(ghostty_terminal_set(vt, GHOSTTY_TERMINAL_OPT_SEMANTIC_PROMPT,
                            (const void *)prompt));
    ok(ghostty_terminal_set(vt, GHOSTTY_TERMINAL_OPT_WRITE_PTY,
                            (const void *)reply));
    ok(ghostty_terminal_set(vt, GHOSTTY_TERMINAL_OPT_RENDER_HOLD,
                            (const void *)render_hold));
    capture();
    winsize size{.ws_row = args.rows, .ws_col = args.cols};
    const auto daemon_pid = getpid();
    pid = forkpty(&master.fd, nullptr, nullptr, &size);
    sys_check(pid >= 0, "forkpty");
    if (pid == 0) {
      if (prctl(PR_SET_PDEATHSIG, SIGHUP) < 0 || getppid() != daemon_pid)
        _exit(126);
      sigset_t empty;
      sigemptyset(&empty);
      sigprocmask(SIG_SETMASK, &empty, nullptr);
      signal(SIGPIPE, SIG_DFL);
      if (!args.cwd.empty() && chdir(args.cwd.c_str()) != 0) {
        perror("chdir");
        _exit(126);
      }
      setenv("SIDE2_SESSION_ID", std::to_string(id.value).c_str(), 1);
      setenv("SIDE2_DAEMON_ID", std::to_string(daemon.value).c_str(), 1);
      setenv("SIDE2_SOCKET", socket.c_str(), 1);
      setenv("TERM", "xterm-256color", 1);
      execvp(command[0], command.data());
      perror("execvp");
      _exit(127);
    }
    sys_check(fcntl(master.fd, F_SETFD, FD_CLOEXEC) == 0, "PTY cloexec");
    sys_check(fcntl(master.fd, F_SETFL, O_NONBLOCK) == 0, "PTY nonblock");
  } catch (...) {
    if (pid > 0) {
      kill(pid, SIGKILL);
      while (waitpid(pid, nullptr, 0) < 0 && errno == EINTR) {
      }
    }
    ghostty_key_event_free(event);
    ghostty_key_encoder_free(encoder);
    ghostty_render_state_row_cells_free(row_cells);
    ghostty_render_state_row_iterator_free(iter);
    ghostty_render_state_free(render);
    ghostty_terminal_free(vt);
    throw;
  }
}
Terminal::~Terminal() {
  if (pid > 0) {
    send_signal(SIGKILL);
    while (waitpid(pid, nullptr, 0) < 0 && errno == EINTR) {
    }
  }
  ghostty_key_event_free(event);
  ghostty_key_encoder_free(encoder);
  ghostty_render_state_row_cells_free(row_cells);
  ghostty_render_state_row_iterator_free(iter);
  ghostty_render_state_free(render);
  ghostty_terminal_free(vt);
}
void Terminal::send_signal(int sig) {
  if (pid <= 0)
    return;
  auto fg = master.fd < 0 ? -1 : tcgetpgrp(master.fd);
  if (fg > 0 && fg != pid)
    kill(-fg, sig);
  if (kill(-pid, sig) < 0 && errno == ESRCH)
    kill(pid, sig);
}
void Terminal::add_signal(SignalKind kind, std::optional<int32_t> status,
                          std::string title, std::string body) {
  if (signals.size() < 256)
    signals.push_back({summary.session_id,
                       {},
                       kind,
                       status,
                       std::move(title),
                       std::move(body)});
  Generation gen{summary.generation.value + 1};
  if (kind == SignalKind::Notification || kind == SignalKind::Bell)
    return;
  // A redraw may repeat A before input. If a new A arrives after output
  // and the shell omitted D, keep the old partial block and start another.
  if (commands.empty() || commands.back().complete ||
      (kind == SignalKind::PromptStart && commands.back().output_start)) {
    auto &block = commands.emplace_back();
    block.start = gen;
    uint16_t y{};
    GhosttyTrackedGridRef ref{};
    if (ghostty_terminal_get(vt, GHOSTTY_TERMINAL_DATA_CURSOR_Y, &y) ==
            GHOSTTY_SUCCESS &&
        ghostty_terminal_get(vt, GHOSTTY_TERMINAL_DATA_ACTIVE_SCREEN,
                             &block.screen) == GHOSTTY_SUCCESS &&
        ghostty_terminal_grid_ref_track(
            vt,
            {.tag = GHOSTTY_POINT_TAG_ACTIVE, .value = {.coordinate = {0, y}}},
            &ref) == GHOSTTY_SUCCESS)
      block.anchor.reset(ref);
    if (commands.size() > 256)
      commands.pop_front();
  }
  if (kind == SignalKind::InputStart)
    commands.back().input_start = gen;
  if (kind == SignalKind::OutputStart)
    commands.back().output_start = gen;
  if (kind == SignalKind::CommandEnd) {
    commands.back().complete = true;
    commands.back().end = gen;
    commands.back().status = status;
  }
}
TerminalBlocks Terminal::blocks(uint32_t limit) const {
  TerminalBlocks out{summary.session_id};
  GhosttyTerminalScreen active{};
  ok(ghostty_terminal_get(vt, GHOSTTY_TERMINAL_DATA_ACTIVE_SCREEN, &active));
  if (pid > 0) {
    char path[4096];
    auto n = readlink(("/proc/" + std::to_string(pid) + "/cwd").c_str(), path,
                      sizeof(path));
    if (n > 0 && size_t(n) < sizeof(path))
      out.cwd.assign(path, n);
  }
  size_t begin = commands.size() - std::min<size_t>(limit, commands.size());
  for (size_t i = begin; i < commands.size(); ++i) {
    auto &b = commands[i];
    GhosttyPointCoordinate point{};
    int32_t y = -1;
    if (b.screen == active && b.anchor &&
        ghostty_tracked_grid_ref_point(b.anchor.get(), GHOSTTY_POINT_TAG_ACTIVE,
                                       &point) == GHOSTTY_SUCCESS)
      y = point.y;
    out.blocks.push_back({b.start, b.end, b.status.has_value(),
                          b.status.value_or(0), b.complete, y});
  }
  return out;
}
Row Terminal::read_row(uint32_t y, GhosttyPointTag tag) const {
  Row row{y, {}};
  row.cells.reserve(summary.cols);
  for (uint16_t x = 0; x < summary.cols; x++) {
    GhosttyGridRef ref = GHOSTTY_INIT_SIZED(GhosttyGridRef);
    ok(ghostty_terminal_grid_ref(
        vt, {.tag = tag, .value = {.coordinate = {x, y}}}, &ref));
    GhosttyCell raw;
    ok(ghostty_grid_ref_cell(&ref, &raw));
    GhosttyCellWide wide;
    ok(ghostty_cell_get(raw, GHOSTTY_CELL_DATA_WIDE, &wide));
    GhosttyStyle style = GHOSTTY_INIT_SIZED(GhosttyStyle);
    ok(ghostty_grid_ref_style(&ref, &style));
    Cell c;
    c.wide = wide;
    c.fg = color(style.fg_color);
    c.bg = color(style.bg_color);
    // Erased cells can store their background directly in the raw cell.
    GhosttyCellContentTag content;
    ok(ghostty_cell_get(raw, GHOSTTY_CELL_DATA_CONTENT_TAG, &content));
    if (content == GHOSTTY_CELL_CONTENT_BG_COLOR_PALETTE) {
      GhosttyColorPaletteIndex idx;
      ok(ghostty_cell_get(raw, GHOSTTY_CELL_DATA_COLOR_PALETTE, &idx));
      c.bg = {ColorTag::Palette, idx};
    } else if (content == GHOSTTY_CELL_CONTENT_BG_COLOR_RGB) {
      GhosttyColorRgb rgb;
      ok(ghostty_cell_get(raw, GHOSTTY_CELL_DATA_COLOR_RGB, &rgb));
      c.bg = {ColorTag::RGB, 0, rgb.r, rgb.g, rgb.b};
    }
    c.underline = style.underline;
    c.attrs = (style.bold ? Bold : 0) | (style.italic ? Italic : 0) |
              (style.inverse ? Inverse : 0) |
              (style.strikethrough ? Strike : 0) | (style.faint ? Faint : 0);
    std::array<uint32_t, 8> small;
    size_t count{};
    auto res =
        ghostty_grid_ref_graphemes(&ref, small.data(), small.size(), &count);
    if (res == GHOSTTY_OUT_OF_SPACE) {
      c.grapheme.resize(count);
      ok(ghostty_grid_ref_graphemes(&ref, c.grapheme.data(), count, &count));
    } else {
      ok(res);
      c.grapheme.assign(small.begin(), small.begin() + count);
    }
    row.cells.push_back(std::move(c));
  }
  return row;
}
Row Terminal::read_render_row(uint32_t y) {
  Row row{y, {}};
  row.cells.reserve(summary.cols);
  ok(ghostty_render_state_row_get(iter, GHOSTTY_RENDER_STATE_ROW_DATA_CELLS,
                                  &row_cells));
  while (ghostty_render_state_row_cells_next(row_cells)) {
    GhosttyCell raw{};
    ok(ghostty_render_state_row_cells_get(
        row_cells, GHOSTTY_RENDER_STATE_ROW_CELLS_DATA_RAW, &raw));
    GhosttyCellWide wide{};
    ok(ghostty_cell_get(raw, GHOSTTY_CELL_DATA_WIDE, &wide));
    Cell c;
    c.wide = wide;
    bool has_styling = false;
    ok(ghostty_render_state_row_cells_get(
        row_cells, GHOSTTY_RENDER_STATE_ROW_CELLS_DATA_HAS_STYLING,
        &has_styling));
    if (has_styling) {
      GhosttyStyle style = GHOSTTY_INIT_SIZED(GhosttyStyle);
      ok(ghostty_render_state_row_cells_get(
          row_cells, GHOSTTY_RENDER_STATE_ROW_CELLS_DATA_STYLE, &style));
      c.fg = color(style.fg_color);
      c.bg = color(style.bg_color);
      c.underline = style.underline;
      c.attrs = (style.bold ? Bold : 0) | (style.italic ? Italic : 0) |
                (style.inverse ? Inverse : 0) |
                (style.strikethrough ? Strike : 0) | (style.faint ? Faint : 0);
    }
    GhosttyCellContentTag content{};
    ok(ghostty_cell_get(raw, GHOSTTY_CELL_DATA_CONTENT_TAG, &content));
    if (content == GHOSTTY_CELL_CONTENT_BG_COLOR_PALETTE) {
      GhosttyColorPaletteIndex idx{};
      ok(ghostty_cell_get(raw, GHOSTTY_CELL_DATA_COLOR_PALETTE, &idx));
      c.bg = {ColorTag::Palette, idx};
    } else if (content == GHOSTTY_CELL_CONTENT_BG_COLOR_RGB) {
      GhosttyColorRgb rgb{};
      ok(ghostty_cell_get(raw, GHOSTTY_CELL_DATA_COLOR_RGB, &rgb));
      c.bg = {ColorTag::RGB, 0, rgb.r, rgb.g, rgb.b};
    }
    uint32_t glen = 0;
    ok(ghostty_render_state_row_cells_get(
        row_cells, GHOSTTY_RENDER_STATE_ROW_CELLS_DATA_GRAPHEMES_LEN, &glen));
    if (glen > 0) {
      c.grapheme.resize(glen);
      ok(ghostty_render_state_row_cells_get(
          row_cells, GHOSTTY_RENDER_STATE_ROW_CELLS_DATA_GRAPHEMES_BUF,
          c.grapheme.data()));
    }
    row.cells.push_back(std::move(c));
  }
  return row;
}
void Terminal::feed(std::span<const uint8_t> bytes) {
  if (!bytes.empty())
    touch_activity();
  for (const auto &rep : osc7501.feed(summary.session_id, bytes)) {
    apply_agent_report(rep);
    if (agent_status.take_changed())
      osc_updates.push_back(agent_status.status());
  }
  ghostty_terminal_vt_write(vt, bytes.data(), bytes.size());
}
void Terminal::release_render_hold() {
  if (!render_held_)
    return;
  GhosttyTerminalModeConfig mode{};
  mode.mode = GHOSTTY_MODE_SYNC_OUTPUT;
  mode.value = false;
  (void)ghostty_terminal_set(vt, GHOSTTY_TERMINAL_OPT_MODE, &mode);
  render_held_ = false;
  render_hold_started_ms_ = 0;
}
bool Terminal::is_render_held(uint64_t now_ms) {
  if (!render_held_)
    return false;
  if (render_hold_started_ms_ > 0 &&
      now_ms >= render_hold_started_ms_ + kSyncHoldTimeoutMs) {
    release_render_hold();
    return false;
  }
  return true;
}
std::optional<TerminalFrame> Terminal::capture(bool force) {
  if (force)
    release_render_hold();
  else if (is_render_held(steady_now_ms()))
    return {};
  ok(ghostty_render_state_update(render, vt));
  GhosttyRenderStateDirty dirty;
  ok(ghostty_render_state_get(render, GHOSTTY_RENDER_STATE_DATA_DIRTY, &dirty));
  GhosttyRenderStateCursor cur = GHOSTTY_INIT_SIZED(GhosttyRenderStateCursor);
  ok(ghostty_render_state_get(render, GHOSTTY_RENDER_STATE_DATA_CURSOR, &cur));
  Cursor cursor{cur.viewport_x, cur.viewport_y,
                cur.visible && cur.viewport_has_value,
                uint8_t(cur.visual_style)};
  if (dirty == GHOSTTY_RENDER_STATE_DIRTY_FALSE &&
      cursor.fields() == screen.cursor.fields() && signals.empty() &&
      summary.generation.value)
    return {};
  bool full = dirty == GHOSTTY_RENDER_STATE_DIRTY_FULL ||
              !summary.generation.value || screen.cols != summary.cols ||
              screen.rows != summary.rows;
  GhosttyTerminalScreen active;
  ok(ghostty_terminal_get(vt, GHOSTTY_TERMINAL_DATA_ACTIVE_SCREEN, &active));
  TerminalFrame delta{summary.session_id,
                      {++summary.generation.value},
                      full,
                      summary.cols,
                      summary.rows,
                      uint8_t(active),
                      cursor,
                      {}};
  auto prior = std::move(screen.changed);
  screen = delta;
  screen.is_full_snapshot = true;
  screen.changed = std::move(prior);
  screen.changed.resize(summary.rows);
  ok(ghostty_render_state_get(render, GHOSTTY_RENDER_STATE_DATA_ROW_ITERATOR,
                              &iter));
  if (full) {
    delta.changed.reserve(summary.rows);
    uint16_t y = 0;
    while (ghostty_render_state_row_iterator_next(iter)) {
      if (y >= summary.rows)
        break;
      auto row = read_render_row(y);
      screen.changed.at(y) = row;
      delta.changed.push_back(std::move(row));
      ++y;
    }
  } else {
    uint16_t y;
    while (ghostty_render_state_row_iterator_next_dirty(iter, &y)) {
      if (y >= summary.rows)
        continue;
      auto row = read_render_row(y);
      screen.changed.at(y) = row;
      delta.changed.push_back(std::move(row));
    }
  }
  ok(ghostty_render_state_clean(render));
  agent_status.observe_frame(screen);
  if (agent_status.status().state == AgentState::Working)
    submitted_agent_message = false;
  ring.push_back(delta);
  if (ring.size() > 32)
    ring.pop_front();
  return delta;
}
std::vector<TerminalSignal> Terminal::take_signals() {
  for (auto &s : signals)
    s.generation = summary.generation;
  return std::exchange(signals, {});
}
TerminalFrame Terminal::attach(Generation seen) const {
  if (!seen.value || seen > summary.generation ||
      seen.value + 1 < ring.front().generation.value)
    return screen;
  std::map<uint32_t, const Row *> latest;
  for (auto &d : ring)
    if (d.generation > seen) {
      if (d.is_full_snapshot)
        return screen;
      for (auto &row : d.changed)
        latest[row.y] = &row;
    }
  TerminalFrame out{
      summary.session_id, summary.generation,   false,         summary.cols,
      summary.rows,       screen.active_screen, screen.cursor, {}};
  for (auto [y, row] : latest)
    out.changed.push_back(*row);
  return out;
}
ScrollbackRows Terminal::history(const TerminalScrollbackRead &r) const {
  size_t n{};
  ok(ghostty_terminal_get(vt, GHOSTTY_TERMINAL_DATA_SCROLLBACK_ROWS, &n));
  ScrollbackRows out{summary.session_id, n, {}};
  size_t end = std::min(n, size_t(r.start_row) +
                               std::min(r.max_rows, 32768u / summary.cols));
  for (size_t y = r.start_row; y < end; ++y)
    out.rows.push_back(read_row(y, GHOSTTY_POINT_TAG_HISTORY));
  return out;
}
void Terminal::resize(const TerminalResize &r) {
  dimensions(r.cols, r.rows);
  if (master.fd < 0)
    throw Problem(ErrorCode::Invalid, "terminal closed");
  winsize w{
      .ws_row = r.rows,
      .ws_col = r.cols,
      .ws_xpixel = uint16_t(std::min(65535u, unsigned(r.cols) * r.cell_w_px)),
      .ws_ypixel = uint16_t(std::min(65535u, unsigned(r.rows) * r.cell_h_px))};
  sys_check(ioctl(master.fd, TIOCSWINSZ, &w) == 0, "resize PTY");
  ok(ghostty_terminal_resize(vt, r.cols, r.rows, r.cell_w_px, r.cell_h_px));
  summary.cols = r.cols;
  summary.rows = r.rows;
}
void Terminal::queue(std::string_view s) {
  if (!summary.alive || master.fd < 0)
    throw Problem(ErrorCode::Invalid, "terminal closed");
  if (s.size() > 1024 * 1024 - input.size())
    throw Problem(ErrorCode::Limit, "terminal input queue full");
  if (!s.empty()) {
    last_input = summary.generation;
    touch_activity();
  }
  input.append(s);
}

void Terminal::submit_agent(const AgentSubmit &req) {
  auto refuse = [] {
    throw Problem(ErrorCode::Invalid, "agent is not ready");
  };
  const auto &status = current_agent_status();
  GhosttyTerminalModeConfig mode{};
  mode.mode = GHOSTTY_MODE_BRACKETED_PASTE;
  if (req.session_id != summary.session_id || !summary.alive || master.fd < 0 ||
      !valid_agent_text(req.text) || req.generation != summary.generation ||
      last_input == summary.generation || submitted_agent_message ||
      !input.empty() || render_held_ || status.state != AgentState::Idle ||
      status.harness != req.harness || question_pending(status) ||
      (!status.external_session_id.empty() &&
       status.external_session_id != req.external_session_id) ||
      ghostty_terminal_get(vt, GHOSTTY_TERMINAL_DATA_MODE, &mode) != GHOSTTY_SUCCESS ||
      !mode.value || !empty_agent_prompt(screen, req.harness))
    refuse();

  auto foreground = inspect_pty_foreground(pid);
  if (foreground.pid != pid || foreground.harness != req.harness ||
      (!foreground.external_session_id.empty() &&
       foreground.external_session_id != req.external_session_id))
    refuse();

  // One nonblocking write, from the PTY owner. Never append a delayed Enter,
  // queue a remainder, or let text fall through to a parent shell. Require a
  // direct native session leader and no unread UI transition at the last check.
  std::string payload = "\x1b[200~" + req.text + "\x1b[201~\r";
  int pending = 0;
  if (!direct_agent(pid, req.harness) || tcgetpgrp(master.fd) != pid ||
      ioctl(master.fd, FIONREAD, &pending) != 0 || pending)
    refuse();
  auto size = write(master.fd, payload.data(), payload.size());
  if (size <= 0)
    refuse();
  // The round latch guards this write. Keep last_input exclusively for
  // unobserved ordinary input: an entire OSC round may produce no new frame.
  submitted_agent_message = true;
  touch_activity();
  if (size_t(size) != payload.size())
    throw Problem(ErrorCode::Io, "partial agent submission");
}
void Terminal::flush() {
  if (input.empty())
    return;
  auto n = write(master.fd, input.data(), input.size());
  if (n < 0 && (errno == EAGAIN || errno == EINTR))
    return;
  if (n < 0 && errno == EIO) {
    input.clear();
    return;
  }
  sys_check(n >= 0, "PTY write");
  input.erase(0, n);
}
void Terminal::key(const TerminalKeyEvent &k) {
  if (k.key > GHOSTTY_KEY_PASTE || k.action > 2 || !valid_utf8(k.utf8) ||
      k.utf8.size() > 4096)
    throw Problem(ErrorCode::Invalid, "invalid key event");
  ghostty_key_encoder_setopt_from_terminal(encoder, vt);
  ghostty_key_event_set_key(event, static_cast<GhosttyKey>(k.key));
  ghostty_key_event_set_action(event, static_cast<GhosttyKeyAction>(k.action));
  ghostty_key_event_set_mods(event, k.mods);
  ghostty_key_event_set_consumed_mods(event, 0);
  uint32_t unshifted = 0;
  if (!k.utf8.empty()) {
    unsigned char c0 = static_cast<unsigned char>(k.utf8[0]);
    if (c0 < 0x80) {
      unshifted = (c0 >= 'A' && c0 <= 'Z') ? uint32_t(c0 - 'A' + 'a') : c0;
    } else if ((c0 & 0xE0) == 0xC0 && k.utf8.size() >= 2) {
      unshifted = ((c0 & 0x1F) << 6) | (static_cast<unsigned char>(k.utf8[1]) & 0x3F);
    } else if ((c0 & 0xF0) == 0xE0 && k.utf8.size() >= 3) {
      unshifted = ((c0 & 0x0F) << 12) |
                  ((static_cast<unsigned char>(k.utf8[1]) & 0x3F) << 6) |
                  (static_cast<unsigned char>(k.utf8[2]) & 0x3F);
    } else if ((c0 & 0xF8) == 0xF0 && k.utf8.size() >= 4) {
      unshifted = ((c0 & 0x07) << 18) |
                  ((static_cast<unsigned char>(k.utf8[1]) & 0x3F) << 12) |
                  ((static_cast<unsigned char>(k.utf8[2]) & 0x3F) << 6) |
                  (static_cast<unsigned char>(k.utf8[3]) & 0x3F);
    }
  } else if (k.key >= GHOSTTY_KEY_A && k.key <= GHOSTTY_KEY_Z) {
    unshifted = uint32_t('a' + (k.key - GHOSTTY_KEY_A));
  }
  ghostty_key_event_set_unshifted_codepoint(event, unshifted);
  const bool suppress_text =
      (k.mods & (GHOSTTY_MODS_CTRL | GHOSTTY_MODS_SUPER)) != 0;
  ghostty_key_event_set_utf8(
      event, (suppress_text || k.utf8.empty()) ? nullptr : k.utf8.data(),
      suppress_text ? 0 : k.utf8.size());
  size_t count{};
  char small[128];
  auto result =
      ghostty_key_encoder_encode(encoder, event, small, sizeof small, &count);
  if (result == GHOSTTY_OUT_OF_SPACE) {
    std::string data(count, '\0');
    ok(ghostty_key_encoder_encode(encoder, event, data.data(), count, &count));
    queue(data);
  } else {
    ok(result);
    queue({small, count});
  }
}
void Terminal::paste(std::string text) {
  if (text.empty())
    return;
  if (text.size() > 1024 * 1024 || !valid_utf8(text))
    throw Problem(ErrorCode::Invalid, "invalid paste text");
  const GhosttyString mime{reinterpret_cast<const uint8_t *>("text/plain"), 10};
  GhosttyPaste gp = GHOSTTY_INIT_SIZED(GhosttyPaste);
  gp.location = GHOSTTY_CLIPBOARD_LOCATION_STANDARD;
  gp.source = GHOSTTY_PASTE_SOURCE_TEXT;
  gp.mimes = &mime;
  gp.mimes_len = 1;
  gp.reader = {
      [](void *ud, GhosttyString, GhosttyWriter writer) -> bool {
        auto *s = static_cast<const std::string *>(ud);
        if (s->empty())
          return true;
        return writer.write(writer.userdata,
                            reinterpret_cast<const uint8_t *>(s->data()),
                            s->size());
      },
      &text,
  };
  gp.allow_unsafe = true;
  bool written = false;
  ok(ghostty_terminal_paste(vt, &gp, &written));
  touch_activity();
}
} // namespace side2
