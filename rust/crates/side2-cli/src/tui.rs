//! Lean rescue console TUI (`side2` / `side2d tui` / `side2d ui --tui`).
//!
//! Matches `tests/tui_test.py`:
//! - `--help` prints `"SIDE2 Console TUI"`
//! - Strict `--host <peer>` binding via `FleetBind` (exits 1 with error on stderr and
//!   zero stdout if unknown; never falls back to local)
//! - Raw termios + alt-screen + clean restore (including `O_NONBLOCK` and `TERM=linux` clear)
//! - Sidebar (`SPACES @<host>`), space/tab navigation, live PTY I/O, `[NO-RESIZE]`/`[RO]`
//! - `Ctrl+]` (`0x1d`) commands: `p`/`n` tab, `P`/`N` space, `b` sidebar, `?` help overlay
//!   (`"SIDE2 TUI Shortcuts"`, dismissed by any key), `d`/`q` clean detach (exit 0).

use std::collections::BTreeMap;
use std::io::{self, Write};
use std::os::fd::{AsRawFd, RawFd};
use std::path::PathBuf;
use std::sync::atomic::{AtomicBool, AtomicI32, Ordering};
use std::sync::Mutex;
use std::time::{Duration, Instant};

use side2_core::{default_socket, flatten_tab_nodes};
use side2_net::unix_io::set_nonblock;
use side2_proto::{
    decode, encode, payload_size, ErrorResponse, FleetBind, Hello, Message, Packet, PaneKind,
    Problem, RequestId, Row, SessionId, SpaceId, SpaceSelect, TabId, TabSelect,
    TerminalAttach, TerminalDetach, TerminalFrame, TerminalInputBytes, TerminalList,
    TerminalResize, TerminalScrollbackRead, TerminalSummary, WireBytes, WorkspaceGet,
    WorkspaceState, PROTOCOL_VERSION,
};

use crate::ipc_client::{connect_unix_local, IpcClient};

static WINCH_FLAG: AtomicBool = AtomicBool::new(false);

extern "C" fn on_sigwinch(_: libc::c_int) {
    WINCH_FLAG.store(true, Ordering::SeqCst);
}

/// Signal that asked the TUI to stop, or 0. The main loop sees it after
/// `poll` is interrupted and leaves through the normal path, so the terminal
/// is put back the same way as on a detach.
static EXIT_SIGNAL: AtomicI32 = AtomicI32::new(0);

extern "C" fn on_exit_signal(sig: libc::c_int) {
    EXIT_SIGNAL.store(sig, Ordering::SeqCst);
}

/// Terminal state to put back when the TUI ends.
#[derive(Clone, Copy)]
struct SavedTty {
    fd: RawFd,
    termios: libc::termios,
    flags: libc::c_int,
    is_linux_term: bool,
}

/// Set while the terminal is in raw mode on the alternate screen. The panic
/// hook reads it: release builds abort on panic, so `Drop` never runs there.
static SAVED_TTY: Mutex<Option<SavedTty>> = Mutex::new(None);

/// Put the terminal back. Does nothing if it was already restored.
fn restore_tty() {
    let saved = match SAVED_TTY.lock() {
        Ok(mut slot) => slot.take(),
        Err(poisoned) => poisoned.into_inner().take(),
    };
    let Some(saved) = saved else {
        return;
    };
    unsafe {
        let _ = libc::tcsetattr(saved.fd, libc::TCSANOW, &saved.termios);
        if saved.flags >= 0 {
            let _ = libc::fcntl(saved.fd, libc::F_SETFL, saved.flags);
        }
    }
    let mut out = io::stdout().lock();
    let _ = out.write_all(b"\x1b[?25h\x1b[0m\x1b[?1049l");
    if saved.is_linux_term {
        let _ = out.write_all(b"\x1b[2J\x1b[H");
    }
    let _ = out.flush();
}

/// A key in scroll or sidebar mode. Arrow and paging keys arrive as escape
/// sequences, which must not be read as a bare Escape followed by letters.
#[derive(Debug, Clone, Copy, PartialEq, Eq)]
enum NavKey {
    Byte(u8),
    Escape,
    Up,
    Down,
    PageUp,
    PageDown,
    Home,
    End,
    /// An escape sequence with no meaning here.
    Ignored,
}

/// Read one key from the start of `buf`, returning it and its length in
/// bytes. `buf` must not be empty. An Escape that ends the buffer is the
/// Escape key: terminals send a sequence in one write.
fn parse_nav_key(buf: &[u8]) -> (NavKey, usize) {
    if buf[0] != 0x1b {
        return (NavKey::Byte(buf[0]), 1);
    }
    match buf.get(1) {
        None => (NavKey::Escape, 1),
        Some(b'[') => {
            // CSI: parameter and intermediate bytes, then one final byte.
            let mut end = 2;
            while end < buf.len() && !(0x40..=0x7e).contains(&buf[end]) {
                end += 1;
            }
            if end >= buf.len() {
                return (NavKey::Ignored, buf.len());
            }
            let key = match (&buf[2..end], buf[end]) {
                (b"", b'A') => NavKey::Up,
                (b"", b'B') => NavKey::Down,
                (b"", b'H') | (b"1", b'~') | (b"7", b'~') => NavKey::Home,
                (b"", b'F') | (b"4", b'~') | (b"8", b'~') => NavKey::End,
                (b"5", b'~') => NavKey::PageUp,
                (b"6", b'~') => NavKey::PageDown,
                _ => NavKey::Ignored,
            };
            (key, end + 1)
        }
        Some(b'O') => match buf.get(2) {
            Some(b'A') => (NavKey::Up, 3),
            Some(b'B') => (NavKey::Down, 3),
            Some(b'H') => (NavKey::Home, 3),
            Some(b'F') => (NavKey::End, 3),
            Some(_) => (NavKey::Ignored, 3),
            None => (NavKey::Ignored, 2),
        },
        // Alt+key: Escape, then the key on its own.
        Some(_) => (NavKey::Escape, 1),
    }
}

