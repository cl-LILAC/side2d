//! Full PTY-backed `Terminal` integrating `libghostty-vt`, OSC 7501/133/9/BEL,
//! semantic command block anchors, scrollback history, 32-frame delta ring,
//! render hold timeout (350ms), and `AgentStatusTracker`.

use std::collections::{BTreeMap, VecDeque};
use std::ffi::{c_void, CString};
use std::os::fd::{AsRawFd, FromRawFd, OwnedFd, RawFd};
use std::path::Path;
use std::time::{Instant, SystemTime, UNIX_EPOCH};

use side2_proto::{
    valid_utf8, AgentReport, AgentState, AgentStatusUpdate, CommandBlockInfo, DaemonId, Generation,
    Problem, Row, ScrollbackRows, SessionId, SignalKind, TerminalBlocks, TerminalCreate,
    TerminalFrame, TerminalKeyEvent, TerminalResize, TerminalScrollbackRead, TerminalSignal,
    TerminalSummary,
};

use crate::agent_status::{AgentStatusTracker, Osc7501Scanner};
use crate::{VtAnchor, VtCallbacks, VtTerminal};

pub const SYNC_HOLD_TIMEOUT_MS: u64 = 350;

pub fn steady_now_ms() -> u64 {
    static START: std::sync::OnceLock<Instant> = std::sync::OnceLock::new();
    START.get_or_init(Instant::now).elapsed().as_millis() as u64
}

pub fn wall_now_ms() -> u64 {
    SystemTime::now()
        .duration_since(UNIX_EPOCH)
        .map(|d| d.as_millis() as u64)
        .unwrap_or(0)
}

struct CommandBlock {
    start: Generation,
    end: Generation,
    input_start: Option<Generation>,
    output_start: Option<Generation>,
    status: Option<i32>,
    complete: bool,
    screen: u8,
    anchor: Option<VtAnchor>,
}

/// Callback sink owned via `Box` so its address stays stable across moves of `Terminal`.
struct CallbackSink {
    session_id: SessionId,
    signals: Vec<TerminalSignal>,
    pending_prompts: Vec<(SignalKind, Option<i32>)>,
    pty_replies: Vec<u8>,
    reply_overflow: bool,
    render_held: bool,
    render_hold_started_ms: u64,
}

impl CallbackSink {
    fn new(session_id: SessionId) -> Self {
        Self {
            session_id,
            signals: Vec::new(),
            pending_prompts: Vec::new(),
            pty_replies: Vec::new(),
            reply_overflow: false,
            render_held: false,
            render_hold_started_ms: 0,
        }
    }
}

extern "C" fn cb_bell(ctx: *mut c_void) {
    let sink = unsafe { &mut *(ctx as *mut CallbackSink) };
    if sink.signals.len() < 256 {
        sink.signals.push(TerminalSignal {
            session_id: sink.session_id,
            generation: Generation(0),
            kind: SignalKind::Bell,
            exit_code: None,
            title: String::new(),
            body: String::new(),
        });
    }
}

extern "C" fn cb_notify(
    ctx: *mut c_void,
    title: *const u8,
    title_len: usize,
    body: *const u8,
    body_len: usize,
) {
    let sink = unsafe { &mut *(ctx as *mut CallbackSink) };
    if sink.signals.len() < 256 {
        let t = if !title.is_null() && title_len > 0 {
            let sl = unsafe { std::slice::from_raw_parts(title, title_len.min(4096)) };
            String::from_utf8_lossy(sl).into_owned()
        } else {
            String::new()
        };
        let b = if !body.is_null() && body_len > 0 {
            let sl = unsafe { std::slice::from_raw_parts(body, body_len.min(4096)) };
            String::from_utf8_lossy(sl).into_owned()
        } else {
            String::new()
        };
        sink.signals.push(TerminalSignal {
            session_id: sink.session_id,
            generation: Generation(0),
            kind: SignalKind::Notification,
            exit_code: None,
            title: t,
            body: b,
        });
    }
}

