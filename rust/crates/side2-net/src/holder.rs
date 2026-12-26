//! Detached terminal holder server (`side2d hold`) and daemon-side `HeldTerminal` proxy.
//! 100% wire-compatible with C++ `daemon/holder.cpp` in both directions.

use std::collections::{BTreeMap, VecDeque};
use std::ffi::CString;
use std::fs;
use std::io;
use std::os::fd::{AsRawFd, FromRawFd, OwnedFd, RawFd};
use std::os::unix::fs::MetadataExt;
use std::path::{Path, PathBuf};
use std::time::Duration;

use rustix::event::epoll;
use side2_core::{direct_agent_pid, lock_file, private_directory, probe_foreground_agent, self_exe_path};
use side2_proto::{
    decode, encode, payload_size, Ack, AgentReport, AgentState, AgentStatusUpdate, AgentSubmit,
    AgentTurnReport, DaemonId, ErrorCode, ErrorResponse, Generation, Message, Packet, Problem,
    RequestId, ScrollbackRows, ServerCapabilities, SessionId, TerminalAttach, TerminalBlocks,
    TerminalBlocksRead, TerminalClose, TerminalCreate, TerminalExited, TerminalFrame,
    TerminalInputBytes, TerminalKeyEvent, TerminalList, TerminalListing, TerminalPaste,
    TerminalResize, TerminalScrollbackRead, TerminalSessionRegister, TerminalSignal,
    TerminalSummary, WireBytes, WIRE_CAP_AGENT_EXEC_SHELL_SUBMIT, WIRE_CAP_AGENT_PROMPT_V2,
    WIRE_CAP_AGENT_SUBMIT,
};
use side2_vt::{steady_now_ms, wall_now_ms, Terminal, TerminalScreen};

use crate::unix_io::{
    accept_unix_nonblock, bind_unix_listener, create_signalfd, read_packet_blocking, read_signalfd,
    set_nonblock, set_socket_timeouts, unix_sockaddr, write_all_blocking, Epoll,
};

const PTY_DRAIN_BUDGET: usize = 512 * 1024;
const HOLDER_FRAME_INTERVAL_MS: u64 = 16;
const RESIZE_SETTLE_MS: u64 = 45;
const CONNECT_RETRY_DEADLINE_MS: u64 = 250;
const LEGACY_REFUSED_RETRY_MS: u64 = 25;
const HANDSHAKE_TIMEOUT_MS: u64 = 500;
const SPAWN_HANDSHAKE_TIMEOUT_MS: u64 = 2000;
const HOLDER_OUT_LIMIT: usize = 16 * 1024 * 1024;

// ---------- Non-destructive holder lock probe ----------

enum LockProbe {
    LockedByLiveHolder,
    NotPresent,
    UnlockedStale(OwnedFd),
    Error,
}

fn probe_and_lock_holder_lock(lock_path: &Path) -> LockProbe {
    let Ok(cpath) = CString::new(lock_path.as_os_str().as_encoded_bytes()) else {
        return LockProbe::Error;
    };
    let raw = loop {
        let fd = unsafe {
            libc::open(
                cpath.as_ptr(),
                libc::O_RDONLY | libc::O_CLOEXEC | libc::O_NOFOLLOW,
            )
        };
        if fd < 0 && io::Error::last_os_error().raw_os_error() == Some(libc::EINTR) {
            continue;
        }
        break fd;
    };
    if raw < 0 {
        return if io::Error::last_os_error().raw_os_error() == Some(libc::ENOENT) {
            LockProbe::NotPresent
        } else {
            LockProbe::Error
        };
    }
    let f = unsafe { OwnedFd::from_raw_fd(raw) };
    let r = loop {
        let rc = unsafe { libc::flock(f.as_raw_fd(), libc::LOCK_EX | libc::LOCK_NB) };
        if rc < 0 && io::Error::last_os_error().raw_os_error() == Some(libc::EINTR) {
            continue;
        }
        break rc;
    };
    if r < 0 {
        let err = io::Error::last_os_error().raw_os_error().unwrap_or(0);
        return if err == libc::EWOULDBLOCK || err == libc::EAGAIN {
            LockProbe::LockedByLiveHolder
        } else {
            LockProbe::Error
        };
    }
    let mut fst: libc::stat = unsafe { std::mem::zeroed() };
    let ok_fstat = unsafe { libc::fstat(f.as_raw_fd(), &mut fst) } == 0;
    let ok_lstat = fs::symlink_metadata(lock_path)
        .map(|m| m.dev() == fst.st_dev && m.ino() == fst.st_ino)
        .unwrap_or(false);
    if !ok_fstat || !ok_lstat {
        return LockProbe::Error;
    }
    LockProbe::UnlockedStale(f)
}

#[derive(Debug)]
enum ConnectOutcome {
    Connected(OwnedFd),
    TransientFailure(String),
    ConfirmedDead(String),
}

/// Holders outlive the daemon and have no terminal of their own, so their
/// stderr goes to one shared append-only log beside the holders directory.
const HOLDER_LOG_MAX_BYTES: u64 = 1024 * 1024;

/// Path of the shared holder log, rotated to `holder.log.1` once it is large.
/// Called in the daemon before forking a holder.
fn holder_log_path(holders_dir: &Path) -> Option<PathBuf> {
    let path = holders_dir.parent()?.join("holder.log");
    if let Ok(meta) = fs::symlink_metadata(&path) {
        if !meta.file_type().is_file() {
            return None;
        }
        if meta.len() >= HOLDER_LOG_MAX_BYTES {
            let _ = fs::rename(&path, path.with_extension("log.1"));
        }
    }
    Some(path)
}

fn connect_holder_socket(sock_path: &Path) -> ConnectOutcome {
    let addr = match unix_sockaddr(sock_path) {
        Ok(a) => a,
        Err(e) => return ConnectOutcome::TransientFailure(e.message),
    };
    let lock_path = PathBuf::from(format!("{}.lock", sock_path.display()));
    let deadline = steady_now_ms() + CONNECT_RETRY_DEADLINE_MS;
    let mut retried_legacy_refused = false;

    loop {
        let fd = unsafe {
            libc::socket(
                libc::AF_UNIX,
                libc::SOCK_STREAM | libc::SOCK_CLOEXEC | libc::SOCK_NONBLOCK,
                0,
            )
        };
        if fd < 0 {
            return ConnectOutcome::TransientFailure(format!(
                "socket failed: {}",
                io::Error::last_os_error()
            ));
        }
        let s = unsafe { OwnedFd::from_raw_fd(fd) };
        let rc = unsafe {
            libc::connect(
                s.as_raw_fd(),
                (&addr as *const libc::sockaddr_un).cast::<libc::sockaddr>(),
                std::mem::size_of::<libc::sockaddr_un>() as libc::socklen_t,
            )
        };
        if rc == 0 {
            return ConnectOutcome::Connected(s);
        }
        let err_io = io::Error::last_os_error();
        let err = err_io.raw_os_error().unwrap_or(0);
        if err == libc::EINTR || err == libc::EAGAIN || err == libc::EWOULDBLOCK {
            let now = steady_now_ms();
            if now >= deadline {
                return ConnectOutcome::TransientFailure(format!(
                    "connect transient timeout: {err_io}"
                ));
            }
            if err != libc::EINTR {
                let sleep_ms = (deadline - now).min(10);
                std::thread::sleep(Duration::from_millis(sleep_ms));
            }
            continue;
        }
        if err == libc::ECONNREFUSED || err == libc::ENOENT {
            match probe_and_lock_holder_lock(&lock_path) {
                LockProbe::LockedByLiveHolder => {
                    return ConnectOutcome::TransientFailure(format!(
                        "connect failed: {err_io} (holder lock active)"
                    ));
                }
                LockProbe::Error => {
                    return ConnectOutcome::TransientFailure(format!(
                        "connect failed: {err_io} (holder lock check indeterminate)"
                    ));
                }
                LockProbe::UnlockedStale(_held_lock) => {
                    if err == libc::ECONNREFUSED {
                        let _ = fs::remove_file(sock_path);
                    }
                    let _ = fs::remove_file(&lock_path);
                    return ConnectOutcome::ConfirmedDead(format!(
                        "stale holder removed: {err_io}"
                    ));
                }
                LockProbe::NotPresent => {
                    if err == libc::ENOENT {
                        return ConnectOutcome::ConfirmedDead(
                            "holder socket gone (ENOENT)".into(),
                        );
                    }
                    if !retried_legacy_refused {
                        retried_legacy_refused = true;
                        let now = steady_now_ms();
                        if now < deadline {
                            let sleep_ms = (deadline - now).min(LEGACY_REFUSED_RETRY_MS);
                            std::thread::sleep(Duration::from_millis(sleep_ms));
                            continue;
                        }
                    }
                    let _ = fs::remove_file(sock_path);
                    return ConnectOutcome::ConfirmedDead(
                        "stale legacy holder removed (ECONNREFUSED)".into(),
                    );
                }
            }
        }
        return ConnectOutcome::TransientFailure(format!("connect failed: {err_io}"));
    }
}