/// The request for the newest scrollback rows of a terminal `cols` wide that
/// has `total` rows of history. The server returns at most 32768 cells a
/// read, counted from `start_row`, so the read has to start near the end.
fn scroll_tail_request(total: u64, cols: u16) -> (u32, u32) {
    let per_read = (32768 / u64::from(cols.max(1))).max(1);
    let start = total.saturating_sub(per_read).min(u64::from(u32::MAX));
    (start as u32, per_read as u32)
}

fn tui_help() -> &'static str {
    "SIDE2 Console TUI — terminal rescue client for side2d\n\
Usage: side2d tui [options]\n\
  --socket PATH      Daemon IPC socket path\n\
  --host PEER        Bind to remote fleet peer (strict; fails if unknown)\n\
  --session ID       Attach directly to terminal session ID\n\
  --readonly, -r     Read-only mode (no PTY input or workspace mutations)\n\
  --no-resize        Do not resize remote PTY to fit terminal window\n\
  --ascii            Use plain ASCII borders instead of Unicode box drawing\n\
  --help, -h         Show this help text\n\
\n\
Keybindings (prefix Ctrl+]):\n\
  n / p   Next / previous tab\n\
  N / P   Next / previous space\n\
  b       Toggle spaces sidebar\n\
  s       Focus the sidebar (j/k or arrows, Enter to open, Esc to leave)\n\
  [       Scroll back (j/k, arrows, PgUp/PgDn, g/G; q or Esc returns)\n\
  ?       Toggle shortcuts help overlay\n\
  d / q   Detach cleanly\n"
}

struct TermGuard;

impl TermGuard {
    fn enter(fd: RawFd) -> Option<Self> {
        let mut orig: libc::termios = unsafe { std::mem::zeroed() };
        if unsafe { libc::tcgetattr(fd, &mut orig) } != 0 {
            return None;
        }
        let orig_flags = unsafe { libc::fcntl(fd, libc::F_GETFL) };
        let mut raw = orig;
        unsafe { libc::cfmakeraw(&mut raw) };
        if unsafe { libc::tcsetattr(fd, libc::TCSANOW, &raw) } != 0 {
            return None;
        }
        let _ = set_nonblock(fd);
        let is_linux_term = std::env::var("TERM")
            .map(|t| t == "linux")
            .unwrap_or(false);
        if let Ok(mut slot) = SAVED_TTY.lock() {
            *slot = Some(SavedTty {
                fd,
                termios: orig,
                flags: orig_flags,
                is_linux_term,
            });
        }
        let mut out = io::stdout().lock();
        let _ = out.write_all(b"\x1b[?1049h\x1b[?25l\x1b[2J\x1b[H");
        let _ = out.flush();
        Some(Self)
    }
}

impl Drop for TermGuard {
    fn drop(&mut self) {
        restore_tty();
    }
}

fn query_winsize(fd: RawFd) -> (u16, u16) {
    let mut ws: libc::winsize = unsafe { std::mem::zeroed() };
    if unsafe { libc::ioctl(fd, libc::TIOCGWINSZ, &mut ws) } == 0
        && ws.ws_col >= 20
        && ws.ws_row >= 6
    {
        return (ws.ws_col, ws.ws_row);
    }
    (80, 24)
}

fn row_text(row: &Row) -> String {
    let mut s = String::new();
    for c in &row.cells {
        if c.wide == 2 {
            continue;
        }
        if c.grapheme.is_empty() {
            s.push(' ');
        } else {
            for &cp in &c.grapheme {
                if let Some(ch) = char::from_u32(cp) {
                    s.push(ch);
                }
            }
        }
    }
    s
}

fn truncate_chars(s: &str, max_cols: usize) -> String {
    let mut out = String::new();
    let mut n = 0usize;
    for ch in s.chars() {
        if n >= max_cols {
            break;
        }
        if ch.is_control() {
            out.push(' ');
        } else {
            out.push(ch);
        }
        n += 1;
    }
    while n < max_cols {
        out.push(' ');
        n += 1;
    }
    out
}

enum SidebarEntry {
    Space(SpaceId),
    Tab(SpaceId, TabId),
}

struct TuiState {
    host_label: String,
    readonly: bool,
    no_resize: bool,
    ascii: bool,
    show_sidebar: bool,
    sidebar_focus: bool,
    sidebar_cursor: usize,
    scroll_mode: bool,
    scroll_want_top: bool,
    scroll_offset: usize,
    scroll_total: usize,
    scroll_rows: Vec<String>,
    /// A read that only asks for the history length is outstanding.
    scroll_probe: bool,
    notice: Option<(String, Instant)>,
    show_help: bool,
    prefix_pending: bool,
    cols: u16,
    rows: u16,
    workspace: WorkspaceState,
    terminals: BTreeMap<SessionId, TerminalSummary>,
    active_space: SpaceId,
    active_tab: TabId,
    active_session: Option<SessionId>,
    screen_rows: Vec<Row>,
    screen_cols: u16,
    screen_height: u16,
    next_req_id: u64,
}

impl TuiState {
    fn tabs_in_space(&self, sp_id: SpaceId) -> Vec<TabId> {
        if let Some(sp) = self.workspace.spaces.iter().find(|s| s.space_id == sp_id) {
            if !sp.tab_order.is_empty() {
                return sp.tab_order.clone();
            }
        }
        self.workspace
            .tabs
            .iter()
            .filter(|t| t.space_id == sp_id)
            .map(|t| t.tab_id)
            .collect()
    }

