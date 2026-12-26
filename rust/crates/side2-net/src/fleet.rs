//! Fleet mesh over SSH / custom command stdio bridge (`daemon/fleet.{hpp,cpp}`).
//!
//! Manages remote peer daemons over non-blocking `socketpair` + stderr pipe,
//! maintains mirrored workspace/terminal/agent/prompt state, multiplexes bound
//! local & WS v2 clients (`FleetBind`) with refcounted terminal & transcript
//! subscriptions, capability enforcement, Prompt V1<->V2 & CompactFrame<->Frame
//! translation, and bounded-deadline `call_peer` RPCs.

use std::collections::{BTreeMap, BTreeSet, VecDeque};
use std::ffi::CString;
use std::io;
use std::net::{Ipv4Addr, Ipv6Addr};
use std::os::fd::{AsRawFd, FromRawFd, OwnedFd, RawFd};
use std::path::PathBuf;

use rustix::event::epoll;
use side2_core::{
    parse_fleet_config_entries, read_fleet_config_file, FleetConfigEntry,
};
use side2_proto::{
    decode, downgrade_prompt_v1, downgrade_result_v1, encode, pack_frame, payload_size,
    unpack_frame, upgrade_answer_v1, upgrade_prompt_v1, upgrade_result_v1, Ack, AgentStatusList,
    AgentStatusUpdate, ClientNegotiate, DaemonId, ErrorCode, ErrorResponse, FleetPeerInfo,
    FleetPeerSpec, FleetPeerState, Hello, LayoutSnapshot, Message, Packet, Ping, Pong, Problem,
    PromptOpened, PromptV2Opened, PromptsRead, PromptsV2Read, RequestId, ServerCapabilities,
    SessionId, TerminalAttach, TerminalDetach, TerminalStatusUpdate, TerminalSummary,
    TranscriptUnwatch, Welcome, WorkspaceGet, WorkspaceState,
    CONFIG_SERVER_REVISION, PROTOCOL_VERSION, WIRE_CAP_AGENT_EXEC_SHELL_SUBMIT,
    WIRE_CAP_AGENT_PROMPT_V2, WIRE_CAP_AGENT_SUBMIT,
    WIRE_CAP_AGENT_V1, WIRE_CAP_COMPACT_FRAMES, WIRE_CAP_EVENT_REPLAY, WIRE_CAP_FLEET_MESH,
    WIRE_CAP_HEARTBEAT, WIRE_CAP_IMAGE_FETCH, WIRE_CAP_IMAGE_UPLOAD, WIRE_CAP_LIFECYCLE_EVENTS,
    WIRE_CAP_PROMPT_V2, WIRE_CAP_TAB_UPDATE_IF_REVISION, WIRE_CAP_TERMINAL_RENAME,
    WIRE_CAP_TERMINAL_SEND_SIGNAL, WIRE_CAP_TRANSCRIPT_PUSH, WIRE_CAP_WORKSPACE_EDITS,
    WIRE_V5_SERVER_REVISION,
};
use side2_vt::steady_now_ms;

use crate::unix_io::{set_nonblock, Epoll};

const MAX_PEER_TX_QUEUE: usize = 16 * 1024 * 1024;
const MAX_STDERR_BYTES: usize = 4096;
const PING_INTERVAL_MS: u64 = 10_000;
const PING_TIMEOUT_MS: u64 = 20_000;
const HANDSHAKE_STEP_TIMEOUT_MS: u64 = 20_000;
const INITIAL_BACKOFF_MS: u32 = 1_000;
const MAX_BACKOFF_MS: u32 = 30_000;
/// A link must stay up this long before its reconnect delay starts over.
/// One that completes the handshake and then drops keeps backing off.
const STABLE_LINK_MS: u64 = 30_000;
const KILL_GRACE_MS: u64 = 500;

const FLEET_WANTED_CAPS: u64 = WIRE_CAP_COMPACT_FRAMES
    | WIRE_CAP_EVENT_REPLAY
    | WIRE_CAP_TRANSCRIPT_PUSH
    | WIRE_CAP_HEARTBEAT
    | WIRE_CAP_IMAGE_FETCH
    | WIRE_CAP_TERMINAL_RENAME
    | WIRE_CAP_LIFECYCLE_EVENTS
    | WIRE_CAP_TAB_UPDATE_IF_REVISION
    | WIRE_CAP_TERMINAL_SEND_SIGNAL
    | WIRE_CAP_WORKSPACE_EDITS
    | side2_proto::WIRE_CAP_MCP_WORKSPACE
    | side2_proto::WIRE_CAP_TRANSCRIPT_BLOCKS
    | WIRE_CAP_IMAGE_UPLOAD
    | WIRE_CAP_AGENT_V1
    | WIRE_CAP_AGENT_SUBMIT
    | WIRE_CAP_AGENT_PROMPT_V2
    | WIRE_CAP_AGENT_EXEC_SHELL_SUBMIT
    | WIRE_CAP_PROMPT_V2;

#[derive(Debug, Clone)]
pub enum FleetAction {
    PeerUpdated(FleetPeerInfo),
    TranscriptStarted {
        cookie: u64,
        request_id: RequestId,
    },
    ClientSend {
        cookie: u64,
        packet: Packet,
    },
    ClientClose {
        cookie: u64,
    },
    RpcReply {
        call_id: u64,
        reply: Result<Packet, Problem>,
    },
}

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
enum HandshakePhase {
    None,
    WaitHelloV5,
    WaitHelloV4,
    WaitHelloV1,
    WaitNegotiate,
    WaitWorkspace,
    WaitAgents,
    WaitPrompts,
    Connected,
}

#[derive(Debug, Clone)]
struct BoundClient {
    cookie: u64,
    protocol_version: u16,
    capabilities: u64,
    config_capable: bool,
    attached_sessions: BTreeSet<SessionId>,
    watched_transcripts: BTreeSet<String>,
}

impl BoundClient {
    fn new(cookie: u64) -> Self {
        Self {
            cookie,
            protocol_version: PROTOCOL_VERSION,
            capabilities: 0,
            config_capable: false,
            attached_sessions: BTreeSet::new(),
            watched_transcripts: BTreeSet::new(),
        }
    }
}

#[derive(Debug)]
enum PendingRoute {
    Client {
        cookie: u64,
        orig_req_id: RequestId,
        expect_prompt_v1_list: bool,
        expect_prompt_v1_result: bool,
        expect_prompt_v2_list: bool,
        expect_prompt_v2_result: bool,
    },
    InternalRpc {
        call_id: u64,
        deadline_ms: u64,
        expect_prompt_v1_list: bool,
        expect_prompt_v1_result: bool,
        expect_prompt_v2_list: bool,
        expect_prompt_v2_result: bool,
    },
    Handshake { deadline_ms: u64 },
}

struct Peer {
    spec: FleetPeerSpec,
    state: FleetPeerState,
    phase: HandshakePhase,
    error: String,
    active_target: String,
    transport: String,
    rtt_ms: u32,
    last_seen_ms: u64,
    daemon_id: DaemonId,
    protocol_version: u16,
    capabilities: u64,
    workspace: WorkspaceState,
    terminals: Vec<TerminalSummary>,
    statuses: BTreeMap<SessionId, TerminalStatusUpdate>,
    agent_statuses: BTreeMap<SessionId, AgentStatusUpdate>,
    prompts: BTreeMap<u64, PromptOpened>,
    prompts_v2: BTreeMap<u64, PromptV2Opened>,

    // Transport subprocess & fds
    pid: libc::pid_t,
    sock_fd: Option<OwnedFd>,
    stderr_fd: Option<OwnedFd>,
    /// Encoded packets not yet fully written, with the request each
    /// belongs to.
    tx_queue: VecDeque<(RequestId, Vec<u8>)>,
    tx_offset: usize,
    tx_queued_bytes: usize,
    rx_buf: Vec<u8>,
    transcript_rx: crate::transcript_blocks::TranscriptReceiver,
    stderr_buf: Vec<u8>,
    want_write: bool,

    // Target fallback & reconnect state
    targets: Vec<String>,
    target_idx: usize,
    backoff_ms: u32,
    /// When the handshake completed, or zero when not connected.
    connected_at_ms: u64,
    next_retry_ms: u64,
    kill_pid: libc::pid_t,
    kill_deadline_ms: u64,

    // Heartbeat
    next_ping_ms: u64,
    ping_inflight: bool,
    ping_nonce: u64,
    ping_sent_ms: u64,

    // Request multiplexing
    next_req_id: u64,
    pending: BTreeMap<RequestId, PendingRoute>,

    // Bound downstream clients & subscription refcounts
    clients: BTreeMap<u64, BoundClient>,
    session_refs: BTreeMap<SessionId, usize>,
    transcript_refs: BTreeMap<String, usize>,
}

impl Peer {
    fn new(spec: FleetPeerSpec) -> Self {
        let mut targets = Vec::new();
        if !spec.ssh.is_empty() {
            targets.push(spec.ssh.clone());
        }
        for fb in &spec.ssh_fallbacks {
            if !fb.is_empty() && !targets.contains(fb) {
                targets.push(fb.clone());
            }
        }
        Self {
            spec,
            state: FleetPeerState::Disconnected,
            phase: HandshakePhase::None,
            error: String::new(),
            active_target: String::new(),
            transport: String::new(),
            rtt_ms: 0,
            last_seen_ms: 0,
            daemon_id: DaemonId(0),
            protocol_version: 0,
            capabilities: 0,
            workspace: WorkspaceState::default(),
            terminals: Vec::new(),
            statuses: BTreeMap::new(),
            agent_statuses: BTreeMap::new(),
            prompts: BTreeMap::new(),
            prompts_v2: BTreeMap::new(),
            pid: 0,
            sock_fd: None,
            stderr_fd: None,
            tx_queue: VecDeque::new(),
            tx_offset: 0,
            tx_queued_bytes: 0,
            rx_buf: Vec::new(),
            transcript_rx: Default::default(),
            stderr_buf: Vec::new(),
            want_write: false,
            targets,
            target_idx: 0,
            backoff_ms: INITIAL_BACKOFF_MS,
            connected_at_ms: 0,
            next_retry_ms: 0,
            kill_pid: 0,
            kill_deadline_ms: 0,
            next_ping_ms: 0,
            ping_inflight: false,
            ping_nonce: 1,
            ping_sent_ms: 0,
            next_req_id: 1,
            pending: BTreeMap::new(),
            clients: BTreeMap::new(),
            session_refs: BTreeMap::new(),
            transcript_refs: BTreeMap::new(),
        }
    }