// ---------- Detached holder process (`side2d hold`) ----------

struct HolderServer {
    sock_path: PathBuf,
    lock_path: PathBuf,
    _lock_fd: OwnedFd,
    listener: OwnedFd,
    ep: Epoll,
    signals: OwnedFd,
    term: Terminal,
    running: bool,
    exited: Option<TerminalExited>,
    client: Option<OwnedFd>,
    incoming: Vec<u8>,
    outgoing: VecDeque<Vec<u8>>,
    out_offset: usize,
    dirty: bool,
    last_publish_ms: u64,
    next_publish_ms: u64,
    resize_settle_until_ms: u64,
}

impl HolderServer {
    fn new(
        sock_path: PathBuf,
        id: SessionId,
        args: &TerminalCreate,
        did: DaemonId,
        daemon_sock: &str,
    ) -> Result<Self, Problem> {
        let signals = create_signalfd()?;
        let ep = Epoll::new()?;
        if let Some(parent) = sock_path.parent() {
            private_directory(parent)?;
        }
        let lock_path = PathBuf::from(format!("{}.lock", sock_path.display()));
        let lock_fd = lock_file(&lock_path)?;
        let term = match Terminal::spawn(id, args, did, daemon_sock) {
            Ok(t) => t,
            Err(e) => {
                let _ = fs::remove_file(&lock_path);
                return Err(e);
            }
        };
        let listener = match bind_unix_listener(&sock_path, 4) {
            Ok(l) => l,
            Err(e) => {
                let _ = fs::remove_file(&lock_path);
                return Err(e);
            }
        };
        ep.add(listener.as_raw_fd(), epoll::EventFlags::IN)?;
        ep.add(signals.as_raw_fd(), epoll::EventFlags::IN)?;
        if let Some(mfd) = term.master_raw_fd() {
            ep.add(mfd, epoll::EventFlags::IN)?;
        }
        Ok(Self {
            sock_path,
            lock_path,
            _lock_fd: lock_fd,
            listener,
            ep,
            signals,
            term,
            running: true,
            exited: None,
            client: None,
            incoming: Vec::new(),
            outgoing: VecDeque::new(),
            out_offset: 0,
            dirty: false,
            last_publish_ms: 0,
            next_publish_ms: 0,
            resize_settle_until_ms: 0,
        })
    }

    fn arm_client(&self) {
        if let Some(c) = &self.client {
            let mut flags = epoll::EventFlags::IN | epoll::EventFlags::RDHUP;
            if !self.outgoing.is_empty() {
                flags |= epoll::EventFlags::OUT;
            }
            let _ = self.ep.modify(c.as_raw_fd(), flags);
        }
    }

    fn arm_pty(&self) {
        if let Some(mfd) = self.term.master_raw_fd() {
            let mut flags = epoll::EventFlags::IN;
            if self.term.wants_write() {
                flags |= epoll::EventFlags::OUT;
            }
            let _ = self.ep.modify(mfd, flags);
        }
    }

    fn drop_client(&mut self) {
        if let Some(c) = self.client.take() {
            self.ep.delete(c.as_raw_fd());
        }
        self.incoming.clear();
        self.outgoing.clear();
        self.out_offset = 0;
    }

    fn enqueue(&mut self, pkt: &Packet) {
        if self.client.is_none() {
            return;
        }
        let Ok(bytes) = encode(pkt) else {
            return;
        };
        let queued: usize = self.outgoing.iter().map(|b| b.len()).sum();
        if queued + bytes.len() > HOLDER_OUT_LIMIT {
            self.drop_client();
            return;
        }
        let first = self.outgoing.is_empty();
        self.outgoing.push_back(bytes);
        if first {
            self.arm_client();
        }
    }

    fn publish_signals_only(&mut self) {
        for upd in self.term.take_osc_updates() {
            self.enqueue(&Packet {
                request_id: RequestId(0),
                message: Message::AgentStatusUpdate(upd),
            });
        }
        for sig in self.term.take_signals() {
            self.enqueue(&Packet {
                request_id: RequestId(0),
                message: Message::TerminalSignal(sig),
            });
        }
    }

    fn publish_term(&mut self, force: bool) {
        match self.term.capture(force) {
            Ok(Some(frame)) => {
                self.enqueue(&Packet {
                    request_id: RequestId(0),
                    message: Message::TerminalFrame(frame),
                });
                self.dirty = false;
                self.last_publish_ms = steady_now_ms();
                self.next_publish_ms = 0;
            }
            _ => {
                if !self.term.is_render_held(steady_now_ms()) {
                    self.dirty = false;
                    self.next_publish_ms = 0;
                }
            }
        }
        self.publish_signals_only();
        if self.term.take_agent_status_changed() {
            let st = self.term.current_agent_status().clone();
            self.enqueue(&Packet {
                request_id: RequestId(0),
                message: Message::AgentStatusUpdate(st),
            });
        }
    }

    fn finish_if_ready(&mut self) {
        if self.term.master_raw_fd().is_some() {
            return;
        }
        let Some(ex) = self.exited.clone() else {
            return;
        };
        self.term.summary.alive = false;
        self.term.summary.exit_status = if ex.term_signal != 0 {
            128 + ex.term_signal
        } else {
            ex.exit_code
        };
        self.term.mark_exited();
        self.enqueue(&Packet {
            request_id: RequestId(0),
            message: Message::TerminalExited(ex),
        });
        if self.term.take_agent_status_changed() {
            let st = self.term.current_agent_status().clone();
            self.enqueue(&Packet {
                request_id: RequestId(0),
                message: Message::AgentStatusUpdate(st),
            });
        }
    }

    fn handle_packet(&mut self, pkt: Packet) {
        let wants_reply = pkt.request_id.0 != 0;
        let is_attach = matches!(pkt.message, Message::TerminalAttach(_));
        let reply_res: Result<Message, Problem> = match pkt.message {
            Message::TerminalList(_) => Ok(Message::TerminalListing(TerminalListing {
                terminals: vec![self.term.summary.clone()],
            })),
            Message::TerminalAttach(m) => {
                if self.dirty && !self.term.is_render_held(steady_now_ms()) {
                    if let Ok(Some(_)) = self.term.capture(false) {
                        self.last_publish_ms = steady_now_ms();
                    }
                    self.dirty = false;
                    self.next_publish_ms = 0;
                }
                self.enqueue(&Packet {
                    request_id: RequestId(0),
                    message: Message::ServerCapabilities(ServerCapabilities {
                        capabilities: WIRE_CAP_AGENT_SUBMIT
                            | WIRE_CAP_AGENT_PROMPT_V2
                            | WIRE_CAP_AGENT_EXEC_SHELL_SUBMIT,
                        current_event_seq: 0,
                        oldest_event_seq: 0,
                        replay_gap: false,
                    }),
                });
                Ok(Message::TerminalFrame(
                    self.term.attach(m.last_seen_generation),
                ))
            }
            Message::AgentSubmit(m) => {
                if self.dirty && !self.term.is_render_held(steady_now_ms()) {
                    self.publish_term(false);
                }
                if self.dirty {
                    Err(Problem::invalid("pending terminal update"))
                } else {
                    let fg = probe_foreground_agent(self.term.master_raw_fd(), self.term.pid);
                    let direct_pid = direct_agent_pid(self.term.pid, &m.harness, true);
                    self.term
                        .submit_agent(&m, direct_pid, fg.pid, &fg.harness, &fg.external_session_id)
                        .map(|_| Message::Ack(Ack {}))
                }
            }
            Message::TerminalInputBytes(m) => self
                .term
                .queue(&m.bytes.0)
                .and_then(|_| self.term.flush())
                .map(|_| {
                    self.arm_pty();
                    Message::Ack(Ack {})
                }),
            Message::TerminalKeyEvent(m) => {
                self.term.key(&m).and_then(|_| self.term.flush()).map(|_| {
                    self.arm_pty();
                    Message::Ack(Ack {})
                })
            }
            Message::TerminalPaste(m) => self
                .term
                .paste(&m.utf8.0)
                .and_then(|_| self.term.flush())
                .map(|_| {
                    self.arm_pty();
                    Message::Ack(Ack {})
                }),
            Message::TerminalResize(m) => self.term.resize(&m).map(|_| {
                self.publish_term(true);
                self.resize_settle_until_ms = steady_now_ms() + RESIZE_SETTLE_MS;
                Message::Ack(Ack {})
            }),
            Message::TerminalBlocksRead(m) => {
                Ok(Message::TerminalBlocks(self.term.blocks(m.max_blocks)))
            }
            Message::TerminalScrollbackRead(m) => {
                self.term.history(&m).map(Message::ScrollbackRows)
            }
            Message::AgentReport(m) => {
                self.term.apply_agent_report(m);
                let st = self.term.current_agent_status().clone();
                if self.term.take_agent_status_changed() {
                    self.enqueue(&Packet {
                        request_id: RequestId(0),
                        message: Message::AgentStatusUpdate(st.clone()),
                    });
                }
                Ok(Message::AgentStatusUpdate(st))
            }
            Message::TerminalSessionRegister(m) => {
                self.term
                    .set_agent_identity(&m.harness, &m.external_session_id);
                if self.term.take_agent_status_changed() {
                    let st = self.term.current_agent_status().clone();
                    self.enqueue(&Packet {
                        request_id: RequestId(0),
                        message: Message::AgentStatusUpdate(st),
                    });
                }
                Ok(Message::Ack(Ack {}))
            }
            Message::TerminalClose(m) => {
                if m.signal == -1 {
                    self.running = false;
                } else if self.term.summary.alive {
                    self.term.send_signal(if m.signal != 0 {
                        m.signal
                    } else {
                        libc::SIGHUP
                    });
                } else {
                    self.running = false;
                }
                Ok(Message::Ack(Ack {}))
            }
            _ => Err(Problem::invalid("unsupported holder request")),
        };

        let reply = match reply_res {
            Ok(msg) => msg,
            Err(e) => Message::ErrorResponse(ErrorResponse {
                code: e.code,
                message: e.message,
            }),
        };
        if wants_reply {
            self.enqueue(&Packet {
                request_id: pkt.request_id,
                message: reply,
            });
        }
        if is_attach {
            let st = self.term.current_agent_status().clone();
            self.enqueue(&Packet {
                request_id: RequestId(0),
                message: Message::AgentStatusUpdate(st),
            });
            if !self.term.summary.alive {
                if let Some(ex) = self.exited.clone() {
                    self.enqueue(&Packet {
                        request_id: RequestId(0),
                        message: Message::TerminalExited(ex),
                    });
                }
            }
        }
    }