    fn tab_session(&self, tid: TabId) -> Option<SessionId> {
        let tab = self.workspace.tabs.iter().find(|t| t.tab_id == tid)?;
        let mut flat = tab.clone();
        flatten_tab_nodes(&mut flat);
        let idx = (flat.active_leaf as usize).min(flat.nodes.len().saturating_sub(1));
        flat.nodes
            .get(idx)
            .filter(|n| n.kind == PaneKind::Terminal && n.session_id.0 != 0)
            .map(|n| n.session_id)
            .or_else(|| {
                flat.nodes
                    .iter()
                    .find(|n| n.kind == PaneKind::Terminal && n.session_id.0 != 0)
                    .map(|n| n.session_id)
            })
    }

    fn pick_initial_target(&mut self, explicit_sid: Option<SessionId>) {
        if let Some(sid) = explicit_sid {
            self.active_session = Some(sid);
            for t in &self.workspace.tabs {
                let mut flat = t.clone();
                flatten_tab_nodes(&mut flat);
                if flat.nodes.iter().any(|n| n.session_id == sid) {
                    self.active_tab = t.tab_id;
                    self.active_space = t.space_id;
                    return;
                }
            }
            return;
        }
        let sp = self
            .workspace
            .spaces
            .iter()
            .find(|s| s.space_id == self.workspace.active_space_id)
            .or_else(|| self.workspace.spaces.first());
        if let Some(sp) = sp {
            self.active_space = sp.space_id;
            let tid = if sp.active_tab_id.0 != 0 {
                sp.active_tab_id
            } else {
                self.tabs_in_space(sp.space_id)
                    .first()
                    .copied()
                    .unwrap_or(TabId(0))
            };
            self.active_tab = tid;
            if tid.0 != 0 {
                self.active_session = self.tab_session(tid);
            }
        }
        if self.active_session.is_none() {
            self.active_session = self.terminals.keys().next().copied();
        }
    }

    fn apply_frame(&mut self, frame: &TerminalFrame) {
        if self.active_session != Some(frame.session_id) {
            return;
        }
        self.screen_cols = frame.cols;
        self.screen_height = frame.rows;
        if frame.is_full_snapshot || self.screen_rows.len() != frame.rows as usize {
            self.screen_rows = (0..frame.rows)
                .map(|r| Row {
                    y: r as u32,
                    cells: Vec::new(),
                })
                .collect();
        }
        for row in &frame.changed {
            let idx = row.y as usize;
            if idx < self.screen_rows.len() {
                self.screen_rows[idx] = row.clone();
            }
        }
    }

    fn pane_dims(&self) -> (u16, u16) {
        let side_w: u16 = if self.show_sidebar && self.cols >= 40 {
            24
        } else {
            0
        };
        let pane_w = self.cols.saturating_sub(side_w).max(10);
        let pane_h = self.rows.saturating_sub(1).max(3);
        (pane_w, pane_h)
    }

    fn sidebar_entries(&self) -> Vec<SidebarEntry> {
        let mut out = Vec::new();
        for sp in &self.workspace.spaces {
            out.push(SidebarEntry::Space(sp.space_id));
            for tid in self.tabs_in_space(sp.space_id) {
                if self.workspace.tabs.iter().any(|t| t.tab_id == tid) {
                    out.push(SidebarEntry::Tab(sp.space_id, tid));
                }
            }
        }
        out
    }

    fn set_notice(&mut self, msg: impl Into<String>) {
        self.notice = Some((msg.into(), Instant::now() + Duration::from_millis(2500)));
    }

