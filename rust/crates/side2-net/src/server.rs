//! Single-threaded raw Linux `epoll` daemon server (`side2d daemon`).
//!
//! Handles UDS binary IPC, detached/in-process terminals, non-destructive holder
//! recovery & auto-reconnect, workspace/tab/space CRUD, wire v5 negotiation +
//! replay ring + compact frames + lag coalescing, agent status + attention/unread
//! indicators, and dead-terminal reaping.

use std::collections::{BTreeMap, BTreeSet, VecDeque};
use std::fs;
use std::io;
use std::os::fd::{AsRawFd, OwnedFd, RawFd};
use std::path::PathBuf;
use std::rc::Rc;
use std::sync::mpsc;

use rand::RngCore;
use rustix::event::epoll;
use side2_core::{
    default_socket, default_state, fetch_image, flatten_split_nodes, init_log_from_env,
    load_dead_timestamps, log_info, parse_auto_close_mode, parse_log_format, parse_log_level,
    parse_ttl_seconds, plan_reap_sweep, read_config_file, read_config_manifest,
    reconcile_dead_timestamps, save_dead_timestamps, set_log_format, set_log_level,
    write_config_file, ReapCandidate, ReapConfig, ReapPaneAction, WorkspaceStore,
};
use side2_proto::{
    decode, encode, pack_frame, payload_size, valid_utf8, Ack, AgentState, AgentStatusListing,
    AgentStatusUpdate, BufferListing, ConfigChanged, DaemonId, ErrorCode, ErrorResponse,
    EventSeqMarker, Generation, LayoutUpdated, Message, Packet, PaneKind, Pong, Problem,
    PromptListing, PromptV2Listing, RequestId, ServerCapabilities, SessionId, SignalKind,
    SplitNode, TabUpdate, TabUpdateIfRevision, TerminalCreate, TerminalCreated, TerminalExited,
    TerminalLifecycleEvent, TerminalLifecycleKind, TerminalListing, TerminalSessionRegister,
    TerminalStatusUpdate, TerminalSummary, TranscriptPath, Welcome, WorkspaceStateUpdated,
    CONFIG_SERVER_REVISION, LIFECYCLE_SERVER_REVISION, PROTOCOL_VERSION, WIRE_CAP_COMPACT_FRAMES,
    WIRE_CAP_EVENT_REPLAY, WIRE_CAP_HEARTBEAT, WIRE_CAP_IMAGE_FETCH, WIRE_CAP_LIFECYCLE_EVENTS,
    WIRE_CAP_PROMPT_V2, WIRE_CAP_TAB_UPDATE_IF_REVISION, WIRE_CAP_TERMINAL_RENAME,
    WIRE_CAP_TERMINAL_SEND_SIGNAL, WIRE_CAP_WORKSPACE_EDITS,
};
use side2_vt::{steady_now_ms, wall_now_ms, Terminal};

use crate::holder::{HeldTerminal, PumpResult};
use crate::unix_io::{
    accept_unix_nonblock, bind_unix_listener, create_eventfd, create_signalfd, drain_eventfd,
    read_signalfd, signal_eventfd, Epoll,
};

const QUEUE_LIMIT: usize = 24 * 1024 * 1024;
const MAX_EVENT_RING: usize = 512;
const SUPPORTED_WIRE_CAPS: u64 = WIRE_CAP_COMPACT_FRAMES
    | WIRE_CAP_EVENT_REPLAY
    | WIRE_CAP_HEARTBEAT
    | WIRE_CAP_IMAGE_FETCH
    | WIRE_CAP_TERMINAL_RENAME
    | WIRE_CAP_LIFECYCLE_EVENTS
    | WIRE_CAP_TAB_UPDATE_IF_REVISION
    | WIRE_CAP_TERMINAL_SEND_SIGNAL
    | WIRE_CAP_WORKSPACE_EDITS
    | WIRE_CAP_PROMPT_V2;

pub struct DaemonConfig {
    pub socket_path: PathBuf,
    pub state_dir: PathBuf,
    pub use_holders: bool,
    pub allow_mcp_terminal_read: bool,
    pub reap: ReapConfig,
}

impl Default for DaemonConfig {
    fn default() -> Self {
        let use_holders = std::env::var("SIDE2_NO_HOLDERS").as_deref() != Ok("1");
        let mut reap = ReapConfig::default();
        if let Ok(v) = std::env::var("SIDE2_DEAD_ORPHAN_TTL") {
            if let Ok(s) = parse_ttl_seconds(&v, "SIDE2_DEAD_ORPHAN_TTL") {
                reap.dead_orphan_ttl_s = s;
            }
        }
        if let Ok(v) = std::env::var("SIDE2_DEAD_KEPT_TTL") {
            if let Ok(s) = parse_ttl_seconds(&v, "SIDE2_DEAD_KEPT_TTL") {
                reap.dead_kept_ttl_s = s;
            }
        }
        if let Ok(v) = std::env::var("SIDE2_AUTO_CLOSE_EXITED") {
            if let Ok(m) = parse_auto_close_mode(&v, "SIDE2_AUTO_CLOSE_EXITED") {
                reap.auto_close_exited = m;
            }
        }
        if let Ok(v) = std::env::var("SIDE2_AUTO_CLOSE_GRACE_S") {
            if let Ok(s) = parse_ttl_seconds(&v, "SIDE2_AUTO_CLOSE_GRACE_S") {
                reap.auto_close_grace_s = s;
            }
        }
        Self {
            socket_path: default_socket(),
            state_dir: default_state(),
            use_holders,
            allow_mcp_terminal_read: false,
            reap,
        }
    }
}

struct Client {
    _socket: OwnedFd,
    ready: bool,
    bridge: bool,
    config_capable: bool,
    closing: bool,
    drop_flag: bool,
    capabilities: u64,
    min_frame_interval_ms: u16,
    max_queued_bytes: u32,
    last_frame_ms: u64,
    incoming: Vec<u8>,
    outgoing: VecDeque<(Rc<Vec<u8>>, usize)>,
    queued: usize,
    attached: BTreeSet<SessionId>,
    last_sent: BTreeMap<SessionId, Generation>,
    pending_frames: BTreeSet<SessionId>,
}

impl Client {
    fn new(socket: OwnedFd) -> Self {
        Self {
            _socket: socket,
            ready: false,
            bridge: false,
            config_capable: false,
            closing: false,
            drop_flag: false,
            capabilities: 0,
            min_frame_interval_ms: 16,
            max_queued_bytes: 1024 * 1024,
            last_frame_ms: 0,
            incoming: Vec::new(),
            outgoing: VecDeque::new(),
            queued: 0,
            attached: BTreeSet::new(),
            last_sent: BTreeMap::new(),
            pending_frames: BTreeSet::new(),
        }
    }
}

struct PendingHolder {
    sock_path: PathBuf,
    next_retry_ms: u64,
}

struct ReconnectResult {
    sid: SessionId,
    terminal: Option<HeldTerminal>,
    gone: bool,
}

#[derive(Default)]
struct AgentProbeState {
    previous_state: AgentState,
    has_published: bool,
    published_state: AgentState,
    published_source: String,
    published_detail: String,
}

pub struct DaemonServer {
    id: DaemonId,
    socket_path: PathBuf,
    state_dir: PathBuf,
    use_holders: bool,
    reap: ReapConfig,
    store: WorkspaceStore,
    ep: Epoll,
    signals: OwnedFd,
    listener: OwnedFd,
    wakeup_efd: OwnedFd,
    reconnect_tx: mpsc::Sender<ReconnectResult>,
    reconnect_rx: mpsc::Receiver<ReconnectResult>,
    reconnecting: BTreeSet<SessionId>,
    reconnect_queue: VecDeque<SessionId>,
    running: bool,
    clients: BTreeMap<RawFd, Client>,
    terminals: BTreeMap<SessionId, HeldTerminal>,
    masters: BTreeMap<RawFd, SessionId>,
    late_holders: BTreeMap<SessionId, PendingHolder>,
    probes: BTreeMap<SessionId, AgentProbeState>,
    dead_since_ms: BTreeMap<SessionId, u64>,
    exited_local: BTreeMap<SessionId, TerminalExited>,
    next_event_seq: u64,
    event_ring: VecDeque<(u64, Message)>,
    last_reap_ms: u64,
}

impl DaemonServer {
    pub fn new(cfg: DaemonConfig) -> Result<Self, Problem> {
        let abs_socket = if cfg.socket_path.is_absolute() {
            cfg.socket_path
        } else {
            std::env::current_dir()
                .map_err(|e| Problem::io(format!("cwd: {e}")))?
                .join(cfg.socket_path)
        };
        let abs_state = if cfg.state_dir.is_absolute() {
            cfg.state_dir
        } else {
            std::env::current_dir()
                .map_err(|e| Problem::io(format!("cwd: {e}")))?
                .join(cfg.state_dir)
        };

        let signals = create_signalfd()?;
        let wakeup_efd = create_eventfd()?;
        let ep = Epoll::new()?;
        let store = WorkspaceStore::open(&abs_state)?;
        let listener = bind_unix_listener(&abs_socket, 64)?;
        ep.add(listener.as_raw_fd(), epoll::EventFlags::IN)?;
        ep.add(signals.as_raw_fd(), epoll::EventFlags::IN)?;
        ep.add(wakeup_efd.as_raw_fd(), epoll::EventFlags::IN)?;

        let mut id_bytes = [0u8; 8];
        rand::rngs::OsRng.fill_bytes(&mut id_bytes);
        let mut did = u64::from_ne_bytes(id_bytes);
        if did == 0 {
            did = 1;
        }

        let (reconnect_tx, reconnect_rx) = mpsc::channel();
        let dead_since_ms = load_dead_timestamps(&abs_state);
        let mut srv = Self {
            id: DaemonId(did),
            socket_path: abs_socket,
            state_dir: abs_state,
            use_holders: cfg.use_holders,
            reap: cfg.reap,
            store,
            ep,
            signals,
            listener,
            wakeup_efd,
            reconnect_tx,
            reconnect_rx,
            reconnecting: BTreeSet::new(),
            reconnect_queue: VecDeque::new(),
            running: true,
            clients: BTreeMap::new(),
            terminals: BTreeMap::new(),
            masters: BTreeMap::new(),
            late_holders: BTreeMap::new(),
            probes: BTreeMap::new(),
            dead_since_ms,
            exited_local: BTreeMap::new(),
            next_event_seq: 0,
            event_ring: VecDeque::new(),
            last_reap_ms: 0,
        };
        srv.recover_holders();
        srv.reconcile_dead();
        log_info(
            "server",
            &format!(
                "side2d starting socket={} state={} holders={}",
                srv.socket_path.display(),
                srv.state_dir.display(),
                srv.use_holders
            ),
        );
        Ok(srv)
    }