    fn info(&self) -> FleetPeerInfo {
        FleetPeerInfo {
            id: self.spec.id.clone(),
            label: if self.spec.label.is_empty() {
                self.spec.id.clone()
            } else {
                self.spec.label.clone()
            },
            ssh: self.spec.ssh.clone(),
            ssh_fallbacks: self.spec.ssh_fallbacks.clone(),
            state: self.state,
            error: self.error.clone(),
            active_target: self.active_target.clone(),
            transport: self.transport.clone(),
            rtt_ms: self.rtt_ms,
            last_seen_ms: self.last_seen_ms,
            daemon_id: self.daemon_id,
            protocol_version: self.protocol_version,
            capabilities: self.capabilities,
            workspace: self.workspace.clone(),
            terminals: self.terminals.clone(),
            statuses: self.statuses.values().cloned().collect(),
            agent_statuses: self.agent_statuses.values().cloned().collect(),
            prompts: self.prompts.values().cloned().collect(),
        }
    }

    fn alloc_req_id(&mut self) -> RequestId {
        let id = RequestId(self.next_req_id);
        self.next_req_id = self.next_req_id.wrapping_add(1).max(1);
        id
    }

    fn begin_handshake_step(&mut self, phase: HandshakePhase) -> RequestId {
        self.phase = phase;
        let request_id = self.alloc_req_id();
        let deadline_ms = steady_now_ms().saturating_add(HANDSHAKE_STEP_TIMEOUT_MS);
        self.pending
            .insert(request_id, PendingRoute::Handshake { deadline_ms });
        request_id
    }

    fn enqueue(&mut self, ep: &Epoll, pkt: &Packet) -> bool {
        let Some(fd) = self.sock_fd.as_ref().map(|f| f.as_raw_fd()) else {
            return false;
        };
        let Ok(bytes) = encode(pkt) else {
            return false;
        };
        if self.tx_queued_bytes + bytes.len() > MAX_PEER_TX_QUEUE {
            return false;
        }
        self.tx_queued_bytes += bytes.len();
        self.tx_queue.push_back((pkt.request_id, bytes));
        self.flush_tx(ep, fd)
    }

    fn flush_tx(&mut self, ep: &Epoll, fd: RawFd) -> bool {
        while let Some((_, front)) = self.tx_queue.front() {
            let slice = &front[self.tx_offset..];
            let n = unsafe {
                libc::send(
                    fd,
                    slice.as_ptr().cast::<libc::c_void>(),
                    slice.len(),
                    libc::MSG_NOSIGNAL,
                )
            };
            if n > 0 {
                let wrote = n as usize;
                self.tx_offset += wrote;
                self.tx_queued_bytes = self.tx_queued_bytes.saturating_sub(wrote);
                if self.tx_offset >= front.len() {
                    self.tx_queue.pop_front();
                    self.tx_offset = 0;
                }
            } else if n < 0 {
                let err = io::Error::last_os_error().raw_os_error().unwrap_or(0);
                if err == libc::EINTR {
                    continue;
                }
                if err == libc::EAGAIN || err == libc::EWOULDBLOCK {
                    if !self.want_write {
                        self.want_write = true;
                        let _ = ep.modify(fd, epoll::EventFlags::IN | epoll::EventFlags::OUT);
                    }
                    return true;
                }
                return false;
            } else {
                return false;
            }
        }
        if self.want_write {
            self.want_write = false;
            let _ = ep.modify(fd, epoll::EventFlags::IN);
        }
        true
    }
}

pub struct FleetMesh {
    peers: BTreeMap<String, Peer>,
    fd_to_peer: BTreeMap<RawFd, (String, bool)>,
    pid_to_peer: BTreeMap<libc::pid_t, String>,
    client_to_peer: BTreeMap<u64, String>,
    actions: VecDeque<FleetAction>,
    next_call_id: u64,
    started: bool,
}

impl Default for FleetMesh {
    fn default() -> Self {
        Self::new()
    }
}

impl FleetMesh {
    pub fn new() -> Self {
        Self {
            peers: BTreeMap::new(),
            fd_to_peer: BTreeMap::new(),
            pid_to_peer: BTreeMap::new(),
            client_to_peer: BTreeMap::new(),
            actions: VecDeque::new(),
            next_call_id: 1,
            started: false,
        }
    }

    pub fn take_actions(&mut self) -> Vec<FleetAction> {
        self.actions.drain(..).collect()
    }

    pub fn classify_transport(target: &str) -> String {
        let mut host = target.trim().to_ascii_lowercase();
        if let Some(at) = host.rfind('@') {
            host = host[at + 1..].to_string();
        }
        if host.starts_with('[') {
            if let Some(close) = host.find(']') {
                host = host[1..close].to_string();
            } else {
                host = host[1..].to_string();
            }
        }
        if host.is_empty() {
            return "custom".to_string();
        }
        if let Ok(v4) = host.parse::<Ipv4Addr>() {
            let ip = u32::from(v4);
            if (ip & 0xFFC0_0000) == 0x6440_0000 {
                return "tailscale".to_string();
            }
            if (ip >> 24) == 10
                || (ip >> 16) == 0xC0A8
                || (ip & 0xFFF0_0000) == 0xAC10_0000
                || (ip >> 16) == 0xA9FE
            {
                return "lan".to_string();
            }
            return "custom".to_string();
        }
        if let Ok(v6) = host.parse::<Ipv6Addr>() {
            let seg = v6.octets();
            if seg[0..6] == [0xfd, 0x7a, 0x11, 0x5c, 0xa1, 0xe0] {
                return "tailscale".to_string();
            }
            if (seg[0] & 0xfe) == 0xfc || (seg[0] == 0xfe && (seg[1] & 0xc0) == 0x80) {
                return "lan".to_string();
            }
            return "custom".to_string();
        }
        if let Some(colon) = host.find(':') {
            host.truncate(colon);
        }
        if host.ends_with(".ts.net") || host.ends_with(".ts.net.") {
            return "tailscale".to_string();
        }
        if host.ends_with(".lan")
            || host.ends_with(".local")
            || host.ends_with(".home.arpa")
            || host.ends_with(".localdomain")
        {
            return "lan".to_string();
        }
        if host == "localhost" {
            return "custom".to_string();
        }
        if !host.contains('.') {
            return "tailscale".to_string();
        }
        "custom".to_string()
    }

    pub fn load_default_config(&mut self, ep: &Epoll) {
        if std::env::var("SIDE2_NO_USER_CONFIG")
            .ok()
            .filter(|v| !v.is_empty())
            .is_some()
        {
            return;
        }
        let Some(path) = resolve_fleet_config_path() else {
            return;
        };
        let entries = read_fleet_config_file(&path);
        self.apply_config_entries(ep, &entries);
    }

    pub fn load_config_source(&mut self, ep: &Epoll, src: &str) {
        let entries = parse_fleet_config_entries(src);
        self.apply_config_entries(ep, &entries);
    }

    fn apply_config_entries(&mut self, ep: &Epoll, entries: &[FleetConfigEntry]) {
        let self_names = collect_self_names();
        for spec in build_specs_from_entries(entries, &self_names) {
            let _ = self.upsert_peer(ep, spec);
        }
    }

    pub fn start(&mut self, ep: &Epoll) {
        self.started = true;
        let ids: Vec<String> = self
            .peers
            .iter()
            .filter(|(_, p)| p.spec.auto_connect && p.state == FleetPeerState::Disconnected)
            .map(|(id, _)| id.clone())
            .collect();
        for id in ids {
            self.connect_peer(ep, &id);
        }
    }

    pub fn stop(&mut self, ep: &Epoll) {
        self.started = false;
        let ids: Vec<String> = self.peers.keys().cloned().collect();
        for id in ids {
            self.disconnect_peer(ep, &id, "", false, true);
        }
        for p in self.peers.values_mut() {
            if p.kill_pid > 0 {
                unsafe {
                    libc::kill(p.kill_pid, libc::SIGKILL);
                }
                p.kill_pid = 0;
            }
        }
    }

    pub fn list_peers(&self) -> Vec<FleetPeerInfo> {
        self.peers.values().map(Peer::info).collect()
    }

    pub fn peer_info(&self, id: &str) -> Option<FleetPeerInfo> {
        self.peers.get(id).map(Peer::info)
    }

    pub fn peer_workspace(&self, id: &str) -> Option<&WorkspaceState> {
        self.peers.get(id).map(|p| &p.workspace)
    }

    pub fn peer_prompts_v2(&self, id: &str) -> Vec<PromptV2Opened> {
        self.peers
            .get(id)
            .map(|p| p.prompts_v2.values().cloned().collect())
            .unwrap_or_default()
    }

    pub fn peer_connected(&self, id: &str) -> bool {
        self.peers
            .get(id)
            .map(|p| p.state == FleetPeerState::Connected)
            .unwrap_or(false)
    }

    pub fn peer_capabilities(&self, id: &str) -> u64 {
        self.peers.get(id).map(|p| p.capabilities).unwrap_or(0)
    }

    pub fn owns_fd(&self, fd: RawFd) -> bool {
        self.fd_to_peer.contains_key(&fd)
    }

    pub fn upsert_peer(&mut self, ep: &Epoll, mut spec: FleetPeerSpec) -> Result<FleetPeerInfo, Problem> {
        spec.id = spec.id.trim().to_string();
        if spec.id.is_empty() || spec.id == "local" {
            return Err(Problem::invalid("invalid fleet peer id"));
        }
        if spec.ssh.trim().is_empty() && spec.cmd.is_empty() {
            return Err(Problem::invalid("fleet peer requires ssh target or bridge cmd"));
        }
        if spec.label.trim().is_empty() {
            spec.label = spec.id.clone();
        }

        let id = spec.id.clone();
        let should_connect = self.started && spec.auto_connect;
        if self.peers.contains_key(&id) {
            self.disconnect_peer(ep, &id, "", false, false);
        }
        let peer = Peer::new(spec);
        let info = peer.info();
        self.peers.insert(id.clone(), peer);
        self.actions.push_back(FleetAction::PeerUpdated(info.clone()));
        if should_connect {
            self.connect_peer(ep, &id);
        }
        Ok(self.peers.get(&id).map(Peer::info).unwrap_or(info))
    }

    pub fn remove_peer(&mut self, ep: &Epoll, id: &str) -> Result<(), Problem> {
        if !self.peers.contains_key(id) {
            return Err(Problem::missing("fleet peer not found"));
        }
        self.disconnect_peer(ep, id, "removed", false, false);
        if let Some(p) = self.peers.remove(id) {
            if p.kill_pid > 0 {
                unsafe {
                    libc::kill(p.kill_pid, libc::SIGKILL);
                }
            }
        }
        Ok(())
    }