extern "C" fn cb_semantic_prompt(
    ctx: *mut c_void,
    kind: u8,
    has_exit_code: bool,
    exit_code: i32,
) {
    let sink = unsafe { &mut *(ctx as *mut CallbackSink) };
    let k = match kind {
        0 => SignalKind::PromptStart,
        1 => SignalKind::InputStart,
        2 => SignalKind::OutputStart,
        3 => SignalKind::CommandEnd,
        _ => return,
    };
    let status = if has_exit_code { Some(exit_code) } else { None };
    if sink.signals.len() < 256 {
        sink.signals.push(TerminalSignal {
            session_id: sink.session_id,
            generation: Generation(0),
            kind: k,
            exit_code: status,
            title: String::new(),
            body: String::new(),
        });
    }
    sink.pending_prompts.push((k, status));
}

extern "C" fn cb_write_pty(ctx: *mut c_void, bytes: *const u8, len: usize) {
    let sink = unsafe { &mut *(ctx as *mut CallbackSink) };
    if len > 1024 * 1024 - sink.pty_replies.len() {
        sink.reply_overflow = true;
    } else if !bytes.is_null() && len > 0 {
        let sl = unsafe { std::slice::from_raw_parts(bytes, len) };
        sink.pty_replies.extend_from_slice(sl);
    }
}

extern "C" fn cb_render_hold(ctx: *mut c_void, held: bool) {
    let sink = unsafe { &mut *(ctx as *mut CallbackSink) };
    sink.render_held = held;
    sink.render_hold_started_ms = if held { steady_now_ms() } else { 0 };
}

pub struct Terminal {
    vt: VtTerminal,
    sink: Box<CallbackSink>,
    screen: TerminalFrame,
    ring: VecDeque<TerminalFrame>,
    osc7501: Osc7501Scanner,
    agent_status: AgentStatusTracker,
    commands: VecDeque<CommandBlock>,
    input: Vec<u8>,
    last_input: Generation,
    submitted_agent_message: bool,
    osc_updates: Vec<AgentStatusUpdate>,
    pub summary: TerminalSummary,
    pub created_at_ms: u64,
    pub last_activity_ms: u64,
    pub attention: bool,
    pub unread: bool,
    pub master: Option<OwnedFd>,
    pub pid: libc::pid_t,
}