    fn holders_dir(&self) -> PathBuf {
        self.state_dir.join("holders")
    }

    fn arm_client_fd(&self, fd: RawFd) {
        if let Some(c) = self.clients.get(&fd) {
            if c.drop_flag {
                return;
            }
            let mut flags = epoll::EventFlags::RDHUP;
            if !c.closing {
                flags |= epoll::EventFlags::IN;
            }
            if !c.outgoing.is_empty() {
                flags |= epoll::EventFlags::OUT;
            }
            let _ = self.ep.modify(fd, flags);
        }
    }

    fn arm_terminal_fd(&self, sid: SessionId) {
        if let Some(t) = self.terminals.get(&sid) {
            if let Some(fd) = t.raw_fd() {
                let mut flags = epoll::EventFlags::IN;
                if t.wants_write() {
                    flags |= epoll::EventFlags::OUT;
                }
                let _ = self.ep.modify(fd, flags);
            }
        }
    }

    fn enqueue_to(&mut self, fd: RawFd, blob: Rc<Vec<u8>>) {
        let Some(c) = self.clients.get_mut(&fd) else {
            return;
        };
        if c.drop_flag {
            return;
        }
        if blob.len() > QUEUE_LIMIT.saturating_sub(c.queued) {
            c.drop_flag = true;
            return;
        }
        let was_empty = c.outgoing.is_empty();
        c.queued += blob.len();
        c.outgoing.push_back((blob, 0));
        if was_empty {
            self.arm_client_fd(fd);
        }
    }

    fn should_replay_event(msg: &Message) -> bool {
        !matches!(
            msg,
            Message::TerminalFrame(_) | Message::CompactTerminalFrame(_)
        )
    }

    fn emit(&mut self, msg: Message, attached_filter: Option<SessionId>) {
        let mut seq = 0u64;
        if Self::should_replay_event(&msg) {
            self.next_event_seq += 1;
            seq = self.next_event_seq;
            self.event_ring.push_back((seq, msg.clone()));
            while self.event_ring.len() > MAX_EVENT_RING {
                self.event_ring.pop_front();
            }
        }
        let Ok(raw) = encode(&Packet {
            request_id: RequestId(0),
            message: msg.clone(),
        }) else {
            return;
        };
        let blob = Rc::new(raw);
        let seq_blob = if seq > 0 {
            encode(&Packet {
                request_id: RequestId(0),
                message: Message::EventSeqMarker(EventSeqMarker { seq }),
            })
            .ok()
            .map(Rc::new)
        } else {
            None
        };
        let is_lifecycle = matches!(msg, Message::TerminalLifecycleEvent(_));
        let is_config = matches!(msg, Message::ConfigChanged(_));

        let fds: Vec<RawFd> = self.clients.keys().copied().collect();
        for fd in fds {
            let (send, wants_seq) = {
                let Some(c) = self.clients.get(&fd) else {
                    continue;
                };
                let ok = if !c.ready || c.drop_flag || c.closing || c.bridge {
                    false
                } else if is_lifecycle && (c.capabilities & WIRE_CAP_LIFECYCLE_EVENTS) == 0 {
                    false
                } else if is_config && !c.config_capable {
                    false
                } else if let Some(sid) = attached_filter {
                    c.attached.contains(&sid)
                } else {
                    true
                };
                (ok, (c.capabilities & WIRE_CAP_EVENT_REPLAY) != 0)
            };
            if send {
                self.enqueue_to(fd, blob.clone());
                if wants_seq {
                    if let Some(sb) = &seq_blob {
                        self.enqueue_to(fd, sb.clone());
                    }
                }
            }
        }
    }

    fn replay_events_to_client(&mut self, fd: RawFd, resume_seq: u64) {
        let (caps, config_capable) = match self.clients.get(&fd) {
            Some(c) if c.ready && !c.drop_flag && !c.closing => (c.capabilities, c.config_capable),
            _ => return,
        };
        if (caps & WIRE_CAP_EVENT_REPLAY) == 0 || resume_seq == 0 {
            return;
        }
        let mut last_sent_seq = resume_seq;
        let to_send: Vec<(u64, Message)> = self
            .event_ring
            .iter()
            .filter(|(seq, _)| *seq > resume_seq)
            .cloned()
            .collect();
        for (seq, ev) in to_send {
            if matches!(ev, Message::TerminalLifecycleEvent(_))
                && (caps & WIRE_CAP_LIFECYCLE_EVENTS) == 0
            {
                continue;
            }
            if matches!(ev, Message::ConfigChanged(_)) && !config_capable {
                continue;
            }
            if let Ok(raw) = encode(&Packet {
                request_id: RequestId(0),
                message: ev,
            }) {
                self.enqueue_to(fd, Rc::new(raw));
            }
            if let Ok(raw) = encode(&Packet {
                request_id: RequestId(0),
                message: Message::EventSeqMarker(EventSeqMarker { seq }),
            }) {
                self.enqueue_to(fd, Rc::new(raw));
            }
            last_sent_seq = seq;
        }
        if let Some(&(back_seq, _)) = self.event_ring.back() {
            if back_seq > last_sent_seq {
                if let Ok(raw) = encode(&Packet {
                    request_id: RequestId(0),
                    message: Message::EventSeqMarker(EventSeqMarker { seq: back_seq }),
                }) {
                    self.enqueue_to(fd, Rc::new(raw));
                }
            }
        }
    }

    fn list_terminals(&self) -> Vec<TerminalSummary> {
        self.terminals
            .values()
            .map(|t| t.summary.clone())
            .collect()
    }

    fn flush_client_frames(&mut self, fd: RawFd, force: bool) {
        let now = steady_now_ms();
        let (todo, caps, max_q, cur_q) = {
            let Some(c) = self.clients.get_mut(&fd) else {
                return;
            };
            if c.pending_frames.is_empty() || c.drop_flag || c.closing || !c.ready {
                return;
            }
            if c.queued >= c.max_queued_bytes as usize {
                return;
            }
            if !force
                && (c.queued > 0 || c.min_frame_interval_ms > 16)
                && c.last_frame_ms > 0
                && now >= c.last_frame_ms
                && now - c.last_frame_ms < c.min_frame_interval_ms as u64
            {
                return;
            }
            (
                std::mem::take(&mut c.pending_frames),
                c.capabilities,
                c.max_queued_bytes as usize,
                c.queued,
            )
        };

        let mut queued_now = cur_q;
        let mut remaining = BTreeSet::new();
        let mut iter = todo.into_iter();
        while let Some(sid) = iter.next() {
            if queued_now >= max_q {
                remaining.insert(sid);
                remaining.extend(iter);
                break;
            }
            let (attached, seen) = match self.clients.get(&fd) {
                Some(c) => (
                    c.attached.contains(&sid),
                    c.last_sent.get(&sid).copied().unwrap_or(Generation(0)),
                ),
                None => return,
            };
            if !attached {
                continue;
            }
            let Some(t) = self.terminals.get(&sid) else {
                continue;
            };
            if seen == t.summary.generation {
                continue;
            }
            let frame = t.attach(seen);
            let gen = frame.generation;
            let pkt_msg = if (caps & WIRE_CAP_COMPACT_FRAMES) != 0 {
                match pack_frame(&frame) {
                    Ok(cf) => Message::CompactTerminalFrame(cf),
                    Err(_) => Message::TerminalFrame(frame),
                }
            } else {
                Message::TerminalFrame(frame)
            };
            let Ok(raw) = encode(&Packet {
                request_id: RequestId(0),
                message: pkt_msg,
            }) else {
                continue;
            };
            if raw.len() > QUEUE_LIMIT.saturating_sub(queued_now) {
                remaining.insert(sid);
                remaining.extend(iter);
                break;
            }
            queued_now += raw.len();
            if let Some(c) = self.clients.get_mut(&fd) {
                c.last_sent.insert(sid, gen);
            }
            self.enqueue_to(fd, Rc::new(raw));
        }
        if let Some(c) = self.clients.get_mut(&fd) {
            c.pending_frames.extend(remaining);
            c.last_frame_ms = now;
        }
    }

    fn notify_frame(&mut self, sid: SessionId) {
        let targets: Vec<(RawFd, bool)> = self
            .clients
            .iter()
            .filter(|(_, c)| c.ready && !c.drop_flag && !c.bridge && c.attached.contains(&sid))
            .map(|(&fd, c)| (fd, c.queued == 0 && c.min_frame_interval_ms <= 16))
            .collect();
        for (fd, immediate) in targets {
            if let Some(c) = self.clients.get_mut(&fd) {
                c.pending_frames.insert(sid);
            }
            if immediate {
                self.flush_client_frames(fd, true);
            }
        }
    }