    pub fn reconnect_peer(&mut self, ep: &Epoll, id: &str) -> Result<(), Problem> {
        if !self.peers.contains_key(id) {
            return Err(Problem::missing("fleet peer not found"));
        }
        self.disconnect_peer(ep, id, "", false, false);
        if let Some(p) = self.peers.get_mut(id) {
            p.target_idx = 0;
            p.backoff_ms = INITIAL_BACKOFF_MS;
            p.next_retry_ms = 0;
            p.error.clear();
        }
        self.connect_peer(ep, id);
        Ok(())
    }

    pub fn bind_client(&mut self, cookie: u64, peer_id: &str) -> Result<(), Problem> {
        let Some(peer) = self.peers.get_mut(peer_id) else {
            return Err(Problem::missing(format!("unknown fleet peer: {peer_id}")));
        };
        if peer.state != FleetPeerState::Connected {
            return Err(Problem::io("fleet peer is not connected"));
        }
        self.client_to_peer.insert(cookie, peer_id.to_string());
        peer.clients.insert(cookie, BoundClient::new(cookie));
        Ok(())
    }

    pub fn unbind_client(&mut self, ep: &Epoll, cookie: u64) {
        let Some(peer_id) = self.client_to_peer.remove(&cookie) else {
            return;
        };
        let Some(peer) = self.peers.get_mut(&peer_id) else {
            return;
        };
        let Some(client) = peer.clients.remove(&cookie) else {
            return;
        };
        let mut detach_sids = Vec::new();
        for sid in client.attached_sessions {
            if let Some(cnt) = peer.session_refs.get_mut(&sid) {
                *cnt = cnt.saturating_sub(1);
                if *cnt == 0 {
                    peer.session_refs.remove(&sid);
                    detach_sids.push(sid);
                }
            }
        }
        let mut unwatch_paths = Vec::new();
        for path in client.watched_transcripts {
            if let Some(cnt) = peer.transcript_refs.get_mut(&path) {
                *cnt = cnt.saturating_sub(1);
                if *cnt == 0 {
                    peer.transcript_refs.remove(&path);
                    unwatch_paths.push(path);
                }
            }
        }
        peer.pending.retain(|_, route| {
            !matches!(route, PendingRoute::Client { cookie: c, .. } if *c == cookie)
        });

        if peer.state == FleetPeerState::Connected {
            for sid in detach_sids {
                let req = peer.alloc_req_id();
                let _ = peer.enqueue(
                    ep,
                    &Packet {
                        request_id: req,
                        message: Message::TerminalDetach(TerminalDetach { session_id: sid }),
                    },
                );
            }
            for path in unwatch_paths {
                let req = peer.alloc_req_id();
                let _ = peer.enqueue(
                    ep,
                    &Packet {
                        request_id: req,
                        message: Message::TranscriptUnwatch(TranscriptUnwatch { path }),
                    },
                );
            }
        }
    }

    pub fn forward_from_client(&mut self, ep: &Epoll, cookie: u64, pkt: Packet) {
        let Some(peer_id) = self.client_to_peer.get(&cookie).cloned() else {
            return;
        };
        let Some(peer) = self.peers.get_mut(&peer_id) else {
            return;
        };
        if peer.state != FleetPeerState::Connected {
            self.actions.push_back(FleetAction::ClientSend {
                cookie,
                packet: Packet {
                    request_id: pkt.request_id,
                    message: Message::ErrorResponse(ErrorResponse {
                        code: ErrorCode::Io,
                        message: "fleet peer disconnected".to_string(),
                    }),
                },
            });
            return;
        }

        // Handle local intercepts (Hello, ClientNegotiate, Ping).
        match &pkt.message {
            Message::Hello(h) => {
                if let Some(c) = peer.clients.get_mut(&cookie) {
                    c.protocol_version = h.version.min(peer.protocol_version);
                    c.config_capable = h.version >= CONFIG_SERVER_REVISION;
                }
                let welcome = Welcome {
                    daemon_id: peer.daemon_id,
                    version: h.version.min(peer.protocol_version),
                    terminals: peer.terminals.clone(),
                    buffers: Vec::new(),
                    layout: LayoutSnapshot::default(),
                };
                self.actions.push_back(FleetAction::ClientSend {
                    cookie,
                    packet: Packet {
                        request_id: pkt.request_id,
                        message: Message::Welcome(welcome),
                    },
                });
                return;
            }
            Message::ClientNegotiate(n) => {
                let granted = n.capabilities & peer.capabilities;
                if let Some(c) = peer.clients.get_mut(&cookie) {
                    c.capabilities = granted;
                }
                // Fleet proxy does not retain an upstream event replay ring:
                // if the client asks to resume from any seq > 0, force replay_gap = true.
                let caps = ServerCapabilities {
                    capabilities: granted,
                    current_event_seq: 0,
                    oldest_event_seq: 0,
                    replay_gap: n.resume_event_seq > 0,
                };
                self.actions.push_back(FleetAction::ClientSend {
                    cookie,
                    packet: Packet {
                        request_id: pkt.request_id,
                        message: Message::ServerCapabilities(caps),
                    },
                });
                return;
            }
            Message::Ping(p) => {
                let pong = Pong {
                    nonce: p.nonce,
                    sent_ms: p.sent_ms,
                    server_ms: steady_now_ms(),
                    event_seq: 0,
                };
                self.actions.push_back(FleetAction::ClientSend {
                    cookie,
                    packet: Packet {
                        request_id: pkt.request_id,
                        message: Message::Pong(pong),
                    },
                });
                return;
            }
            _ => {}
        }

        // Enforce peer capability checks before forwarding.
        if let Err(prob) = check_peer_capability(peer, &pkt.message) {
            self.actions.push_back(FleetAction::ClientSend {
                cookie,
                packet: Packet {
                    request_id: pkt.request_id,
                    message: Message::ErrorResponse(ErrorResponse {
                        code: prob.code,
                        message: prob.message,
                    }),
                },
            });
            return;
        }

        // Refcount TerminalAttach / TerminalDetach and TranscriptWatch / TranscriptUnwatch.
        match &pkt.message {
            Message::TerminalAttach(att) => {
                if let Some(c) = peer.clients.get_mut(&cookie) {
                    if c.attached_sessions.insert(att.session_id) {
                        *peer.session_refs.entry(att.session_id).or_insert(0) += 1;
                    }
                }
                // Always ask upstream for a fresh snapshot (gen 0) so the newly bound
                // client receives a full initial frame even if already attached.
                let req = peer.alloc_req_id();
                peer.pending.insert(
                    req,
                    PendingRoute::Client {
                        cookie,
                        orig_req_id: pkt.request_id,
                        expect_prompt_v1_list: false,
                        expect_prompt_v1_result: false,
                        expect_prompt_v2_list: false,
                        expect_prompt_v2_result: false,
                    },
                );
                let _ = peer.enqueue(
                    ep,
                    &Packet {
                        request_id: req,
                        message: Message::TerminalAttach(TerminalAttach {
                            session_id: att.session_id,
                            last_seen_generation: side2_proto::Generation(0),
                        }),
                    },
                );
                return;
            }
            Message::TerminalDetach(det) => {
                let mut forward = false;
                if let Some(c) = peer.clients.get_mut(&cookie) {
                    if c.attached_sessions.remove(&det.session_id) {
                        if let Some(cnt) = peer.session_refs.get_mut(&det.session_id) {
                            *cnt = cnt.saturating_sub(1);
                            if *cnt == 0 {
                                peer.session_refs.remove(&det.session_id);
                                forward = true;
                            }
                        }
                    }
                }
                if !forward {
                    self.actions.push_back(FleetAction::ClientSend {
                        cookie,
                        packet: Packet {
                            request_id: pkt.request_id,
                            message: Message::Ack(Ack {}),
                        },
                    });
                    return;
                }
            }
            Message::TranscriptWatch(w) => {
                if (peer.capabilities & WIRE_CAP_TRANSCRIPT_PUSH) == 0 {
                    self.actions.push_back(FleetAction::ClientSend {
                        cookie,
                        packet: Packet {
                            request_id: pkt.request_id,
                            message: Message::ErrorResponse(ErrorResponse {
                                code: ErrorCode::Version,
                                message: "peer does not support transcript push".to_string(),
                            }),
                        },
                    });
                    return;
                }
                if let Some(c) = peer.clients.get_mut(&cookie) {
                    if c.watched_transcripts.insert(w.path.clone()) {
                        *peer.transcript_refs.entry(w.path.clone()).or_insert(0) += 1;
                    }
                }
            }
            Message::TranscriptUnwatch(u) => {
                let mut forward = false;
                if let Some(c) = peer.clients.get_mut(&cookie) {
                    if c.watched_transcripts.remove(&u.path) {
                        if let Some(cnt) = peer.transcript_refs.get_mut(&u.path) {
                            *cnt = cnt.saturating_sub(1);
                            if *cnt == 0 {
                                peer.transcript_refs.remove(&u.path);
                                forward = true;
                            }
                        }
                    }
                }
                if !forward {
                    self.actions.push_back(FleetAction::ClientSend {
                        cookie,
                        packet: Packet {
                            request_id: pkt.request_id,
                            message: Message::Ack(Ack {}),
                        },
                    });
                    return;
                }
            }
            _ => {}
        }

        // Translate Prompt V1 <-> V2 if upstream capability differs from client request.
        let (out_msg, expect_v1_list, expect_v1_res, expect_v2_list, expect_v2_res) =
            translate_prompt_outbound(peer.capabilities, pkt.message);

        let req = peer.alloc_req_id();
        peer.pending.insert(
            req,
            PendingRoute::Client {
                cookie,
                orig_req_id: pkt.request_id,
                expect_prompt_v1_list: expect_v1_list,
                expect_prompt_v1_result: expect_v1_res,
                expect_prompt_v2_list: expect_v2_list,
                expect_prompt_v2_result: expect_v2_res,
            },
        );
        let _ = peer.enqueue(
            ep,
            &Packet {
                request_id: req,
                message: out_msg,
            },
        );
    }