impl Terminal {
    pub fn spawn(
        id: SessionId,
        args: &TerminalCreate,
        daemon: DaemonId,
        socket_path: &str,
    ) -> Result<Self, Problem> {
        if args.cols == 0
            || args.rows == 0
            || args.cols > 512
            || args.rows > 512
            || (args.cols as u32) * (args.rows as u32) > 32768
        {
            return Err(Problem::limit("invalid terminal dimensions"));
        }

        let mut argv = args.argv.clone();
        if argv.is_empty() {
            let shell = std::env::var("SHELL")
                .ok()
                .filter(|s| !s.is_empty())
                .unwrap_or_else(|| "/bin/sh".into());
            argv.push(shell);
        }
        if argv.len() > 256 || argv[0].is_empty() || args.cwd.as_bytes().contains(&0) {
            return Err(Problem::invalid("invalid terminal command"));
        }
        let mut c_argv: Vec<CString> = Vec::with_capacity(argv.len());
        for a in &argv {
            c_argv.push(
                CString::new(a.as_str()).map_err(|_| Problem::invalid("NUL in argument"))?,
            );
        }
        let c_cwd = if args.cwd.is_empty() {
            None
        } else {
            Some(CString::new(args.cwd.as_str()).map_err(|_| Problem::invalid("NUL in cwd"))?)
        };
        let c_sid = CString::new(id.0.to_string()).unwrap();
        let c_did = CString::new(daemon.0.to_string()).unwrap();
        let c_sock = CString::new(socket_path).map_err(|_| Problem::invalid("NUL in socket"))?;
        let k_sid = CString::new("SIDE2_SESSION_ID").unwrap();
        let k_did = CString::new("SIDE2_DAEMON_ID").unwrap();
        let k_sock = CString::new("SIDE2_SOCKET").unwrap();
        let k_term = CString::new("TERM").unwrap();
        let v_term = CString::new("xterm-256color").unwrap();

        let mut agent_status = AgentStatusTracker::new(id);
        let exe_name = argv[0].rsplit('/').next().unwrap_or(&argv[0]);
        if exe_name.contains("claude") {
            agent_status.set_identity("claude", "");
        } else if exe_name.contains("codex") {
            agent_status.set_identity("codex", "");
        } else if exe_name == "agy" || exe_name.contains("antigravity") {
            agent_status.set_identity("agy", "");
        }

        let mut vt = VtTerminal::new(id, args.cols, args.rows)?;
        let mut sink = Box::new(CallbackSink::new(id));
        let sink_ptr = (&mut *sink as *mut CallbackSink).cast::<c_void>();
        vt.set_callbacks(VtCallbacks {
            ctx: sink_ptr,
            bell: Some(cb_bell),
            notify: Some(cb_notify),
            semantic_prompt: Some(cb_semantic_prompt),
            write_pty: Some(cb_write_pty),
            render_hold: Some(cb_render_hold),
        });

        // Open PTY pair before fork so child only runs async-signal-safe syscalls!
        let mut master_fd: RawFd = -1;
        let mut slave_fd: RawFd = -1;
        let mut ws = libc::winsize {
            ws_row: args.rows,
            ws_col: args.cols,
            ws_xpixel: 0,
            ws_ypixel: 0,
        };
        let rc = unsafe {
            libc::openpty(
                &mut master_fd,
                &mut slave_fd,
                std::ptr::null_mut(),
                std::ptr::null_mut(),
                &mut ws,
            )
        };
        if rc != 0 {
            return Err(Problem::io(format!(
                "openpty failed: {}",
                std::io::Error::last_os_error()
            )));
        }

        let mut argv_ptrs: Vec<*const libc::c_char> =
            c_argv.iter().map(|s| s.as_ptr()).collect();
        argv_ptrs.push(std::ptr::null());

        let parent_pid = unsafe { libc::getpid() };
        let pid = unsafe { libc::fork() };
        if pid < 0 {
            unsafe {
                libc::close(master_fd);
                libc::close(slave_fd);
            }
            return Err(Problem::io(format!(
                "fork failed: {}",
                std::io::Error::last_os_error()
            )));
        }
        if pid == 0 {
            unsafe {
                libc::close(master_fd);
                if libc::prctl(libc::PR_SET_PDEATHSIG, libc::SIGHUP) < 0
                    || libc::getppid() != parent_pid
                {
                    libc::_exit(126);
                }
                if libc::setsid() < 0 {
                    libc::_exit(126);
                }
                let _ = libc::ioctl(slave_fd, libc::TIOCSCTTY as _, 0);
                libc::dup2(slave_fd, 0);
                libc::dup2(slave_fd, 1);
                libc::dup2(slave_fd, 2);
                if slave_fd > 2 {
                    libc::close(slave_fd);
                }
                let mut empty: libc::sigset_t = std::mem::zeroed();
                libc::sigemptyset(&mut empty);
                libc::sigprocmask(libc::SIG_SETMASK, &empty, std::ptr::null_mut());
                libc::signal(libc::SIGPIPE, libc::SIG_DFL);
                if let Some(ref cwd) = c_cwd {
                    if libc::chdir(cwd.as_ptr()) != 0 {
                        libc::_exit(126);
                    }
                }
                libc::setenv(k_sid.as_ptr(), c_sid.as_ptr(), 1);
                libc::setenv(k_did.as_ptr(), c_did.as_ptr(), 1);
                libc::setenv(k_sock.as_ptr(), c_sock.as_ptr(), 1);
                libc::setenv(k_term.as_ptr(), v_term.as_ptr(), 1);
                libc::execvp(argv_ptrs[0], argv_ptrs.as_ptr());
                libc::_exit(127);
            }
        }

        unsafe {
            libc::close(slave_fd);
            libc::fcntl(master_fd, libc::F_SETFD, libc::FD_CLOEXEC);
            let fl = libc::fcntl(master_fd, libc::F_GETFL);
            libc::fcntl(master_fd, libc::F_SETFL, fl | libc::O_NONBLOCK);
        }
        let master = unsafe { OwnedFd::from_raw_fd(master_fd) };

        let now_wall = wall_now_ms();
        let mut term = Self {
            vt,
            sink,
            screen: TerminalFrame {
                session_id: id,
                generation: Generation(0),
                is_full_snapshot: true,
                cols: args.cols,
                rows: args.rows,
                active_screen: 0,
                cursor: Default::default(),
                changed: Vec::new(),
            },
            ring: VecDeque::new(),
            osc7501: Osc7501Scanner::default(),
            agent_status,
            commands: VecDeque::new(),
            input: Vec::new(),
            last_input: Generation(0),
            submitted_agent_message: false,
            osc_updates: Vec::new(),
            summary: TerminalSummary {
                session_id: id,
                cols: args.cols,
                rows: args.rows,
                alive: true,
                exit_status: -1,
                generation: Generation(0),
            },
            created_at_ms: now_wall,
            last_activity_ms: now_wall,
            attention: false,
            unread: false,
            master: Some(master),
            pid,
        };
        let _ = term.capture(true);
        Ok(term)
    }