    fn render(&self) {
        let mut buf = String::with_capacity(4096);
        let side_w: usize = if self.show_sidebar && self.cols >= 40 {
            24
        } else {
            0
        };
        let total_w = self.cols as usize;
        let total_h = self.rows as usize;
        let body_h = total_h.saturating_sub(1);
        let pane_w = total_w.saturating_sub(side_w);
        let vbar = if self.ascii { '|' } else { '│' };

        // Build sidebar lines
        let mut side_lines: Vec<String> = Vec::with_capacity(body_h);
        if side_w > 0 {
            let inner = side_w.saturating_sub(1);
            side_lines.push(truncate_chars(&format!(" SPACES @{}", self.host_label), inner));
            let mut idx = 0usize;
            for sp in &self.workspace.spaces {
                let sel = self.sidebar_focus && idx == self.sidebar_cursor;
                let mark = if sel {
                    '@'
                } else if sp.space_id == self.active_space {
                    '>'
                } else {
                    ' '
                };
                side_lines.push(truncate_chars(&format!("{mark} {}", sp.name), inner));
                idx += 1;
                for tid in self.tabs_in_space(sp.space_id) {
                    if let Some(tab) = self.workspace.tabs.iter().find(|t| t.tab_id == tid) {
                        let tsel = self.sidebar_focus && idx == self.sidebar_cursor;
                        let tmark = if tsel {
                            '@'
                        } else if tab.tab_id == self.active_tab {
                            '*'
                        } else {
                            '-'
                        };
                        side_lines.push(truncate_chars(&format!("  {tmark} {}", tab.title), inner));
                        idx += 1;
                    }
                }
            }
            while side_lines.len() < body_h {
                side_lines.push(" ".repeat(inner));
            }
        }

        // Compose visible pane rows (scrollback + live or live only)
        let mut combined: Vec<String> = Vec::new();
        if self.scroll_mode {
            combined.extend(self.scroll_rows.iter().cloned());
            for row in &self.screen_rows {
                combined.push(row_text(row));
            }
        }
        let scroll_start = if self.scroll_mode {
            let total_lines = combined.len();
            let live_top = total_lines.saturating_sub(body_h);
            live_top.saturating_sub(self.scroll_offset.min(live_top))
        } else {
            0
        };

        buf.push_str("\x1b[?2026h\x1b[H\x1b[0m");
        for r in 0..body_h {
            buf.push_str(&format!("\x1b[{};1H", r + 1));
            if side_w > 0 {
                buf.push_str(&side_lines[r]);
                buf.push(vbar);
            }
            let text = if self.scroll_mode {
                combined.get(scroll_start + r).cloned().unwrap_or_default()
            } else {
                self.screen_rows
                    .get(r)
                    .map(row_text)
                    .unwrap_or_default()
            };
            buf.push_str(&truncate_chars(&text, pane_w));
        }

        // Status bar on bottom row
        let now = Instant::now();
        let active_notice = self
            .notice
            .as_ref()
            .filter(|(_, until)| now < *until)
            .map(|(msg, _)| msg.as_str());
        let status = if let Some(msg) = active_notice {
            format!(" {msg}")
        } else {
            let sp_name = self
                .workspace
                .spaces
                .iter()
                .find(|s| s.space_id == self.active_space)
                .map(|s| s.name.as_str())
                .unwrap_or("local");
            let tab_title = self
                .workspace
                .tabs
                .iter()
                .find(|t| t.tab_id == self.active_tab)
                .map(|t| t.title.as_str())
                .unwrap_or("terminal");
            let mut left = format!(" [SIDE2] {} > {} > {}", self.host_label, sp_name, tab_title);
            if let Some(sid) = self.active_session {
                left.push_str(&format!(" (#{})", sid.0));
            }
            if self.prefix_pending {
                left.push_str("  [PREFIX ^]]");
            } else if self.scroll_mode {
                left.push_str(&format!(
                    "  [SCROLL +{}/{} q=live]",
                    self.scroll_offset, self.scroll_total
                ));
            } else if self.sidebar_focus {
                left.push_str("  [SIDEBAR j/k Enter Esc]");
            }
            if self.no_resize {
                left.push_str(" [NO-RESIZE]");
            }
            if self.readonly {
                left.push_str(" [RO]");
            }
            left
        };
        buf.push_str(&format!(
            "\x1b[{};1H\x1b[7m{}\x1b[0m",
            total_h,
            truncate_chars(&status, total_w)
        ));

        // Help overlay
        if self.show_help {
            let lines = [
                " SIDE2 TUI Shortcuts ",
                "---------------------",
                " Ctrl+] n / p : Next / Prev tab",
                " Ctrl+] N / P : Next / Prev space",
                " Ctrl+] b / s : Toggle / focus sidebar",
                " Ctrl+] [     : Scrollback mode",
                " Ctrl+] R     : Toggle PTY resize",
                " Ctrl+] ?     : Toggle help",
                " Ctrl+] d / q : Detach cleanly",
                " (Press any key to close)",
            ];
            let box_w = 40usize.min(total_w.saturating_sub(2));
            let start_r = (total_h.saturating_sub(lines.len() + 2)) / 2 + 1;
            let start_c = (total_w.saturating_sub(box_w + 2)) / 2 + 1;
            let hch = if self.ascii { '-' } else { '─' };
            let top = format!("+{}+", hch.to_string().repeat(box_w));
            buf.push_str(&format!("\x1b[{start_r};{start_c}H\x1b[7m{top}"));
            for (idx, line) in lines.iter().enumerate() {
                buf.push_str(&format!(
                    "\x1b[{};{start_c}H|{}|",
                    start_r + 1 + idx,
                    truncate_chars(line, box_w)
                ));
            }
            buf.push_str(&format!(
                "\x1b[{};{start_c}H{top}\x1b[0m",
                start_r + 1 + lines.len()
            ));
        }

        buf.push_str("\x1b[?2026l");
        let mut out = io::stdout().lock();
        let _ = out.write_all(buf.as_bytes());
        let _ = out.flush();
    }
}

fn send_ipc_msg(fd: RawFd, state: &mut TuiState, msg: Message) {
    state.next_req_id += 1;
    let pkt = Packet {
        request_id: RequestId(state.next_req_id),
        message: msg,
    };
    if let Ok(bytes) = encode(&pkt) {
        let mut off = 0;
        while off < bytes.len() {
            let n = unsafe {
                libc::send(
                    fd,
                    bytes[off..].as_ptr().cast::<libc::c_void>(),
                    bytes.len() - off,
                    libc::MSG_NOSIGNAL,
                )
            };
            if n < 0 {
                let err = io::Error::last_os_error().raw_os_error().unwrap_or(0);
                if err == libc::EINTR || err == libc::EAGAIN || err == libc::EWOULDBLOCK {
                    continue;
                }
                break;
            }
            if n == 0 {
                break;
            }
            off += n as usize;
        }
    }
}

fn switch_session(fd: RawFd, state: &mut TuiState, new_sid: Option<SessionId>) {
    if state.active_session == new_sid {
        return;
    }
    if let Some(old) = state.active_session {
        send_ipc_msg(fd, state, Message::TerminalDetach(TerminalDetach { session_id: old }));
    }
    state.active_session = new_sid;
    state.screen_rows.clear();
    if let Some(sid) = new_sid {
        send_ipc_msg(
            fd,
            state,
            Message::TerminalAttach(TerminalAttach {
                session_id: sid,
                last_seen_generation: Default::default(),
            }),
        );
        if !state.no_resize && !state.readonly {
            let (pw, ph) = state.pane_dims();
            send_ipc_msg(
                fd,
                state,
                Message::TerminalResize(TerminalResize {
                    session_id: sid,
                    cols: pw,
                    rows: ph,
                    cell_w_px: 0,
                    cell_h_px: 0,
                }),
            );
        }
    }
}