    fn read_client(&mut self) {
        let Some(cfd) = self.client.as_ref().map(|c| c.as_raw_fd()) else {
            return;
        };
        let mut buf = [0u8; 16384];
        let mut eof = false;
        loop {
            let n = unsafe {
                libc::recv(cfd, buf.as_mut_ptr().cast::<libc::c_void>(), buf.len(), 0)
            };
            if n < 0 {
                let err = io::Error::last_os_error().raw_os_error().unwrap_or(0);
                if err == libc::EINTR {
                    continue;
                }
                if err == libc::EAGAIN || err == libc::EWOULDBLOCK {
                    break;
                }
                eof = true;
                break;
            }
            if n == 0 {
                eof = true;
                break;
            }
            self.incoming.extend_from_slice(&buf[..n as usize]);
        }

        let mut offset = 0usize;
        while self.running && self.incoming.len().saturating_sub(offset) >= 4 {
            let sz = match payload_size(&self.incoming[offset..offset + 4]) {
                Ok(s) => s as usize,
                Err(_) => {
                    self.drop_client();
                    return;
                }
            };
            if self.incoming.len() - offset - 4 < sz {
                break;
            }
            let pkt = match decode(&self.incoming[offset + 4..offset + 4 + sz]) {
                Ok(p) => p,
                Err(_) => {
                    self.drop_client();
                    return;
                }
            };
            offset += 4 + sz;
            self.handle_packet(pkt);
            if self.client.is_none() {
                // The reply overflowed the output queue and dropped the
                // client, which also discarded the rest of `incoming`.
                return;
            }
        }
        if offset > 0 {
            self.incoming.drain(..offset);
        }
        if eof {
            self.drop_client();
        }
    }

    fn write_client(&mut self) {
        let Some(cfd) = self.client.as_ref().map(|c| c.as_raw_fd()) else {
            return;
        };
        while let Some(front) = self.outgoing.front() {
            let slice = &front[self.out_offset..];
            let n = unsafe {
                libc::send(
                    cfd,
                    slice.as_ptr().cast::<libc::c_void>(),
                    slice.len(),
                    libc::MSG_NOSIGNAL,
                )
            };
            if n < 0 {
                let err = io::Error::last_os_error().raw_os_error().unwrap_or(0);
                if err == libc::EINTR {
                    continue;
                }
                if err == libc::EAGAIN || err == libc::EWOULDBLOCK {
                    break;
                }
                self.drop_client();
                return;
            }
            if n == 0 {
                self.drop_client();
                return;
            }
            self.out_offset += n as usize;
            if self.out_offset == front.len() {
                self.out_offset = 0;
                self.outgoing.pop_front();
            }
        }
        self.arm_client();
    }

    fn accept_client(&mut self) {
        let Some(s) = accept_unix_nonblock(&self.ep, self.listener.as_raw_fd(), "holder") else {
            return;
        };
        self.drop_client();
        let fd = s.as_raw_fd();
        if self
            .ep
            .add(fd, epoll::EventFlags::IN | epoll::EventFlags::RDHUP)
            .is_ok()
        {
            self.client = Some(s);
        }
    }

    fn handle_pty(&mut self, flags: epoll::EventFlags) {
        let Some(mfd) = self.term.master_raw_fd() else {
            return;
        };
        if flags.intersects(
            epoll::EventFlags::IN | epoll::EventFlags::HUP | epoll::EventFlags::ERR,
        ) {
            let mut buf = [0u8; 65536];
            let mut total_read = 0usize;
            let mut hit_eof = false;
            while total_read < PTY_DRAIN_BUDGET {
                let n = unsafe {
                    libc::read(mfd, buf.as_mut_ptr().cast::<libc::c_void>(), buf.len())
                };
                if n > 0 {
                    self.term.feed(&buf[..n as usize]);
                    total_read += n as usize;
                    continue;
                }
                if n < 0 {
                    let err = io::Error::last_os_error().raw_os_error().unwrap_or(0);
                    if err == libc::EINTR {
                        continue;
                    }
                    if err == libc::EAGAIN || err == libc::EWOULDBLOCK {
                        break;
                    }
                }
                hit_eof = true;
                break;
            }
            if hit_eof {
                if total_read > 0 || self.dirty {
                    self.publish_term(true);
                }
                self.ep.delete(mfd);
                self.term.close_master();
                self.finish_if_ready();
                return;
            }
            if total_read > 0 {
                self.dirty = true;
                self.publish_signals_only();
                let now = steady_now_ms();
                if self.term.is_render_held(now) {
                    self.next_publish_ms = self.term.render_hold_deadline_ms();
                } else if now < self.resize_settle_until_ms {
                    self.next_publish_ms = if total_read >= PTY_DRAIN_BUDGET {
                        self.resize_settle_until_ms
                    } else {
                        self.resize_settle_until_ms
                            .min(now + HOLDER_FRAME_INTERVAL_MS)
                    };
                } else if self.last_publish_ms > 0
                    && now < self.last_publish_ms + HOLDER_FRAME_INTERVAL_MS
                {
                    self.next_publish_ms = self.last_publish_ms + HOLDER_FRAME_INTERVAL_MS;
                } else {
                    self.publish_term(false);
                }
            }
        }
        if flags.contains(epoll::EventFlags::OUT) {
            let _ = self.term.flush();
        }
        self.arm_pty();
    }

    fn handle_signal(&mut self) {
        let Some(sig) = read_signalfd(self.signals.as_raw_fd()) else {
            return;
        };
        if sig != libc::SIGCHLD as u32 {
            self.running = false;
            return;
        }
        loop {
            let mut status: libc::c_int = 0;
            let pid = unsafe { libc::waitpid(-1, &mut status, libc::WNOHANG) };
            if pid <= 0 {
                break;
            }
            if self.term.pid == pid {
                self.term.pid = -1;
                let exit_code = if libc::WIFEXITED(status) {
                    libc::WEXITSTATUS(status)
                } else {
                    -1
                };
                let term_signal = if libc::WIFSIGNALED(status) {
                    libc::WTERMSIG(status)
                } else {
                    0
                };
                self.exited = Some(TerminalExited {
                    session_id: self.term.summary.session_id,
                    exit_code,
                    term_signal,
                });
                self.finish_if_ready();
            }
        }
    }

    fn next_timeout_ms(&self) -> i32 {
        let mut soonest = u64::MAX;
        if self.dirty && self.next_publish_ms > 0 {
            soonest = soonest.min(self.next_publish_ms);
        }
        let hold_dl = self.term.render_hold_deadline_ms();
        if hold_dl > 0 {
            soonest = soonest.min(hold_dl);
        }
        if soonest == u64::MAX {
            return -1;
        }
        let now = steady_now_ms();
        if soonest <= now {
            0
        } else {
            (soonest - now).min(1000) as i32
        }
    }