    pub fn master_raw_fd(&self) -> Option<RawFd> {
        self.master.as_ref().map(|f| f.as_raw_fd())
    }

    pub fn wants_write(&self) -> bool {
        !self.input.is_empty()
    }

    pub fn render_hold_deadline_ms(&self) -> u64 {
        if self.sink.render_held {
            self.sink.render_hold_started_ms + SYNC_HOLD_TIMEOUT_MS
        } else {
            0
        }
    }

    pub fn release_render_hold(&mut self) {
        if !self.sink.render_held {
            return;
        }
        self.vt.release_render_hold();
        self.sink.render_held = false;
        self.sink.render_hold_started_ms = 0;
    }

    pub fn is_render_held(&mut self, now_ms: u64) -> bool {
        if !self.sink.render_held {
            return false;
        }
        if self.sink.render_hold_started_ms > 0
            && now_ms >= self.sink.render_hold_started_ms + SYNC_HOLD_TIMEOUT_MS
        {
            self.release_render_hold();
            return false;
        }
        true
    }

    fn drain_sink_side_effects(&mut self) {
        if !self.sink.pty_replies.is_empty() {
            let take = std::mem::take(&mut self.sink.pty_replies);
            if take.len() <= 1024 * 1024 - self.input.len() {
                self.input.extend_from_slice(&take);
            }
        }
        let prompts = std::mem::take(&mut self.sink.pending_prompts);
        let gen = Generation(self.summary.generation.0 + 1);
        for (kind, status) in prompts {
            let start_new = self.commands.is_empty()
                || self.commands.back().is_some_and(|b| b.complete)
                || (kind == SignalKind::PromptStart
                    && self.commands.back().is_some_and(|b| b.output_start.is_some()));
            if start_new {
                let anchor = self.vt.track_cursor_anchor();
                let screen = anchor.as_ref().map(|a| a.screen()).unwrap_or(0);
                self.commands.push_back(CommandBlock {
                    start: gen,
                    end: Generation(0),
                    input_start: None,
                    output_start: None,
                    status: None,
                    complete: false,
                    screen,
                    anchor,
                });
                if self.commands.len() > 256 {
                    self.commands.pop_front();
                }
            }
            if let Some(back) = self.commands.back_mut() {
                match kind {
                    SignalKind::InputStart => back.input_start = Some(gen),
                    SignalKind::OutputStart => back.output_start = Some(gen),
                    SignalKind::CommandEnd => {
                        back.complete = true;
                        back.end = gen;
                        back.status = status;
                    }
                    _ => {}
                }
            }
        }
    }

    pub fn feed(&mut self, bytes: &[u8]) {
        if !bytes.is_empty() {
            self.last_activity_ms = wall_now_ms();
        }
        let reps = self.osc7501.feed(self.summary.session_id, bytes);
        for rep in reps {
            self.apply_agent_report(rep);
            if self.agent_status.take_changed() {
                self.osc_updates.push(self.agent_status.status().clone());
            }
        }
        self.vt.write(bytes);
        self.drain_sink_side_effects();
    }