    pub fn call_peer(
        &mut self,
        ep: &Epoll,
        peer_id: &str,
        msg: Message,
        timeout_ms: u64,
    ) -> Result<u64, Problem> {
        let Some(peer) = self.peers.get_mut(peer_id) else {
            return Err(Problem::missing("fleet peer not found"));
        };
        if peer.state != FleetPeerState::Connected {
            return Err(Problem::io("fleet peer is not connected"));
        }
        check_peer_capability(peer, &msg)?;

        let (out_msg, expect_v1_list, expect_v1_res, expect_v2_list, expect_v2_res) =
            translate_prompt_outbound(peer.capabilities, msg);

        let call_id = self.next_call_id;
        self.next_call_id = self.next_call_id.wrapping_add(1).max(1);
        let req = peer.alloc_req_id();
        let deadline_ms = steady_now_ms().saturating_add(timeout_ms.max(100));
        peer.pending.insert(
            req,
            PendingRoute::InternalRpc {
                call_id,
                deadline_ms,
                expect_prompt_v1_list: expect_v1_list,
                expect_prompt_v1_result: expect_v1_res,
                expect_prompt_v2_list: expect_v2_list,
                expect_prompt_v2_result: expect_v2_res,
            },
        );
        if !peer.enqueue(
            ep,
            &Packet {
                request_id: req,
                message: out_msg,
            },
        ) {
            peer.pending.remove(&req);
            return Err(Problem::io("failed to send to fleet peer"));
        }
        Ok(call_id)
    }

    pub fn on_event(&mut self, ep: &Epoll, fd: RawFd, flags: epoll::EventFlags) {
        let Some((peer_id, is_stderr)) = self.fd_to_peer.get(&fd).cloned() else {
            return;
        };
        if is_stderr {
            self.read_peer_stderr(ep, &peer_id, fd);
            return;
        }
        if flags.contains(epoll::EventFlags::OUT) {
            let ok = if let Some(peer) = self.peers.get_mut(&peer_id) {
                peer.flush_tx(ep, fd)
            } else {
                false
            };
            if !ok {
                self.handle_peer_io_error(ep, &peer_id, "write failed");
                return;
            }
        }
        if flags.contains(epoll::EventFlags::IN)
            || flags.contains(epoll::EventFlags::HUP)
            || flags.contains(epoll::EventFlags::ERR)
        {
            self.read_peer_socket(ep, &peer_id, fd);
        }
    }

    pub fn reaped(&mut self, ep: &Epoll, pid: libc::pid_t) -> bool {
        if let Some(peer_id) = self.pid_to_peer.remove(&pid) {
            let mut need_reconnect = false;
            if let Some(peer) = self.peers.get_mut(&peer_id) {
                if peer.pid == pid {
                    peer.pid = 0;
                    // If socket is already gone or closed, schedule reconnect.
                    if peer.sock_fd.is_none() && peer.state != FleetPeerState::Disconnected {
                        need_reconnect = true;
                    }
                }
                if peer.kill_pid == pid {
                    peer.kill_pid = 0;
                }
            }
            if need_reconnect {
                self.schedule_reconnect(ep, &peer_id);
            }
            return true;
        }
        for peer in self.peers.values_mut() {
            if peer.kill_pid == pid {
                peer.kill_pid = 0;
                return true;
            }
        }
        false
    }

    pub fn tick(&mut self, ep: &Epoll, now_ms: u64) {
        let ids: Vec<String> = self.peers.keys().cloned().collect();
        for id in ids {
            let mut do_connect = false;
            let mut timeout_reason = None;
            let mut expired_rpcs: Vec<(u64, Problem)> = Vec::new();

            if let Some(peer) = self.peers.get_mut(&id) {
                if peer.kill_pid > 0 && now_ms >= peer.kill_deadline_ms {
                    unsafe {
                        libc::kill(peer.kill_pid, libc::SIGKILL);
                    }
                    peer.kill_pid = 0;
                }

                if peer.state == FleetPeerState::Reconnecting
                    && peer.next_retry_ms > 0
                    && now_ms >= peer.next_retry_ms
                {
                    peer.next_retry_ms = 0;
                    do_connect = true;
                }

                // Only a matching handshake reply starts a new deadline.
                // Unrelated terminal activity cannot keep a stalled peer alive.
                let mut dead_reqs = Vec::new();
                for (&req_id, route) in &peer.pending {
                    match route {
                        PendingRoute::InternalRpc {
                            call_id,
                            deadline_ms,
                            ..
                        } if now_ms >= *deadline_ms => dead_reqs.push((req_id, *call_id)),
                        PendingRoute::Handshake { deadline_ms } if now_ms >= *deadline_ms => {
                            timeout_reason = Some("fleet handshake timeout");
                        }
                        _ => {}
                    }
                }
                for (req_id, call_id) in dead_reqs {
                    peer.pending.remove(&req_id);
                    expired_rpcs.push((call_id, Problem::io("fleet peer request timed out")));
                }

                // Heartbeat ping/timeout on connected peers.
                if peer.state == FleetPeerState::Connected {
                    if peer.ping_inflight {
                        if now_ms.saturating_sub(peer.ping_sent_ms) >= PING_TIMEOUT_MS {
                            timeout_reason = Some("heartbeat timeout");
                        }
                    } else if peer.next_ping_ms > 0 && now_ms >= peer.next_ping_ms {
                        if (peer.capabilities & WIRE_CAP_HEARTBEAT) != 0 {
                            let nonce = peer.ping_nonce;
                            peer.ping_nonce = peer.ping_nonce.wrapping_add(1).max(1);
                            peer.ping_inflight = true;
                            peer.ping_sent_ms = now_ms;
                            let req = peer.alloc_req_id();
                            let _ = peer.enqueue(
                                ep,
                                &Packet {
                                    request_id: req,
                                    message: Message::Ping(Ping {
                                        nonce,
                                        sent_ms: now_ms,
                                    }),
                                },
                            );
                        } else {
                            peer.next_ping_ms = now_ms + PING_INTERVAL_MS;
                        }
                    }
                }
            }

            for (call_id, prob) in expired_rpcs {
                self.actions.push_back(FleetAction::RpcReply {
                    call_id,
                    reply: Err(prob),
                });
            }
            if let Some(reason) = timeout_reason {
                self.handle_peer_io_error(ep, &id, reason);
            } else if do_connect {
                self.connect_peer(ep, &id);
            }
        }
    }

    pub fn next_timeout_ms(&self, now_ms: u64) -> Option<u64> {
        let mut best: Option<u64> = None;
        let mut consider = |ms: u64| {
            best = Some(match best {
                Some(cur) => cur.min(ms),
                None => ms,
            });
        };
        for p in self.peers.values() {
            if p.kill_pid > 0 {
                consider(p.kill_deadline_ms.saturating_sub(now_ms));
            }
            if p.state == FleetPeerState::Reconnecting && p.next_retry_ms > 0 {
                consider(p.next_retry_ms.saturating_sub(now_ms));
            }
            if p.state == FleetPeerState::Connected {
                if p.ping_inflight {
                    consider(
                        p.ping_sent_ms
                            .saturating_add(PING_TIMEOUT_MS)
                            .saturating_sub(now_ms),
                    );
                } else if p.next_ping_ms > 0 {
                    consider(p.next_ping_ms.saturating_sub(now_ms));
                }
            }
            for route in p.pending.values() {
                if let PendingRoute::InternalRpc { deadline_ms, .. }
                | PendingRoute::Handshake { deadline_ms } = route
                {
                    consider(deadline_ms.saturating_sub(now_ms));
                }
            }
        }
        best
    }

    fn connect_peer(&mut self, ep: &Epoll, id: &str) {
        let Some(peer) = self.peers.get_mut(id) else {
            return;
        };
        if peer.sock_fd.is_some() {
            return;
        }

        let (argv, target, transport) = if !peer.spec.cmd.is_empty() {
            (
                peer.spec.cmd.clone(),
                peer.spec.cmd.first().cloned().unwrap_or_default(),
                "custom".to_string(),
            )
        } else {
            if peer.targets.is_empty() {
                peer.state = FleetPeerState::Disconnected;
                peer.error = "no ssh target configured".to_string();
                let info = peer.info();
                self.actions.push_back(FleetAction::PeerUpdated(info));
                return;
            }
            let idx = peer.target_idx % peer.targets.len();
            let tgt = peer.targets[idx].clone();
            let tr = Self::classify_transport(&tgt);
            let connect_timeout = if peer.targets.len() > 1 && idx == 0 {
                "3"
            } else {
                "5"
            };
            let argv = vec![
                "ssh".to_string(),
                "-o".to_string(),
                "BatchMode=yes".to_string(),
                "-o".to_string(),
                format!("ConnectTimeout={connect_timeout}"),
                "-o".to_string(),
                "ServerAliveInterval=10".to_string(),
                "-o".to_string(),
                "ServerAliveCountMax=3".to_string(),
                "--".to_string(),
                tgt.clone(),
                "sh -lc 'if command -v side2d >/dev/null 2>&1; then exec side2d connect; else exec side2ctl connect; fi'"
                    .to_string(),
            ];
            (argv, tgt, tr)
        };

        let Ok((sock_fd, stderr_fd, pid)) = spawn_bridge(&argv) else {
            peer.error = "failed to spawn fleet bridge".to_string();
            peer.state = FleetPeerState::Reconnecting;
            peer.next_retry_ms = steady_now_ms().saturating_add(peer.backoff_ms as u64);
            peer.backoff_ms = (peer.backoff_ms.saturating_mul(2)).min(MAX_BACKOFF_MS);
            let info = peer.info();
            self.actions.push_back(FleetAction::PeerUpdated(info));
            return;
        };

        let sfd = sock_fd.as_raw_fd();
        let efd = stderr_fd.as_raw_fd();
        let _ = ep.add(sfd, epoll::EventFlags::IN);
        let _ = ep.add(efd, epoll::EventFlags::IN);

        peer.pid = pid;
        peer.sock_fd = Some(sock_fd);
        peer.stderr_fd = Some(stderr_fd);
        peer.active_target = target;
        peer.transport = transport;
        peer.state = FleetPeerState::Connecting;
        peer.rx_buf.clear();
        peer.transcript_rx = Default::default();
        peer.stderr_buf.clear();
        peer.tx_queue.clear();
        peer.tx_offset = 0;
        peer.tx_queued_bytes = 0;
        peer.want_write = false;
        peer.ping_inflight = false;
        peer.pending.clear();

        self.fd_to_peer.insert(sfd, (id.to_string(), false));
        self.fd_to_peer.insert(efd, (id.to_string(), true));
        self.pid_to_peer.insert(pid, id.to_string());

        let req = peer.begin_handshake_step(HandshakePhase::WaitHelloV5);
        let _ = peer.enqueue(
            ep,
            &Packet {
                request_id: req,
                message: Message::Hello(Hello {
                    version: WIRE_V5_SERVER_REVISION,
                    client_name: "side2-fleet".to_string(),
                }),
            },
        );
        let info = peer.info();
        self.actions.push_back(FleetAction::PeerUpdated(info));
    }