    fn run(&mut self) {
        let mut events = epoll::EventVec::with_capacity(16);
        while self.running {
            if self.ep.wait(&mut events, self.next_timeout_ms()).is_err() {
                break;
            }
            let list: Vec<(RawFd, epoll::EventFlags)> = events
                .iter()
                .map(|ev| (ev.data.u64() as RawFd, ev.flags))
                .collect();
            for (efd, flags) in list {
                if !self.running {
                    break;
                }
                if efd == self.listener.as_raw_fd() {
                    self.accept_client();
                } else if efd == self.signals.as_raw_fd() {
                    self.handle_signal();
                } else if self.term.master_raw_fd() == Some(efd) {
                    self.handle_pty(flags);
                } else if self.client.as_ref().map(|c| c.as_raw_fd()) == Some(efd) {
                    if flags.intersects(epoll::EventFlags::IN | epoll::EventFlags::RDHUP) {
                        self.read_client();
                    }
                    if self.client.is_some() && flags.contains(epoll::EventFlags::OUT) {
                        self.write_client();
                    }
                    if self.client.is_some()
                        && flags.intersects(epoll::EventFlags::HUP | epoll::EventFlags::ERR)
                    {
                        self.drop_client();
                    }
                }
            }
            if self.running && self.dirty {
                let now = steady_now_ms();
                if !self.term.is_render_held(now)
                    && (self.next_publish_ms == 0 || now >= self.next_publish_ms)
                {
                    self.publish_term(false);
                } else if self.term.is_render_held(now) {
                    self.next_publish_ms = self.term.render_hold_deadline_ms();
                }
            }
        }
    }
}

impl Drop for HolderServer {
    fn drop(&mut self) {
        let _ = fs::remove_file(&self.sock_path);
        let _ = fs::remove_file(&self.lock_path);
    }
}

#[cfg(test)]
mod holder_server_tests {
    use super::*;
    use side2_proto::TerminalList;

    /// A reply that overflows the output queue drops the client in the middle
    /// of a batch of pipelined requests. The holder must survive that: it owns
    /// the PTY, so a panic here ends the user's session.
    #[test]
    fn dropping_the_client_mid_batch_does_not_abort_the_holder() {
        let dir = std::env::temp_dir().join(format!("s2-holder-test-{}", std::process::id()));
        let _ = fs::remove_dir_all(&dir);
        let sock = dir.join("term-1.sock");
        let create = TerminalCreate {
            cols: 80,
            rows: 24,
            cwd: String::new(),
            argv: vec!["/bin/sh".into(), "-c".into(), "sleep 30".into()],
        };
        let mut holder =
            HolderServer::new(sock, SessionId(1), &create, DaemonId(1), "").expect("holder");

        let mut fds = [0 as RawFd; 2];
        let rc = unsafe {
            libc::socketpair(
                libc::AF_UNIX,
                libc::SOCK_STREAM | libc::SOCK_NONBLOCK | libc::SOCK_CLOEXEC,
                0,
                fds.as_mut_ptr(),
            )
        };
        assert_eq!(rc, 0);
        let (ours, theirs) = unsafe { (OwnedFd::from_raw_fd(fds[0]), OwnedFd::from_raw_fd(fds[1])) };
        holder.client = Some(theirs);
        // The daemon is not reading: the output queue is already at its limit.
        holder.outgoing.push_back(vec![0u8; HOLDER_OUT_LIMIT]);

        let mut wire = Vec::new();
        for id in 1..=3u64 {
            wire.extend(
                encode(&Packet {
                    request_id: RequestId(id),
                    message: Message::TerminalList(TerminalList {}),
                })
                .unwrap(),
            );
        }
        let sent = unsafe {
            libc::send(ours.as_raw_fd(), wire.as_ptr().cast(), wire.len(), libc::MSG_NOSIGNAL)
        };
        assert_eq!(sent as usize, wire.len());

        holder.read_client();

        assert!(holder.client.is_none(), "client should have been dropped");
        assert!(holder.incoming.is_empty() && holder.outgoing.is_empty());
        assert!(holder.running);
        drop(holder);
        let _ = fs::remove_dir_all(&dir);
    }
}

pub fn run_holder_main(args: &[String]) -> i32 {
    let mut sock_path = String::new();
    let mut cwd = String::new();
    let mut daemon_sock = String::new();
    let mut sid = SessionId(1);
    let mut did = DaemonId(1);
    let mut cols: u16 = 80;
    let mut rows: u16 = 24;
    let mut cmd: Vec<String> = Vec::new();

    let mut i = 0;
    while i < args.len() {
        let opt = args[i].as_str();
        if opt == "--" {
            cmd.extend(args[i + 1..].iter().cloned());
            break;
        }
        if i + 1 >= args.len() {
            eprintln!("side2d hold: missing value for {opt}");
            return 1;
        }
        i += 1;
        let val = &args[i];
        match opt {
            "--socket" => sock_path = val.clone(),
            "--id" => match val.parse::<u64>() {
                Ok(v) => sid = SessionId(v),
                Err(_) => return 1,
            },
            "--cols" => match val.parse::<u16>() {
                Ok(v) => cols = v,
                Err(_) => return 1,
            },
            "--rows" => match val.parse::<u16>() {
                Ok(v) => rows = v,
                Err(_) => return 1,
            },
            "--cwd" => cwd = val.clone(),
            "--daemon-id" => match val.parse::<u64>() {
                Ok(v) => did = DaemonId(v),
                Err(_) => return 1,
            },
            "--daemon-sock" => daemon_sock = val.clone(),
            other => {
                eprintln!("side2d hold: unknown option {other}");
                return 1;
            }
        }
        i += 1;
    }

    if sock_path.is_empty() {
        eprintln!("side2d hold requires --socket");
        return 1;
    }
    let create = TerminalCreate {
        cols,
        rows,
        cwd,
        argv: cmd,
    };
    match HolderServer::new(PathBuf::from(sock_path), sid, &create, did, &daemon_sock) {
        Ok(mut srv) => {
            srv.run();
            0
        }
        Err(e) => {
            eprintln!("side2d hold: {e}");
            1
        }
    }
}

// ---------- Daemon-side HeldTerminal proxy ----------

#[derive(Default)]
pub struct PumpResult {
    pub frame_updated: bool,
    pub agent_updated: bool,
    pub agent_updates: Vec<(AgentStatusUpdate, Option<Box<AgentTurnReport>>)>,
    pub eof: bool,
    pub signals: Vec<TerminalSignal>,
    pub exited: Option<TerminalExited>,
    pub(crate) rpc_replies: Vec<(ReplyTo, Message)>,
}

// Pair asynchronous replies with their original connection. Descriptors can
// be recycled while a holder is busy or its socket is reconnecting.
#[derive(Debug, Clone)]
pub(crate) enum ReplyTo {
    Ipc {
        fd: RawFd,
        cookie: u64,
        rid: RequestId,
    },
    McpEdit(Box<crate::mcp_edits::PendingEdit>),
    McpRead {
        fd: RawFd,
        key: u64,
    },
    LookupCwd {
        fd: RawFd,
        cookie: u64,
        rid: RequestId,
        query: Box<side2_proto::TranscriptFind>,
    },
    WebSocket(WsReply),
    Agent(Box<crate::ws_v2_dispatch::PendingAgent>),
}

#[derive(Debug, Clone)]
pub(crate) struct WsReply {
    pub fd: RawFd,
    pub client_id: u64,
    pub id: serde_json::Value,
    pub op: WsDeferredOp,
}

#[derive(Debug, Clone, Copy)]
pub(crate) enum WsDeferredOp {
    Create,
    Resize,
    Attach { binary_frames: bool, stream_id: u64 },
    Scrollback { start_row: u32 },
    ImageUpload,
    ImageFetch,
}

struct PendingRpc {
    due_ms: u64,
    retry_on_io: bool,
    req: Message,
    reply: ReplyTo,
}

pub struct HeldTerminal {
    local: Option<Terminal>,
    sock_path: PathBuf,
    conn: Option<OwnedFd>,
    incoming: Vec<u8>,
    outgoing: VecDeque<Vec<u8>>,
    out_offset: usize,
    out_bytes: usize,
    next_req: u64,
    pushes: VecDeque<Message>,
    deferred_replies: VecDeque<Packet>,
    pending_rpcs: BTreeMap<u64, PendingRpc>,
    screen: TerminalScreen,
    agent_status: AgentStatusUpdate,
    pub holder_capabilities: u64,
    pub summary: TerminalSummary,
    pub created_at_ms: u64,
    pub last_activity_ms: u64,
    pub attention: bool,
    pub unread: bool,
}

impl HeldTerminal {
    pub fn from_local(local: Terminal) -> Self {
        let summary = local.summary.clone();
        let created_at_ms = local.created_at_ms;
        let last_activity_ms = local.last_activity_ms;
        let agent_status = local.current_agent_status().clone();
        let screen = TerminalScreen::new(summary.session_id, summary.cols, summary.rows);
        Self {
            local: Some(local),
            sock_path: PathBuf::new(),
            conn: None,
            incoming: Vec::new(),
            outgoing: VecDeque::new(),
            out_offset: 0,
            out_bytes: 0,
            next_req: 1,
            pushes: VecDeque::new(),
            deferred_replies: VecDeque::new(),
            pending_rpcs: BTreeMap::new(),
            screen,
            agent_status,
            holder_capabilities: WIRE_CAP_AGENT_SUBMIT
                | WIRE_CAP_AGENT_PROMPT_V2
                | WIRE_CAP_AGENT_EXEC_SHELL_SUBMIT,
            summary,
            created_at_ms,
            last_activity_ms,
            attention: false,
            unread: false,
        }
    }