    pub fn capture(&mut self, force: bool) -> Result<Option<TerminalFrame>, Problem> {
        if force {
            self.release_render_hold();
        } else if self.is_render_held(steady_now_ms()) {
            return Ok(None);
        }

        let need_full = force
            || self.summary.generation.0 == 0
            || self.screen.cols != self.summary.cols
            || self.screen.rows != self.summary.rows;

        let (meta, changed) = self.vt.capture_raw(need_full)?;
        let cursor = side2_proto::Cursor {
            x: meta.cursor_x,
            y: meta.cursor_y,
            visible: meta.cursor_visible != 0,
            style: meta.cursor_style,
        };
        if meta.dirty == 0
            && cursor == self.screen.cursor
            && self.sink.signals.is_empty()
            && self.summary.generation.0 != 0
            && !need_full
        {
            return Ok(None);
        }

        let full = need_full || meta.dirty == 2;
        self.summary.generation.0 += 1;
        let delta = TerminalFrame {
            session_id: self.summary.session_id,
            generation: self.summary.generation,
            is_full_snapshot: full,
            cols: self.summary.cols,
            rows: self.summary.rows,
            active_screen: meta.active_screen,
            cursor,
            changed,
        };

        if self.screen.changed.len() != self.summary.rows as usize {
            self.screen.changed.resize_with(self.summary.rows as usize, || Row {
                y: 0,
                cells: Vec::new(),
            });
        }
        self.screen.generation = delta.generation;
        self.screen.is_full_snapshot = true;
        self.screen.cols = delta.cols;
        self.screen.rows = delta.rows;
        self.screen.active_screen = delta.active_screen;
        self.screen.cursor = delta.cursor;
        for row in &delta.changed {
            if (row.y as usize) < self.screen.changed.len() {
                self.screen.changed[row.y as usize] = row.clone();
            }
        }

        self.agent_status.observe_frame(&self.screen);
        if self.agent_status.status().state != AgentState::Idle {
            self.submitted_agent_message = false;
        }
        self.ring.push_back(delta.clone());
        if self.ring.len() > 32 {
            self.ring.pop_front();
        }
        Ok(Some(delta))
    }

    pub fn attach(&self, seen: Generation) -> TerminalFrame {
        let front_gen = self.ring.front().map(|f| f.generation.0).unwrap_or(0);
        if seen.0 == 0 || seen > self.summary.generation || seen.0 + 1 < front_gen {
            return self.screen.clone();
        }
        let mut latest: BTreeMap<u32, &Row> = BTreeMap::new();
        for d in &self.ring {
            if d.generation > seen {
                if d.is_full_snapshot {
                    return self.screen.clone();
                }
                for row in &d.changed {
                    latest.insert(row.y, row);
                }
            }
        }
        TerminalFrame {
            session_id: self.summary.session_id,
            generation: self.summary.generation,
            is_full_snapshot: false,
            cols: self.summary.cols,
            rows: self.summary.rows,
            active_screen: self.screen.active_screen,
            cursor: self.screen.cursor,
            changed: latest.into_values().cloned().collect(),
        }
    }

    pub fn current_screen(&self) -> &TerminalFrame {
        &self.screen
    }

    pub fn take_signals(&mut self) -> Vec<TerminalSignal> {
        let gen = self.summary.generation;
        let mut out = std::mem::take(&mut self.sink.signals);
        for s in &mut out {
            s.generation = gen;
        }
        out
    }

    pub fn take_osc_updates(&mut self) -> Vec<AgentStatusUpdate> {
        std::mem::take(&mut self.osc_updates)
    }

    pub fn take_agent_status_changed(&mut self) -> bool {
        self.agent_status.take_changed()
    }

    pub fn current_agent_status(&self) -> &AgentStatusUpdate {
        self.agent_status.status()
    }

    pub fn apply_agent_report(&mut self, r: AgentReport) {
        let prev = self.agent_status.status().state;
        self.agent_status.apply_report(r);
        let cur = self.agent_status.status().state;
        if cur != AgentState::Idle || prev != AgentState::Idle {
            self.submitted_agent_message = false;
        }
    }

    pub fn set_agent_identity(&mut self, harness: &str, ext_id: &str) {
        self.agent_status.set_identity(harness, ext_id);
    }

    pub fn mark_exited(&mut self) {
        self.agent_status.set_alive(false);
    }