    fn read_peer_stderr(&mut self, ep: &Epoll, id: &str, fd: RawFd) {
        let mut buf = [0u8; 1024];
        loop {
            let n = unsafe { libc::read(fd, buf.as_mut_ptr().cast::<libc::c_void>(), buf.len()) };
            if n > 0 {
                if let Some(peer) = self.peers.get_mut(id) {
                    let avail = MAX_STDERR_BYTES.saturating_sub(peer.stderr_buf.len());
                    let take = (n as usize).min(avail);
                    peer.stderr_buf.extend_from_slice(&buf[..take]);
                }
            } else if n == 0 {
                ep.delete(fd);
                self.fd_to_peer.remove(&fd);
                if let Some(peer) = self.peers.get_mut(id) {
                    peer.stderr_fd = None;
                }
                break;
            } else {
                let err = io::Error::last_os_error().raw_os_error().unwrap_or(0);
                if err == libc::EINTR {
                    continue;
                }
                if err == libc::EAGAIN || err == libc::EWOULDBLOCK {
                    break;
                }
                ep.delete(fd);
                self.fd_to_peer.remove(&fd);
                if let Some(peer) = self.peers.get_mut(id) {
                    peer.stderr_fd = None;
                }
                break;
            }
        }
    }

    fn read_peer_socket(&mut self, ep: &Epoll, id: &str, fd: RawFd) {
        let mut tmp = [0u8; 16384];
        let mut packets = Vec::new();
        let mut eof_err: Option<&'static str> = None;

        if let Some(peer) = self.peers.get_mut(id) {
            loop {
                let n = unsafe {
                    libc::recv(fd, tmp.as_mut_ptr().cast::<libc::c_void>(), tmp.len(), 0)
                };
                if n > 0 {
                    peer.rx_buf.extend_from_slice(&tmp[..n as usize]);
                } else if n == 0 {
                    eof_err = Some("peer closed connection");
                    break;
                } else {
                    let err = io::Error::last_os_error().raw_os_error().unwrap_or(0);
                    if err == libc::EINTR {
                        continue;
                    }
                    if err == libc::EAGAIN || err == libc::EWOULDBLOCK {
                        break;
                    }
                    eof_err = Some("peer read error");
                    break;
                }
            }

            while peer.rx_buf.len() >= 4 {
                let len = match payload_size(&peer.rx_buf[..4]) {
                    Ok(n) => n as usize,
                    Err(_) => {
                        eof_err = Some("malformed peer frame");
                        break;
                    }
                };
                if peer.rx_buf.len() < 4 + len {
                    break;
                }
                let pkt = match decode(&peer.rx_buf[4..4 + len]) {
                    Ok(p) => p,
                    Err(_) => {
                        eof_err = Some("malformed peer packet");
                        break;
                    }
                };
                peer.rx_buf.drain(..4 + len);
                packets.push(pkt);
            }
        }

        for pkt in packets {
            self.handle_peer_packet(ep, id, pkt);
            // A protocol failure may have torn down the peer. The rest of
            // this read belongs to the retired connection, including EOF.
            if !self.fd_to_peer.contains_key(&fd) {
                return;
            }
        }

        if let Some(reason) = eof_err {
            self.handle_peer_io_error(ep, id, reason);
        }
    }

    fn handle_peer_io_error(&mut self, ep: &Epoll, id: &str, fallback_reason: &str) {
        let msg = if let Some(peer) = self.peers.get(id) {
            let stderr_str = String::from_utf8_lossy(&peer.stderr_buf).trim().to_string();
            if !stderr_str.is_empty() {
                stderr_str
                    .lines()
                    .last()
                    .unwrap_or(fallback_reason)
                    .trim()
                    .to_string()
            } else {
                fallback_reason.to_string()
            }
        } else {
            return;
        };
        let should_reconnect = self.started
            && self
                .peers
                .get(id)
                .map(|p| p.spec.auto_connect)
                .unwrap_or(false);
        self.disconnect_peer(ep, id, &msg, should_reconnect, false);
    }

    fn disconnect_peer(
        &mut self,
        ep: &Epoll,
        id: &str,
        reason: &str,
        schedule_reconnect: bool,
        silent: bool,
    ) {
        let Some(peer) = self.peers.get_mut(id) else {
            return;
        };
        if let Some(sfd) = peer.sock_fd.take() {
            let raw = sfd.as_raw_fd();
            ep.delete(raw);
            self.fd_to_peer.remove(&raw);
        }
        if let Some(efd) = peer.stderr_fd.take() {
            let raw = efd.as_raw_fd();
            ep.delete(raw);
            self.fd_to_peer.remove(&raw);
        }
        if peer.pid > 0 {
            let pid = peer.pid;
            peer.pid = 0;
            unsafe {
                libc::kill(pid, libc::SIGTERM);
            }
            peer.kill_pid = pid;
            peer.kill_deadline_ms = steady_now_ms().saturating_add(KILL_GRACE_MS);
        }

        peer.phase = HandshakePhase::None;
        // A request still whole in the queue never reached the peer. One
        // that was written, even in part, may have been carried out.
        let never_sent: BTreeSet<RequestId> = peer
            .tx_queue
            .iter()
            .enumerate()
            .filter(|(i, _)| *i > 0 || peer.tx_offset == 0)
            .map(|(_, (req, _))| *req)
            .collect();
        let connected_at = std::mem::take(&mut peer.connected_at_ms);
        if connected_at != 0 && steady_now_ms().saturating_sub(connected_at) >= STABLE_LINK_MS {
            peer.backoff_ms = INITIAL_BACKOFF_MS;
        }
        peer.tx_queue.clear();
        peer.tx_offset = 0;
        peer.tx_queued_bytes = 0;
        peer.rx_buf.clear();
        peer.transcript_rx = Default::default();
        peer.want_write = false;
        peer.ping_inflight = false;
        peer.session_refs.clear();
        peer.transcript_refs.clear();
        peer.error = reason.to_string();

        // Fail all pending requests and close all bound clients.
        let pending = std::mem::take(&mut peer.pending);
        for (req, route) in pending {
            let lost = if never_sent.contains(&req) {
                "fleet peer disconnected before the request was sent".to_string()
            } else {
                "outcome_unknown: fleet peer disconnected after the request was sent".to_string()
            };
            match route {
                PendingRoute::InternalRpc { call_id, .. } => {
                    self.actions.push_back(FleetAction::RpcReply {
                        call_id,
                        reply: Err(Problem::io(if reason.is_empty() {
                            lost
                        } else {
                            format!("{lost} ({reason})")
                        })),
                    });
                }
                PendingRoute::Client {
                    cookie,
                    orig_req_id,
                    ..
                } => {
                    self.actions.push_back(FleetAction::ClientSend {
                        cookie,
                        packet: Packet {
                            request_id: orig_req_id,
                            message: Message::ErrorResponse(ErrorResponse {
                                code: ErrorCode::Io,
                                message: lost,
                            }),
                        },
                    });
                }
                PendingRoute::Handshake { .. } => {}
            }
        }

        let clients: Vec<u64> = peer.clients.keys().copied().collect();
        peer.clients.clear();
        for cookie in clients {
            self.client_to_peer.remove(&cookie);
            self.actions.push_back(FleetAction::ClientClose { cookie });
        }

        if schedule_reconnect {
            if !peer.targets.is_empty() {
                peer.target_idx = (peer.target_idx + 1) % peer.targets.len();
            }
            let delay = if peer.targets.len() > 1 && peer.target_idx != 0 {
                // Fast failover to fallback target!
                100
            } else {
                let d = peer.backoff_ms;
                peer.backoff_ms = (peer.backoff_ms.saturating_mul(2)).min(MAX_BACKOFF_MS);
                d
            };
            peer.state = FleetPeerState::Reconnecting;
            peer.next_retry_ms = steady_now_ms().saturating_add(delay as u64);
        } else {
            peer.state = FleetPeerState::Disconnected;
            peer.next_retry_ms = 0;
        }

        if !silent {
            let info = peer.info();
            self.actions.push_back(FleetAction::PeerUpdated(info));
        }
    }

    fn schedule_reconnect(&mut self, ep: &Epoll, id: &str) {
        let should_reconnect = self.started
            && self
                .peers
                .get(id)
                .map(|p| p.spec.auto_connect)
                .unwrap_or(false);
        if should_reconnect {
            if let Some(peer) = self.peers.get_mut(id) {
                if peer.state != FleetPeerState::Reconnecting {
                    peer.state = FleetPeerState::Reconnecting;
                    peer.next_retry_ms = steady_now_ms().saturating_add(peer.backoff_ms as u64);
                    peer.backoff_ms = (peer.backoff_ms.saturating_mul(2)).min(MAX_BACKOFF_MS);
                    let info = peer.info();
                    self.actions.push_back(FleetAction::PeerUpdated(info));
                }
            }
        } else {
            let _ = ep;
        }
    }