    fn publish_agent(&mut self, sid: SessionId, only_if_changed: bool) -> Option<AgentStatusUpdate> {
        let (ag, alive, exit_status, old_unread, old_attention) = {
            let t = self.terminals.get(&sid)?;
            (
                t.current_agent_status().clone(),
                t.summary.alive,
                t.summary.exit_status,
                t.unread,
                t.attention,
            )
        };

        let probe = self.probes.entry(sid).or_default();
        let mut new_unread = old_unread;
        if ag.state == AgentState::Working {
            new_unread = false;
        } else if probe.previous_state == AgentState::Working
            && (ag.state == AgentState::Idle
                || ag.state == AgentState::Unknown
                || (ag.state == AgentState::Exited && ag.source == "hook"))
        {
            new_unread = true;
        }
        let newly_blocked = ag.state == AgentState::Blocked
            && probe.previous_state != AgentState::Blocked
            && !old_attention;
        probe.previous_state = ag.state;
        let new_attention = old_attention || newly_blocked;

        let status_changed = !probe.has_published
            || ag.state != probe.published_state
            || ag.source != probe.published_source
            || ag.detail != probe.published_detail;

        if let Some(t) = self.terminals.get_mut(&sid) {
            t.unread = new_unread;
            t.attention = new_attention;
        }

        if new_unread != old_unread || newly_blocked {
            self.emit(
                Message::TerminalStatusUpdate(TerminalStatusUpdate {
                    session_id: sid,
                    attention: new_attention,
                    unread: new_unread,
                    alive,
                    exit_status,
                }),
                None,
            );
        }

        if !ag.harness.is_empty() && !ag.external_session_id.is_empty() {
            let reg = TerminalSessionRegister {
                session_id: sid,
                harness: ag.harness.clone(),
                external_session_id: ag.external_session_id.clone(),
                cwd: String::new(),
            };
            if let Ok(true) = self.store.register_terminal_session(&reg) {
                let ws = self.store.workspace().clone();
                self.emit(
                    Message::WorkspaceStateUpdated(WorkspaceStateUpdated { state: ws }),
                    None,
                );
            }
        }

        if !only_if_changed || status_changed {
            let probe = self.probes.entry(sid).or_default();
            probe.has_published = true;
            probe.published_state = ag.state;
            probe.published_source = ag.source.clone();
            probe.published_detail = ag.detail.clone();
            self.emit(Message::AgentStatusUpdate(ag.clone()), None);
        }
        Some(ag)
    }

    fn record_terminal_dead(&mut self, sid: SessionId) {
        let now = wall_now_ms();
        if !self.dead_since_ms.contains_key(&sid) {
            self.dead_since_ms.insert(sid, now);
            save_dead_timestamps(&self.state_dir, &self.dead_since_ms);
        }
    }

    fn reconcile_dead(&mut self) {
        let cands: Vec<ReapCandidate> = self
            .terminals
            .values()
            .map(|t| ReapCandidate {
                session_id: t.summary.session_id,
                alive: t.summary.alive,
                exit_status: t.summary.exit_status,
            })
            .collect();
        if reconcile_dead_timestamps(&mut self.dead_since_ms, &cands, wall_now_ms()) {
            save_dead_timestamps(&self.state_dir, &self.dead_since_ms);
        }
    }

    fn apply_pump_result(&mut self, sid: SessionId, res: PumpResult) {
        let mut status_changed = false;
        if res.frame_updated {
            self.notify_frame(sid);
        }
        for s in res.signals {
            let is_alert = matches!(s.kind, SignalKind::Notification | SignalKind::Bell);
            self.emit(Message::TerminalSignal(s), Some(sid));
            if is_alert {
                if let Some(t) = self.terminals.get_mut(&sid) {
                    if !t.attention {
                        t.attention = true;
                        status_changed = true;
                    }
                }
            }
        }
        if res.agent_updated {
            self.publish_agent(sid, false);
        } else if res.frame_updated
            && self.terminals.get(&sid).is_some_and(|t| t.is_held())
        {
            self.publish_agent(sid, true);
        }
        if let Some(ex) = res.exited {
            self.record_terminal_dead(sid);
            self.emit(Message::TerminalExited(ex), Some(sid));
            let exit_status = self
                .terminals
                .get(&sid)
                .map(|t| t.summary.exit_status)
                .unwrap_or(-1);
            let ws_rev = self.store.workspace().workspace_rev;
            self.emit(
                Message::TerminalLifecycleEvent(TerminalLifecycleEvent {
                    session_id: sid,
                    kind: TerminalLifecycleKind::Exited,
                    exit_status,
                    workspace_rev: ws_rev,
                    cause: "exited".into(),
                }),
                None,
            );
            status_changed = true;
        }
        if status_changed {
            if let Some(t) = self.terminals.get(&sid) {
                self.emit(
                    Message::TerminalStatusUpdate(TerminalStatusUpdate {
                        session_id: sid,
                        attention: t.attention,
                        unread: t.unread,
                        alive: t.summary.alive,
                        exit_status: t.summary.exit_status,
                    }),
                    None,
                );
            }
        }
        self.send_rpc_replies(sid, res.rpc_replies);
    }

    fn send_rpc_replies(&mut self, sid: SessionId, replies: Vec<(RawFd, RequestId, Message)>) {
        for (cfd, rid, mut msg) in replies {
            if matches!(msg, Message::AgentStatusUpdate(_)) {
                if let Some(st) = self.publish_agent(sid, false) {
                    msg = Message::AgentStatusUpdate(st);
                }
            }
            if let Ok(raw) = encode(&Packet {
                request_id: rid,
                message: msg,
            }) {
                self.enqueue_to(cfd, Rc::new(raw));
            }
        }
    }

    fn adopt_holder(&mut self, sid: SessionId, ht: HeldTerminal) {
        if let Some(fd) = ht.raw_fd() {
            let _ = self.ep.add(fd, epoll::EventFlags::IN);
            self.masters.insert(fd, sid);
        }
        let alive = ht.summary.alive;
        let mut ht = ht;
        let res = ht.drain_pushes();
        self.terminals.insert(sid, ht);
        self.apply_pump_result(sid, res);
        if !alive || self.terminals.get(&sid).is_some_and(|t| !t.summary.alive) {
            self.record_terminal_dead(sid);
        }
    }

    fn recover_holders(&mut self) {
        if !self.use_holders {
            return;
        }
        let hdir = self.holders_dir();
        let Ok(entries) = fs::read_dir(&hdir) else {
            return;
        };
        for entry in entries.flatten() {
            let name = entry.file_name().to_string_lossy().into_owned();
            let Some(rest) = name.strip_prefix("term-") else {
                continue;
            };
            let Some(id_str) = rest.strip_suffix(".sock") else {
                continue;
            };
            let Ok(raw_id) = id_str.parse::<u64>() else {
                continue;
            };
            if raw_id == 0 || raw_id == u64::MAX || id_str != raw_id.to_string() {
                continue;
            }
            let sid = SessionId(raw_id);
            let sock_path = entry.path();
            let (maybe_ht, _reason, _gone) = HeldTerminal::reconnect_held(sid, sock_path.clone());
            if let Some(ht) = maybe_ht {
                self.store.reserve_session_id(raw_id);
                self.adopt_holder(sid, ht);
            } else if fs::symlink_metadata(&sock_path).is_ok() {
                self.store.reserve_session_id(raw_id);
                self.late_holders.insert(
                    sid,
                    PendingHolder {
                        sock_path,
                        next_retry_ms: steady_now_ms() + 250,
                    },
                );
            }
        }
    }

    fn retry_late_holders(&mut self) {
        if !self.use_holders || self.late_holders.is_empty() {
            return;
        }
        let now = steady_now_ms();
        let due: Vec<SessionId> = self
            .late_holders
            .iter()
            .filter(|(_, p)| now >= p.next_retry_ms)
            .map(|(&sid, _)| sid)
            .collect();
        for sid in due {
            let Some(sock_path) = self.late_holders.get(&sid).map(|p| p.sock_path.clone()) else {
                continue;
            };
            let (maybe_ht, _reason, gone) = HeldTerminal::reconnect_held(sid, sock_path.clone());
            if let Some(ht) = maybe_ht {
                self.late_holders.remove(&sid);
                self.adopt_holder(sid, ht);
            } else if gone || fs::symlink_metadata(&sock_path).is_err() {
                self.late_holders.remove(&sid);
            } else if let Some(p) = self.late_holders.get_mut(&sid) {
                p.next_retry_ms = steady_now_ms() + 250;
            }
        }
    }

    fn schedule_reconnect_holder(&mut self, sid: SessionId) {
        let is_held = self.terminals.get(&sid).is_some_and(|t| t.is_held());
        if !is_held {
            return;
        }
        if let Some(old_fd) = self.terminals.get(&sid).and_then(|t| t.raw_fd()) {
            self.ep.delete(old_fd);
            self.masters.remove(&old_fd);
        }
        if let Some(t) = self.terminals.get_mut(&sid) {
            t.disconnect_holder();
        }
        if !self.reconnecting.contains(&sid) && !self.reconnect_queue.contains(&sid) {
            self.reconnect_queue.push_back(sid);
        }
        self.pump_reconnect_queue();
    }

    fn pump_reconnect_queue(&mut self) {
        while self.reconnecting.len() < 2 {
            let Some(sid) = self.reconnect_queue.pop_front() else {
                break;
            };
            let Some(sock_path) = self
                .terminals
                .get(&sid)
                .filter(|t| t.is_held() && t.raw_fd().is_none())
                .map(|t| t.sock_path().to_path_buf())
            else {
                continue;
            };
            self.reconnecting.insert(sid);
            let tx = self.reconnect_tx.clone();
            let wake_fd = self.wakeup_efd.as_raw_fd();
            std::thread::spawn(move || {
                let (terminal, _reason, gone) = HeldTerminal::reconnect_held(sid, sock_path);
                let _ = tx.send(ReconnectResult {
                    sid,
                    terminal,
                    gone,
                });
                signal_eventfd(wake_fd);
            });
        }
    }