    pub fn from_connected_holder(
        id: SessionId,
        conn: OwnedFd,
        sock_path: PathBuf,
        handshake_timeout_ms: u64,
    ) -> Result<Self, Problem> {
        let now_wall = wall_now_ms();
        let mut ht = Self {
            local: None,
            sock_path,
            conn: Some(conn),
            incoming: Vec::new(),
            outgoing: VecDeque::new(),
            out_offset: 0,
            out_bytes: 0,
            next_req: 1,
            pushes: VecDeque::new(),
            deferred_replies: VecDeque::new(),
            pending_rpcs: BTreeMap::new(),
            screen: TerminalScreen::new(id, 80, 24),
            agent_status: AgentStatusUpdate {
                session_id: id,
                state: AgentState::Unknown,
                source: "unknown".into(),
                detail: String::new(),
                harness: String::new(),
                external_session_id: String::new(),
                seq: 0,
            },
            holder_capabilities: 0,
            summary: TerminalSummary {
                session_id: id,
                cols: 80,
                rows: 24,
                alive: true,
                exit_status: -1,
                generation: Generation(0),
            },
            created_at_ms: now_wall,
            last_activity_ms: now_wall,
            attention: false,
            unread: false,
        };
        ht.init_connected_holder(handshake_timeout_ms)?;
        Ok(ht)
    }

    fn init_connected_holder(&mut self, handshake_timeout_ms: u64) -> Result<(), Problem> {
        let fd = self
            .conn
            .as_ref()
            .ok_or_else(|| Problem::io("holder disconnected"))?
            .as_raw_fd();
        set_socket_timeouts(fd, handshake_timeout_ms);
        let deadline = steady_now_ms() + handshake_timeout_ms;

        let listing = match self.sync_rpc(Message::TerminalList(TerminalList {}), deadline)? {
            Message::TerminalListing(l) => l,
            _ => return Err(Problem::io("unexpected holder TerminalList reply")),
        };
        if listing.terminals.len() != 1 || listing.terminals[0].session_id != self.summary.session_id
        {
            return Err(Problem::io("holder session identity mismatch"));
        }
        self.summary = listing.terminals[0].clone();

        let screen = match self.sync_rpc(
            Message::TerminalAttach(TerminalAttach {
                session_id: self.summary.session_id,
                last_seen_generation: Generation(0),
            }),
            deadline,
        )? {
            Message::TerminalFrame(f) => f,
            _ => return Err(Problem::io("unexpected holder TerminalAttach reply")),
        };
        if screen.session_id != self.summary.session_id {
            return Err(Problem::io("holder snapshot identity mismatch"));
        }
        self.summary.generation = screen.generation;
        self.screen.apply(screen);

        set_socket_timeouts(fd, 0);
        set_nonblock(fd)?;
        let res = self.pump_read();
        if res.eof || self.conn.is_none() {
            return Err(Problem::io("holder disconnected during handshake"));
        }
        Ok(())
    }

    pub fn spawn_held(
        id: SessionId,
        args: &TerminalCreate,
        did: DaemonId,
        daemon_sock: &Path,
        holders_dir: &Path,
    ) -> Result<Self, Problem> {
        let sock_path = Self::launch_holder(id, args, did, daemon_sock, holders_dir)?;
        Self::await_holder(id, sock_path)
    }

    pub fn launch_holder(
        id: SessionId,
        args: &TerminalCreate,
        did: DaemonId,
        daemon_sock: &Path,
        holders_dir: &Path,
    ) -> Result<PathBuf, Problem> {
        private_directory(holders_dir)?;
        let sock_path = holders_dir.join(format!("term-{}.sock", id.0));
        let _ = fs::remove_file(&sock_path);

        let exe = self_exe_path();
        let mut argv_str = vec![
            exe.to_string_lossy().into_owned(),
            "hold".into(),
            "--socket".into(),
            sock_path.to_string_lossy().into_owned(),
            "--id".into(),
            id.0.to_string(),
            "--cols".into(),
            args.cols.to_string(),
            "--rows".into(),
            args.rows.to_string(),
            "--cwd".into(),
            args.cwd.clone(),
            "--daemon-id".into(),
            did.0.to_string(),
            "--daemon-sock".into(),
            daemon_sock.to_string_lossy().into_owned(),
            "--".into(),
        ];
        argv_str.extend(args.argv.iter().cloned());

        let c_exe = CString::new(argv_str[0].as_str())
            .map_err(|_| Problem::invalid("NUL in self_exe"))?;
        let c_args: Vec<CString> = argv_str
            .iter()
            .map(|s| CString::new(s.as_str()).map_err(|_| Problem::invalid("NUL in holder arg")))
            .collect::<Result<_, _>>()?;
        let mut ptrs: Vec<*const libc::c_char> = c_args.iter().map(|s| s.as_ptr()).collect();
        ptrs.push(std::ptr::null());
        let c_log = holder_log_path(holders_dir)
            .and_then(|p| CString::new(p.as_os_str().as_encoded_bytes()).ok());

        let child = unsafe { libc::fork() };
        if child < 0 {
            return Err(Problem::io(format!(
                "fork holder: {}",
                io::Error::last_os_error()
            )));
        }
        if child == 0 {
            unsafe {
                let _ = libc::setsid();
                let grand = libc::fork();
                if grand < 0 {
                    libc::_exit(127);
                }
                if grand > 0 {
                    libc::_exit(0);
                }
                let devnull = libc::open(c"/dev/null".as_ptr(), libc::O_RDWR);
                if devnull >= 0 {
                    libc::dup2(devnull, 0);
                    libc::dup2(devnull, 1);
                    libc::dup2(devnull, 2);
                    if devnull > 2 {
                        libc::close(devnull);
                    }
                }
                // Startup errors and panic messages would otherwise be lost.
                if let Some(log) = c_log.as_ref() {
                    let fd = libc::open(
                        log.as_ptr(),
                        libc::O_WRONLY | libc::O_CREAT | libc::O_APPEND | libc::O_NOFOLLOW,
                        0o600 as libc::c_uint,
                    );
                    if fd >= 0 {
                        libc::dup2(fd, 2);
                        if fd > 2 {
                            libc::close(fd);
                        }
                    }
                }
                let mut empty: libc::sigset_t = std::mem::zeroed();
                libc::sigemptyset(&mut empty);
                libc::sigprocmask(libc::SIG_SETMASK, &empty, std::ptr::null_mut());
                libc::execv(c_exe.as_ptr(), ptrs.as_ptr());
                libc::_exit(127);
            }
        }
        loop {
            let r = unsafe { libc::waitpid(child, std::ptr::null_mut(), 0) };
            if r >= 0 || io::Error::last_os_error().raw_os_error() != Some(libc::EINTR) {
                break;
            }
        }
        Ok(sock_path)
    }

    pub fn await_holder(id: SessionId, sock_path: PathBuf) -> Result<Self, Problem> {
        let addr = unix_sockaddr(&sock_path)?;
        for _ in 0..500 {
            let fd = unsafe {
                libc::socket(
                    libc::AF_UNIX,
                    libc::SOCK_STREAM | libc::SOCK_CLOEXEC | libc::SOCK_NONBLOCK,
                    0,
                )
            };
            if fd >= 0 {
                let s = unsafe { OwnedFd::from_raw_fd(fd) };
                let rc = unsafe {
                    libc::connect(
                        s.as_raw_fd(),
                        (&addr as *const libc::sockaddr_un).cast::<libc::sockaddr>(),
                        std::mem::size_of::<libc::sockaddr_un>() as libc::socklen_t,
                    )
                };
                if rc == 0 {
                    return Self::from_connected_holder(
                        id,
                        s,
                        sock_path,
                        SPAWN_HANDSHAKE_TIMEOUT_MS,
                    );
                }
            }
            std::thread::sleep(Duration::from_millis(5));
        }
        Err(Problem::io("timed out waiting for side2d hold socket"))
    }

    /// Reconnect to an existing holder socket non-destructively.
    /// Returns `(Option<HeldTerminal>, reason, confirmed_gone)`.
    pub fn reconnect_held(
        id: SessionId,
        sock_path: PathBuf,
    ) -> (Option<Self>, String, bool) {
        match connect_holder_socket(&sock_path) {
            ConnectOutcome::Connected(s) => {
                match Self::from_connected_holder(id, s, sock_path, HANDSHAKE_TIMEOUT_MS) {
                    Ok(ht) => (Some(ht), String::new(), false),
                    Err(e) => (None, format!("handshake failed: {e}"), false),
                }
            }
            ConnectOutcome::TransientFailure(reason) => (None, reason, false),
            ConnectOutcome::ConfirmedDead(reason) => (None, reason, true),
        }
    }

    pub fn is_held(&self) -> bool {
        self.local.is_none()
    }

    pub fn sock_path(&self) -> &Path {
        &self.sock_path
    }

    pub fn raw_fd(&self) -> Option<RawFd> {
        if let Some(local) = &self.local {
            local.master_raw_fd()
        } else {
            self.conn.as_ref().map(|c| c.as_raw_fd())
        }
    }