    fn handle_peer_packet(&mut self, ep: &Epoll, id: &str, pkt: Packet) {
        let now = steady_now_ms();
        let Some(peer) = self.peers.get_mut(id) else {
            return;
        };
        peer.last_seen_ms = now;

        let negotiated = peer.phase == HandshakePhase::Connected
            && peer.capabilities & side2_proto::WIRE_CAP_TRANSCRIPT_BLOCKS != 0;
        let first = match &pkt.message {
            Message::TranscriptBlock(b) if b.offset == 0 && pkt.request_id.0 != 0 => {
                Some(pkt.request_id)
            }
            _ => None,
        };
        let pkt = match peer.transcript_rx.accept(pkt, negotiated) {
            Ok(Some(p)) => p,
            Ok(None) => {
                if let Some(PendingRoute::Client {
                    cookie,
                    orig_req_id,
                    ..
                }) = first.and_then(|id| peer.pending.get(&id))
                {
                    self.actions.push_back(FleetAction::TranscriptStarted {
                        cookie: *cookie,
                        request_id: *orig_req_id,
                    });
                }
                return;
            }
            Err(reason) => {
                self.handle_peer_io_error(ep, id, reason);
                return;
            }
        };

        // Handle heartbeat Pong directly.
        if let Message::Pong(p) = &pkt.message {
            if peer.ping_inflight && p.nonce == peer.ping_nonce.wrapping_sub(1) {
                peer.ping_inflight = false;
                peer.rtt_ms = now.saturating_sub(peer.ping_sent_ms) as u32;
                peer.next_ping_ms = now.saturating_add(PING_INTERVAL_MS);
                let info = peer.info();
                self.actions.push_back(FleetAction::PeerUpdated(info));
            }
            return;
        }

        // Ignore EventSeqMarker from upstream.
        if matches!(pkt.message, Message::EventSeqMarker(_)) {
            return;
        }

        // Owners can publish updates immediately after Hello. A push has
        // request ID zero and must never consume a capabilities or snapshot
        // reply. In particular, losing ServerCapabilities disables Chat for
        // the entire connection even though the peer looks connected.
        if peer.phase != HandshakePhase::Connected {
            if pkt.request_id.0 == 0 {
                self.handle_peer_push(id, pkt);
            } else if matches!(
                peer.pending.get(&pkt.request_id),
                Some(PendingRoute::Handshake { .. })
            ) {
                self.handle_handshake_packet(ep, id, pkt);
            }
            return;
        }

        // Route matched request responses.
        if pkt.request_id.0 != 0 {
            if let Some(route) = peer.pending.remove(&pkt.request_id) {
                self.deliver_routed_reply(id, route, pkt);
            }
            // Otherwise this answers a request that has timed out or whose
            // client has gone. A push always has request ID zero, so a
            // late reply must not be handed to every bound client as one.
            return;
        }

        // Unsolicited push events: update mirror and fan out to bound clients.
        self.handle_peer_push(id, pkt);
    }

    fn handle_handshake_packet(&mut self, ep: &Epoll, id: &str, pkt: Packet) {
        let now = steady_now_ms();
        let Some(peer) = self.peers.get_mut(id) else {
            return;
        };
        peer.pending.remove(&pkt.request_id);

        match peer.phase {
            HandshakePhase::WaitHelloV5 => match pkt.message {
                Message::Welcome(w) => {
                    peer.daemon_id = w.daemon_id;
                    peer.protocol_version = w.version;
                    peer.terminals = w.terminals;
                    peer.capabilities = 0;
                    let req = peer.begin_handshake_step(HandshakePhase::WaitNegotiate);
                    let _ = peer.enqueue(
                        ep,
                        &Packet {
                            request_id: req,
                            message: Message::ClientNegotiate(ClientNegotiate {
                                capabilities: FLEET_WANTED_CAPS,
                                min_frame_interval_ms: 0,
                                max_queued_bytes: 0,
                                resume_event_seq: 0,
                            }),
                        },
                    );
                }
                Message::ErrorResponse(e) if e.code == ErrorCode::Version => {
                    let req = peer.begin_handshake_step(HandshakePhase::WaitHelloV4);
                    let _ = peer.enqueue(
                        ep,
                        &Packet {
                            request_id: req,
                            message: Message::Hello(Hello {
                                version: CONFIG_SERVER_REVISION,
                                client_name: "side2-fleet".to_string(),
                            }),
                        },
                    );
                }
                Message::ErrorResponse(e) => {
                    let msg = e.message;
                    self.handle_peer_io_error(ep, id, &msg);
                }
                _ => self.handle_peer_io_error(ep, id, "invalid fleet hello reply"),
            },
            HandshakePhase::WaitHelloV4 => match pkt.message {
                Message::Welcome(w) => {
                    peer.daemon_id = w.daemon_id;
                    peer.protocol_version = w.version;
                    peer.terminals = w.terminals;
                    peer.capabilities = 0;
                    self.send_handshake_workspace(ep, id);
                }
                Message::ErrorResponse(e) if e.code == ErrorCode::Version => {
                    let req = peer.begin_handshake_step(HandshakePhase::WaitHelloV1);
                    let _ = peer.enqueue(
                        ep,
                        &Packet {
                            request_id: req,
                            message: Message::Hello(Hello {
                                version: PROTOCOL_VERSION,
                                client_name: "side2-fleet".to_string(),
                            }),
                        },
                    );
                }
                Message::ErrorResponse(e) => {
                    let msg = e.message;
                    self.handle_peer_io_error(ep, id, &msg);
                }
                _ => self.handle_peer_io_error(ep, id, "invalid fleet hello reply"),
            },
            HandshakePhase::WaitHelloV1 => match pkt.message {
                Message::Welcome(w) => {
                    peer.daemon_id = w.daemon_id;
                    peer.protocol_version = w.version;
                    peer.terminals = w.terminals;
                    peer.capabilities = 0;
                    self.send_handshake_workspace(ep, id);
                }
                Message::ErrorResponse(e) => {
                    let msg = e.message;
                    self.handle_peer_io_error(ep, id, &msg);
                }
                _ => self.handle_peer_io_error(ep, id, "invalid fleet hello reply"),
            },
            HandshakePhase::WaitNegotiate => {
                if let Message::ServerCapabilities(sc) = pkt.message {
                    peer.capabilities = sc.capabilities;
                }
                self.send_handshake_workspace(ep, id);
            }
            HandshakePhase::WaitWorkspace => {
                if let Message::WorkspaceState(ws) = pkt.message {
                    peer.workspace = ws;
                }
                let req = peer.begin_handshake_step(HandshakePhase::WaitAgents);
                let _ = peer.enqueue(
                    ep,
                    &Packet {
                        request_id: req,
                        message: Message::AgentStatusList(AgentStatusList {}),
                    },
                );
            }
            HandshakePhase::WaitAgents => {
                if let Message::AgentStatusListing(list) = pkt.message {
                    peer.agent_statuses.clear();
                    for item in list.items {
                        peer.agent_statuses.insert(item.session_id, item);
                    }
                }
                let req = peer.begin_handshake_step(HandshakePhase::WaitPrompts);
                let msg = if (peer.capabilities & WIRE_CAP_PROMPT_V2) != 0 {
                    Message::PromptsV2Read(PromptsV2Read {})
                } else {
                    Message::PromptsRead(PromptsRead {})
                };
                let _ = peer.enqueue(ep, &Packet { request_id: req, message: msg });
            }
            HandshakePhase::WaitPrompts => {
                match pkt.message {
                    Message::PromptV2Listing(list) => {
                        peer.prompts.clear();
                        peer.prompts_v2.clear();
                        for p in list.prompts {
                            peer.prompts.insert(p.prompt_id, downgrade_prompt_v1(&p));
                            peer.prompts_v2.insert(p.prompt_id, p);
                        }
                    }
                    Message::PromptListing(list) => {
                        peer.prompts.clear();
                        peer.prompts_v2.clear();
                        for p in list.prompts {
                            peer.prompts_v2.insert(p.prompt_id, upgrade_prompt_v1(&p));
                            peer.prompts.insert(p.prompt_id, p);
                        }
                    }
                    _ => {}
                }
                peer.phase = HandshakePhase::Connected;
                peer.state = FleetPeerState::Connected;
                peer.error.clear();
                peer.connected_at_ms = now.max(1);
                peer.last_seen_ms = now;
                peer.next_ping_ms = now.saturating_add(PING_INTERVAL_MS);

                // Kick off an immediate heartbeat ping to measure initial RTT.
                if (peer.capabilities & WIRE_CAP_HEARTBEAT) != 0 {
                    let nonce = peer.ping_nonce;
                    peer.ping_nonce = peer.ping_nonce.wrapping_add(1).max(1);
                    peer.ping_inflight = true;
                    peer.ping_sent_ms = now;
                    let req = peer.alloc_req_id();
                    let _ = peer.enqueue(
                        ep,
                        &Packet {
                            request_id: req,
                            message: Message::Ping(Ping {
                                nonce,
                                sent_ms: now,
                            }),
                        },
                    );
                }

                let info = peer.info();
                self.actions.push_back(FleetAction::PeerUpdated(info));
            }
            HandshakePhase::None | HandshakePhase::Connected => {}
        }
    }

    fn send_handshake_workspace(&mut self, ep: &Epoll, id: &str) {
        if let Some(peer) = self.peers.get_mut(id) {
            let req = peer.begin_handshake_step(HandshakePhase::WaitWorkspace);
            let _ = peer.enqueue(
                ep,
                &Packet {
                    request_id: req,
                    message: Message::WorkspaceGet(WorkspaceGet {}),
                },
            );
        }
    }

    fn deliver_routed_reply(&mut self, id: &str, route: PendingRoute, mut pkt: Packet) {
        let Some(peer) = self.peers.get_mut(id) else {
            return;
        };

        // Update local mirror for mutating replies that also carry state.
        match &pkt.message {
            Message::WorkspaceState(ws) => {
                peer.workspace = ws.clone();
            }
            Message::TerminalListing(tl) => {
                peer.terminals = tl.terminals.clone();
            }
            Message::TerminalCreated(tc) => {
                let sum = TerminalSummary {
                    session_id: tc.session_id,
                    cols: tc.frame.cols,
                    rows: tc.frame.rows,
                    alive: true,
                    exit_status: 0,
                    generation: tc.frame.generation,
                };
                if let Some(existing) = peer
                    .terminals
                    .iter_mut()
                    .find(|t| t.session_id == tc.session_id)
                {
                    *existing = sum;
                } else {
                    peer.terminals.push(sum);
                }
            }
            _ => {}
        }

        match route {
            PendingRoute::Handshake { .. } => {}
            PendingRoute::Client {
                cookie,
                orig_req_id,
                expect_prompt_v1_list,
                expect_prompt_v1_result,
                expect_prompt_v2_list,
                expect_prompt_v2_result,
            } => {
                let client_compact = peer
                    .clients
                    .get(&cookie)
                    .map(|c| (c.capabilities & WIRE_CAP_COMPACT_FRAMES) != 0)
                    .unwrap_or(false);
                pkt.request_id = orig_req_id;
                pkt.message = translate_prompt_inbound(
                    &peer.prompts_v2,
                    pkt.message,
                    expect_prompt_v1_list,
                    expect_prompt_v1_result,
                    expect_prompt_v2_list,
                    expect_prompt_v2_result,
                );
                pkt.message = adapt_frame_for_client(pkt.message, client_compact);
                self.actions.push_back(FleetAction::ClientSend {
                    cookie,
                    packet: pkt,
                });
            }
            PendingRoute::InternalRpc {
                call_id,
                expect_prompt_v1_list,
                expect_prompt_v1_result,
                expect_prompt_v2_list,
                expect_prompt_v2_result,
                ..
            } => {
                pkt.message = translate_prompt_inbound(
                    &peer.prompts_v2,
                    pkt.message,
                    expect_prompt_v1_list,
                    expect_prompt_v1_result,
                    expect_prompt_v2_list,
                    expect_prompt_v2_result,
                );
                // Always unpack CompactTerminalFrame for internal RPC callers.
                pkt.message = adapt_frame_for_client(pkt.message, false);
                self.actions.push_back(FleetAction::RpcReply {
                    call_id,
                    reply: Ok(pkt),
                });
            }
        }
    }