    fn poll_reconnects(&mut self) {
        while let Ok(res) = self.reconnect_rx.try_recv() {
            self.reconnecting.remove(&res.sid);
            let sid = res.sid;
            if let Some(mut fresh) = res.terminal {
                if let Some(old) = self.terminals.get_mut(&sid) {
                    if old.raw_fd().is_some() {
                        continue;
                    }
                    fresh.resume_from(old);
                } else {
                    continue;
                }
                if let Some(fd) = fresh.raw_fd() {
                    let _ = self.ep.add(fd, epoll::EventFlags::IN);
                    self.masters.insert(fd, sid);
                }
                let alive = fresh.summary.alive;
                let pr = fresh.drain_pushes();
                let replay_errs = fresh.replay_pending_rpcs(steady_now_ms());
                self.terminals.insert(sid, fresh);
                self.notify_frame(sid);
                self.apply_pump_result(sid, pr);
                self.send_rpc_replies(sid, replay_errs);
                self.publish_agent(sid, true);
                if !alive || self.terminals.get(&sid).is_some_and(|t| !t.summary.alive) {
                    self.record_terminal_dead(sid);
                    if let Some(t) = self.terminals.get(&sid) {
                        self.emit(
                            Message::TerminalStatusUpdate(TerminalStatusUpdate {
                                session_id: sid,
                                attention: t.attention,
                                unread: t.unread,
                                alive: false,
                                exit_status: t.summary.exit_status,
                            }),
                            None,
                        );
                    }
                }
                self.arm_terminal_fd(sid);
            } else if res.gone {
                self.mark_holder_gone(sid);
            } else {
                let failed = self
                    .terminals
                    .get_mut(&sid)
                    .map(|t| t.fail_pending_rpcs(ErrorCode::Io, "holder disconnected"))
                    .unwrap_or_default();
                self.send_rpc_replies(sid, failed);
            }
        }
        self.pump_reconnect_queue();
    }

    fn mark_holder_gone(&mut self, sid: SessionId) {
        if let Some(old_fd) = self.terminals.get(&sid).and_then(|t| t.raw_fd()) {
            self.ep.delete(old_fd);
            self.masters.remove(&old_fd);
        }
        let (was_alive, failed_rpcs) = if let Some(t) = self.terminals.get_mut(&sid) {
            t.disconnect_holder();
            let failed = t.fail_pending_rpcs(ErrorCode::Io, "holder disconnected");
            let a = t.summary.alive;
            if a {
                t.summary.alive = false;
                t.summary.exit_status = -1;
            }
            (a, failed)
        } else {
            (false, Vec::new())
        };
        self.send_rpc_replies(sid, failed_rpcs);
        if was_alive {
            self.record_terminal_dead(sid);
            self.emit(
                Message::TerminalExited(TerminalExited {
                    session_id: sid,
                    exit_code: -1,
                    term_signal: 0,
                }),
                Some(sid),
            );
            let ws_rev = self.store.workspace().workspace_rev;
            self.emit(
                Message::TerminalLifecycleEvent(TerminalLifecycleEvent {
                    session_id: sid,
                    kind: TerminalLifecycleKind::Exited,
                    exit_status: -1,
                    workspace_rev: ws_rev,
                    cause: "holder_gone".into(),
                }),
                None,
            );
            if let Some(t) = self.terminals.get(&sid) {
                self.emit(
                    Message::TerminalStatusUpdate(TerminalStatusUpdate {
                        session_id: sid,
                        attention: t.attention,
                        unread: t.unread,
                        alive: false,
                        exit_status: -1,
                    }),
                    None,
                );
            }
        }
    }

    fn destroy_terminal(
        &mut self,
        sid: SessionId,
        pane_action: ReapPaneAction,
        cause: &str,
    ) {
        if let Some(mut t) = self.terminals.remove(&sid) {
            if let Some(fd) = t.raw_fd() {
                self.ep.delete(fd);
                self.masters.remove(&fd);
            }
            t.close_holder();
            let exit_status = t.summary.exit_status;
            self.probes.remove(&sid);
            self.exited_local.remove(&sid);
            if self.dead_since_ms.remove(&sid).is_some() {
                save_dead_timestamps(&self.state_dir, &self.dead_since_ms);
            }
            for c in self.clients.values_mut() {
                c.attached.remove(&sid);
                c.last_sent.remove(&sid);
                c.pending_frames.remove(&sid);
            }
            let ws_changed = match pane_action {
                ReapPaneAction::ClosePane => self.store.close_terminal_pane(sid).unwrap_or(false),
                ReapPaneAction::DetachKeep => {
                    self.store.detach_reaped_terminal(sid).unwrap_or(false)
                }
                ReapPaneAction::None => false,
            };
            if ws_changed {
                let ws = self.store.workspace().clone();
                self.emit(Message::WorkspaceStateUpdated(WorkspaceStateUpdated { state: ws }), None);
            }
            let ws_rev = self.store.workspace().workspace_rev;
            self.emit(
                Message::TerminalLifecycleEvent(TerminalLifecycleEvent {
                    session_id: sid,
                    kind: TerminalLifecycleKind::Removed,
                    exit_status,
                    workspace_rev: ws_rev,
                    cause: cause.into(),
                }),
                None,
            );
        }
    }

    fn emit_detached_terminals(&mut self, before: &BTreeSet<SessionId>, cause: &str) {
        let after = self.store.referenced_sessions();
        let ws_rev = self.store.workspace().workspace_rev;
        for &sid in before.difference(&after) {
            if let Some(t) = self.terminals.get(&sid) {
                let exit_status = t.summary.exit_status;
                self.emit(
                    Message::TerminalLifecycleEvent(TerminalLifecycleEvent {
                        session_id: sid,
                        kind: TerminalLifecycleKind::Detached,
                        exit_status,
                        workspace_rev: ws_rev,
                        cause: cause.into(),
                    }),
                    None,
                );
            }
        }
    }

    fn sweep_reaper(&mut self) {
        let now = steady_now_ms();
        if self.last_reap_ms > 0 && now.saturating_sub(self.last_reap_ms) < 500 {
            return;
        }
        self.last_reap_ms = now;
        let cands: Vec<ReapCandidate> = self
            .terminals
            .values()
            .map(|t| ReapCandidate {
                session_id: t.summary.session_id,
                alive: t.summary.alive,
                exit_status: t.summary.exit_status,
            })
            .collect();
        let (decisions, dirty) = plan_reap_sweep(
            &self.reap,
            self.store.workspace(),
            &cands,
            &mut self.dead_since_ms,
            wall_now_ms(),
        );
        if dirty {
            save_dead_timestamps(&self.state_dir, &self.dead_since_ms);
        }
        for dec in decisions {
            let cause = match dec.pane_action {
                ReapPaneAction::ClosePane => "auto_close_exited",
                ReapPaneAction::DetachKeep => "dead_kept_ttl",
                ReapPaneAction::None => "dead_orphan_ttl",
            };
            self.destroy_terminal(dec.session_id, dec.pane_action, cause);
        }
    }

    fn require_connection(&mut self, sid: SessionId) -> Result<(), Problem> {
        let (is_held, disconnected) = {
            let t = self
                .terminals
                .get(&sid)
                .ok_or_else(|| Problem::missing("unknown terminal"))?;
            (t.is_held(), t.raw_fd().is_none())
        };
        if is_held && disconnected {
            self.schedule_reconnect_holder(sid);
            return Err(Problem::io("holder reconnecting"));
        }
        Ok(())
    }

    fn with_holder_rpc<T>(
        &mut self,
        sid: SessionId,
        mut f: impl FnMut(&mut HeldTerminal) -> Result<T, Problem>,
    ) -> Result<T, Problem> {
        self.require_connection(sid)?;
        let before_fd = self.terminals.get(&sid).and_then(|t| t.raw_fd());
        let res = {
            let t = self
                .terminals
                .get_mut(&sid)
                .ok_or_else(|| Problem::missing("unknown terminal"))?;
            f(t)
        };
        match res {
            Ok(v) => {
                if let Some(t) = self.terminals.get_mut(&sid) {
                    if t.has_pending_pushes() {
                        let pr = t.drain_pushes();
                        self.apply_pump_result(sid, pr);
                    }
                }
                Ok(v)
            }
            Err(e) if e.code == ErrorCode::Io => {
                if self.terminals.get(&sid).is_some_and(|t| t.is_held()) {
                    if let Some(fd) = before_fd {
                        self.ep.delete(fd);
                        self.masters.remove(&fd);
                    }
                    self.schedule_reconnect_holder(sid);
                }
                Err(e)
            }
            Err(e) => Err(e),
        }
    }

    /// Non-idempotent PTY writes MUST NEVER be replayed on holder disconnect (`holder_write_no_replay`).
    fn with_holder_write<T>(
        &mut self,
        sid: SessionId,
        f: impl FnOnce(&mut HeldTerminal) -> Result<T, Problem>,
    ) -> Result<T, Problem> {
        self.require_connection(sid)?;
        let before_fd = self.terminals.get(&sid).and_then(|t| t.raw_fd());
        let res = {
            let t = self
                .terminals
                .get_mut(&sid)
                .ok_or_else(|| Problem::missing("unknown terminal"))?;
            f(t)
        };
        match res {
            Ok(v) => {
                self.arm_terminal_fd(sid);
                Ok(v)
            }
            Err(e) => {
                if e.code == ErrorCode::Io
                    && self.terminals.get(&sid).is_some_and(|t| t.is_held())
                {
                    if let Some(fd) = before_fd {
                        self.ep.delete(fd);
                        self.masters.remove(&fd);
                    }
                    self.schedule_reconnect_holder(sid);
                    return Err(Problem::io(
                        "holder write outcome unknown after disconnect",
                    ));
                }
                Err(e)
            }
        }
    }

    fn dispatch_async_holder(
        &mut self,
        cfd: RawFd,
        rid: RequestId,
        msg: &Message,
    ) -> Result<bool, Problem> {
        let (sid, req, retry_on_io) = match msg {
            Message::TerminalResize(m) => (m.session_id, msg.clone(), true),
            Message::TerminalScrollbackRead(m) => (m.session_id, msg.clone(), true),
            Message::TerminalBlocksRead(m) => (m.session_id, msg.clone(), true),
            Message::AgentReport(m) => (m.session_id, msg.clone(), true),
            _ => return Ok(false),
        };
        let is_held = self
            .terminals
            .get(&sid)
            .ok_or_else(|| Problem::missing("unknown terminal"))?
            .is_held();
        if !is_held {
            return Ok(false);
        }
        self.require_connection(sid)?;
        let before_fd = self.terminals.get(&sid).and_then(|t| t.raw_fd());
        let due_ms = steady_now_ms() + 2500;
        let t = self
            .terminals
            .get_mut(&sid)
            .ok_or_else(|| Problem::missing("unknown terminal"))?;
        t.start_rpc(req, due_ms, retry_on_io, cfd, rid)?;
        let disconnected = t.raw_fd().is_none();
        if disconnected {
            if let Some(fd) = before_fd {
                self.ep.delete(fd);
                self.masters.remove(&fd);
            }
            self.schedule_reconnect_holder(sid);
        } else {
            self.arm_terminal_fd(sid);
        }
        Ok(true)
    }