    pub fn blocks(&self, limit: u32) -> TerminalBlocks {
        let active = self.vt.active_screen();
        let cwd = if self.pid > 0 {
            std::fs::read_link(Path::new(&format!("/proc/{}/cwd", self.pid)))
                .ok()
                .and_then(|p| p.into_os_string().into_string().ok())
                .unwrap_or_default()
        } else {
            String::new()
        };
        let n = self.commands.len();
        let begin = n.saturating_sub(limit as usize);
        let mut blocks = Vec::with_capacity(n - begin);
        for b in self.commands.iter().skip(begin) {
            let y = if b.screen == active {
                b.anchor.as_ref().map(|a| a.active_y()).unwrap_or(-1)
            } else {
                -1
            };
            blocks.push(CommandBlockInfo {
                start_gen: b.start,
                end_gen: b.end,
                has_exit_code: b.status.is_some(),
                exit_code: b.status.unwrap_or(0),
                complete: b.complete,
                command_row_hint: y,
            });
        }
        TerminalBlocks {
            session_id: self.summary.session_id,
            blocks,
            cwd,
        }
    }

    pub fn history(&self, req: &TerminalScrollbackRead) -> Result<ScrollbackRows, Problem> {
        let total = self.vt.scrollback_rows() as u64;
        let max_by_cols = 32768u32 / self.summary.cols.max(1) as u32;
        let count = req.max_rows.min(max_by_cols) as u64;
        let end = total.min((req.start_row as u64).saturating_add(count));
        let mut rows = Vec::new();
        for y in (req.start_row as u64)..end {
            rows.push(self.vt.read_history_row(y as u32)?);
        }
        Ok(ScrollbackRows {
            session_id: self.summary.session_id,
            total,
            rows,
        })
    }

    pub fn resize(&mut self, req: &TerminalResize) -> Result<(), Problem> {
        if req.cols == 0
            || req.rows == 0
            || req.cols > 512
            || req.rows > 512
            || (req.cols as u32) * (req.rows as u32) > 32768
        {
            return Err(Problem::limit("invalid terminal dimensions"));
        }
        let Some(fd) = self.master_raw_fd() else {
            return Err(Problem::invalid("terminal closed"));
        };
        let ws = libc::winsize {
            ws_row: req.rows,
            ws_col: req.cols,
            ws_xpixel: ((req.cols as u32) * (req.cell_w_px as u32)).min(65535) as u16,
            ws_ypixel: ((req.rows as u32) * (req.cell_h_px as u32)).min(65535) as u16,
        };
        if unsafe { libc::ioctl(fd, libc::TIOCSWINSZ, &ws) } != 0 {
            return Err(Problem::io("resize PTY failed"));
        }
        self.vt.resize(req.cols, req.rows, req.cell_w_px, req.cell_h_px)?;
        self.summary.cols = req.cols;
        self.summary.rows = req.rows;
        Ok(())
    }

    pub fn queue(&mut self, bytes: &[u8]) -> Result<(), Problem> {
        if !self.summary.alive || self.master.is_none() {
            return Err(Problem::invalid("terminal closed"));
        }
        if bytes.len() > 1024 * 1024 - self.input.len() {
            return Err(Problem::limit("terminal input queue full"));
        }
        if !bytes.is_empty() {
            self.last_input = self.summary.generation;
            self.last_activity_ms = wall_now_ms();
            self.input.extend_from_slice(bytes);
        }
        Ok(())
    }

    pub fn flush(&mut self) -> Result<(), Problem> {
        let Some(fd) = self.master_raw_fd() else {
            self.input.clear();
            return Ok(());
        };
        if self.input.is_empty() {
            return Ok(());
        }
        let n = unsafe {
            libc::write(
                fd,
                self.input.as_ptr().cast::<c_void>(),
                self.input.len(),
            )
        };
        if n < 0 {
            let err = std::io::Error::last_os_error();
            let raw = err.raw_os_error().unwrap_or(0);
            if raw == libc::EAGAIN || raw == libc::EINTR {
                return Ok(());
            }
            if raw == libc::EIO {
                self.input.clear();
                return Ok(());
            }
            return Err(Problem::io(format!("PTY write: {err}")));
        }
        self.input.drain(..n as usize);
        Ok(())
    }

    pub fn key(&mut self, k: &TerminalKeyEvent) -> Result<(), Problem> {
        if k.action > 2 || !valid_utf8(&k.utf8.0) || k.utf8.0.len() > 4096 {
            return Err(Problem::invalid("invalid key event"));
        }
        let encoded = self.vt.encode_key(k.key, k.action, k.mods, &k.utf8.0)?;
        self.queue(&encoded)
    }