    fn handle_peer_push(&mut self, id: &str, pkt: Packet) {
        let Some(peer) = self.peers.get_mut(id) else {
            return;
        };
        let mut peer_changed = false;

        match &pkt.message {
            Message::WorkspaceStateUpdated(u) => {
                peer.workspace = u.state.clone();
                peer_changed = true;
            }
            Message::TerminalStatusUpdate(st) => {
                peer.statuses.insert(st.session_id, st.clone());
                if let Some(t) = peer
                    .terminals
                    .iter_mut()
                    .find(|t| t.session_id == st.session_id)
                {
                    t.alive = st.alive;
                    t.exit_status = st.exit_status;
                } else {
                    peer.terminals.push(TerminalSummary {
                        session_id: st.session_id,
                        cols: 80,
                        rows: 24,
                        alive: st.alive,
                        exit_status: st.exit_status,
                        generation: side2_proto::Generation(0),
                    });
                }
                peer_changed = true;
            }
            Message::TerminalExited(ex) => {
                if let Some(t) = peer
                    .terminals
                    .iter_mut()
                    .find(|t| t.session_id == ex.session_id)
                {
                    t.alive = false;
                    t.exit_status = ex.exit_code;
                }
                peer_changed = true;
            }
            Message::TerminalLifecycleEvent(ev) => {
                match ev.kind {
                    side2_proto::TerminalLifecycleKind::Created => {
                        if !peer.terminals.iter().any(|t| t.session_id == ev.session_id) {
                            peer.terminals.push(TerminalSummary {
                                session_id: ev.session_id,
                                cols: 80,
                                rows: 24,
                                alive: true,
                                exit_status: 0,
                                generation: side2_proto::Generation(0),
                            });
                        }
                    }
                    side2_proto::TerminalLifecycleKind::Exited => {
                        if let Some(t) = peer
                            .terminals
                            .iter_mut()
                            .find(|t| t.session_id == ev.session_id)
                        {
                            t.alive = false;
                            t.exit_status = ev.exit_status;
                        }
                    }
                    side2_proto::TerminalLifecycleKind::Removed => {
                        peer.terminals.retain(|t| t.session_id != ev.session_id);
                        peer.statuses.remove(&ev.session_id);
                        peer.agent_statuses.remove(&ev.session_id);
                        peer.session_refs.remove(&ev.session_id);
                        for client in peer.clients.values_mut() {
                            client.attached_sessions.remove(&ev.session_id);
                        }
                    }
                    side2_proto::TerminalLifecycleKind::Detached => {}
                }
                peer_changed = true;
            }
            Message::AgentStatusUpdate(ag) => {
                peer.agent_statuses.insert(ag.session_id, ag.clone());
                peer_changed = true;
            }
            Message::PromptV2Opened(p) => {
                peer.prompts.insert(p.prompt_id, downgrade_prompt_v1(p));
                peer.prompts_v2.insert(p.prompt_id, p.clone());
                peer_changed = true;
            }
            Message::PromptOpened(p) => {
                peer.prompts.insert(p.prompt_id, p.clone());
                peer.prompts_v2.insert(p.prompt_id, upgrade_prompt_v1(p));
                peer_changed = true;
            }
            Message::PromptV2Result(r) => {
                peer.prompts.remove(&r.prompt_id);
                peer.prompts_v2.remove(&r.prompt_id);
                peer_changed = true;
            }
            Message::PromptResult(r) => {
                peer.prompts.remove(&r.prompt_id);
                peer.prompts_v2.remove(&r.prompt_id);
                peer_changed = true;
            }
            _ => {}
        }

        // Keep changes since the last snapshot, but publish the initial
        // mirror only once the remaining handshake replies have arrived.
        if peer.phase != HandshakePhase::Connected {
            return;
        }

        // Fan out push event to bound clients based on subscription & capability filters.
        let client_list: Vec<(u64, u64, bool, bool, bool)> = peer
            .clients
            .values()
            .map(|c| {
                let wants_session = match &pkt.message {
                    Message::TerminalFrame(f) => c.attached_sessions.contains(&f.session_id),
                    Message::CompactTerminalFrame(f) => c.attached_sessions.contains(&f.session_id),
                    _ => true,
                };
                let wants_transcript = match &pkt.message {
                    Message::TranscriptUpdate(u) => c.watched_transcripts.contains(&u.path),
                    _ => true,
                };
                (
                    c.cookie,
                    c.capabilities,
                    c.config_capable,
                    wants_session,
                    wants_transcript,
                )
            })
            .collect();

        for (cookie, caps, config_capable, wants_session, wants_transcript) in client_list {
            if !wants_session || !wants_transcript {
                continue;
            }
            match &pkt.message {
                Message::TerminalLifecycleEvent(_)
                    if (caps & WIRE_CAP_LIFECYCLE_EVENTS) == 0 =>
                {
                    continue;
                }
                Message::TranscriptUpdate(_) if (caps & WIRE_CAP_TRANSCRIPT_PUSH) == 0 => {
                    continue;
                }
                Message::ConfigChanged(_) if !config_capable => {
                    continue;
                }
                Message::FleetPeerUpdated(_) if (caps & WIRE_CAP_FLEET_MESH) == 0 => {
                    continue;
                }
                Message::PromptV2Opened(p) => {
                    let msg = if (caps & WIRE_CAP_PROMPT_V2) != 0 {
                        Message::PromptV2Opened(p.clone())
                    } else {
                        Message::PromptOpened(downgrade_prompt_v1(p))
                    };
                    self.actions.push_back(FleetAction::ClientSend {
                        cookie,
                        packet: Packet {
                            request_id: RequestId(0),
                            message: msg,
                        },
                    });
                    continue;
                }
                Message::PromptOpened(p) => {
                    let msg = if (caps & WIRE_CAP_PROMPT_V2) != 0 {
                        Message::PromptV2Opened(upgrade_prompt_v1(p))
                    } else {
                        Message::PromptOpened(p.clone())
                    };
                    self.actions.push_back(FleetAction::ClientSend {
                        cookie,
                        packet: Packet {
                            request_id: RequestId(0),
                            message: msg,
                        },
                    });
                    continue;
                }
                Message::PromptV2Result(r) => {
                    let msg = if (caps & WIRE_CAP_PROMPT_V2) != 0 {
                        Message::PromptV2Result(r.clone())
                    } else {
                        Message::PromptResult(downgrade_result_v1(r))
                    };
                    self.actions.push_back(FleetAction::ClientSend {
                        cookie,
                        packet: Packet {
                            request_id: RequestId(0),
                            message: msg,
                        },
                    });
                    continue;
                }
                Message::PromptResult(r) => {
                    let msg = if (caps & WIRE_CAP_PROMPT_V2) != 0 {
                        Message::PromptV2Result(upgrade_result_v1(r, None))
                    } else {
                        Message::PromptResult(r.clone())
                    };
                    self.actions.push_back(FleetAction::ClientSend {
                        cookie,
                        packet: Packet {
                            request_id: RequestId(0),
                            message: msg,
                        },
                    });
                    continue;
                }
                _ => {}
            }

            let compact = (caps & WIRE_CAP_COMPACT_FRAMES) != 0;
            let msg = adapt_frame_for_client(pkt.message.clone(), compact);
            self.actions.push_back(FleetAction::ClientSend {
                cookie,
                packet: Packet {
                    request_id: RequestId(0),
                    message: msg,
                },
            });
        }

        if peer_changed {
            let info = peer.info();
            self.actions.push_back(FleetAction::PeerUpdated(info));
        }
    }
}

fn check_peer_capability(peer: &Peer, msg: &Message) -> Result<(), Problem> {
    match msg {
        Message::ImageUpload(_) if (peer.capabilities & WIRE_CAP_IMAGE_UPLOAD) == 0 => Err(
            Problem::new(ErrorCode::Version, "image_peer_unsupported"),
        ),
        Message::TabAddShellIfRevision(_)
        | Message::SpaceUpdateIfRevision(_)
        | Message::TabCloseIfRevision(_)
            if (peer.capabilities & WIRE_CAP_WORKSPACE_EDITS) == 0 =>
        {
            Err(Problem::new(
                ErrorCode::Version,
                "peer lacks revision-checked workspace edits",
            ))
        }
        Message::TerminalSendSignal(_)
            if (peer.capabilities & WIRE_CAP_TERMINAL_SEND_SIGNAL) == 0 =>
        {
            Err(Problem::new(
                ErrorCode::Version,
                "peer lacks terminal signal delivery",
            ))
        }
        Message::TabUpdateIfRevision(_)
            if (peer.capabilities & WIRE_CAP_TAB_UPDATE_IF_REVISION) == 0 =>
        {
            Err(Problem::new(
                ErrorCode::Version,
                "peer lacks revision-checked tab updates",
            ))
        }
        Message::AgentRpc(rpc) => {
            if (peer.capabilities & WIRE_CAP_AGENT_V1) == 0 {
                return Err(Problem::new(
                    ErrorCode::Version,
                    "peer does not support agent.v1",
                ));
            }
            if !rpc.host.is_empty() && rpc.host != peer.spec.id {
                return Err(Problem::invalid("agent rpc host mismatch"));
            }
            Ok(())
        }
        _ => Ok(()),
    }
}

fn translate_prompt_outbound(
    peer_caps: u64,
    msg: Message,
) -> (Message, bool, bool, bool, bool) {
    let peer_v2 = (peer_caps & WIRE_CAP_PROMPT_V2) != 0;
    match msg {
        Message::PromptsRead(r) if peer_v2 => {
            let _ = r;
            (Message::PromptsV2Read(PromptsV2Read {}), true, false, false, false)
        }
        Message::PromptAnswer(a) if peer_v2 => (
            Message::PromptV2Answer(upgrade_answer_v1(&a)),
            false,
            true,
            false,
            false,
        ),
        Message::PromptsV2Read(_) if !peer_v2 => (
            Message::PromptsRead(PromptsRead {}),
            false,
            false,
            true,
            false,
        ),
        Message::PromptV2Answer(a) if !peer_v2 => {
            let opt = if a.cancel {
                -1
            } else {
                a.answers
                    .first()
                    .map(|q| {
                        if q.option_index >= 0 {
                            q.option_index
                        } else {
                            q.selected_indices.first().copied().unwrap_or(0)
                        }
                    })
                    .unwrap_or(0)
            };
            (
                Message::PromptAnswer(side2_proto::PromptAnswer {
                    prompt_id: a.prompt_id,
                    prompt_epoch: a.prompt_epoch,
                    request_id: a.request_id,
                    option_index: opt,
                }),
                false,
                false,
                false,
                true,
            )
        }
        other => (other, false, false, false, false),
    }
}