    fn create_terminal(
        &mut self,
        req: &TerminalCreate,
        attach_client_fd: Option<RawFd>,
    ) -> Result<TerminalCreated, Problem> {
        if self.terminals.len() + self.late_holders.len() >= 128 {
            return Err(Problem::limit("terminal limit reached"));
        }
        let sid = SessionId(self.store.allocate_session_id()?);
        let obj = if self.use_holders {
            HeldTerminal::spawn_held(sid, req, self.id, &self.socket_path, &self.holders_dir())?
        } else {
            HeldTerminal::from_local(Terminal::spawn(
                sid,
                req,
                self.id,
                &self.socket_path.to_string_lossy(),
            )?)
        };
        let frame = obj.attach(Generation(0));
        let gen = frame.generation;
        self.adopt_holder(sid, obj);

        if let Some(cfd) = attach_client_fd {
            if let Some(c) = self.clients.get_mut(&cfd) {
                c.attached.insert(sid);
                c.last_sent.insert(sid, gen);
                c.pending_frames.remove(&sid);
            }
        }

        let ws_rev = self.store.workspace().workspace_rev;
        self.emit(
            Message::TerminalLifecycleEvent(TerminalLifecycleEvent {
                session_id: sid,
                kind: TerminalLifecycleKind::Created,
                exit_status: -1,
                workspace_rev: ws_rev,
                cause: "created".into(),
            }),
            None,
        );
        Ok(TerminalCreated {
            session_id: sid,
            frame,
        })
    }