    pub fn local_pid(&self) -> libc::pid_t {
        self.local.as_ref().map(|l| l.pid).unwrap_or(-1)
    }

    pub fn clear_local_pid(&mut self) {
        if let Some(l) = &mut self.local {
            l.pid = -1;
        }
    }

    pub fn disconnect_holder(&mut self) {
        self.conn = None;
        self.incoming.clear();
        self.outgoing.clear();
        self.out_offset = 0;
        self.out_bytes = 0;
    }

    pub fn resume_from(&mut self, old: &mut HeldTerminal) {
        if old.created_at_ms > 0 {
            self.created_at_ms = old.created_at_ms;
        }
        if old.last_activity_ms > 0 {
            self.last_activity_ms = old.last_activity_ms;
        }
        if self.created_at_ms > 0 && self.last_activity_ms < self.created_at_ms {
            self.last_activity_ms = self.created_at_ms;
        }
        self.attention = old.attention;
        self.unread = old.unread;
        if self.agent_status.source == "unknown" {
            self.agent_status = old.agent_status.clone();
        }
        self.pending_rpcs = std::mem::take(&mut old.pending_rpcs);
    }

    pub fn wants_write(&self) -> bool {
        if let Some(local) = &self.local {
            local.wants_write()
        } else {
            !self.outgoing.is_empty()
        }
    }

    pub fn next_local_hold_deadline_ms(&self) -> u64 {
        self.local
            .as_ref()
            .map(|l| l.render_hold_deadline_ms())
            .unwrap_or(0)
    }

    pub fn flush_local_hold_if_expired(&mut self, now_ms: u64) -> PumpResult {
        let mut res = PumpResult::default();
        let Some(local) = &mut self.local else {
            return res;
        };
        if !local.is_render_held(now_ms) && local.render_hold_deadline_ms() == 0 {
            if let Ok(Some(frame)) = local.capture(false) {
                self.summary = local.summary.clone();
                res.frame_updated = true;
                let _ = frame;
            }
            res.signals = local.take_signals();
            if local.take_agent_status_changed() {
                self.agent_status = local.current_agent_status().clone();
                res.agent_updated = true;
            }
        }
        res
    }

    pub fn current_agent_status(&self) -> &AgentStatusUpdate {
        if let Some(local) = &self.local {
            local.current_agent_status()
        } else {
            &self.agent_status
        }
    }

    pub(crate) fn screen(&self) -> &TerminalScreen {
        if let Some(local) = &self.local {
            local.screen()
        } else {
            &self.screen
        }
    }

    pub fn current_screen(&self) -> &TerminalFrame {
        self.screen().current()
    }

    pub fn attach(&self, seen: Generation) -> TerminalFrame {
        self.screen().attach(seen).into_owned()
    }

    fn sync_rpc(&mut self, req: Message, mut deadline_ms: u64) -> Result<Message, Problem> {
        let fd = self
            .conn
            .as_ref()
            .ok_or_else(|| Problem::io("holder disconnected"))?
            .as_raw_fd();
        if deadline_ms == 0 {
            deadline_ms = steady_now_ms() + 1000;
        }
        while let Some(front) = self.outgoing.front() {
            let slice = &front[self.out_offset..];
            write_all_blocking(fd, slice, deadline_ms)?;
            self.out_bytes = self.out_bytes.saturating_sub(slice.len());
            self.out_offset = 0;
            self.outgoing.pop_front();
        }
        let rid = RequestId(self.next_req);
        self.next_req += 1;
        let encoded = encode(&Packet {
            request_id: rid,
            message: req,
        })?;
        write_all_blocking(fd, &encoded, deadline_ms)?;

        loop {
            if deadline_ms > 0 && steady_now_ms() >= deadline_ms {
                return Err(Problem::io("holder rpc timeout"));
            }
            let pkt = if self.incoming.len() >= 4 {
                let sz = payload_size(&self.incoming[..4])? as usize;
                if self.incoming.len() - 4 >= sz {
                    let p = decode(&self.incoming[4..4 + sz])?;
                    self.incoming.drain(..4 + sz);
                    p
                } else {
                    let mut buf = [0u8; 4096];
                    let n = unsafe {
                        libc::recv(fd, buf.as_mut_ptr().cast::<libc::c_void>(), buf.len(), 0)
                    };
                    if n < 0 {
                        let err = io::Error::last_os_error().raw_os_error().unwrap_or(0);
                        if err == libc::EINTR {
                            continue;
                        }
                        if err == libc::EAGAIN || err == libc::EWOULDBLOCK {
                            let rem = deadline_ms.saturating_sub(steady_now_ms()).min(2500) as i32;
                            let mut pfd = libc::pollfd {
                                fd,
                                events: libc::POLLIN,
                                revents: 0,
                            };
                            let r = unsafe { libc::poll(&mut pfd, 1, rem) };
                            if r <= 0 {
                                return Err(Problem::io("holder rpc timeout"));
                            }
                            continue;
                        }
                        return Err(Problem::io("holder disconnected"));
                    }
                    if n == 0 {
                        return Err(Problem::io("holder disconnected"));
                    }
                    self.incoming.extend_from_slice(&buf[..n as usize]);
                    continue;
                }
            } else if !self.incoming.is_empty() {
                let mut buf = [0u8; 4096];
                let n = unsafe {
                    libc::recv(fd, buf.as_mut_ptr().cast::<libc::c_void>(), buf.len(), 0)
                };
                if n <= 0 {
                    let err = io::Error::last_os_error().raw_os_error().unwrap_or(0);
                    if n < 0 && (err == libc::EINTR || err == libc::EAGAIN || err == libc::EWOULDBLOCK)
                    {
                        std::thread::sleep(Duration::from_millis(2));
                        continue;
                    }
                    return Err(Problem::io("holder disconnected"));
                }
                self.incoming.extend_from_slice(&buf[..n as usize]);
                continue;
            } else {
                read_packet_blocking(fd, deadline_ms)?
            };

            if pkt.request_id.0 == 0 {
                self.pushes.push_back(pkt.message);
                continue;
            }
            if pkt.request_id == rid {
                if let Message::ErrorResponse(err) = pkt.message {
                    return Err(Problem::new(err.code, err.message));
                }
                return Ok(pkt.message);
            }
            self.deferred_replies.push_back(pkt);
        }
    }

    fn enqueue_frame(&mut self, encoded: Vec<u8>) -> Result<(), Problem> {
        if self.conn.is_none() {
            return Err(Problem::io("holder disconnected"));
        }
        if encoded.len() > HOLDER_OUT_LIMIT.saturating_sub(self.out_bytes) {
            return Err(Problem::limit("holder output queue full"));
        }
        self.out_bytes += encoded.len();
        self.outgoing.push_back(encoded);
        if !self.pump_write() {
            self.disconnect_holder();
            return Err(Problem::io("holder write failed"));
        }
        Ok(())
    }

    fn enqueue_async(&mut self, m: Message) -> Result<(), Problem> {
        let encoded = encode(&Packet {
            request_id: RequestId(0),
            message: m,
        })?;
        self.enqueue_frame(encoded)
    }

    pub(crate) fn start_rpc(
        &mut self,
        req: Message,
        due_ms: u64,
        retry_on_io: bool,
        reply: ReplyTo,
    ) -> Result<(), Problem> {
        if self.conn.is_none() {
            return Err(Problem::io("holder disconnected"));
        }
        if let Message::TerminalResize(ref r) = req {
            if r.cols == 0
                || r.rows == 0
                || r.cols > 512
                || r.rows > 512
                || (r.cols as u32) * (r.rows as u32) > 32768
            {
                return Err(Problem::limit("invalid terminal dimensions"));
            }
            if !self.summary.alive {
                return Err(Problem::invalid("terminal closed"));
            }
        }
        if self.pending_rpcs.len() >= 128 {
            return Err(Problem::limit("too many pending holder requests"));
        }
        let rid = RequestId(self.next_req);
        self.next_req += 1;
        // Legacy holders understand AgentReport. Keep the round metadata
        // locally until the holder acknowledges this exact status change.
        let wire = match &req {
            Message::AgentTurnReport(turn) => Message::AgentReport(turn.report.clone()),
            other => other.clone(),
        };
        let encoded = encode(&Packet {
            request_id: rid,
            message: wire,
        })?;
        self.pending_rpcs.insert(
            rid.0,
            PendingRpc {
                due_ms,
                retry_on_io,
                req,
                reply,
            },
        );
        match self.enqueue_frame(encoded) {
            Ok(()) => Ok(()),
            Err(e) if e.code == ErrorCode::Io && self.conn.is_none() => {
                // Keep pending RPC so reconnect can replay idempotent requests
                // (or fail non-idempotent ones cleanly).
                Ok(())
            }
            Err(e) => {
                self.pending_rpcs.remove(&rid.0);
                Err(e)
            }
        }
    }