    pub fn paste(&mut self, utf8: &[u8]) -> Result<(), Problem> {
        if utf8.is_empty() {
            return Ok(());
        }
        if utf8.len() > 1024 * 1024 || !valid_utf8(utf8) {
            return Err(Problem::invalid("invalid paste text"));
        }
        // Ghostty can emit multiple callbacks for a bracketed paste. Commit
        // the entire encoded operation or none, including both delimiters.
        self.sink.reply_overflow = false;
        let result = self.vt.paste(utf8);
        let encoded = std::mem::take(&mut self.sink.pty_replies);
        result?;
        if self.sink.reply_overflow {
            return Err(Problem::limit("encoded paste too large"));
        }
        self.queue(&encoded)
    }

    pub fn send_signal(&self, sig: i32) {
        if self.pid <= 0 {
            return;
        }
        unsafe {
            if let Some(fd) = self.master_raw_fd() {
                let fg = libc::tcgetpgrp(fd);
                if fg > 0 && fg != self.pid {
                    libc::kill(-fg, sig);
                }
            }
            if libc::kill(-self.pid, sig) < 0 {
                let err = std::io::Error::last_os_error().raw_os_error().unwrap_or(0);
                if err == libc::ESRCH {
                    libc::kill(self.pid, sig);
                }
            }
        }
    }

    pub fn close_master(&mut self) {
        self.master = None;
    }

    pub fn bracketed_paste_enabled(&self) -> bool {
        self.vt.bracketed_paste_enabled()
    }

    pub fn is_idle(&self) -> bool {
        self.agent_status.status().state == AgentState::Idle
    }

    pub fn submit_agent(
        &mut self,
        req: &side2_proto::AgentSubmit,
        direct_ok: bool,
        fg_pid: libc::pid_t,
        fg_harness: &str,
        fg_ext_id: &str,
    ) -> Result<(), Problem> {
        let refuse = || Problem::invalid("agent is not ready");
        let status = self.current_agent_status();
        let Some(fd) = self.master_raw_fd() else {
            return Err(refuse());
        };
        if req.session_id != self.summary.session_id
            || !self.summary.alive
            || !crate::valid_agent_text(&req.text)
            || req.generation != self.summary.generation
            || self.last_input == self.summary.generation
            || self.submitted_agent_message
            || !self.input.is_empty()
            || self.sink.render_held
            || status.state != AgentState::Idle
            || status.harness != req.harness
            || crate::question_pending(status)
            || (!status.external_session_id.is_empty()
                && status.external_session_id != req.external_session_id)
            || !self.vt.bracketed_paste_enabled()
            || !crate::empty_agent_prompt(&self.screen, &req.harness, true)
        {
            return Err(refuse());
        }
        if fg_pid != self.pid
            || fg_harness != req.harness
            || (!fg_ext_id.is_empty() && fg_ext_id != req.external_session_id)
        {
            return Err(refuse());
        }
        let mut pending: libc::c_int = 0;
        let fg_pgrp = unsafe { libc::tcgetpgrp(fd) };
        let fion_rc = unsafe { libc::ioctl(fd, libc::FIONREAD, &mut pending) };
        if !direct_ok || fg_pgrp != self.pid || fion_rc != 0 || pending != 0 {
            return Err(refuse());
        }
        let payload = format!("\x1b[200~{}\x1b[201~\r", req.text);
        let n = unsafe {
            libc::write(
                fd,
                payload.as_ptr().cast::<c_void>(),
                payload.len(),
            )
        };
        if n <= 0 {
            return Err(refuse());
        }
        self.submitted_agent_message = true;
        self.last_activity_ms = wall_now_ms();
        if (n as usize) != payload.len() {
            return Err(Problem::io("partial agent submission"));
        }
        Ok(())
    }
}

impl Drop for Terminal {
    fn drop(&mut self) {
        if self.pid > 0 {
            self.send_signal(libc::SIGKILL);
            loop {
                let r = unsafe { libc::waitpid(self.pid, std::ptr::null_mut(), 0) };
                if r >= 0 || std::io::Error::last_os_error().raw_os_error() != Some(libc::EINTR) {
                    break;
                }
            }
        }
    }
}