    fn handle_request(&mut self, cfd: RawFd, msg: Message) -> Result<(Message, Option<u64>), Problem> {
        if let Message::Hello(h) = msg {
            if h.version < PROTOCOL_VERSION || h.version > LIFECYCLE_SERVER_REVISION {
                return Err(Problem::new(
                    ErrorCode::Version,
                    "unsupported protocol version",
                ));
            }
            let c = self
                .clients
                .get_mut(&cfd)
                .ok_or_else(|| Problem::io("client gone"))?;
            if c.ready {
                return Err(Problem::invalid("duplicate Hello"));
            }
            c.bridge = h.client_name == "side2-mcp" || h.client_name.starts_with("side2-mcp:");
            c.config_capable = h.version >= CONFIG_SERVER_REVISION;
            c.ready = true;
            return Ok((
                Message::Welcome(Welcome {
                    daemon_id: self.id,
                    version: LIFECYCLE_SERVER_REVISION,
                    terminals: self.list_terminals(),
                    buffers: Vec::new(),
                    layout: self.store.layout().clone(),
                }),
                None,
            ));
        }

        let is_ready = self.clients.get(&cfd).is_some_and(|c| c.ready);
        if !is_ready {
            return Err(Problem::new(ErrorCode::Version, "send Hello first"));
        }

        let reply = match msg {
            Message::ClientNegotiate(m) => {
                let c = self
                    .clients
                    .get_mut(&cfd)
                    .ok_or_else(|| Problem::io("client gone"))?;
                c.capabilities = m.capabilities & SUPPORTED_WIRE_CAPS;
                c.min_frame_interval_ms = if m.min_frame_interval_ms == 0 {
                    16
                } else {
                    m.min_frame_interval_ms.min(500)
                };
                c.max_queued_bytes = if m.max_queued_bytes == 0 {
                    1024 * 1024
                } else {
                    m.max_queued_bytes.clamp(64 * 1024, 8 * 1024 * 1024)
                };
                let caps = c.capabilities;
                let oldest = self.event_ring.front().map(|(s, _)| *s).unwrap_or(0);
                let replay_gap = m.resume_event_seq > 0
                    && (caps & WIRE_CAP_EVENT_REPLAY) != 0
                    && (m.resume_event_seq > self.next_event_seq
                        || (oldest > 0 && m.resume_event_seq < oldest - 1));
                let replay_from = if m.resume_event_seq > 0 && !replay_gap {
                    Some(m.resume_event_seq)
                } else {
                    None
                };
                return Ok((
                    Message::ServerCapabilities(ServerCapabilities {
                        capabilities: caps,
                        current_event_seq: self.next_event_seq,
                        oldest_event_seq: oldest,
                        replay_gap,
                    }),
                    replay_from,
                ));
            }
            Message::Ping(m) => Message::Pong(Pong {
                nonce: m.nonce,
                sent_ms: m.sent_ms,
                server_ms: steady_now_ms(),
                event_seq: self.next_event_seq,
            }),
            Message::TerminalCreate(m) => {
                Message::TerminalCreated(self.create_terminal(&m, Some(cfd))?)
            }
            Message::TerminalList(_) => Message::TerminalListing(TerminalListing {
                terminals: self.list_terminals(),
            }),
            Message::TerminalAttach(m) => {
                let sid = m.session_id;
                self.require_connection(sid)?;
                if let Some(t) = self.terminals.get_mut(&sid) {
                    if t.has_pending_pushes() {
                        let pr = t.drain_pushes();
                        self.apply_pump_result(sid, pr);
                    }
                }
                let frame = self
                    .terminals
                    .get(&sid)
                    .ok_or_else(|| Problem::missing("unknown terminal"))?
                    .attach(m.last_seen_generation);
                if let Some(c) = self.clients.get_mut(&cfd) {
                    c.attached.insert(sid);
                    c.last_sent.insert(sid, frame.generation);
                    c.pending_frames.remove(&sid);
                }
                Message::TerminalFrame(frame)
            }
            Message::TerminalDetach(m) => {
                if let Some(c) = self.clients.get_mut(&cfd) {
                    c.attached.remove(&m.session_id);
                    c.last_sent.remove(&m.session_id);
                    c.pending_frames.remove(&m.session_id);
                }
                Message::Ack(Ack {})
            }
            Message::TerminalInputBytes(m) => {
                self.with_holder_write(m.session_id, |t| t.queue(&m.bytes.0))?;
                Message::Ack(Ack {})
            }
            Message::TerminalKeyEvent(m) => {
                self.with_holder_write(m.session_id, |t| t.key(&m))?;
                Message::Ack(Ack {})
            }
            Message::TerminalPaste(m) => {
                self.with_holder_write(m.session_id, |t| t.paste(&m.utf8.0))?;
                Message::Ack(Ack {})
            }
            Message::TerminalResize(m) => {
                let sid = m.session_id;
                let changed = self.with_holder_write(sid, |t| t.resize(&m))?;
                if changed {
                    self.notify_frame(sid);
                }
                Message::Ack(Ack {})
            }
            Message::TerminalBlocksRead(m) => {
                Message::TerminalBlocks(self.with_holder_rpc(m.session_id, |t| t.blocks(m.max_blocks))?)
            }
            Message::TerminalScrollbackRead(m) => {
                Message::ScrollbackRows(self.with_holder_rpc(m.session_id, |t| t.history(&m))?)
            }
            Message::TerminalSendSignal(m) => {
                if m.signal <= 0 || m.signal >= 64 {
                    return Err(Problem::invalid("invalid signal"));
                }
                let sid = m.session_id;
                let alive = self
                    .terminals
                    .get(&sid)
                    .ok_or_else(|| Problem::missing("unknown terminal"))?
                    .summary
                    .alive;
                if !alive {
                    return Err(Problem::invalid("terminal has already exited"));
                }
                self.with_holder_write(sid, |t| t.send_signal(m.signal))?;
                Message::Ack(Ack {})
            }
            Message::TerminalClose(m) => {
                if m.signal < 0 || m.signal >= 64 {
                    return Err(Problem::invalid("invalid signal"));
                }
                let sid = m.session_id;
                let alive = self
                    .terminals
                    .get(&sid)
                    .ok_or_else(|| Problem::missing("unknown terminal"))?
                    .summary
                    .alive;
                if alive {
                    let sig = if m.signal != 0 {
                        m.signal
                    } else {
                        libc::SIGHUP
                    };
                    if let Err(e) = self.with_holder_write(sid, |t| t.send_signal(sig)) {
                        if self.terminals.get(&sid).is_some_and(|t| !t.summary.alive) {
                            self.destroy_terminal(sid, ReapPaneAction::None, "closed");
                        } else {
                            return Err(e);
                        }
                    }
                } else {
                    self.destroy_terminal(sid, ReapPaneAction::None, "closed");
                }
                Message::Ack(Ack {})
            }
            Message::TerminalRename(m) => {
                if m.session_id.0 == 0 || m.name.len() > 256 || !valid_utf8(m.name.as_bytes()) {
                    return Err(Problem::invalid("invalid terminal name"));
                }
                if self.store.terminal_rename(&m)? {
                    let ws = self.store.workspace().clone();
                    self.emit(
                        Message::WorkspaceStateUpdated(WorkspaceStateUpdated { state: ws }),
                        None,
                    );
                }
                Message::Ack(Ack {})
            }
            Message::TerminalClearFlags(m) => {
                let sid = m.session_id;
                let changed = {
                    let t = self
                        .terminals
                        .get_mut(&sid)
                        .ok_or_else(|| Problem::missing("unknown terminal"))?;
                    if t.attention || t.unread {
                        t.attention = false;
                        t.unread = false;
                        Some((t.summary.alive, t.summary.exit_status))
                    } else {
                        None
                    }
                };
                if let Some((alive, exit_status)) = changed {
                    self.emit(
                        Message::TerminalStatusUpdate(TerminalStatusUpdate {
                            session_id: sid,
                            attention: false,
                            unread: false,
                            alive,
                            exit_status,
                        }),
                        None,
                    );
                }
                Message::Ack(Ack {})
            }
            Message::TerminalSessionRegister(m) => {
                if self.store.register_terminal_session(&m)? {
                    let ws = self.store.workspace().clone();
                    self.emit(
                        Message::WorkspaceStateUpdated(WorkspaceStateUpdated { state: ws }),
                        None,
                    );
                }
                let sid = m.session_id;
                if self.terminals.get(&sid).is_some_and(|t| t.summary.alive) {
                    let _ = self.with_holder_write(sid, |t| {
                        t.set_agent_identity(&m.harness, &m.external_session_id)
                    });
                    if self.terminals.get(&sid).is_some_and(|t| !t.is_held()) {
                        self.publish_agent(sid, false);
                    }
                }
                Message::Ack(Ack {})
            }
            Message::AgentReport(m) => {
                let sid = m.session_id;
                self.with_holder_rpc(sid, |t| t.apply_agent_report(m.clone()))?;
                let st = self
                    .publish_agent(sid, false)
                    .ok_or_else(|| Problem::missing("unknown terminal"))?;
                Message::AgentStatusUpdate(st)
            }
            Message::AgentStatusList(_) => {
                let items: Vec<AgentStatusUpdate> = self
                    .terminals
                    .values()
                    .map(|t| t.current_agent_status().clone())
                    .collect();
                let alerts: Vec<TerminalStatusUpdate> = self
                    .terminals
                    .iter()
                    .filter(|(_, t)| t.attention || t.unread)
                    .map(|(&sid, t)| TerminalStatusUpdate {
                        session_id: sid,
                        attention: t.attention,
                        unread: t.unread,
                        alive: t.summary.alive,
                        exit_status: t.summary.exit_status,
                    })
                    .collect();
                let is_bridge = self.clients.get(&cfd).is_some_and(|c| c.bridge);
                if !is_bridge {
                    for alert in alerts {
                        if let Ok(raw) = encode(&Packet {
                            request_id: RequestId(0),
                            message: Message::TerminalStatusUpdate(alert),
                        }) {
                            self.enqueue_to(cfd, Rc::new(raw));
                        }
                    }
                }
                Message::AgentStatusListing(AgentStatusListing { items })
            }
            Message::LayoutGet(_) => Message::LayoutSnapshot(self.store.layout().clone()),
            Message::LayoutSet(m) => {
                let snap = self.store.layout_set(m.blob)?;
                self.emit(
                    Message::LayoutUpdated(LayoutUpdated {
                        layout: snap.clone(),
                    }),
                    None,
                );
                Message::LayoutSnapshot(snap)
            }
            Message::WorkspaceGet(_) => Message::WorkspaceState(self.store.workspace().clone()),
            Message::SpaceCreate(m) => {
                let s = self.store.space_create(&m, true)?;
                let ws = self.store.workspace().clone();
                self.emit(
                    Message::WorkspaceStateUpdated(WorkspaceStateUpdated { state: ws }),
                    None,
                );
                Message::SpaceState(s)
            }
            Message::SpaceUpdate(m) => {
                let s = self.store.space_update(&m)?;
                let ws = self.store.workspace().clone();
                self.emit(
                    Message::WorkspaceStateUpdated(WorkspaceStateUpdated { state: ws }),
                    None,
                );
                Message::SpaceState(s)
            }
            Message::SpaceUpdateIfRevision(m) => {
                if self.store.workspace().workspace_rev != m.workspace_rev {
                    return Err(Problem::new(
                        ErrorCode::RevisionConflict,
                        "workspace changed",
                    ));
                }
                let s = self.store.space_update(&m.update)?;
                let ws = self.store.workspace().clone();
                self.emit(
                    Message::WorkspaceStateUpdated(WorkspaceStateUpdated { state: ws }),
                    None,
                );
                Message::SpaceState(s)
            }
            Message::SpaceDelete(m) => {
                let before = self.store.referenced_sessions();
                self.store.space_delete(m.space_id)?;
                let ws = self.store.workspace().clone();
                self.emit(
                    Message::WorkspaceStateUpdated(WorkspaceStateUpdated { state: ws }),
                    None,
                );
                self.emit_detached_terminals(&before, "space_deleted");
                Message::Ack(Ack {})
            }
            Message::SpaceSelect(m) => {
                let ws = self.store.space_select(m.space_id)?;
                self.emit(
                    Message::WorkspaceStateUpdated(WorkspaceStateUpdated { state: ws.clone() }),
                    None,
                );
                Message::WorkspaceState(ws)
            }
            Message::TabCreate(mut m) => {
                let mut dummy = 0u32;
                flatten_split_nodes(&mut m.nodes, &mut dummy);
                let tab = self.store.tab_create(&m, true)?;
                let ws = self.store.workspace().clone();
                self.emit(
                    Message::WorkspaceStateUpdated(WorkspaceStateUpdated { state: ws }),
                    None,
                );
                Message::TabState(tab)
            }
            Message::TabUpdate(mut m) => {
                let before = self.store.referenced_sessions();
                flatten_split_nodes(&mut m.nodes, &mut m.active_leaf);
                let tab = self.store.tab_update(&m)?;
                let ws = self.store.workspace().clone();
                self.emit(
                    Message::WorkspaceStateUpdated(WorkspaceStateUpdated { state: ws }),
                    None,
                );
                self.emit_detached_terminals(&before, "pane_detached");
                Message::TabState(tab)
            }
            Message::TabUpdateIfRevision(mut m) => {
                if self.store.workspace().workspace_rev != m.workspace_rev {
                    return Err(Problem::new(
                        ErrorCode::RevisionConflict,
                        "workspace changed",
                    ));
                }
                let before = self.store.referenced_sessions();
                flatten_split_nodes(&mut m.update.nodes, &mut m.update.active_leaf);
                let tab = self.store.tab_update(&m.update)?;
                let ws = self.store.workspace().clone();
                self.emit(
                    Message::WorkspaceStateUpdated(WorkspaceStateUpdated { state: ws }),
                    None,
                );
                self.emit_detached_terminals(&before, "pane_detached");
                Message::TabState(tab)
            }
            Message::TabAddShellIfRevision(m) => {
                if self.store.workspace().workspace_rev != m.workspace_rev {
                    return Err(Problem::new(
                        ErrorCode::RevisionConflict,
                        "workspace changed",
                    ));
                }
                let tab = self
                    .store
                    .workspace()
                    .tabs
                    .iter()
                    .find(|t| t.tab_id == m.tab_id)
                    .cloned()
                    .ok_or_else(|| Problem::missing("unknown tab"))?;
                let mut nodes = tab.nodes.clone();
                let mut active = tab.active_leaf;
                flatten_split_nodes(&mut nodes, &mut active);
                if nodes.len() >= 64 {
                    return Err(Problem::limit("tab shell limit reached"));
                }
                if m.pane_name.len() > 256 || !valid_utf8(m.pane_name.as_bytes()) {
                    return Err(Problem::invalid("invalid shell name"));
                }
                let create = TerminalCreate {
                    cols: m.cols,
                    rows: m.rows,
                    cwd: m.keep.cwd.clone(),
                    argv: m.keep.argv.clone(),
                };
                let created = self.create_terminal(&create, None)?;
                let sid = created.session_id;
                nodes.push(SplitNode {
                    is_split: false,
                    vertical: false,
                    ratio_milli: 500,
                    first: 0,
                    second: 0,
                    kind: PaneKind::Terminal,
                    session_id: sid,
                    buffer_id: Default::default(),
                    pane_name: m.pane_name,
                    keep: m.keep,
                });
                let update = TabUpdateIfRevision {
                    workspace_rev: m.workspace_rev,
                    update: TabUpdate {
                        tab_id: tab.tab_id,
                        title: tab.title,
                        pinned: tab.pinned,
                        active_leaf: (nodes.len() - 1) as u32,
                        nodes,
                        labels: tab.labels,
                        meta_json: tab.meta_json,
                    },
                };
                match self.handle_request(cfd, Message::TabUpdateIfRevision(update)) {
                    Ok((msg, r)) => return Ok((msg, r)),
                    Err(e) => {
                        if !self.store.referenced_sessions().contains(&sid) {
                            self.destroy_terminal(sid, ReapPaneAction::None, "shell_add_failed");
                        }
                        return Err(e);
                    }
                }
            }
            Message::TabReorder(m) => {
                let s = self.store.tab_reorder(&m)?;
                let ws = self.store.workspace().clone();
                self.emit(
                    Message::WorkspaceStateUpdated(WorkspaceStateUpdated { state: ws }),
                    None,
                );
                Message::SpaceState(s)
            }
            Message::TabClose(m) => {
                let before = self.store.referenced_sessions();
                self.store.tab_close(m.tab_id)?;
                let ws = self.store.workspace().clone();
                self.emit(
                    Message::WorkspaceStateUpdated(WorkspaceStateUpdated { state: ws }),
                    None,
                );
                self.emit_detached_terminals(&before, "tab_closed");
                Message::Ack(Ack {})
            }
            Message::TabCloseIfRevision(m) => {
                if self.store.workspace().workspace_rev != m.workspace_rev {
                    return Err(Problem::new(
                        ErrorCode::RevisionConflict,
                        "workspace changed",
                    ));
                }
                let before = self.store.referenced_sessions();
                self.store.tab_close(m.tab_id)?;
                let ws = self.store.workspace().clone();
                self.emit(
                    Message::WorkspaceStateUpdated(WorkspaceStateUpdated { state: ws }),
                    None,
                );
                self.emit_detached_terminals(&before, "tab_closed");
                Message::Ack(Ack {})
            }
            Message::TabSelect(m) => {
                let s = self.store.tab_select(&m)?;
                let ws = self.store.workspace().clone();
                self.emit(
                    Message::WorkspaceStateUpdated(WorkspaceStateUpdated { state: ws }),
                    None,
                );
                Message::SpaceState(s)
            }
            Message::ConfigManifestGet(_) => {
                if let Some(c) = self.clients.get_mut(&cfd) {
                    c.config_capable = true;
                }
                Message::ConfigManifest(read_config_manifest()?)
            }
            Message::ConfigFileGet(m) => {
                if let Some(c) = self.clients.get_mut(&cfd) {
                    c.config_capable = true;
                }
                Message::ConfigFileData(read_config_file(&m.relpath)?)
            }
            Message::ConfigFilePut(m) => {
                if let Some(c) = self.clients.get_mut(&cfd) {
                    c.config_capable = true;
                }
                if write_config_file(&m)? {
                    self.emit(
                        Message::ConfigChanged(ConfigChanged {
                            relpath: m.relpath,
                            mtime_ms: m.mtime_ms,
                        }),
                        None,
                    );
                }
                Message::Ack(Ack {})
            }
            Message::ImageFetch(m) => Message::ImageData(fetch_image(&m)?),
            Message::TranscriptFind(m) => {
                let sid = m.session_id;
                if m.cwd.is_empty() && m.external_session_id.is_empty() {
                    if self
                        .terminals
                        .get(&sid)
                        .is_some_and(|t| t.is_held() && t.summary.alive)
                    {
                        let _ = self.with_holder_rpc(sid, |t| t.blocks(1));
                    }
                }
                let (harness, ext_id) = self
                    .terminals
                    .get(&sid)
                    .map(|t| {
                        let ag = t.current_agent_status();
                        (
                            if m.harness.is_empty() {
                                ag.harness.clone()
                            } else {
                                m.harness.clone()
                            },
                            if m.external_session_id.is_empty() {
                                ag.external_session_id.clone()
                            } else {
                                m.external_session_id.clone()
                            },
                        )
                    })
                    .unwrap_or((m.harness, m.external_session_id));
                Message::TranscriptPath(TranscriptPath {
                    path: String::new(),
                    harness,
                    external_session_id: ext_id,
                })
            }
            // Clean compatibility stubs for dropped editor/buffer/LSP/syntax subsystem (Step 0 cut)
            Message::BufferList(_) => Message::BufferListing(BufferListing { buffers: Vec::new() }),
            Message::PromptsRead(_) => Message::PromptListing(PromptListing { prompts: Vec::new() }),
            Message::PromptsV2Read(_) => {
                Message::PromptV2Listing(PromptV2Listing { prompts: Vec::new() })
            }
            Message::BufferOpen(_)
            | Message::BufferGet(_)
            | Message::BufferEdit(_)
            | Message::BufferSave(_)
            | Message::BufferClose(_)
            | Message::BufferUndo(_)
            | Message::BufferRedo(_)
            | Message::BufferPosition(_)
            | Message::BufferSetCursor(_)
            | Message::BufferHighlightsRead(_)
            | Message::BufferFoldsRead(_)
            | Message::BufferAstMove(_)
            | Message::BufferAstRange(_)
            | Message::WorkspaceSearch(_)
            | Message::BufferProposeDiff(_)
            | Message::BufferListProposals(_)
            | Message::BufferResolveHunk(_)
            | Message::DiagnosticsRead(_)
            | Message::LspHover(_)
            | Message::LspDefinition(_)
            | Message::LspComplete(_)
            | Message::AnnotationsRead(_) => {
                return Err(Problem::invalid("editor subsystem removed in Rust side2d"));
            }
            _ => return Err(Problem::invalid("expected request opcode")),
        };

        Ok((reply, None))
    }