    pub fn forget_client(&mut self, fd: RawFd) {
        // The IPC descriptor can be reused as soon as its socket closes.
        // Discard late replies and never replay reads for a departed client.
        self.pending_rpcs.retain(|_, pending| match &pending.reply {
            ReplyTo::Ipc { fd: owner, .. } => {
                *owner != fd || matches!(pending.req, Message::AgentTurnReport(_))
            }
            ReplyTo::McpRead { fd: owner, .. } | ReplyTo::LookupCwd { fd: owner, .. } => {
                *owner != fd
            }
            // The agent receipt must still be committed after a disconnect.
            ReplyTo::WebSocket(_) | ReplyTo::Agent(_) | ReplyTo::McpEdit(_) => true,
        });
    }

    pub(crate) fn forget_web_clients(&mut self, ids: &[u64]) {
        self.pending_rpcs.retain(|_, pending| {
            !matches!(
                &pending.reply, ReplyTo::WebSocket(ws) if ids.contains(&ws.client_id)
            )
        });
    }

    pub(crate) fn cancel_pending_attach(&mut self, client_id: u64) -> Option<serde_json::Value> {
        let rid = self
            .pending_rpcs
            .iter()
            .find_map(|(&rid, pending)| match &pending.reply {
                ReplyTo::WebSocket(ws)
                    if ws.client_id == client_id
                        && matches!(ws.op, WsDeferredOp::Attach { .. }) =>
                {
                    Some(rid)
                }
                _ => None,
            })?;
        match self.pending_rpcs.remove(&rid)?.reply {
            ReplyTo::WebSocket(ws) => Some(ws.id),
            _ => unreachable!(),
        }
    }

    pub(crate) fn fail_pending_rpcs(
        &mut self,
        code: ErrorCode,
        msg: &str,
    ) -> Vec<(ReplyTo, Message)> {
        let doomed = std::mem::take(&mut self.pending_rpcs);
        doomed
            .into_values()
            .map(|p| {
                (
                    p.reply,
                    Message::ErrorResponse(ErrorResponse {
                        code,
                        message: msg.to_string(),
                    }),
                )
            })
            .collect()
    }

    pub(crate) fn expire_rpcs(&mut self, now_ms: u64) -> Vec<(ReplyTo, Message)> {
        let expired_ids: Vec<u64> = self
            .pending_rpcs
            .iter()
            .filter(|(_, p)| p.due_ms <= now_ms)
            .map(|(&id, _)| id)
            .collect();
        let mut out = Vec::new();
        for id in expired_ids {
            if let Some(p) = self.pending_rpcs.remove(&id) {
                out.push((
                    p.reply,
                    Message::ErrorResponse(ErrorResponse {
                        code: ErrorCode::Io,
                        message: "holder rpc timeout".into(),
                    }),
                ));
            }
        }
        out
    }

    pub(crate) fn replay_pending_rpcs(&mut self, now_ms: u64) -> Vec<(ReplyTo, Message)> {
        if self.pending_rpcs.is_empty() {
            return Vec::new();
        }
        let old = std::mem::take(&mut self.pending_rpcs);
        let mut immediate = Vec::new();
        for (_, mut p) in old {
            if p.due_ms <= now_ms {
                immediate.push((
                    p.reply,
                    Message::ErrorResponse(ErrorResponse {
                        code: ErrorCode::Io,
                        message: "holder rpc timeout".into(),
                    }),
                ));
                continue;
            }
            if !p.retry_on_io || self.conn.is_none() {
                immediate.push((
                    p.reply,
                    Message::ErrorResponse(ErrorResponse {
                        code: ErrorCode::Io,
                        message: "holder disconnected".into(),
                    }),
                ));
                continue;
            }
            let rid = RequestId(self.next_req);
            self.next_req += 1;
            let encoded = match encode(&Packet {
                request_id: rid,
                message: p.req.clone(),
            }) {
                Ok(b) => b,
                Err(e) => {
                    immediate.push((
                        p.reply,
                        Message::ErrorResponse(ErrorResponse {
                            code: e.code,
                            message: e.message,
                        }),
                    ));
                    continue;
                }
            };
            p.retry_on_io = false;
            self.pending_rpcs.insert(rid.0, p);
            if let Err(e) = self.enqueue_frame(encoded) {
                if let Some(failed) = self.pending_rpcs.remove(&rid.0) {
                    immediate.push((
                        failed.reply,
                        Message::ErrorResponse(ErrorResponse {
                            code: e.code,
                            message: e.message,
                        }),
                    ));
                }
            }
        }
        immediate
    }

    pub fn next_rpc_deadline_ms(&self) -> u64 {
        self.pending_rpcs
            .values()
            .map(|p| p.due_ms)
            .min()
            .unwrap_or(u64::MAX)
    }

    pub fn has_pending_rpcs(&self) -> bool {
        !self.pending_rpcs.is_empty()
    }

    pub fn blocks(&mut self, limit: u32) -> Result<TerminalBlocks, Problem> {
        if let Some(local) = &self.local {
            return Ok(local.blocks(limit));
        }
        match self.sync_rpc(
            Message::TerminalBlocksRead(TerminalBlocksRead {
                session_id: self.summary.session_id,
                max_blocks: limit,
            }),
            0,
        )? {
            Message::TerminalBlocks(b) => Ok(b),
            _ => Err(Problem::io("unexpected blocks reply")),
        }
    }

    pub fn history(&mut self, req: &TerminalScrollbackRead) -> Result<ScrollbackRows, Problem> {
        if let Some(local) = &self.local {
            return local.history(req);
        }
        match self.sync_rpc(Message::TerminalScrollbackRead(req.clone()), 0)? {
            Message::ScrollbackRows(r) => Ok(r),
            _ => Err(Problem::io("unexpected scrollback reply")),
        }
    }

    pub fn resize(&mut self, req: &TerminalResize) -> Result<bool, Problem> {
        if let Some(local) = &mut self.local {
            local.resize(req)?;
            let changed = local.capture(true)?.is_some();
            self.summary = local.summary.clone();
            return Ok(changed);
        }
        if req.cols == 0
            || req.rows == 0
            || req.cols > 512
            || req.rows > 512
            || (req.cols as u32) * (req.rows as u32) > 32768
        {
            return Err(Problem::limit("invalid terminal dimensions"));
        }
        if !self.summary.alive {
            return Err(Problem::invalid("terminal closed"));
        }
        self.sync_rpc(Message::TerminalResize(req.clone()), 0)?;
        self.summary.cols = req.cols;
        self.summary.rows = req.rows;
        Ok(false)
    }

    pub fn queue(&mut self, bytes: &[u8]) -> Result<(), Problem> {
        if let Some(local) = &mut self.local {
            local.queue(bytes)?;
            return local.flush();
        }
        if !self.summary.alive {
            return Err(Problem::invalid("terminal closed"));
        }
        self.enqueue_async(Message::TerminalInputBytes(TerminalInputBytes {
            session_id: self.summary.session_id,
            bytes: WireBytes(bytes.to_vec()),
        }))
    }

    pub fn key(&mut self, ev: &TerminalKeyEvent) -> Result<(), Problem> {
        if let Some(local) = &mut self.local {
            local.key(ev)?;
            return local.flush();
        }
        if !self.summary.alive {
            return Err(Problem::invalid("terminal closed"));
        }
        self.enqueue_async(Message::TerminalKeyEvent(ev.clone()))
    }

    pub fn paste(&mut self, utf8: &[u8]) -> Result<(), Problem> {
        if let Some(local) = &mut self.local {
            local.paste(utf8)?;
            return local.flush();
        }
        if !self.summary.alive {
            return Err(Problem::invalid("terminal closed"));
        }
        self.enqueue_async(Message::TerminalPaste(TerminalPaste {
            session_id: self.summary.session_id,
            utf8: WireBytes(utf8.to_vec()),
        }))
    }

    pub fn send_signal(&mut self, sig: i32) -> Result<(), Problem> {
        if let Some(local) = &self.local {
            local.send_signal(sig);
            return Ok(());
        }
        self.enqueue_async(Message::TerminalClose(TerminalClose {
            session_id: self.summary.session_id,
            signal: sig,
        }))
    }

    pub fn supports_submit(&self) -> bool {
        self.local.is_some() || (self.holder_capabilities & WIRE_CAP_AGENT_SUBMIT) != 0
    }

    pub fn supports_prompt_v2(&self) -> bool {
        self.local.is_some() || (self.holder_capabilities & WIRE_CAP_AGENT_PROMPT_V2) != 0
    }

    pub fn supports_exec_shell_submit(&self) -> bool {
        self.local.is_some() || (self.holder_capabilities & WIRE_CAP_AGENT_EXEC_SHELL_SUBMIT) != 0
    }

    pub fn submit_local_agent(&mut self, req: &AgentSubmit) -> Result<(), Problem> {
        let Some(local) = &mut self.local else {
            return Err(Problem::invalid("not a local terminal"));
        };
        let fg = probe_foreground_agent(local.master_raw_fd(), local.pid);
        let direct_pid = direct_agent_pid(local.pid, &req.harness, true);
        local.submit_agent(req, direct_pid, fg.pid, &fg.harness, &fg.external_session_id)?;
        self.last_activity_ms = local.last_activity_ms;
        Ok(())
    }