pub fn run_tui_main(args: &[String]) -> i32 {
    match run_tui_inner(args) {
        Ok(code) => code,
        Err(e) => {
            eprintln!("side2 tui: {}", e.message);
            1
        }
    }
}

fn run_tui_inner(args: &[String]) -> Result<i32, Problem> {
    let mut sock_path = default_socket();
    let mut host = String::new();
    let mut explicit_sid: Option<SessionId> = None;
    let mut readonly = false;
    let mut no_resize = false;
    let mut ascii = false;

    let mut i = 1usize;
    while i < args.len() {
        let a = args[i].as_str();
        i += 1;
        match a {
            "--help" | "-h" => {
                print!("{}", tui_help());
                return Ok(0);
            }
            "--tui" => {}
            "--socket" if i < args.len() => {
                sock_path = PathBuf::from(&args[i]);
                i += 1;
            }
            "--host" if i < args.len() => {
                host = args[i].clone();
                i += 1;
            }
            "--session" if i < args.len() => {
                let id: u64 = args[i]
                    .parse()
                    .map_err(|_| Problem::invalid("invalid --session"))?;
                explicit_sid = Some(SessionId(id));
                i += 1;
            }
            "--readonly" | "-r" => readonly = true,
            "--no-resize" => no_resize = true,
            "--ascii" => ascii = true,
            _ => return Err(Problem::invalid(format!("unknown tui option: {a}"))),
        }
    }

    // Connect and handshake BEFORE entering alt-screen or emitting any stdout!
    let mut cli = IpcClient::connect(&sock_path, 5000)?;

    let host_label = if !host.is_empty() && host != "local" {
        match cli.call(
            Message::FleetBind(FleetBind {
                peer_id: host.clone(),
            }),
            5000,
        )? {
            Message::Ack(_) | Message::Welcome(_) => host.clone(),
            Message::ErrorResponse(ErrorResponse { message, .. }) => {
                return Err(Problem::missing(message));
            }
            _ => host.clone(),
        }
    } else {
        "local".to_string()
    };

    let _welcome = match cli.call(
        Message::Hello(Hello {
            version: PROTOCOL_VERSION,
            client_name: "side2-tui".into(),
        }),
        5000,
    )? {
        Message::Welcome(w) => w,
        _ => return Err(Problem::invalid("unexpected Hello reply")),
    };

    let workspace = match cli.call(Message::WorkspaceGet(WorkspaceGet {}), 5000)? {
        Message::WorkspaceState(ws) => ws,
        _ => WorkspaceState::default(),
    };
    let terminals_list = match cli.call(Message::TerminalList(TerminalList {}), 5000)? {
        Message::TerminalListing(l) => l.terminals,
        _ => Vec::new(),
    };

    // Switch IPC socket to non-blocking for interactive event loop
    let ipc_fd = cli.fd.as_raw_fd();
    side2_net::unix_io::set_socket_timeouts(ipc_fd, 0);
    let _ = set_nonblock(ipc_fd);

    let stdin_fd = libc::STDIN_FILENO;
    let _guard = TermGuard::enter(stdin_fd);

    unsafe {
        libc::signal(libc::SIGWINCH, on_sigwinch as *const () as libc::sighandler_t);
        for sig in [libc::SIGTERM, libc::SIGHUP, libc::SIGINT, libc::SIGQUIT] {
            libc::signal(sig, on_exit_signal as *const () as libc::sighandler_t);
        }
    }
    let previous_hook = std::panic::take_hook();
    std::panic::set_hook(Box::new(move |info| {
        restore_tty();
        previous_hook(info);
    }));

    let (cols, rows) = query_winsize(stdin_fd);
    let mut terminals = BTreeMap::new();
    for t in terminals_list {
        terminals.insert(t.session_id, t);
    }

    let mut state = TuiState {
        host_label,
        readonly,
        no_resize,
        ascii,
        show_sidebar: explicit_sid.is_none(),
        sidebar_focus: false,
        sidebar_cursor: 0,
        scroll_mode: false,
        scroll_want_top: false,
        scroll_offset: 0,
        scroll_total: 0,
        scroll_rows: Vec::new(),
        scroll_probe: false,
        notice: None,
        show_help: false,
        prefix_pending: false,
        cols,
        rows,
        workspace,
        terminals,
        active_space: SpaceId(0),
        active_tab: TabId(0),
        active_session: None,
        screen_rows: Vec::new(),
        screen_cols: 80,
        screen_height: 24,
        next_req_id: 100,
    };
    state.pick_initial_target(explicit_sid);
    if let Some(sid) = state.active_session {
        send_ipc_msg(
            ipc_fd,
            &mut state,
            Message::TerminalAttach(TerminalAttach {
                session_id: sid,
                last_seen_generation: Default::default(),
            }),
        );
        if !state.no_resize && !state.readonly {
            let (pw, ph) = state.pane_dims();
            send_ipc_msg(
                ipc_fd,
                &mut state,
                Message::TerminalResize(TerminalResize {
                    session_id: sid,
                    cols: pw,
                    rows: ph,
                    cell_w_px: 0,
                    cell_h_px: 0,
                }),
            );
        }
    }
    state.render();

    let mut rx_buf: Vec<u8> = Vec::new();
    let mut raw_buf = [0u8; 8192];
    let mut should_exit = false;

    while !should_exit {
        let sig = EXIT_SIGNAL.load(Ordering::SeqCst);
        if sig != 0 {
            return Ok(128 + sig);
        }
        if WINCH_FLAG.swap(false, Ordering::SeqCst) {
            let (c, r) = query_winsize(stdin_fd);
            state.cols = c;
            state.rows = r;
            if !state.no_resize && !state.readonly {
                if let Some(sid) = state.active_session {
                    let (pw, ph) = state.pane_dims();
                    send_ipc_msg(
                        ipc_fd,
                        &mut state,
                        Message::TerminalResize(TerminalResize {
                            session_id: sid,
                            cols: pw,
                            rows: ph,
                            cell_w_px: 0,
                            cell_h_px: 0,
                        }),
                    );
                }
            }
            state.render();
        }

        let mut pfds = [
            libc::pollfd {
                fd: stdin_fd,
                events: libc::POLLIN,
                revents: 0,
            },
            libc::pollfd {
                fd: ipc_fd,
                events: libc::POLLIN,
                revents: 0,
            },
        ];
        let prc = unsafe { libc::poll(pfds.as_mut_ptr(), 2, 100) };
        if prc < 0 {
            if io::Error::last_os_error().raw_os_error() == Some(libc::EINTR) {
                continue;
            }
            break;
        }
        let mut dirty = false;

        // Handle IPC messages from daemon
        if (pfds[1].revents & (libc::POLLIN | libc::POLLHUP | libc::POLLERR)) != 0 {
            loop {
                let n = unsafe {
                    libc::read(
                        ipc_fd,
                        raw_buf.as_mut_ptr().cast::<libc::c_void>(),
                        raw_buf.len(),
                    )
                };
                if n > 0 {
                    rx_buf.extend_from_slice(&raw_buf[..n as usize]);
                    continue;
                }
                if n == 0 {
                    should_exit = true;
                    break;
                }
                let err = io::Error::last_os_error().raw_os_error().unwrap_or(0);
                if err == libc::EINTR {
                    continue;
                }
                if err == libc::EAGAIN || err == libc::EWOULDBLOCK {
                    break;
                }
                should_exit = true;
                break;
            }
            while rx_buf.len() >= 4 {
                let Ok(plen) = payload_size(&rx_buf[..4]) else {
                    should_exit = true;
                    break;
                };
                let total = 4 + plen as usize;
                if rx_buf.len() < total {
                    break;
                }
                let frame_bytes: Vec<u8> = rx_buf.drain(..total).collect();
                if let Ok(pkt) = decode(&frame_bytes[4..]) {
                    match pkt.message {
                        Message::TerminalFrame(f) => {
                            state.apply_frame(&f);
                            dirty = true;
                        }
                        Message::ScrollbackRows(sb) => {
                            if state.active_session == Some(sb.session_id) && state.scroll_probe {
                                // The probe only asked how much history
                                // there is. Now read its newest rows.
                                state.scroll_probe = false;
                                state.scroll_total = sb.total as usize;
                                let (start_row, max_rows) =
                                    scroll_tail_request(sb.total, state.screen_cols);
                                send_ipc_msg(
                                    ipc_fd,
                                    &mut state,
                                    Message::TerminalScrollbackRead(TerminalScrollbackRead {
                                        session_id: sb.session_id,
                                        start_row,
                                        max_rows,
                                    }),
                                );
                            } else if state.active_session == Some(sb.session_id) {
                                state.scroll_total = sb.total as usize;
                                state.scroll_rows = sb.rows.iter().map(row_text).collect();
                                if state.scroll_mode {
                                    let max_off = state.scroll_rows.len();
                                    if state.scroll_want_top {
                                        state.scroll_offset = max_off;
                                    } else {
                                        state.scroll_offset = state.scroll_offset.min(max_off);
                                    }
                                }
                                dirty = true;
                            }
                        }
                        Message::WorkspaceState(ws) => {
                            state.workspace = ws;
                            dirty = true;
                        }
                        Message::WorkspaceStateUpdated(u) => {
                            state.workspace = u.state;
                            dirty = true;
                        }
                        Message::TerminalStatusUpdate(t) => {
                            if let Some(term) = state.terminals.get_mut(&t.session_id) {
                                term.alive = t.alive;
                                term.exit_status = t.exit_status;
                            }
                            dirty = true;
                        }
                        Message::TerminalExited(ex) => {
                            if let Some(t) = state.terminals.get_mut(&ex.session_id) {
                                t.alive = false;
                            }
                            dirty = true;
                        }
                        _ => {}
                    }
                }
            }
        }

        // Handle keyboard input
        if !should_exit && (pfds[0].revents & (libc::POLLIN | libc::POLLHUP)) != 0 {
            let n = unsafe {
                libc::read(
                    stdin_fd,
                    raw_buf.as_mut_ptr().cast::<libc::c_void>(),
                    raw_buf.len(),
                )
            };
            if n == 0 {
                should_exit = true;
            } else if n > 0 {
                let mut forward = Vec::new();
                let input = &raw_buf[..n as usize];
                let mut pos = 0usize;
                while pos < input.len() {
                    let b = input[pos];
                    pos += 1;
                    if state.show_help {
                        state.show_help = false;
                        state.prefix_pending = false;
                        dirty = true;
                        continue;
                    }
                    if state.scroll_mode && !state.prefix_pending {
                        let (key, used) = parse_nav_key(&input[pos - 1..]);
                        pos += used - 1;
                        let page = usize::from(state.pane_dims().1.max(2)) - 1;
                        match key {
                            NavKey::Byte(0x1d) => {
                                state.prefix_pending = true;
                                dirty = true;
                            }
                            NavKey::Byte(b'q') | NavKey::Escape => {
                                state.scroll_mode = false;
                                state.scroll_want_top = false;
                                state.scroll_offset = 0;
                                dirty = true;
                            }
                            NavKey::Byte(b'g') | NavKey::Home => {
                                state.scroll_want_top = true;
                                state.scroll_offset = state.scroll_rows.len();
                                dirty = true;
                            }
                            NavKey::Byte(b'G') | NavKey::End => {
                                state.scroll_want_top = false;
                                state.scroll_offset = 0;
                                dirty = true;
                            }
                            NavKey::Byte(b'k') | NavKey::Up => {
                                state.scroll_want_top = false;
                                state.scroll_offset = (state.scroll_offset + 1).min(state.scroll_rows.len());
                                dirty = true;
                            }
                            NavKey::Byte(b'j') | NavKey::Down => {
                                state.scroll_want_top = false;
                                state.scroll_offset = state.scroll_offset.saturating_sub(1);
                                dirty = true;
                            }
                            NavKey::PageUp | NavKey::Byte(0x02) => {
                                state.scroll_want_top = false;
                                state.scroll_offset =
                                    (state.scroll_offset + page).min(state.scroll_rows.len());
                                dirty = true;
                            }
                            NavKey::PageDown | NavKey::Byte(0x06) => {
                                state.scroll_want_top = false;
                                state.scroll_offset = state.scroll_offset.saturating_sub(page);
                                dirty = true;
                            }
                            _ => {}
                        }
                        continue;
                    }
                    if state.sidebar_focus && !state.prefix_pending {
                        let entries = state.sidebar_entries();
                        let (key, used) = parse_nav_key(&input[pos - 1..]);
                        pos += used - 1;
                        match key {
                            NavKey::Byte(0x1d) => {
                                state.prefix_pending = true;
                                dirty = true;
                            }
                            NavKey::Escape => {
                                state.sidebar_focus = false;
                                dirty = true;
                            }
                            NavKey::Byte(b'j') | NavKey::Down => {
                                if !entries.is_empty() {
                                    state.sidebar_cursor = (state.sidebar_cursor + 1) % entries.len();
                                    dirty = true;
                                }
                            }
                            NavKey::Byte(b'k') | NavKey::Up => {
                                if !entries.is_empty() {
                                    state.sidebar_cursor = (state.sidebar_cursor + entries.len() - 1) % entries.len();
                                    dirty = true;
                                }
                            }
                            NavKey::Byte(b'\r') | NavKey::Byte(b'\n') => {
                                if let Some(entry) = entries.get(state.sidebar_cursor) {
                                    match *entry {
                                        SidebarEntry::Space(sp_id) => {
                                            state.active_space = sp_id;
                                            let tabs = state.tabs_in_space(sp_id);
                                            if let Some(tid) = tabs.first().copied() {
                                                state.active_tab = tid;
                                                let new_sid = state.tab_session(tid);
                                                switch_session(ipc_fd, &mut state, new_sid);
                                            }
                                        }
                                        SidebarEntry::Tab(sp_id, tid) => {
                                            state.active_space = sp_id;
                                            state.active_tab = tid;
                                            if !state.readonly {
                                                send_ipc_msg(
                                                    ipc_fd,
                                                    &mut state,
                                                    Message::TabSelect(TabSelect {
                                                        space_id: sp_id,
                                                        tab_id: tid,
                                                    }),
                                                );
                                            }
                                            let new_sid = state.tab_session(tid);
                                            switch_session(ipc_fd, &mut state, new_sid);
                                        }
                                    }
                                }
                                state.sidebar_focus = false;
                                dirty = true;
                            }
                            _ => {}
                        }
                        continue;
                    }
                    if state.prefix_pending {
                        state.prefix_pending = false;
                        match b {
                            b'd' | b'q' => {
                                should_exit = true;
                                break;
                            }
                            b'b' => {
                                state.show_sidebar = !state.show_sidebar;
                                if !state.show_sidebar {
                                    state.sidebar_focus = false;
                                }
                                dirty = true;
                            }
                            b's' => {
                                state.show_sidebar = true;
                                state.sidebar_focus = true;
                                state.scroll_mode = false;
                                let entries = state.sidebar_entries();
                                if let Some(pos) = entries.iter().position(|e| {
                                    matches!(e, SidebarEntry::Tab(_, tid) if *tid == state.active_tab)
                                }) {
                                    state.sidebar_cursor = pos;
                                }
                                dirty = true;
                            }
                            b'[' => {
                                state.scroll_mode = true;
                                state.scroll_want_top = false;
                                state.sidebar_focus = false;
                                state.scroll_offset = 0;
                                state.scroll_rows.clear();
                                state.scroll_total = 0;
                                if let Some(sid) = state.active_session {
                                    send_ipc_msg(
                                        ipc_fd,
                                        &mut state,
                                        Message::TerminalScrollbackRead(TerminalScrollbackRead {
                                            session_id: sid,
                                            start_row: u32::MAX,
                                            max_rows: 0,
                                        }),
                                    );
                                    state.scroll_probe = true;
                                }
                                dirty = true;
                            }
                            b'R' => {
                                state.no_resize = !state.no_resize;
                                let msg = if state.no_resize {
                                    "PTY resize disabled (NO-RESIZE)"
                                } else {
                                    "PTY resize enabled"
                                };
                                state.set_notice(msg);
                                if !state.no_resize && !state.readonly {
                                    if let Some(sid) = state.active_session {
                                        let (pw, ph) = state.pane_dims();
                                        send_ipc_msg(
                                            ipc_fd,
                                            &mut state,
                                            Message::TerminalResize(TerminalResize {
                                                session_id: sid,
                                                cols: pw,
                                                rows: ph,
                                                cell_w_px: 0,
                                                cell_h_px: 0,
                                            }),
                                        );
                                    }
                                }
                                dirty = true;
                            }
                            b'c' => {
                                if state.readonly {
                                    state.set_notice("read-only mode");
                                    dirty = true;
                                }
                            }
                            b'?' => {
                                state.show_help = true;
                                dirty = true;
                            }
                            b'n' | b'p' => {
                                let tabs = state.tabs_in_space(state.active_space);
                                if !tabs.is_empty() {
                                    let cur = tabs
                                        .iter()
                                        .position(|&t| t == state.active_tab)
                                        .unwrap_or(0);
                                    let next_idx = if b == b'n' {
                                        (cur + 1) % tabs.len()
                                    } else {
                                        (cur + tabs.len() - 1) % tabs.len()
                                    };
                                    let new_tid = tabs[next_idx];
                                    state.active_tab = new_tid;
                                    if !state.readonly {
                                        let sp_id = state.active_space;
                                        send_ipc_msg(
                                            ipc_fd,
                                            &mut state,
                                            Message::TabSelect(TabSelect {
                                                space_id: sp_id,
                                                tab_id: new_tid,
                                            }),
                                        );
                                    }
                                    let new_sid = state.tab_session(new_tid);
                                    switch_session(ipc_fd, &mut state, new_sid);
                                    dirty = true;
                                }
                            }
                            b'N' | b'P' => {
                                let spaces = &state.workspace.spaces;
                                if !spaces.is_empty() {
                                    let cur = spaces
                                        .iter()
                                        .position(|s| s.space_id == state.active_space)
                                        .unwrap_or(0);
                                    let next_idx = if b == b'N' {
                                        (cur + 1) % spaces.len()
                                    } else {
                                        (cur + spaces.len() - 1) % spaces.len()
                                    };
                                    let sp = spaces[next_idx].clone();
                                    state.active_space = sp.space_id;
                                    let tabs = state.tabs_in_space(sp.space_id);
                                    let new_tid = if sp.active_tab_id.0 != 0 {
                                        sp.active_tab_id
                                    } else {
                                        tabs.first().copied().unwrap_or(TabId(0))
                                    };
                                    state.active_tab = new_tid;
                                    if !state.readonly {
                                        send_ipc_msg(
                                            ipc_fd,
                                            &mut state,
                                            Message::SpaceSelect(SpaceSelect {
                                                space_id: sp.space_id,
                                            }),
                                        );
                                    }
                                    let new_sid = state.tab_session(new_tid);
                                    switch_session(ipc_fd, &mut state, new_sid);
                                    dirty = true;
                                }
                            }
                            0x1d => {
                                if !state.readonly {
                                    forward.push(0x1d);
                                }
                            }
                            _ => {
                                dirty = true;
                            }
                        }
                    } else if b == 0x1d {
                        state.prefix_pending = true;
                        dirty = true;
                    } else if !state.readonly {
                        forward.push(b);
                    }
                }
                if !forward.is_empty() && !should_exit {
                    if let Some(sid) = state.active_session {
                        send_ipc_msg(
                            ipc_fd,
                            &mut state,
                            Message::TerminalInputBytes(TerminalInputBytes {
                                session_id: sid,
                                bytes: WireBytes(forward),
                            }),
                        );
                    }
                }
            }
        }

        if dirty && !should_exit {
            state.render();
        }
    }

    // Explicitly detach before TermGuard drops
    let _ = connect_unix_local; // silence any unused import if refactored
    Ok(0)
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn arrow_keys_are_not_read_as_escape() {
        assert_eq!(parse_nav_key(b"\x1b[A"), (NavKey::Up, 3));
        assert_eq!(parse_nav_key(b"\x1b[Bj"), (NavKey::Down, 3));
        assert_eq!(parse_nav_key(b"\x1bOA"), (NavKey::Up, 3));
        assert_eq!(parse_nav_key(b"\x1b[5~"), (NavKey::PageUp, 4));
        assert_eq!(parse_nav_key(b"\x1b[6~"), (NavKey::PageDown, 4));
        assert_eq!(parse_nav_key(b"\x1b[H"), (NavKey::Home, 3));
        assert_eq!(parse_nav_key(b"\x1b[4~"), (NavKey::End, 4));
        // Sequences with no meaning here are consumed whole.
        assert_eq!(parse_nav_key(b"\x1b[1;5Cq"), (NavKey::Ignored, 6));
        assert_eq!(parse_nav_key(b"\x1b[200~"), (NavKey::Ignored, 6));
        assert_eq!(parse_nav_key(b"\x1b[1;"), (NavKey::Ignored, 4));
    }

    #[test]
    fn a_lone_escape_is_the_escape_key() {
        assert_eq!(parse_nav_key(b"\x1b"), (NavKey::Escape, 1));
        assert_eq!(parse_nav_key(b"\x1bq"), (NavKey::Escape, 1));
        assert_eq!(parse_nav_key(b"q\x1b"), (NavKey::Byte(b'q'), 1));
    }

    #[test]
    fn scrollback_is_read_from_its_newest_rows() {
        // 80 columns: 409 rows fit in one read.
        assert_eq!(scroll_tail_request(100, 80), (0, 409));
        assert_eq!(scroll_tail_request(409, 80), (0, 409));
        assert_eq!(scroll_tail_request(5_000, 80), (4_591, 409));
        assert_eq!(scroll_tail_request(0, 80), (0, 409));
        assert_eq!(scroll_tail_request(10, 0), (0, 32768));
    }
}