    fn read_client(&mut self, cfd: RawFd) {
        let mut buf = [0u8; 32768];
        let n = unsafe {
            libc::recv(cfd, buf.as_mut_ptr().cast::<libc::c_void>(), buf.len(), 0)
        };
        if n < 0 {
            let err = io::Error::last_os_error().raw_os_error().unwrap_or(0);
            if err == libc::EINTR || err == libc::EAGAIN || err == libc::EWOULDBLOCK {
                return;
            }
            if let Some(c) = self.clients.get_mut(&cfd) {
                c.closing = true;
                c.drop_flag = true;
            }
            return;
        }
        if n == 0 {
            if let Some(c) = self.clients.get_mut(&cfd) {
                c.closing = true;
                if c.outgoing.is_empty() {
                    c.drop_flag = true;
                }
            }
            self.arm_client_fd(cfd);
            return;
        }

        if let Some(c) = self.clients.get_mut(&cfd) {
            c.incoming.extend_from_slice(&buf[..n as usize]);
        }

        loop {
            let step = {
                let Some(c) = self.clients.get_mut(&cfd) else {
                    return;
                };
                if c.drop_flag || c.closing || c.incoming.len() < 4 {
                    None
                } else {
                    match payload_size(&c.incoming[..4]) {
                        Ok(s) => {
                            let sz = s as usize;
                            if c.incoming.len() - 4 < sz {
                                None
                            } else {
                                let decoded = decode(&c.incoming[4..4 + sz]);
                                c.incoming.drain(..4 + sz);
                                Some(Ok(decoded))
                            }
                        }
                        Err(e) => {
                            c.incoming.clear();
                            c.closing = true;
                            Some(Err(e))
                        }
                    }
                }
            };

            let Some(step) = step else {
                break;
            };
            let decoded = match step {
                Ok(d) => d,
                Err(e) => {
                    if let Ok(raw) = encode(&Packet {
                        request_id: RequestId(0),
                        message: Message::ErrorResponse(ErrorResponse {
                            code: e.code,
                            message: e.message,
                        }),
                    }) {
                        self.enqueue_to(cfd, Rc::new(raw));
                    }
                    self.arm_client_fd(cfd);
                    break;
                }
            };
            let pkt = match decoded {
                Ok(p) => p,
                Err(_) => {
                    if let Some(c) = self.clients.get_mut(&cfd) {
                        c.drop_flag = true;
                    }
                    break;
                }
            };
            if pkt.request_id.0 == 0 {
                if let Ok(raw) = encode(&Packet {
                    request_id: RequestId(0),
                    message: Message::ErrorResponse(ErrorResponse {
                        code: ErrorCode::Invalid,
                        message: "request ID zero reserved".into(),
                    }),
                }) {
                    self.enqueue_to(cfd, Rc::new(raw));
                }
                continue;
            }

            let rid = pkt.request_id;
            let is_ready = self.clients.get(&cfd).is_some_and(|c| c.ready);
            if is_ready {
                match self.dispatch_async_holder(cfd, rid, &pkt.message) {
                    Ok(true) => continue,
                    Ok(false) => {}
                    Err(e) => {
                        if let Ok(raw) = encode(&Packet {
                            request_id: rid,
                            message: Message::ErrorResponse(ErrorResponse {
                                code: e.code,
                                message: e.message,
                            }),
                        }) {
                            self.enqueue_to(cfd, Rc::new(raw));
                        }
                        continue;
                    }
                }
            }
            match self.handle_request(cfd, pkt.message) {
                Ok((reply, replay_from)) => {
                    if let Ok(raw) = encode(&Packet {
                        request_id: rid,
                        message: reply,
                    }) {
                        self.enqueue_to(cfd, Rc::new(raw));
                    }
                    if let Some(seq) = replay_from {
                        self.replay_events_to_client(cfd, seq);
                    }
                }
                Err(e) => {
                    if let Ok(raw) = encode(&Packet {
                        request_id: rid,
                        message: Message::ErrorResponse(ErrorResponse {
                            code: e.code,
                            message: e.message,
                        }),
                    }) {
                        self.enqueue_to(cfd, Rc::new(raw));
                    }
                }
            }
        }
    }