fn translate_prompt_inbound(
    prompts_v2: &BTreeMap<u64, PromptV2Opened>,
    msg: Message,
    expect_v1_list: bool,
    expect_v1_result: bool,
    expect_v2_list: bool,
    expect_v2_result: bool,
) -> Message {
    match msg {
        Message::PromptV2Listing(list) if expect_v1_list => {
            Message::PromptListing(side2_proto::PromptListing {
                prompts: list.prompts.iter().map(downgrade_prompt_v1).collect(),
            })
        }
        Message::PromptV2Result(res) if expect_v1_result => {
            Message::PromptResult(downgrade_result_v1(&res))
        }
        Message::PromptListing(list) if expect_v2_list => {
            Message::PromptV2Listing(side2_proto::PromptV2Listing {
                prompts: list.prompts.iter().map(upgrade_prompt_v1).collect(),
            })
        }
        Message::PromptResult(res) if expect_v2_result => {
            let prompt = prompts_v2.get(&res.prompt_id);
            Message::PromptV2Result(upgrade_result_v1(&res, prompt))
        }
        other => other,
    }
}

fn adapt_frame_for_client(msg: Message, client_compact: bool) -> Message {
    match msg {
        Message::CompactTerminalFrame(cf) if !client_compact => {
            if let Ok(tf) = unpack_frame(&cf) {
                Message::TerminalFrame(tf)
            } else {
                Message::CompactTerminalFrame(cf)
            }
        }
        Message::TerminalFrame(tf) if client_compact => {
            if let Ok(cf) = pack_frame(&tf) {
                Message::CompactTerminalFrame(cf)
            } else {
                Message::TerminalFrame(tf)
            }
        }
        other => other,
    }
}

fn spawn_bridge(argv: &[String]) -> Result<(OwnedFd, OwnedFd, libc::pid_t), Problem> {
    if argv.is_empty() {
        return Err(Problem::invalid("empty bridge command"));
    }
    let mut sv = [-1i32; 2];
    if unsafe {
        libc::socketpair(
            libc::AF_UNIX,
            libc::SOCK_STREAM | libc::SOCK_CLOEXEC,
            0,
            sv.as_mut_ptr(),
        )
    } != 0
    {
        return Err(Problem::io("socketpair failed"));
    }
    let parent_sock = unsafe { OwnedFd::from_raw_fd(sv[0]) };
    let child_sock = unsafe { OwnedFd::from_raw_fd(sv[1]) };

    let mut err_pipe = [-1i32; 2];
    if unsafe { libc::pipe2(err_pipe.as_mut_ptr(), libc::O_CLOEXEC) } != 0 {
        return Err(Problem::io("pipe2 failed"));
    }
    let parent_err = unsafe { OwnedFd::from_raw_fd(err_pipe[0]) };
    let child_err = unsafe { OwnedFd::from_raw_fd(err_pipe[1]) };

    set_nonblock(parent_sock.as_raw_fd())?;
    set_nonblock(parent_err.as_raw_fd())?;

    let c_args: Vec<CString> = argv
        .iter()
        .map(|s| CString::new(s.as_str()).map_err(|_| Problem::invalid("nul in bridge arg")))
        .collect::<Result<_, _>>()?;
    let mut ptrs: Vec<*const libc::c_char> = c_args.iter().map(|s| s.as_ptr()).collect();
    ptrs.push(std::ptr::null());

    let pid = unsafe { libc::fork() };
    if pid < 0 {
        return Err(Problem::io("fork failed"));
    }
    if pid == 0 {
        unsafe {
            let mut empty: libc::sigset_t = std::mem::zeroed();
            libc::sigemptyset(&mut empty);
            libc::sigprocmask(libc::SIG_SETMASK, &empty, std::ptr::null_mut());

            let _ = libc::dup2(child_sock.as_raw_fd(), 0);
            let _ = libc::dup2(child_sock.as_raw_fd(), 1);
            let _ = libc::dup2(child_err.as_raw_fd(), 2);
            // Strip CLOEXEC from stdio 0/1/2 (dup2 clears it automatically when dst != src).
            for fd in 0..=2 {
                let fl = libc::fcntl(fd, libc::F_GETFD);
                if fl >= 0 {
                    libc::fcntl(fd, libc::F_SETFD, fl & !libc::FD_CLOEXEC);
                }
            }
            libc::execvp(ptrs[0], ptrs.as_ptr());
            libc::_exit(127);
        }
    }
    drop(child_sock);
    drop(child_err);
    Ok((parent_sock, parent_err, pid))
}

fn system_hostname() -> String {
    let mut buf = [0u8; 256];
    let rc = unsafe { libc::gethostname(buf.as_mut_ptr().cast::<libc::c_char>(), buf.len() - 1) };
    if rc != 0 {
        return String::new();
    }
    let end = buf.iter().position(|&b| b == 0).unwrap_or(buf.len());
    String::from_utf8_lossy(&buf[..end]).trim().to_string()
}

fn short_host(name: &str) -> String {
    let mut h = name.trim().to_ascii_lowercase();
    if h.is_empty() {
        return String::new();
    }
    if let Some(at) = h.find('@') {
        h = h[at + 1..].to_string();
    }
    if h.starts_with('[') {
        if let Some(close) = h.find(']') {
            h = h[1..close].to_string();
        } else {
            h = h[1..].to_string();
        }
    }
    if let Some(colon) = h.find(':') {
        h.truncate(colon);
    }
    if h.parse::<Ipv4Addr>().is_err() {
        if let Some(dot) = h.find('.') {
            h.truncate(dot);
        }
    }
    h
}

fn ssh_user(target: &str) -> String {
    let t = target.trim();
    t.find('@').map(|at| t[..at].to_string()).unwrap_or_default()
}

fn collect_self_names() -> Vec<String> {
    let mut names = Vec::new();
    let h = short_host(&system_hostname());
    if !h.is_empty() {
        names.push(h);
    }
    if let Ok(env) = std::env::var("SIDE2_HOST_NAME") {
        let s = short_host(&env);
        if !s.is_empty() && !names.contains(&s) {
            names.push(s);
        }
    }
    names
}

fn is_self_entry(entry: &FleetConfigEntry, self_names: &[String]) -> bool {
    if self_names.is_empty() {
        return false;
    }
    for raw in [
        &entry.id,
        &entry.hostname,
        &entry.expected_hostname,
        &entry.label,
        &entry.ssh,
    ] {
        let s = short_host(raw);
        if s.is_empty() {
            continue;
        }
        if self_names.iter().any(|me| !me.is_empty() && me != "local" && me == &s) {
            return true;
        }
    }
    false
}

fn build_specs_from_entries(
    entries: &[FleetConfigEntry],
    self_names: &[String],
) -> Vec<FleetPeerSpec> {
    let mut out = Vec::new();
    for entry in entries {
        if entry.disabled || entry.id.is_empty() || entry.id == "local" {
            continue;
        }
        if is_self_entry(entry, self_names) {
            continue;
        }
        let mut spec = FleetPeerSpec {
            id: entry.id.clone(),
            label: if entry.label.is_empty() {
                entry.id.clone()
            } else {
                entry.label.clone()
            },
            ssh: entry.ssh.clone(),
            ssh_fallbacks: Vec::new(),
            cmd: Vec::new(), // Security: never execute cmd from fleet.lua.
            auto_connect: entry.auto_connect,
        };
        let user = ssh_user(&spec.ssh);
        fn push_fb(spec: &mut FleetPeerSpec, user: &str, raw: &str, prepend_user: bool) {
            let mut t = raw.trim().to_string();
            if t.is_empty() {
                return;
            }
            if prepend_user && !t.contains('@') && !user.is_empty() {
                t = format!("{user}@{t}");
            }
            if t != spec.ssh && !spec.ssh_fallbacks.contains(&t) {
                spec.ssh_fallbacks.push(t);
            }
        }

        for fb in &entry.ssh_fallbacks {
            push_fb(&mut spec, &user, fb, false);
        }
        if !entry.no_tailscale_fallback {
            push_fb(&mut spec, &user, &entry.tailscale, true);
            push_fb(&mut spec, &user, &entry.tailscale_host, true);
            push_fb(&mut spec, &user, &entry.tailscale_ip, true);
            let has_ts = spec
                .ssh_fallbacks
                .iter()
                .any(|fb| FleetMesh::classify_transport(fb) == "tailscale");
            if !has_ts && !spec.ssh.is_empty() && FleetMesh::classify_transport(&spec.ssh) == "lan" {
                let mut primary = spec.ssh.trim().to_ascii_lowercase();
                if let Some(at) = primary.rfind('@') {
                    primary = primary[at + 1..].to_string();
                }
                let spec_id = spec.id.clone();
                for cand in [&entry.hostname, &entry.expected_hostname, &spec_id] {
                    let n = cand.trim().to_ascii_lowercase();
                    if n.is_empty() || n == "local" || n == "localhost" || n == primary {
                        continue;
                    }
                    let mut chars = n.chars();
                    let ok = chars
                        .next()
                        .map(|c| c.is_ascii_alphabetic())
                        .unwrap_or(false)
                        && chars.all(|c| c.is_ascii_alphanumeric() || c == '-');
                    if ok {
                        push_fb(&mut spec, &user, &n, true);
                        break;
                    }
                }
            }
        }
        out.push(spec);
    }
    out
}

fn resolve_fleet_config_path() -> Option<PathBuf> {
    if let Ok(env) = std::env::var("SIDE2_FLEET_FILE") {
        if !env.is_empty() {
            return Some(PathBuf::from(env));
        }
    }
    if let Ok(xdg) = std::env::var("XDG_CONFIG_HOME") {
        if xdg.starts_with('/') {
            return Some(PathBuf::from(xdg).join("side2").join("fleet.lua"));
        }
    }
    if let Ok(home) = std::env::var("HOME") {
        if !home.is_empty() {
            return Some(PathBuf::from(home).join(".config").join("side2").join("fleet.lua"));
        }
    }
    None
}

#[cfg(test)]
mod tests;