    pub fn close_holder(&mut self) {
        if self.local.is_some() {
            return;
        }
        let _ = self.enqueue_async(Message::TerminalClose(TerminalClose {
            session_id: self.summary.session_id,
            signal: -1,
        }));
        self.disconnect_holder();
    }

    pub fn apply_agent_report(&mut self, rep: AgentReport) -> Result<(), Problem> {
        if let Some(local) = &mut self.local {
            local.apply_agent_report(rep);
            self.agent_status = local.current_agent_status().clone();
            return Ok(());
        }
        let reply = self.sync_rpc(Message::AgentReport(rep), 0)?;
        if let Message::AgentStatusUpdate(st) = reply {
            self.agent_status = st;
        }
        Ok(())
    }

    pub fn set_agent_identity(&mut self, harness: &str, ext_id: &str) -> Result<(), Problem> {
        if let Some(local) = &mut self.local {
            local.set_agent_identity(harness, ext_id);
            self.agent_status = local.current_agent_status().clone();
            return Ok(());
        }
        self.enqueue_async(Message::TerminalSessionRegister(TerminalSessionRegister {
            session_id: self.summary.session_id,
            harness: harness.to_string(),
            external_session_id: ext_id.to_string(),
            cwd: String::new(),
        }))
    }

    pub fn mark_local_exited(&mut self, exit_status: i32) {
        self.summary.alive = false;
        self.summary.exit_status = exit_status;
        if let Some(local) = &mut self.local {
            local.summary.alive = false;
            local.summary.exit_status = exit_status;
            local.mark_exited();
            self.agent_status = local.current_agent_status().clone();
        }
    }

    pub fn has_pending_pushes(&self) -> bool {
        !self.pushes.is_empty() || !self.deferred_replies.is_empty() || !self.incoming.is_empty()
    }

    fn ingest_reply(&mut self, pkt: Packet, res: &mut PumpResult) {
        if let Some(p) = self.pending_rpcs.remove(&pkt.request_id.0) {
            if let Message::AgentStatusUpdate(ref st) = pkt.message {
                if *st != self.agent_status {
                    self.agent_status = st.clone();
                    res.agent_updated = true;
                }
                if let Message::AgentTurnReport(ref turn) = p.req {
                    if side2_vt::matches_report(st, &turn.report) {
                        // The holder can push the same transition just before
                        // replying. Annotate it once, preserving OSC order.
                        if res.agent_updates.last().is_some_and(|(prev, annotation)| {
                            annotation.is_none() && side2_vt::matches_report(prev, &turn.report)
                        }) {
                            res.agent_updates.pop();
                        }
                        res.agent_updates
                            .push((st.clone(), Some(Box::new(turn.clone()))));
                    }
                }
            }
            if matches!(pkt.message, Message::Ack(_)) {
                if let Message::TerminalResize(ref r) = p.req {
                    self.summary.cols = r.cols;
                    self.summary.rows = r.rows;
                }
            }
            res.rpc_replies.push((p.reply, pkt.message));
        }
    }

    fn ingest_push(&mut self, msg: Message, res: &mut PumpResult) {
        match msg {
            Message::ServerCapabilities(caps) => {
                self.holder_capabilities = caps.capabilities;
            }
            Message::TerminalFrame(frame) => {
                self.summary.generation = frame.generation;
                self.summary.cols = frame.cols;
                self.summary.rows = frame.rows;
                self.screen.apply(frame);
                res.frame_updated = true;
            }
            Message::TerminalSignal(sig) => {
                res.signals.push(sig);
            }
            Message::AgentStatusUpdate(st) => {
                if st != self.agent_status {
                    self.agent_status = st.clone();
                    res.agent_updated = true;
                    res.agent_updates.push((st, None));
                }
            }
            Message::TerminalExited(ex) => {
                self.summary.alive = false;
                self.summary.exit_status = if ex.term_signal != 0 {
                    128 + ex.term_signal
                } else {
                    ex.exit_code
                };
                res.exited = Some(ex);
            }
            _ => {}
        }
    }

    pub fn drain_pushes(&mut self) -> PumpResult {
        let mut res = PumpResult::default();
        while let Some(m) = self.pushes.pop_front() {
            self.ingest_push(m, &mut res);
        }
        while let Some(pkt) = self.deferred_replies.pop_front() {
            self.ingest_reply(pkt, &mut res);
        }
        res
    }

    pub fn pump_read(&mut self) -> PumpResult {
        let mut res = PumpResult::default();
        if let Some(local) = &mut self.local {
            let Some(mfd) = local.master_raw_fd() else {
                res.eof = true;
                return res;
            };
            let mut buf = [0u8; 65536];
            let mut total = 0usize;
            let mut eof = false;
            while total < PTY_DRAIN_BUDGET {
                let n = unsafe {
                    libc::read(mfd, buf.as_mut_ptr().cast::<libc::c_void>(), buf.len())
                };
                if n > 0 {
                    local.feed(&buf[..n as usize]);
                    total += n as usize;
                    continue;
                }
                if n < 0 {
                    let err = io::Error::last_os_error().raw_os_error().unwrap_or(0);
                    if err == libc::EINTR {
                        continue;
                    }
                    if err == libc::EAGAIN || err == libc::EWOULDBLOCK {
                        break;
                    }
                }
                eof = true;
                break;
            }
            if total > 0 || eof {
                if let Ok(Some(_)) = local.capture(eof) {
                    self.summary = local.summary.clone();
                    res.frame_updated = true;
                }
                res.signals = local.take_signals();
                let osc = local.take_osc_updates();
                let changed = local.take_agent_status_changed();
                if !osc.is_empty() || changed {
                    self.agent_status = local.current_agent_status().clone();
                    res.agent_updated = true;
                    for u in osc {
                        res.agent_updates.push((u, None));
                    }
                    if changed
                        && res.agent_updates.last().map(|(s, _)| s) != Some(&self.agent_status)
                    {
                        res.agent_updates.push((self.agent_status.clone(), None));
                    }
                }
            }
            if eof {
                local.close_master();
                res.eof = true;
            }
            return res;
        }

        // Detached holder socket read
        while let Some(m) = self.pushes.pop_front() {
            self.ingest_push(m, &mut res);
        }
        while let Some(pkt) = self.deferred_replies.pop_front() {
            self.ingest_reply(pkt, &mut res);
        }
        let Some(fd) = self.conn.as_ref().map(|c| c.as_raw_fd()) else {
            res.eof = true;
            return res;
        };
        let mut buf = [0u8; 65536];
        loop {
            let n = unsafe {
                libc::recv(fd, buf.as_mut_ptr().cast::<libc::c_void>(), buf.len(), 0)
            };
            if n > 0 {
                self.incoming.extend_from_slice(&buf[..n as usize]);
                continue;
            }
            if n < 0 {
                let err = io::Error::last_os_error().raw_os_error().unwrap_or(0);
                if err == libc::EINTR {
                    continue;
                }
                if err == libc::EAGAIN || err == libc::EWOULDBLOCK {
                    break;
                }
            }
            res.eof = true;
            break;
        }
        let mut offset = 0usize;
        while self.incoming.len() - offset >= 4 {
            let Ok(sz) = payload_size(&self.incoming[offset..offset + 4]) else {
                res.eof = true;
                break;
            };
            let sz = sz as usize;
            if self.incoming.len() - offset - 4 < sz {
                break;
            }
            let Ok(pkt) = decode(&self.incoming[offset + 4..offset + 4 + sz]) else {
                res.eof = true;
                break;
            };
            offset += 4 + sz;
            if pkt.request_id.0 == 0 {
                self.ingest_push(pkt.message, &mut res);
            } else {
                self.ingest_reply(pkt, &mut res);
            }
        }
        if offset > 0 {
            self.incoming.drain(..offset);
        }
        res
    }

    pub fn pump_write(&mut self) -> bool {
        if let Some(local) = &mut self.local {
            return local.flush().is_ok();
        }
        let Some(fd) = self.conn.as_ref().map(|c| c.as_raw_fd()) else {
            return false;
        };
        while let Some(front) = self.outgoing.front() {
            let slice = &front[self.out_offset..];
            let n = unsafe {
                libc::send(
                    fd,
                    slice.as_ptr().cast::<libc::c_void>(),
                    slice.len(),
                    libc::MSG_NOSIGNAL,
                )
            };
            if n < 0 {
                let err = io::Error::last_os_error().raw_os_error().unwrap_or(0);
                if err == libc::EINTR {
                    continue;
                }
                if err == libc::EAGAIN || err == libc::EWOULDBLOCK {
                    return true;
                }
                return false;
            }
            if n == 0 {
                return false;
            }
            self.out_offset += n as usize;
            self.out_bytes = self.out_bytes.saturating_sub(n as usize);
            if self.out_offset == front.len() {
                self.out_offset = 0;
                self.outgoing.pop_front();
            }
        }
        true
    }
}