    fn write_client(&mut self, cfd: RawFd) {
        let mut drained = false;
        {
            let Some(c) = self.clients.get_mut(&cfd) else {
                return;
            };
            while let Some((buf, off)) = c.outgoing.front_mut() {
                let slice = &buf[*off..];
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
                    c.drop_flag = true;
                    return;
                }
                if n == 0 {
                    c.drop_flag = true;
                    return;
                }
                *off += n as usize;
                c.queued = c.queued.saturating_sub(n as usize);
                if *off == buf.len() {
                    c.outgoing.pop_front();
                    drained = true;
                }
            }
            if c.closing && c.outgoing.is_empty() {
                c.drop_flag = true;
            }
        }
        if drained {
            self.flush_client_frames(cfd, false);
        }
        self.arm_client_fd(cfd);
    }

    fn handle_terminal_fd(&mut self, fd: RawFd, flags: epoll::EventFlags) {
        let Some(&sid) = self.masters.get(&fd) else {
            return;
        };
        if flags.intersects(
            epoll::EventFlags::IN | epoll::EventFlags::HUP | epoll::EventFlags::ERR,
        ) {
            let res = match self.terminals.get_mut(&sid) {
                Some(t) => t.pump_read(),
                None => return,
            };
            let eof = res.eof;
            self.apply_pump_result(sid, res);
            if eof {
                let is_held = self.terminals.get(&sid).is_some_and(|t| t.is_held());
                self.ep.delete(fd);
                self.masters.remove(&fd);
                if is_held {
                    self.schedule_reconnect_holder(sid);
                } else if let Some(ex) = self.exited_local.remove(&sid) {
                    let exit_status = if ex.term_signal != 0 {
                        128 + ex.term_signal
                    } else {
                        ex.exit_code
                    };
                    if let Some(t) = self.terminals.get_mut(&sid) {
                        t.mark_local_exited(exit_status);
                    }
                    let mut pr = PumpResult::default();
                    pr.exited = Some(ex);
                    pr.agent_updated = true;
                    self.apply_pump_result(sid, pr);
                }
                return;
            }
        }
        if flags.contains(epoll::EventFlags::OUT) {
            if let Some(t) = self.terminals.get_mut(&sid) {
                if !t.pump_write() && t.is_held() {
                    self.ep.delete(fd);
                    self.masters.remove(&fd);
                    self.schedule_reconnect_holder(sid);
                    return;
                }
            }
        }
        self.arm_terminal_fd(sid);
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
            let found_sid = self
                .terminals
                .iter()
                .find(|(_, t)| !t.is_held() && t.local_pid() == pid)
                .map(|(&sid, _)| sid);
            if let Some(sid) = found_sid {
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
                let ex = TerminalExited {
                    session_id: sid,
                    exit_code,
                    term_signal,
                };
                let master_open = if let Some(t) = self.terminals.get_mut(&sid) {
                    t.clear_local_pid();
                    t.raw_fd().is_some()
                } else {
                    false
                };
                if master_open {
                    self.exited_local.insert(sid, ex);
                } else {
                    let exit_status = if term_signal != 0 {
                        128 + term_signal
                    } else {
                        exit_code
                    };
                    if let Some(t) = self.terminals.get_mut(&sid) {
                        t.mark_local_exited(exit_status);
                    }
                    let mut pr = PumpResult::default();
                    pr.exited = Some(ex);
                    pr.agent_updated = true;
                    self.apply_pump_result(sid, pr);
                }
            }
        }
    }

    fn next_timeout_ms(&self) -> i32 {
        let now = steady_now_ms();
        let mut soonest = now + 500;
        for c in self.clients.values() {
            if !c.pending_frames.is_empty() && c.queued < c.max_queued_bytes as usize {
                let dl = c.last_frame_ms + c.min_frame_interval_ms as u64;
                soonest = soonest.min(dl);
            }
        }
        for t in self.terminals.values() {
            let dl = t.next_local_hold_deadline_ms();
            if dl > 0 {
                soonest = soonest.min(dl);
            }
            let rpc_dl = t.next_rpc_deadline_ms();
            if rpc_dl < u64::MAX {
                soonest = soonest.min(rpc_dl);
            }
        }
        for p in self.late_holders.values() {
            soonest = soonest.min(p.next_retry_ms);
        }
        if soonest <= now {
            0
        } else {
            (soonest - now).min(500) as i32
        }
    }

    pub fn run(&mut self) {
        let mut events = epoll::EventVec::with_capacity(64);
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
                    while let Some(sock) = accept_unix_nonblock(self.listener.as_raw_fd()) {
                        let fd = sock.as_raw_fd();
                        if self
                            .ep
                            .add(fd, epoll::EventFlags::IN | epoll::EventFlags::RDHUP)
                            .is_ok()
                        {
                            self.clients.insert(fd, Client::new(sock));
                        }
                    }
                } else if efd == self.signals.as_raw_fd() {
                    self.handle_signal();
                } else if efd == self.wakeup_efd.as_raw_fd() {
                    drain_eventfd(self.wakeup_efd.as_raw_fd());
                    self.poll_reconnects();
                } else if self.masters.contains_key(&efd) {
                    self.handle_terminal_fd(efd, flags);
                } else if self.clients.contains_key(&efd) {
                    if flags.intersects(epoll::EventFlags::IN | epoll::EventFlags::RDHUP) {
                        self.read_client(efd);
                    }
                    if self.clients.get(&efd).is_some_and(|c| !c.drop_flag)
                        && flags.contains(epoll::EventFlags::OUT)
                    {
                        self.write_client(efd);
                    }
                    if flags.intersects(epoll::EventFlags::HUP | epoll::EventFlags::ERR) {
                        if let Some(c) = self.clients.get_mut(&efd) {
                            c.drop_flag = true;
                        }
                    }
                }
            }

            self.poll_reconnects();

            // Expire timed-out pending holder RPCs
            let now = steady_now_ms();
            let rpc_sids: Vec<SessionId> = self
                .terminals
                .iter()
                .filter(|(_, t)| t.has_pending_rpcs())
                .map(|(&sid, _)| sid)
                .collect();
            for sid in rpc_sids {
                let expired = self
                    .terminals
                    .get_mut(&sid)
                    .map(|t| t.expire_rpcs(now))
                    .unwrap_or_default();
                self.send_rpc_replies(sid, expired);
            }

            // Flush expired local render holds
            let hold_sids: Vec<SessionId> = self
                .terminals
                .iter()
                .filter(|(_, t)| {
                    let dl = t.next_local_hold_deadline_ms();
                    dl > 0 && now >= dl
                })
                .map(|(&sid, _)| sid)
                .collect();
            for sid in hold_sids {
                if let Some(t) = self.terminals.get_mut(&sid) {
                    let pr = t.flush_local_hold_if_expired(now);
                    self.apply_pump_result(sid, pr);
                }
            }

            // Flush coalesced pending frames
            let pending_fds: Vec<RawFd> = self
                .clients
                .iter()
                .filter(|(_, c)| !c.pending_frames.is_empty() && !c.drop_flag)
                .map(|(&fd, _)| fd)
                .collect();
            for cfd in pending_fds {
                self.flush_client_frames(cfd, false);
            }

            // Drop dead clients cleanly
            let drop_fds: Vec<RawFd> = self
                .clients
                .iter()
                .filter(|(_, c)| c.drop_flag)
                .map(|(&fd, _)| fd)
                .collect();
            for cfd in drop_fds {
                self.ep.delete(cfd);
                self.clients.remove(&cfd);
            }

            self.retry_late_holders();
            self.sweep_reaper();
        }
    }
}

impl Drop for DaemonServer {
    fn drop(&mut self) {
        let _ = fs::remove_file(&self.socket_path);
    }
}

pub fn run_daemon_main(args: &[String]) -> i32 {
    init_log_from_env();
    let mut cfg = DaemonConfig::default();
    let mut i = 0;
    while i < args.len() {
        let opt = args[i].as_str();
        let next_val = |idx: &mut usize, name: &str| -> Result<String, String> {
            *idx += 1;
            args.get(*idx)
                .cloned()
                .ok_or_else(|| format!("expected value for {name}"))
        };
        let res: Result<(), String> = (|| {
            match opt {
                "--no-holders" => cfg.use_holders = false,
                "--holders" => cfg.use_holders = true,
                "--allow-mcp-terminal-read" => cfg.allow_mcp_terminal_read = true,
                "--no-ws-unix" | "--allow-cleartext-ws" | "--ws-v2-tls" | "--no-auto-update" => {}
                "--socket" => cfg.socket_path = PathBuf::from(next_val(&mut i, "--socket")?),
                "--state-dir" => cfg.state_dir = PathBuf::from(next_val(&mut i, "--state-dir")?),
                "--dead-orphan-ttl" => {
                    cfg.reap.dead_orphan_ttl_s =
                        parse_ttl_seconds(&next_val(&mut i, "--dead-orphan-ttl")?, "--dead-orphan-ttl")?;
                }
                "--dead-kept-ttl" => {
                    cfg.reap.dead_kept_ttl_s =
                        parse_ttl_seconds(&next_val(&mut i, "--dead-kept-ttl")?, "--dead-kept-ttl")?;
                }
                "--auto-close-exited" => {
                    cfg.reap.auto_close_exited = parse_auto_close_mode(
                        &next_val(&mut i, "--auto-close-exited")?,
                        "--auto-close-exited",
                    )?;
                }
                "--auto-close-grace-s" => {
                    cfg.reap.auto_close_grace_s = parse_ttl_seconds(
                        &next_val(&mut i, "--auto-close-grace-s")?,
                        "--auto-close-grace-s",
                    )?;
                }
                "--log-level" => {
                    set_log_level(parse_log_level(&next_val(&mut i, "--log-level")?)?);
                }
                "--log-format" => {
                    set_log_format(parse_log_format(&next_val(&mut i, "--log-format")?)?);
                }
                // Accept Phase 2/3 daemon flags cleanly as no-op for now so existing scripts work
                "--ws-unix" | "--ws-v2-listen" | "--ws-v2-tls-listen" | "--ws-v2-tls-cert"
                | "--ws-v2-tls-key" | "--ws-v2-idle-ping-ms" | "--mesh-listen" | "--lsp-cmd"
                | "--auto-update" | "--update-channel" | "--reboot-recovery"
                | "--reboot-recovery-stagger-ms" | "--reboot-recovery-max" => {
                    let _ = next_val(&mut i, opt)?;
                }
                other => {
                    if let Some(v) = other.strip_prefix("--socket=") {
                        cfg.socket_path = PathBuf::from(v);
                    } else if let Some(v) = other.strip_prefix("--state-dir=") {
                        cfg.state_dir = PathBuf::from(v);
                    } else if let Some(v) = other.strip_prefix("--dead-orphan-ttl=") {
                        cfg.reap.dead_orphan_ttl_s = parse_ttl_seconds(v, "--dead-orphan-ttl")?;
                    } else if let Some(v) = other.strip_prefix("--dead-kept-ttl=") {
                        cfg.reap.dead_kept_ttl_s = parse_ttl_seconds(v, "--dead-kept-ttl")?;
                    } else if let Some(v) = other.strip_prefix("--auto-close-exited=") {
                        cfg.reap.auto_close_exited =
                            parse_auto_close_mode(v, "--auto-close-exited")?;
                    } else if let Some(v) = other.strip_prefix("--auto-close-grace-s=") {
                        cfg.reap.auto_close_grace_s =
                            parse_ttl_seconds(v, "--auto-close-grace-s")?;
                    } else if let Some(v) = other.strip_prefix("--log-level=") {
                        set_log_level(parse_log_level(v)?);
                    } else if let Some(v) = other.strip_prefix("--log-format=") {
                        set_log_format(parse_log_format(v)?);
                    } else if other.starts_with("--ws-")
                        || other.starts_with("--mesh-")
                        || other.starts_with("--auto-update=")
                        || other.starts_with("--update-channel=")
                        || other.starts_with("--reboot-recovery")
                    {
                        // Phase 2/3 flag accepted cleanly
                    } else {
                        return Err(format!("unknown option {other}"));
                    }
                }
            }
            Ok(())
        })();
        if let Err(e) = res {
            eprintln!("side2d: {e}");
            return 1;
        }
        i += 1;
    }

    match DaemonServer::new(cfg) {
        Ok(mut srv) => {
            srv.run();
            0
        }
        Err(e) => {
            eprintln!("side2d: {e}");
            1
        }
    }
}
