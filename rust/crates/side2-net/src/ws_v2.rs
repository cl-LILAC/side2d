//! RFC 6455 `side2.v2` WebSocket & TLS 1.3 WSS server (`--ws-unix`, `--ws-v2-listen`,
//! `--ws-v2-tls-listen`), JSON serializers, `S2F2` binary frame streaming, cursor/epoch
//! resume, `transcript.subscribe`/`entries`, `token.*`, `image.upload`, and `agent.v1`.

use std::rc::Rc;
use std::collections::{BTreeMap, BTreeSet, VecDeque};
use std::io::{self, Read, Write};
use std::net::{IpAddr, SocketAddr, TcpListener, ToSocketAddrs};
use std::os::fd::{AsRawFd, FromRawFd, OwnedFd, RawFd};
use std::path::{Path, PathBuf};
use std::sync::Arc;

use base64::Engine;
use rustix::event::epoll;
use rustls::ServerConfig;
use serde_json::{json, Value};
use side2_core::{
    allows_host, allows_session, allows_space, authorize_ws_v2_method, default_scopes_from_env,
    enforce_resource, flatten_tab_nodes, format_scopes, has_scopes, parse_scopes, AgentActor,
    AuditEntry, CallerContext, OpKind, Scope, TerminalTimestamps, TranscriptStreamManager,
    IMAGE_STORAGE_FULL,
};
use side2_proto::{
    encode_s2f2_frame, AgentState, AgentStatusUpdate, ErrorCode, FleetPeerInfo, FleetPeerState,
    Generation, KeepSpec, Label, Message, PaneKind, Problem, PromptQuestionAnswer, PromptV2Answer,
    PromptV2Opened, SessionId, SpaceId, SpaceState, SplitNode, TabId, TabState, TerminalFrame,
    TerminalLifecycleKind, TerminalSummary, TranscriptUpdate, WorkspaceState, WIRE_CAP_AGENT_V1,
};
use side2_vt::{activity_source, question_pending, steady_now_ms, wall_now_ms};

use crate::unix_io::{accept_unix_nonblock, bind_unix_listener, set_nonblock, Epoll};
use crate::ws_framing::{
    build_http_error, build_http_upgrade_101, build_wss_server_config, decode_ws_client_frame,
    encode_ws_close, encode_ws_frame, parse_http_upgrade, WS_OP_BINARY, WS_OP_CLOSE, WS_OP_CONT,
    WS_OP_PING, WS_OP_PONG, WS_OP_TEXT,
};

pub const WS_V2_TRANSCRIPT_COOKIE: u64 = 1u64 << 62;
const WS_V2_PEER_COOKIE_BASE: u64 = 1u64 << 61;
const WS_CLIENT_TX_LIMIT: usize = 8 * 1024 * 1024;
const MAX_CLIENTS: usize = 64;
const RESERVED_LOCAL_CLIENTS: usize = 4;
const UPGRADE_TIMEOUT_MS: u64 = 5000;
const SEND_TIMEOUT_MS: u64 = 30_000;
const PONG_TIMEOUT_MS: u64 = 30_000;
const WS_EVENT_RING_CAP: usize = 512;

#[derive(Debug, Clone)]
pub struct RemoteAttachedTerm {
    pub binary_frames: bool,
    pub stream_id: u64,
    pub snapshot_request: u64,
}

#[derive(Debug, Clone)]
pub struct PendingRemoteAttach {
    pub sid: SessionId,
    pub deadline_ms: u64,
    pub req_id: Value,
}

#[derive(Debug, Clone)]
pub struct PendingRemoteTranscript {
    pub req_id: Value,
    pub sid: u64,
    pub from_epoch: u64,
    pub from_cursor: u64,
    pub limit: usize,
    pub harness: String,
    pub peer: String,
    pub path: String,
    pub deadline_ms: u64,
}

#[derive(Debug, Default)]
struct WsPeerBinding {
    peer_cookie: u64,
    next_req_id: u64,
    attached: BTreeMap<SessionId, RemoteAttachedTerm>,
    pending_attaches: BTreeMap<u64, PendingRemoteAttach>,
    pending_transcripts: BTreeMap<u64, Vec<PendingRemoteTranscript>>,
}

#[derive(Debug, Clone)]
pub struct WsV2Config {
    pub ws_unix_path: Option<PathBuf>,
    pub tcp_listen_addr: String,
    pub allow_cleartext_ws: bool,
    pub ws_v2_tls: bool,
    pub tls_listen_addr: String,
    pub tls_cert_path: PathBuf,
    pub tls_key_path: PathBuf,
    pub idle_ping_ms: u64,
}

impl Default for WsV2Config {
    fn default() -> Self {
        Self {
            ws_unix_path: None,
            tcp_listen_addr: String::new(),
            allow_cleartext_ws: false,
            ws_v2_tls: false,
            tls_listen_addr: String::new(),
            tls_cert_path: PathBuf::new(),
            tls_key_path: PathBuf::new(),
            idle_ping_ms: 120_000,
        }
    }
}

pub struct WsV2TerminalInfo {
    pub summary: TerminalSummary,
    pub created_at_ms: i64,
    pub last_activity_ms: i64,
    pub attention: bool,
    pub unread: bool,
    pub agent: AgentStatusUpdate,
}

struct AttachedTerm {
    binary_frames: bool,
    last_sent: Generation,
    stream_id: u64,
}

#[derive(Debug, Clone)]
pub struct TranscriptSubInfo {
    pub sub_id: u64,
    pub client_id: u64,
    pub session_id: u64,
    pub harness: String,
    pub canonical_path: String,
    pub peer: String,
    pub stream_key: String,
}

struct WsClient {
    fd: OwnedFd,
    id: u64,
    is_unix: bool,
    tls: Option<rustls::ServerConnection>,
    upgraded: bool,
    closing: bool,
    drop_flag: bool,
    caller: CallerContext,
    plain_rx: Vec<u8>,
    frag_opcode: Option<u8>,
    frag_buf: Vec<u8>,
    tx_queue: VecDeque<Vec<u8>>,
    tx_off: usize,
    tx_bytes: usize,
    attached: BTreeMap<SessionId, AttachedTerm>,
    pending_frames: BTreeSet<SessionId>,
    peer_bindings: BTreeMap<String, WsPeerBinding>,
    upgrade_deadline_ms: u64,
    send_deadline_ms: u64,
    last_activity_ms: u64,
    ping_sent_ms: Option<u64>,
}

impl WsClient {
    fn new(fd: OwnedFd, id: u64, is_unix: bool, tls: Option<rustls::ServerConnection>) -> Self {
        let now = steady_now_ms();
        Self {
            fd,
            id,
            is_unix,
            tls,
            upgraded: false,
            closing: false,
            drop_flag: false,
            caller: CallerContext::default(),
            plain_rx: Vec::new(),
            frag_opcode: None,
            frag_buf: Vec::new(),
            tx_queue: VecDeque::new(),
            tx_off: 0,
            tx_bytes: 0,
            attached: BTreeMap::new(),
            pending_frames: BTreeSet::new(),
            peer_bindings: BTreeMap::new(),
            upgrade_deadline_ms: now + UPGRADE_TIMEOUT_MS,
            send_deadline_ms: 0,
            last_activity_ms: now,
            ping_sent_ms: None,
        }
    }

    fn idle_deadline_ms(&self, interval: u64) -> Option<u64> {
        if self.is_unix || self.closing || self.drop_flag || interval == 0 {
            return None;
        }
        Some(match self.ping_sent_ms {
            Some(sent) => sent + interval.min(PONG_TIMEOUT_MS),
            None => self.last_activity_ms + interval,
        })
    }

    fn queue_raw_bytes(&mut self, data: Vec<u8>) {
        if self.drop_flag || data.is_empty() {
            return;
        }
        if data.len() > WS_CLIENT_TX_LIMIT.saturating_sub(self.tx_bytes) {
            self.drop_flag = true;
            return;
        }
        // Only a successful send can extend an existing deadline.
        if self.tx_queue.is_empty() {
            self.send_deadline_ms = steady_now_ms() + SEND_TIMEOUT_MS;
        }
        self.tx_bytes += data.len();
        self.tx_queue.push_back(data);
    }

    fn queue_plain_bytes(&mut self, data: &[u8]) {
        if self.drop_flag || data.is_empty() {
            return;
        }
        if self.tls.is_none() {
            self.queue_raw_bytes(data.to_vec());
            return;
        }
        // Large transcript snapshots can exceed rustls's pending record limit.
        // Drain after each short write so the entire WebSocket frame is queued.
        let mut remaining = data;
        while let Some(tls) = &mut self.tls {
            match tls.writer().write(remaining) {
                Ok(0) | Err(_) => {
                    self.drop_flag = true;
                    return;
                }
                Ok(n) => remaining = &remaining[n..],
            }
            self.drain_tls_tx();
            if remaining.is_empty() || self.drop_flag {
                return;
            }
        }
    }

    fn drain_tls_tx(&mut self) {
        let Some(tls) = &mut self.tls else {
            return;
        };
        let mut out = Vec::new();
        while tls.wants_write() {
            match tls.write_tls(&mut out) {
                Ok(0) => break,
                Ok(_) => continue,
                Err(_) => {
                    self.drop_flag = true;
                    return;
                }
            }
        }
        if !out.is_empty() {
            self.queue_raw_bytes(out);
        }
    }

    fn send_json(&mut self, v: &Value) {
        let s = v.to_string();
        let frame = encode_ws_frame(WS_OP_TEXT, s.as_bytes());
        self.queue_plain_bytes(&frame);
    }

    fn send_binary(&mut self, payload: &[u8]) {
        let frame = encode_ws_frame(WS_OP_BINARY, payload);
        self.queue_plain_bytes(&frame);
    }

    fn send_close(&mut self, code: u16, reason: &str) {
        if self.closing {
            return;
        }
        let frame = encode_ws_close(code, reason);
        self.queue_plain_bytes(&frame);
        self.closing = true;
    }

    fn pump_read(&mut self) -> bool {
        let raw_fd = self.fd.as_raw_fd();
        let mut buf = [0u8; 32768];
        // Level-triggered epoll will return for the next batch. Give other
        // clients a turn, and parse before buffering more than one batch.
        let mut budget = 256 * 1024;
        while budget > 0 {
            let n = unsafe {
                libc::recv(raw_fd, buf.as_mut_ptr().cast::<libc::c_void>(), buf.len(), 0)
            };
            if n < 0 {
                let err = io::Error::last_os_error().raw_os_error().unwrap_or(0);
                if err == libc::EINTR {
                    continue;
                }
                if err == libc::EAGAIN || err == libc::EWOULDBLOCK {
                    break;
                }
                self.drop_flag = true;
                return false;
            }
            if n == 0 {
                self.drop_flag = true;
                return false;
            }
            budget -= n;
            let slice = &buf[..n as usize];
            if let Some(tls) = &mut self.tls {
                let mut cur = slice;
                while !cur.is_empty() {
                    match tls.read_tls(&mut cur) {
                        Ok(0) => break,
                        Ok(_) => {
                            if tls.process_new_packets().is_err() {
                                self.drop_flag = true;
                                return false;
                            }
                            let mut pbuf = [0u8; 16384];
                            loop {
                                match tls.reader().read(&mut pbuf) {
                                    Ok(0) => break,
                                    Ok(k) => self.plain_rx.extend_from_slice(&pbuf[..k]),
                                    Err(e) if e.kind() == io::ErrorKind::WouldBlock => break,
                                    Err(_) => {
                                        self.drop_flag = true;
                                        return false;
                                    }
                                }
                            }
                        }
                        Err(_) => {
                            self.drop_flag = true;
                            return false;
                        }
                    }
                }
                self.drain_tls_tx();
            } else {
                self.plain_rx.extend_from_slice(slice);
            }
        }
        true
    }

    fn pump_write(&mut self) {
        let raw_fd = self.fd.as_raw_fd();
        while let Some(front) = self.tx_queue.front() {
            let slice = &front[self.tx_off..];
            let n = unsafe {
                libc::send(
                    raw_fd,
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
                self.drop_flag = true;
                return;
            }
            if n == 0 {
                self.drop_flag = true;
                return;
            }
            self.send_deadline_ms = steady_now_ms() + SEND_TIMEOUT_MS;
            self.tx_off += n as usize;
            self.tx_bytes = self.tx_bytes.saturating_sub(n as usize);
            if self.tx_off >= front.len() {
                self.tx_off = 0;
                self.tx_queue.pop_front();
            }
        }
        if self.closing && self.tx_queue.is_empty() {
            self.drop_flag = true;
        }
    }
}

pub struct WsV2State {
    unix_path: Option<PathBuf>,
    unix_listener: Option<OwnedFd>,
    tcp_listener: Option<OwnedFd>,
    tcp_bound_addr: String,
    tcp_tls_cfg: Option<Arc<ServerConfig>>,
    tls_listener: Option<OwnedFd>,
    tls_bound_addr: String,
    tls_cfg: Option<Arc<ServerConfig>>,
    idle_ping_ms: u64,
    next_client_id: u64,
    next_sub_id: u64,
    next_peer_cookie: u64,
    clients: BTreeMap<RawFd, WsClient>,
    pub streams: TranscriptStreamManager,
    pub transcript_subs: BTreeMap<u64, TranscriptSubInfo>,
    pub transcript_path_refs: BTreeMap<String, usize>,
    pub epoch: u64,
    pub cursor: u64,
    event_ring: VecDeque<(u64, Rc<Message>)>,
}

fn is_loopback_ip(ip: IpAddr) -> bool {
    ip.is_loopback()
}

fn bind_tcp_listener(addr_str: &str, allow_network: bool) -> Result<(OwnedFd, String), Problem> {
    let addrs: Vec<SocketAddr> = addr_str
        .to_socket_addrs()
        .map_err(|e| Problem::invalid(format!("resolve '{addr_str}': {e}")))?
        .collect();
    if addrs.is_empty() {
        return Err(Problem::invalid(format!("no addresses for '{addr_str}'")));
    }
    let mut blocked = false;
    let mut last_err = None;
    for sa in addrs {
        if !allow_network && !is_loopback_ip(sa.ip()) {
            blocked = true;
            continue;
        }
        match TcpListener::bind(sa) {
            Ok(l) => {
                let bound = l
                    .local_addr()
                    .map(|a| a.to_string())
                    .unwrap_or_else(|_| addr_str.to_string());
                let owned = OwnedFd::from(l);
                set_nonblock(owned.as_raw_fd())?;
                return Ok((owned, bound));
            }
            Err(e) => last_err = Some(e),
        }
    }
    if blocked {
        return Err(Problem::invalid(
            "network WebSockets require WSS or explicit --allow-cleartext-ws",
        ));
    }
    Err(Problem::io(format!(
        "bind '{addr_str}': {}",
        last_err
            .map(|e| e.to_string())
            .unwrap_or_else(|| "failed".into())
    )))
}

fn find_installed_wss_certs() -> Result<Option<(PathBuf, PathBuf)>, Problem> {
    let base = match std::env::var("XDG_CONFIG_HOME") {
        Ok(x) if Path::new(&x).is_absolute() => PathBuf::from(x),
        _ => match std::env::var("HOME") {
            Ok(h) if Path::new(&h).is_absolute() => PathBuf::from(h).join(".config"),
            _ => return Ok(None),
        },
    };
    let dir = base.join("side2/wss");
    let chain = dir.join("chain.pem");
    let key = dir.join("key.pem");
    if chain.exists() || key.exists() {
        if !key.exists() {
            return Err(Problem::invalid(
                "installed WSS chain.pem found without private key key.pem",
            ));
        }
        if !chain.exists() {
            return Err(Problem::invalid(
                "installed WSS key.pem found without certificate chain.pem",
            ));
        }
        return Ok(Some((chain, key)));
    }
    Ok(None)
}

fn accept_tcp_nonblock(ep: &Epoll, listener_fd: RawFd) -> Option<OwnedFd> {
    let fd = unsafe {
        libc::accept4(
            listener_fd,
            std::ptr::null_mut(),
            std::ptr::null_mut(),
            libc::SOCK_NONBLOCK | libc::SOCK_CLOEXEC,
        )
    };
    if fd < 0 {
        ep.accept_error(listener_fd, "websocket", io::Error::last_os_error());
        None
    } else {
        Some(unsafe { OwnedFd::from_raw_fd(fd) })
    }
}

fn query_has_token(path: &str) -> bool {
    let Some((_, qs)) = path.split_once('?') else {
        return false;
    };
    for pair in qs.split('&') {
        let key = pair.split('=').next().unwrap_or("").to_ascii_lowercase();
        if matches!(key.as_str(), "token" | "access_token" | "bearer") {
            return true;
        }
    }
    false
}

fn header_has_token_ci(val: &str, want: &str) -> bool {
    val.split(',')
        .any(|p| p.trim().eq_ignore_ascii_case(want))
}

fn header_has_exact_token(val: &str, want: &str) -> bool {
    val.split(',').any(|p| p.trim() == want)
}

impl WsV2State {
    pub fn new(ep: &Epoll, cfg: &WsV2Config) -> Result<Self, Problem> {
        let unix_listener = if let Some(ref p) = cfg.ws_unix_path {
            let l = bind_unix_listener(p, 32)?;
            ep.add(l.as_raw_fd(), epoll::EventFlags::IN)?;
            Some(l)
        } else {
            None
        };

        let mut tcp_listener = None;
        let mut tcp_bound_addr = String::new();
        let mut tcp_tls_cfg = None;

        if !cfg.tcp_listen_addr.is_empty() {
            if cfg.ws_v2_tls {
                let (chain, key) = if !cfg.tls_cert_path.as_os_str().is_empty()
                    || !cfg.tls_key_path.as_os_str().is_empty()
                {
                    if cfg.tls_cert_path.as_os_str().is_empty()
                        || cfg.tls_key_path.as_os_str().is_empty()
                    {
                        return Err(Problem::invalid(
                            "--ws-v2-tls requires both --ws-v2-tls-cert and --ws-v2-tls-key",
                        ));
                    }
                    (cfg.tls_cert_path.clone(), cfg.tls_key_path.clone())
                } else if let Some(pair) = find_installed_wss_certs()? {
                    pair
                } else {
                    return Err(Problem::invalid(
                        "--ws-v2-tls requires --ws-v2-tls-cert/--ws-v2-tls-key or installed WSS certs",
                    ));
                };
                let sc = build_wss_server_config(&chain, &key)?;
                let (l, bound) = bind_tcp_listener(&cfg.tcp_listen_addr, true)?;
                ep.add(l.as_raw_fd(), epoll::EventFlags::IN)?;
                tcp_listener = Some(l);
                tcp_bound_addr = bound;
                tcp_tls_cfg = Some(sc);
            } else if let Some((chain, key)) = find_installed_wss_certs()? {
                let sc = build_wss_server_config(&chain, &key)?;
                let (l, bound) = bind_tcp_listener(&cfg.tcp_listen_addr, true)?;
                ep.add(l.as_raw_fd(), epoll::EventFlags::IN)?;
                tcp_listener = Some(l);
                tcp_bound_addr = bound;
                tcp_tls_cfg = Some(sc);
            } else {
                let (l, bound) =
                    bind_tcp_listener(&cfg.tcp_listen_addr, cfg.allow_cleartext_ws)?;
                ep.add(l.as_raw_fd(), epoll::EventFlags::IN)?;
                tcp_listener = Some(l);
                tcp_bound_addr = bound;
            }
        }

        let mut tls_listener = None;
        let mut tls_bound_addr = String::new();
        let mut tls_cfg = None;
        if !cfg.tls_listen_addr.is_empty() {
            if cfg.tls_cert_path.as_os_str().is_empty() || cfg.tls_key_path.as_os_str().is_empty() {
                return Err(Problem::invalid(
                    "--ws-v2-tls-listen requires --ws-v2-tls-cert and --ws-v2-tls-key",
                ));
            }
            let sc = build_wss_server_config(&cfg.tls_cert_path, &cfg.tls_key_path)?;
            let (l, bound) = bind_tcp_listener(&cfg.tls_listen_addr, true)?;
            ep.add(l.as_raw_fd(), epoll::EventFlags::IN)?;
            tls_listener = Some(l);
            tls_bound_addr = bound;
            tls_cfg = Some(sc);
        }

        Ok(Self {
            unix_path: cfg.ws_unix_path.clone(),
            unix_listener,
            tcp_listener,
            tcp_bound_addr,
            tcp_tls_cfg,
            tls_listener,
            tls_bound_addr,
            tls_cfg,
            idle_ping_ms: cfg.idle_ping_ms,
            next_client_id: 1,
            next_sub_id: 1,
            next_peer_cookie: WS_V2_PEER_COOKIE_BASE + 1,
            clients: BTreeMap::new(),
            streams: TranscriptStreamManager::default(),
            transcript_subs: BTreeMap::new(),
            transcript_path_refs: BTreeMap::new(),
            epoch: wall_now_ms().max(1),
            cursor: 0,
            event_ring: VecDeque::new(),
        })
    }

    pub fn client_count(&self) -> usize {
        self.clients.len()
    }

    pub fn owns_fd(&self, fd: RawFd) -> bool {
        self.unix_listener.as_ref().is_some_and(|l| l.as_raw_fd() == fd)
            || self.tcp_listener.as_ref().is_some_and(|l| l.as_raw_fd() == fd)
            || self.tls_listener.as_ref().is_some_and(|l| l.as_raw_fd() == fd)
            || self.clients.contains_key(&fd)
    }

    pub fn listeners_json(&self) -> Value {
        let mut arr = Vec::new();
        if !self.tcp_bound_addr.is_empty() {
            arr.push(json!({
                "address": self.tcp_bound_addr,
                "tls": self.tcp_tls_cfg.is_some(),
            }));
        }
        if !self.tls_bound_addr.is_empty() {
            arr.push(json!({
                "address": self.tls_bound_addr,
                "tls": true,
            }));
        }
        Value::Array(arr)
    }

    pub fn arm_client(&self, ep: &Epoll, fd: RawFd) {
        if let Some(c) = self.clients.get(&fd) {
            if c.drop_flag {
                return;
            }
            let mut flags = epoll::EventFlags::RDHUP;
            if !c.closing {
                flags |= epoll::EventFlags::IN;
            }
            if !c.tx_queue.is_empty() {
                flags |= epoll::EventFlags::OUT;
            }
            let _ = ep.modify(fd, flags);
        }
    }

    pub fn accept_if_listener(&mut self, ep: &Epoll, fd: RawFd) -> bool {
        let local = self.unix_listener.as_ref().is_some_and(|l| l.as_raw_fd() == fd);
        let tls_cfg = if local {
            None
        } else if self.tcp_listener.as_ref().is_some_and(|l| l.as_raw_fd() == fd) {
            self.tcp_tls_cfg.as_ref()
        } else if self.tls_listener.as_ref().is_some_and(|l| l.as_raw_fd() == fd) {
            let Some(cfg) = self.tls_cfg.as_ref() else {
                return true;
            };
            Some(cfg)
        } else {
            return false;
        };
        let capacity = if local { MAX_CLIENTS } else { MAX_CLIENTS - RESERVED_LOCAL_CLIENTS };
        // Bound work per event, including rejected sockets. Count handshakes
        // against capacity before allocating per-client TLS buffers.
        for _ in 0..MAX_CLIENTS {
            let accepted = if local {
                accept_unix_nonblock(ep, fd, "websocket")
            } else {
                accept_tcp_nonblock(ep, fd)
            };
            let Some(sock) = accepted else { break };
            if self.clients.len() >= capacity {
                continue;
            }
            let tls = match tls_cfg {
                Some(cfg) => match rustls::ServerConnection::new(cfg.clone()) {
                    Ok(conn) => Some(conn),
                    Err(_) => continue,
                },
                None => None,
            };
            let cfd = sock.as_raw_fd();
            if ep.add(cfd, epoll::EventFlags::IN | epoll::EventFlags::RDHUP).is_ok() {
                let cid = self.next_client_id;
                self.next_client_id += 1;
                self.clients.insert(cfd, WsClient::new(sock, cid, local, tls));
            }
        }
        true
    }

    pub fn revoke_token(&mut self, ep: &Epoll, token_id: &str) {
        let targets: Vec<RawFd> = self
            .clients
            .iter()
            .filter(|(_, c)| c.upgraded && c.caller.token_id == token_id)
            .map(|(&fd, _)| fd)
            .collect();
        for fd in targets {
            if let Some(c) = self.clients.get_mut(&fd) {
                c.send_close(1008, "token revoked");
            }
            self.arm_client(ep, fd);
        }
    }

    pub fn next_timeout_ms(&self, now_ms: u64) -> u64 {
        let mut soonest = now_ms + 500;
        for c in self.clients.values() {
            if !c.upgraded {
                soonest = soonest.min(c.upgrade_deadline_ms);
                continue;
            }
            if !c.tx_queue.is_empty() {
                soonest = soonest.min(c.send_deadline_ms);
            }
            if let Some(deadline) = c.idle_deadline_ms(self.idle_ping_ms) {
                soonest = soonest.min(deadline);
            }
        }
        soonest.saturating_sub(now_ms)
    }

    pub fn tick(&mut self, ep: &Epoll, now_ms: u64) -> Vec<(u64, side2_proto::Packet)> {
        let mut releases = Vec::new();
        let wall = wall_now_ms();
        let fds: Vec<RawFd> = self.clients.keys().copied().collect();
        for fd in fds {
            let mut changed = false;
            if let Some(c) = self.clients.get_mut(&fd) {
                if c.drop_flag {
                    continue;
                }
                if !c.upgraded {
                    if now_ms >= c.upgrade_deadline_ms {
                        c.drop_flag = true;
                    }
                    continue;
                }
                if !c.tx_queue.is_empty() && now_ms >= c.send_deadline_ms {
                    c.drop_flag = true;
                    continue;
                }
                if c.caller.expires_at_ms > 0 && wall >= c.caller.expires_at_ms {
                    c.drop_flag = true;
                    continue;
                }
                // Expire stalled remote terminal.attach and transcript.subscribe requests
                let mut expired_attaches = Vec::new();
                let mut expired_transcripts = Vec::new();
                for pb in c.peer_bindings.values_mut() {
                    let mut release = |message| {
                        let request_id = side2_proto::RequestId(pb.next_req_id);
                        pb.next_req_id = pb.next_req_id.wrapping_add(1).max(1);
                        releases.push((
                            pb.peer_cookie,
                            side2_proto::Packet {
                                request_id,
                                message,
                            },
                        ));
                    };
                    let due: Vec<u64> = pb
                        .pending_attaches
                        .iter()
                        .filter(|(_, p)| p.deadline_ms > 0 && now_ms >= p.deadline_ms)
                        .map(|(&k, _)| k)
                        .collect();
                    for k in due {
                        if let Some(p) = pb.pending_attaches.remove(&k) {
                            if pb
                                .attached
                                .get(&p.sid)
                                .is_some_and(|a| a.snapshot_request == k)
                            {
                                pb.attached.remove(&p.sid);
                                release(Message::TerminalDetach(side2_proto::TerminalDetach {
                                    session_id: p.sid,
                                }));
                            }
                            expired_attaches.push(p);
                        }
                    }
                    let mut empty_tr = Vec::new();
                    for (&rid, waiting) in pb.pending_transcripts.iter_mut() {
                        let before = expired_transcripts.len();
                        waiting.retain(|r| {
                            if r.deadline_ms > 0 && now_ms >= r.deadline_ms {
                                expired_transcripts.push(r.clone());
                                false
                            } else {
                                true
                            }
                        });
                        if waiting.is_empty() {
                            empty_tr.push(rid);
                            // A completed lookup already acquired a fleet reference.
                            // Retain it while any coalesced request or subscription lives.
                            if let Some(r) = expired_transcripts
                                .get(before)
                                .filter(|r| !r.path.is_empty())
                            {
                                let key = Self::peer_transcript_key(c.id, &r.peer, &r.path);
                                if !self.transcript_path_refs.contains_key(&key) {
                                    release(Message::TranscriptUnwatch(
                                        side2_proto::TranscriptUnwatch {
                                            path: r.path.clone(),
                                        },
                                    ));
                                }
                            }
                        }
                    }
                    for rid in empty_tr {
                        pb.pending_transcripts.remove(&rid);
                    }
                }
                for p in expired_attaches {
                    c.send_json(&json_err_response(
                        &p.req_id,
                        "io_error",
                        "remote terminal.attach timed out",
                    ));
                    changed = true;
                }
                for r in expired_transcripts {
                    c.send_json(&json_err_response(
                        &r.req_id,
                        "io",
                        "transcript request timed out",
                    ));
                    changed = true;
                }
                if c.idle_deadline_ms(self.idle_ping_ms).is_some_and(|dl| now_ms >= dl) {
                    if c.ping_sent_ms.is_some() {
                        c.drop_flag = true;
                    } else {
                        let ping = encode_ws_frame(WS_OP_PING, &[]);
                        c.queue_plain_bytes(&ping);
                        c.ping_sent_ms = Some(now_ms);
                    }
                    changed = true;
                }
            }
            if changed {
                self.arm_client(ep, fd);
            }
        }
        releases
    }

    pub fn cleanup_dropped(&mut self, ep: &Epoll) -> (Vec<u64>, Vec<String>, Vec<u64>) {
        let drop_fds: Vec<RawFd> = self
            .clients
            .iter()
            .filter(|(_, c)| c.drop_flag)
            .map(|(&fd, _)| fd)
            .collect();
        let mut dropped_ids = Vec::new();
        let mut unwatch_paths = Vec::new();
        let mut peer_cookies = Vec::new();
        for fd in drop_fds {
            ep.delete(fd);
            if let Some(c) = self.clients.remove(&fd) {
                for pb in c.peer_bindings.values() {
                    peer_cookies.push(pb.peer_cookie);
                }
                let sub_ids: Vec<u64> = self
                    .transcript_subs
                    .iter()
                    .filter(|(_, s)| s.client_id == c.id)
                    .map(|(&id, _)| id)
                    .collect();
                for sid in sub_ids {
                    if let Some((peer, p)) = self.remove_transcript_sub_ex(sid) {
                        if peer.is_empty() {
                            unwatch_paths.push(p);
                        }
                    }
                }
                self.streams.remove_client(c.id);
                dropped_ids.push(c.id);
            }
        }
        (dropped_ids, unwatch_paths, peer_cookies)
    }

    pub fn client_matches_id(&self, fd: RawFd, client_id: u64) -> bool {
        self.clients
            .get(&fd)
            .is_some_and(|c| c.id == client_id && c.upgraded && !c.closing && !c.drop_flag)
    }

    pub fn send_client_json_if_id(&mut self, ep: &Epoll, fd: RawFd, client_id: u64, v: &Value) {
        if self.client_matches_id(fd, client_id) {
            self.send_client_json(ep, fd, v);
        }
    }

    pub fn send_client_binary_if_id(&mut self, ep: &Epoll, fd: RawFd, client_id: u64, bytes: &[u8]) {
        if self.client_matches_id(fd, client_id) {
            if let Some(c) = self.clients.get_mut(&fd) {
                c.send_binary(bytes);
            }
            self.arm_client(ep, fd);
        }
    }

    pub fn alloc_peer_cookie(&mut self) -> u64 {
        let c = self.next_peer_cookie;
        self.next_peer_cookie = self.next_peer_cookie.wrapping_add(1);
        c
    }

    pub fn get_peer_binding_cookie(&self, fd: RawFd, peer_id: &str) -> Option<u64> {
        self.clients
            .get(&fd)
            .and_then(|c| c.peer_bindings.get(peer_id))
            .map(|pb| pb.peer_cookie)
    }

    pub fn insert_peer_binding(&mut self, fd: RawFd, peer_id: &str, peer_cookie: u64) {
        if let Some(c) = self.clients.get_mut(&fd) {
            c.peer_bindings.insert(
                peer_id.to_string(),
                WsPeerBinding {
                    peer_cookie,
                    next_req_id: 1,
                    attached: BTreeMap::new(),
                    pending_attaches: BTreeMap::new(),
                    pending_transcripts: BTreeMap::new(),
                },
            );
        }
    }

    pub fn next_peer_req_id(&mut self, fd: RawFd, peer_id: &str) -> u64 {
        if let Some(pb) = self
            .clients
            .get_mut(&fd)
            .and_then(|c| c.peer_bindings.get_mut(peer_id))
        {
            let id = pb.next_req_id;
            pb.next_req_id = pb.next_req_id.wrapping_add(1).max(1);
            id
        } else {
            1
        }
    }

    pub fn record_remote_attach(
        &mut self,
        fd: RawFd,
        peer_id: &str,
        sid: SessionId,
        att: RemoteAttachedTerm,
        pending: PendingRemoteAttach,
    ) -> Result<Option<PendingRemoteAttach>, Problem> {
        let pb = self
            .clients
            .get_mut(&fd)
            .and_then(|c| c.peer_bindings.get_mut(peer_id))
            .ok_or_else(|| Problem::io("peer binding closed"))?;
        let old = pb
            .attached
            .get(&sid)
            .map(|a| a.snapshot_request)
            .and_then(|rid| pb.pending_attaches.remove(&rid));
        if pb.pending_attaches.len() >= 64 {
            return Err(Problem::limit("too many pending terminal attachments"));
        }
        pb.pending_attaches.insert(att.snapshot_request, pending);
        pb.attached.insert(sid, att);
        Ok(old)
    }

    pub fn take_pending_remote_attach(
        &mut self,
        fd: RawFd,
        peer_id: &str,
        req_id: u64,
    ) -> Option<(PendingRemoteAttach, RemoteAttachedTerm)> {
        let pb = self
            .clients
            .get_mut(&fd)?
            .peer_bindings
            .get_mut(peer_id)?;
        let pending = pb.pending_attaches.remove(&req_id)?;
        let att = pb.attached.get_mut(&pending.sid)?;
        if att.snapshot_request == req_id {
            att.snapshot_request = 0;
        }
        Some((pending, att.clone()))
    }

    pub fn get_remote_attached(
        &self,
        fd: RawFd,
        peer_id: &str,
        sid: SessionId,
    ) -> Option<RemoteAttachedTerm> {
        self.clients
            .get(&fd)?
            .peer_bindings
            .get(peer_id)?
            .attached
            .get(&sid)
            .cloned()
    }

    pub fn detach_remote_term(
        &mut self,
        fd: RawFd,
        peer_id: &str,
        sid: SessionId,
    ) -> Option<(u64, Vec<PendingRemoteAttach>)> {
        let pb = self
            .clients
            .get_mut(&fd)?
            .peer_bindings
            .get_mut(peer_id)?;
        let _ = pb.attached.remove(&sid);
        let keys: Vec<u64> = pb
            .pending_attaches
            .iter()
            .filter(|(_, p)| p.sid == sid)
            .map(|(&k, _)| k)
            .collect();
        let mut cancelled = Vec::with_capacity(keys.len());
        for k in keys {
            if let Some(p) = pb.pending_attaches.remove(&k) {
                cancelled.push(p);
            }
        }
        Some((pb.peer_cookie, cancelled))
    }

    pub fn remove_peer_binding(
        &mut self,
        fd: RawFd,
        client_id: u64,
        peer_id: &str,
        peer_cookie: u64,
    ) -> (Vec<PendingRemoteAttach>, Vec<PendingRemoteTranscript>) {
        let Some(c) = self.clients.get_mut(&fd).filter(|c| c.id == client_id) else {
            return (Vec::new(), Vec::new());
        };
        if c.peer_bindings
            .get(peer_id)
            .is_some_and(|pb| pb.peer_cookie == peer_cookie)
        {
            if let Some(pb) = c.peer_bindings.remove(peer_id) {
                let sub_ids: Vec<u64> = self
                    .transcript_subs
                    .iter()
                    .filter(|(_, s)| s.client_id == client_id && s.peer == peer_id)
                    .map(|(&id, _)| id)
                    .collect();
                for id in sub_ids {
                    let _ = self.remove_transcript_sub_ex(id);
                }
                let attaches = pb.pending_attaches.into_values().collect();
                let transcripts = pb
                    .pending_transcripts
                    .into_values()
                    .flatten()
                    .collect();
                return (attaches, transcripts);
            }
        }
        (Vec::new(), Vec::new())
    }

    pub fn pending_remote_transcript_count(&self, fd: RawFd, peer_id: &str) -> usize {
        self.clients
            .get(&fd)
            .and_then(|c| c.peer_bindings.get(peer_id))
            .map(|pb| pb.pending_transcripts.values().map(Vec::len).sum())
            .unwrap_or(0)
    }

    pub fn add_pending_remote_transcript(
        &mut self,
        fd: RawFd,
        peer_id: &str,
        rid: u64,
        req: PendingRemoteTranscript,
    ) {
        if let Some(pb) = self
            .clients
            .get_mut(&fd)
            .and_then(|c| c.peer_bindings.get_mut(peer_id))
        {
            pb.pending_transcripts.entry(rid).or_default().push(req);
        }
    }

    /// A validated first block earns a one-time grace period. A silent peer
    /// keeps the ordinary five-second budget. Even a trickling response must
    /// finish before the phone's twelve-second request deadline.
    pub(crate) fn transcript_started(&mut self, fd: RawFd, peer_id: &str, rid: u64) {
        if let Some(waiting) = self
            .clients
            .get_mut(&fd)
            .and_then(|c| c.peer_bindings.get_mut(peer_id))
            .and_then(|p| p.pending_transcripts.get_mut(&rid))
        {
            for r in waiting {
                if !r.path.is_empty() {
                    r.deadline_ms = r.deadline_ms.saturating_add(4_000);
                }
            }
        }
    }

    pub fn enqueue_waiting_remote_transcript_path(
        &mut self,
        fd: RawFd,
        peer_id: &str,
        path: &str,
        mut req: PendingRemoteTranscript,
    ) -> bool {
        if let Some(pb) = self
            .clients
            .get_mut(&fd)
            .and_then(|c| c.peer_bindings.get_mut(peer_id))
        {
            for waiting in pb.pending_transcripts.values_mut() {
                if let Some(active) = waiting.first().filter(|r| r.path == path) {
                    req.deadline_ms = req.deadline_ms.max(active.deadline_ms);
                    waiting.push(req);
                    return true;
                }
            }
        }
        false
    }

    pub fn take_pending_remote_transcript(
        &mut self,
        fd: RawFd,
        peer_id: &str,
        rid: u64,
    ) -> Option<Vec<PendingRemoteTranscript>> {
        self.clients
            .get_mut(&fd)?
            .peer_bindings
            .get_mut(peer_id)?
            .pending_transcripts
            .remove(&rid)
    }

    pub fn cancel_remote_transcript_requests(
        &mut self,
        fd: RawFd,
        peer_id: &str,
        sid: u64,
    ) -> Option<(u64, Vec<PendingRemoteTranscript>, Vec<String>)> {
        let pb = self
            .clients
            .get_mut(&fd)?
            .peer_bindings
            .get_mut(peer_id)?;
        let mut cancelled = Vec::new();
        let mut unwatches = Vec::new();
        let mut empty = Vec::new();
        for (&rid, waiting) in pb.pending_transcripts.iter_mut() {
            let path = waiting.first().map(|r| r.path.clone()).unwrap_or_default();
            waiting.retain(|r| {
                if r.sid == sid {
                    cancelled.push(r.clone());
                    false
                } else {
                    true
                }
            });
            if waiting.is_empty() {
                empty.push(rid);
                if !path.is_empty() {
                    unwatches.push(path);
                }
            }
        }
        for rid in empty {
            pb.pending_transcripts.remove(&rid);
        }
        Some((pb.peer_cookie, cancelled, unwatches))
    }

    pub fn peer_transcript_key(client_id: u64, peer_id: &str, path: &str) -> String {
        format!("peer:{client_id}:{peer_id}:{path}")
    }

    pub fn has_remote_transcript_watch(&self, client_id: u64, peer_id: &str, path: &str) -> bool {
        let key = Self::peer_transcript_key(client_id, peer_id, path);
        self.transcript_path_refs.contains_key(&key)
    }

    pub fn remove_transcript_sub_ex(&mut self, sub_id: u64) -> Option<(String, String)> {
        let info = self.transcript_subs.remove(&sub_id)?;
        self.streams.unsubscribe(sub_id);
        let mut unwatch = None;
        if let Some(cnt) = self.transcript_path_refs.get_mut(&info.stream_key) {
            if *cnt <= 1 {
                self.transcript_path_refs.remove(&info.stream_key);
                unwatch = Some((info.peer, info.canonical_path));
            } else {
                *cnt -= 1;
            }
        }
        unwatch
    }

    pub fn remove_transcript_sub(&mut self, sub_id: u64) -> Option<String> {
        self.remove_transcript_sub_ex(sub_id)
            .and_then(|(peer, path)| if peer.is_empty() { Some(path) } else { None })
    }

    pub fn install_transcript_sub(
        &mut self,
        client_id: u64,
        session_id: u64,
        harness: String,
        canonical_path: String,
        initial: Option<&TranscriptUpdate>,
        from_epoch: u64,
        from_cursor: u64,
        limit: usize,
        local_host: &str,
    ) -> Result<(Value, Option<String>), Problem> {
        let mut existing_id = 0u64;
        let mut previous_id = 0u64;
        for (&sid, sub) in &self.transcript_subs {
            if sub.client_id != client_id || !sub.peer.is_empty() || sub.session_id != session_id {
                continue;
            }
            if sub.canonical_path == canonical_path {
                existing_id = sid;
            } else if session_id != 0 {
                previous_id = sid;
            }
        }
        let fresh = !self.transcript_path_refs.contains_key(&canonical_path);
        let id = if existing_id != 0 {
            existing_id
        } else {
            if fresh && initial.is_none() {
                return Err(Problem::io("transcript snapshot missing"));
            }
            let id = self.next_sub_id;
            self.next_sub_id += 1;
            self.streams
                .subscribe(id, &harness, &canonical_path, 0, 0, 1, client_id);
            *self
                .transcript_path_refs
                .entry(canonical_path.clone())
                .or_insert(0) += 1;
            self.transcript_subs.insert(
                id,
                TranscriptSubInfo {
                    sub_id: id,
                    client_id,
                    session_id,
                    harness: harness.clone(),
                    canonical_path: canonical_path.clone(),
                    peer: String::new(),
                    stream_key: canonical_path.clone(),
                },
            );
            if fresh {
                if let Some(init) = initial {
                    self.streams.ingest_bytes(
                        &canonical_path,
                        &init.data.0,
                        init.truncated,
                        init.next_offset > init.data.0.len() as u64,
                    );
                }
            }
            id
        };
        let unwatch_prev = if previous_id != 0 {
            self.remove_transcript_sub(previous_id)
        } else {
            None
        };
        let replace = fresh || previous_id != 0 || from_epoch == 0;
        let mut snap = self.streams.resume(
            id,
            if replace { 0 } else { from_epoch },
            if replace { 0 } else { from_cursor },
            limit,
        );
        if replace && from_epoch != 0 {
            snap.resync_required = true;
        }
        let mut payload = snap.to_json();
        payload["subscription_id"] = json!(id.to_string());
        payload["session_id"] = json!(session_id.to_string());
        payload["path"] = json!(canonical_path);
        payload["host"] = json!(local_host);
        payload["epoch"] = json!(snap.epoch.to_string());
        payload["cursor"] = json!(snap.watermark_cursor.to_string());
        payload["watermark_cursor"] = json!(snap.watermark_cursor.to_string());
        payload["reset"] = json!(replace || snap.resync_required);
        Ok((payload, unwatch_prev))
    }

    pub fn install_remote_transcript_sub(
        &mut self,
        client_id: u64,
        peer_id: &str,
        session_id: u64,
        harness: String,
        remote_path: String,
        initial: Option<&TranscriptUpdate>,
        from_epoch: u64,
        from_cursor: u64,
        limit: usize,
    ) -> Result<(Value, Option<String>), Problem> {
        let stream_key = Self::peer_transcript_key(client_id, peer_id, &remote_path);
        let mut existing_id = 0u64;
        let mut previous_id = 0u64;
        for (&sid, sub) in &self.transcript_subs {
            if sub.client_id != client_id || sub.peer != peer_id || sub.session_id != session_id {
                continue;
            }
            if sub.canonical_path == remote_path {
                existing_id = sid;
            } else if session_id != 0 {
                previous_id = sid;
            }
        }
        let fresh = !self.transcript_path_refs.contains_key(&stream_key);
        let id = if existing_id != 0 {
            existing_id
        } else {
            if fresh && initial.is_none() {
                return Err(Problem::io("transcript snapshot missing"));
            }
            let id = self.next_sub_id;
            self.next_sub_id += 1;
            self.streams
                .subscribe(id, &harness, &stream_key, 0, 0, 1, client_id);
            *self
                .transcript_path_refs
                .entry(stream_key.clone())
                .or_insert(0) += 1;
            self.transcript_subs.insert(
                id,
                TranscriptSubInfo {
                    sub_id: id,
                    client_id,
                    session_id,
                    harness: harness.clone(),
                    canonical_path: remote_path.clone(),
                    peer: peer_id.to_string(),
                    stream_key: stream_key.clone(),
                },
            );
            if fresh {
                if let Some(init) = initial {
                    self.streams.ingest_bytes(
                        &stream_key,
                        &init.data.0,
                        init.truncated,
                        init.next_offset > init.data.0.len() as u64,
                    );
                }
            }
            id
        };
        let unwatch_prev = if previous_id != 0 {
            self.remove_transcript_sub_ex(previous_id).map(|(_, p)| p)
        } else {
            None
        };
        let replace = fresh || previous_id != 0 || from_epoch == 0;
        let mut snap = self.streams.resume(
            id,
            if replace { 0 } else { from_epoch },
            if replace { 0 } else { from_cursor },
            limit,
        );
        if replace && from_epoch != 0 {
            snap.resync_required = true;
        }
        let mut payload = snap.to_json();
        payload["subscription_id"] = json!(id.to_string());
        payload["session_id"] = json!(session_id.to_string());
        payload["path"] = json!(remote_path);
        payload["host"] = json!(peer_id);
        payload["epoch"] = json!(snap.epoch.to_string());
        payload["cursor"] = json!(snap.watermark_cursor.to_string());
        payload["watermark_cursor"] = json!(snap.watermark_cursor.to_string());
        payload["reset"] = json!(replace || snap.resync_required);
        Ok((payload, unwatch_prev))
    }

    pub fn unsubscribe_remote_transcripts(
        &mut self,
        client_id: u64,
        peer_id: &str,
        sub_id: u64,
        session_id: u64,
        req_path: &str,
    ) -> (usize, Vec<String>) {
        let to_remove: Vec<u64> = self
            .transcript_subs
            .iter()
            .filter(|(&id, info)| {
                info.client_id == client_id
                    && info.peer == peer_id
                    && ((sub_id != 0 && id == sub_id)
                        || (sub_id == 0 && session_id != 0 && info.session_id == session_id)
                        || (sub_id == 0
                            && session_id == 0
                            && !req_path.is_empty()
                            && info.canonical_path == req_path))
            })
            .map(|(&id, _)| id)
            .collect();
        let count = to_remove.len();
        let mut unwatches = Vec::new();
        for id in to_remove {
            if let Some((_, p)) = self.remove_transcript_sub_ex(id) {
                unwatches.push(p);
            }
        }
        (count, unwatches)
    }

    pub(crate) fn retire_session_transcripts(&mut self, sid: u64) -> Vec<String> {
        let ids: Vec<_> = self
            .transcript_subs
            .iter()
            .filter(|(_, sub)| sub.peer.is_empty() && sub.session_id == sid)
            .map(|(&id, _)| id)
            .collect();
        ids.into_iter()
            .filter_map(|id| self.remove_transcript_sub(id))
            .collect()
    }

    pub fn unsubscribe_client_transcripts(
        &mut self,
        client_id: u64,
        sub_id: u64,
        session_id: u64,
        canonical_path: &str,
    ) -> (usize, Vec<String>) {
        let to_remove: Vec<u64> = self
            .transcript_subs
            .iter()
            .filter(|(&id, info)| {
                info.client_id == client_id
                    && info.peer.is_empty()
                    && ((sub_id != 0 && id == sub_id)
                        || (sub_id == 0 && session_id != 0 && info.session_id == session_id)
                        || (sub_id == 0
                            && session_id == 0
                            && !canonical_path.is_empty()
                            && info.canonical_path == canonical_path))
            })
            .map(|(&id, _)| id)
            .collect();
        let count = to_remove.len();
        let mut unwatches = Vec::new();
        for id in to_remove {
            if let Some(p) = self.remove_transcript_sub(id) {
                unwatches.push(p);
            }
        }
        (count, unwatches)
    }

    pub fn record_event(&mut self, msg: Rc<Message>) -> u64 {
        self.cursor += 1;
        let seq = self.cursor;
        self.event_ring.push_back((seq, msg));
        while self.event_ring.len() > WS_EVENT_RING_CAP {
            self.event_ring.pop_front();
        }
        seq
    }

    pub fn broadcast_event(
        &mut self,
        ep: &Epoll,
        seq: u64,
        msg: &Message,
        local_host: &str,
        ws: &WorkspaceState,
        mcp: &crate::mcp::McpState,
        timestamps: Option<&BTreeMap<SessionId, TerminalTimestamps>>,
    ) {
        let mut ev = match serialize_ws_event(msg, seq, self.epoch, local_host) {
            Some(v) => v,
            None => return,
        };
        let ts_sid = match msg {
            Message::TerminalLifecycleEvent(e) => Some(e.session_id),
            Message::AgentStatusUpdate(a) => Some(a.session_id),
            Message::TerminalStatusUpdate(t) => Some(t.session_id),
            _ => None,
        };
        if let (Some(sid), Some(ts_map)) = (ts_sid, timestamps) {
            if let Some(ts) = ts_map.get(&sid) {
                if let Some(obj) = ev.get_mut("payload").and_then(|v| v.as_object_mut()) {
                    if ts.created_at_ms > 0 {
                        obj.insert("created_at_ms".into(), json!(ts.created_at_ms));
                    }
                    if ts.last_activity_ms > 0 {
                        obj.insert("last_activity_ms".into(), json!(ts.last_activity_ms));
                    }
                }
            }
        }
        // Clients that see the whole event share one encoded frame. Only a
        // client limited to some spaces or sessions gets its own copy.
        let mut shared_frame: Option<Vec<u8>> = None;
        let fds: Vec<RawFd> = self.clients.keys().copied().collect();
        for fd in fds {
            let mut sent = false;
            if let Some(c) = self.clients.get_mut(&fd) {
                if !c.upgraded || c.closing || c.drop_flag {
                    continue;
                }
                if !event_allowed(&c.caller, msg, local_host, Some((ws, mcp))) {
                    continue;
                }
                if c.caller.resource_scoped() && matches!(msg, Message::WorkspaceStateUpdated(_)) {
                    let mut filtered = ev.clone();
                    filter_event_workspace(&mut filtered, msg, &c.caller);
                    c.send_json(&filtered);
                } else {
                    let frame = shared_frame.get_or_insert_with(|| {
                        encode_ws_frame(WS_OP_TEXT, ev.to_string().as_bytes())
                    });
                    c.queue_plain_bytes(frame);
                }
                sent = true;
            }
            if sent {
                self.arm_client(ep, fd);
            }
        }
    }

    pub fn mark_terminal_dirty(&mut self, sid: SessionId) {
        for c in self.clients.values_mut() {
            if c.attached.contains_key(&sid) {
                c.pending_frames.insert(sid);
            }
        }
    }

    // Coalesce until the socket can drain again. The PTY ring returns the
    // latest version of each dirty row, or a snapshot after a gap or resize.
    pub fn flush_terminal_frames(
        &mut self,
        ep: &Epoll,
        terminals: &BTreeMap<SessionId, crate::holder::HeldTerminal>,
        local_host: &str,
        ws: &WorkspaceState,
    ) {
        let mut armed = Vec::new();
        for (&fd, c) in &mut self.clients {
            if c.pending_frames.is_empty() || !c.upgraded || c.closing || c.drop_flag {
                continue;
            }
            let mut sent = false;
            while c.tx_bytes < WS_CLIENT_TX_LIMIT / 2 && !c.drop_flag {
                let Some(sid) = c.pending_frames.pop_first() else {
                    break;
                };
                let Some(att) = c.attached.get_mut(&sid) else {
                    continue;
                };
                if c.caller.resource_scoped()
                    && !allows_session(&c.caller, sid.0, find_session_space_id(ws, sid))
                {
                    c.attached.remove(&sid);
                    continue;
                }
                let Some(term) = terminals.get(&sid) else {
                    continue;
                };
                if att.last_sent == term.summary.generation {
                    continue;
                }
                let frame = term.screen().attach(att.last_sent);
                if att.binary_frames {
                    let Ok(blob) = encode_stream_frame(&frame, att.stream_id) else {
                        c.send_close(1011, "terminal encoding failed");
                        sent = true;
                        break;
                    };
                    att.last_sent = frame.generation;
                    c.send_binary(&blob);
                } else {
                    att.last_sent = frame.generation;
                    c.send_json(&json!({
                        "type": "event",
                        "event": "terminal.frame",
                        "cursor": self.cursor.to_string(),
                        "epoch": self.epoch.to_string(),
                        "host": local_host,
                        "payload": json_terminal_frame(&frame),
                    }));
                }
                sent = true;
            }
            if sent {
                armed.push(fd);
            }
        }
        for fd in armed {
            self.arm_client(ep, fd);
        }
    }

    pub fn on_transcript_update(
        &mut self,
        ep: &Epoll,
        upd: &TranscriptUpdate,
        local_host: &str,
        ws: &WorkspaceState,
    ) {
        if self.transcript_subs.is_empty() {
            return;
        }
        let canon = std::fs::canonicalize(&upd.path)
            .map(|p| p.to_string_lossy().into_owned())
            .unwrap_or_else(|_| upd.path.clone());
        let deltas = self.streams.ingest_bytes(
            &canon,
            &upd.data.0,
            upd.truncated,
            upd.truncated && upd.next_offset > upd.data.0.len() as u64,
        );
        for sd in deltas {
            let Some(info) = self.transcript_subs.get(&sd.sub_id).cloned() else {
                continue;
            };
            let target = self
                .clients
                .iter()
                .find(|(_, c)| c.id == info.client_id && c.upgraded && !c.closing && !c.drop_flag)
                .map(|(&fd, _)| fd);
            let Some(fd) = target else {
                continue;
            };
            let allowed = {
                let c = self.clients.get(&fd).unwrap();
                has_scopes(&c.caller, Scope::TRANSCRIPT_READ)
                    && allows_host(&c.caller, local_host)
                    && (info.session_id == 0
                        || allows_session(
                            &c.caller,
                            info.session_id,
                            find_session_space_id(ws, SessionId(info.session_id)),
                        ))
            };
            if !allowed {
                continue;
            }
            let dj = sd.delta.to_json();
            let ev = json!({
                "type": "event",
                "event": "transcript.entries",
                "cursor": sd.delta.change_cursor.to_string(),
                "epoch": self.epoch.to_string(),
                "host": local_host,
                "payload": {
                    "subscription_id": info.sub_id.to_string(),
                    "session_id": info.session_id.to_string(),
                    "harness": info.harness,
                    "path": info.canonical_path,
                    "epoch": sd.delta.epoch.to_string(),
                    "change_cursor": sd.delta.change_cursor.to_string(),
                    "reset": sd.delta.reset,
                    "meta": dj["meta"],
                    "entries": dj["entries"],
                }
            });
            if let Some(c) = self.clients.get_mut(&fd) {
                c.send_json(&ev);
            }
            self.arm_client(ep, fd);
        }
    }

    pub fn on_remote_transcript_update(
        &mut self,
        ep: &Epoll,
        fd: RawFd,
        client_id: u64,
        peer_id: &str,
        upd: &TranscriptUpdate,
    ) {
        let allowed = self.clients.get(&fd).is_some_and(|c| {
            c.id == client_id
                && c.upgraded
                && !c.closing
                && !c.drop_flag
                && has_scopes(&c.caller, Scope::TRANSCRIPT_READ)
                && allows_host(&c.caller, peer_id)
        });
        if !allowed {
            return;
        }
        let stream_key = Self::peer_transcript_key(client_id, peer_id, &upd.path);
        let deltas = self.streams.ingest_bytes(
            &stream_key,
            &upd.data.0,
            upd.truncated,
            upd.truncated && upd.next_offset > upd.data.0.len() as u64,
        );
        for sd in deltas {
            let Some(info) = self.transcript_subs.get(&sd.sub_id).cloned() else {
                continue;
            };
            if info.client_id != client_id || info.peer != peer_id {
                continue;
            }
            let dj = sd.delta.to_json();
            let ev = json!({
                "type": "event",
                "event": "transcript.entries",
                "cursor": sd.delta.change_cursor.to_string(),
                "epoch": self.epoch.to_string(),
                "host": peer_id,
                "payload": {
                    "subscription_id": info.sub_id.to_string(),
                    "session_id": info.session_id.to_string(),
                    "harness": info.harness,
                    "path": info.canonical_path,
                    "epoch": sd.delta.epoch.to_string(),
                    "change_cursor": sd.delta.change_cursor.to_string(),
                    "reset": sd.delta.reset,
                    "meta": dj["meta"],
                    "entries": dj["entries"],
                }
            });
            if let Some(c) = self.clients.get_mut(&fd) {
                c.send_json(&ev);
            }
            self.arm_client(ep, fd);
        }
    }

    pub fn pump_client_io(
        &mut self,
        ep: &Epoll,
        fd: RawFd,
        flags: epoll::EventFlags,
    ) -> (bool, Vec<String>, bool) {
        let mut texts = Vec::new();
        let mut needs_upgrade = false;
        let mut alive = true;
        if let Some(c) = self.clients.get_mut(&fd) {
            if flags.intersects(epoll::EventFlags::IN | epoll::EventFlags::RDHUP) {
                alive = c.pump_read();
                if alive {
                    if !c.upgraded {
                        needs_upgrade = c.plain_rx.len() > crate::ws_framing::MAX_WS_HEADER_BYTES
                            || c.plain_rx.windows(4).any(|w| w == b"\r\n\r\n");
                    } else {
                        texts = drain_client_frames(c);
                    }
                }
            }
            if !c.drop_flag && flags.contains(epoll::EventFlags::OUT) {
                c.pump_write();
            }
            if flags.intersects(epoll::EventFlags::HUP | epoll::EventFlags::ERR) {
                c.drop_flag = true;
            }
        }
        self.arm_client(ep, fd);
        (needs_upgrade, texts, alive)
    }

    pub fn try_upgrade_client(
        &mut self,
        ep: &Epoll,
        fd: RawFd,
        auth: &mut side2_core::AuthStore,
        welcome_fn: impl FnOnce(&CallerContext) -> Value,
    ) -> Vec<String> {
        let Some(c) = self.clients.get_mut(&fd) else {
            return Vec::new();
        };
        if steady_now_ms() >= c.upgrade_deadline_ms {
            c.drop_flag = true;
            return Vec::new();
        }
        let parsed = match parse_http_upgrade(&c.plain_rx) {
            Ok(Some(res)) => res,
            Ok(None) => return Vec::new(),
            Err(msg) => {
                let err = build_http_error(400, "Bad Request", msg);
                c.queue_plain_bytes(&err);
                c.closing = true;
                self.arm_client(ep, fd);
                return Vec::new();
            }
        };
        let (req, consumed) = parsed;
        c.plain_rx.drain(..consumed);

        if query_has_token(&req.path) {
            let err = build_http_error(401, "Unauthorized", "query token not permitted");
            c.queue_plain_bytes(&err);
            c.closing = true;
            self.arm_client(ep, fd);
            return Vec::new();
        }

        let has_auth_hdr = req.headers.contains_key("authorization");
        let caller = if has_auth_hdr || !c.is_unix {
            let bearer = req.headers.get("authorization").and_then(|v| {
                let trimmed = v.trim();
                if trimmed
                    .get(..7)
                    .is_some_and(|v| v.eq_ignore_ascii_case("bearer "))
                {
                    Some(trimmed[7..].trim())
                } else {
                    None
                }
            });
            match bearer.and_then(|tok| auth.verify_token(tok, wall_now_ms(), true)) {
                Some(ctx) if !ctx.v1_only => ctx,
                _ => {
                    let err = build_http_error(401, "Unauthorized", "invalid or missing bearer token");
                    c.queue_plain_bytes(&err);
                    c.closing = true;
                    self.arm_client(ep, fd);
                    return Vec::new();
                }
            }
        } else {
            let mut ctx = CallerContext::local_peer();
            ctx.scopes = default_scopes_from_env("SIDE2_WS_V2_DEFAULT_SCOPES");
            ctx
        };

        let upgrade_ok = req
            .headers
            .get("upgrade")
            .is_some_and(|v| header_has_token_ci(v, "websocket"));
        let conn_ok = req
            .headers
            .get("connection")
            .is_some_and(|v| header_has_token_ci(v, "upgrade"));
        let ver_ok = req
            .headers
            .get("sec-websocket-version")
            .is_none_or(|v| v.trim() == "13");
        let proto_ok = req
            .headers
            .get("sec-websocket-protocol")
            .is_some_and(|v| header_has_exact_token(v, "side2.v2"));
        let Some(ws_key) = req.headers.get("sec-websocket-key").cloned() else {
            let err = build_http_error(400, "Bad Request", "missing Sec-WebSocket-Key");
            c.queue_plain_bytes(&err);
            c.closing = true;
            self.arm_client(ep, fd);
            return Vec::new();
        };
        if !upgrade_ok || !conn_ok || !ver_ok || !proto_ok {
            let err = build_http_error(400, "Bad Request", "invalid WebSocket upgrade headers");
            c.queue_plain_bytes(&err);
            c.closing = true;
            self.arm_client(ep, fd);
            return Vec::new();
        }

        c.caller = caller.clone();
        c.upgraded = true;
        c.last_activity_ms = steady_now_ms();
        let resp101 = build_http_upgrade_101(&ws_key, "side2.v2");
        c.queue_plain_bytes(&resp101);
        let welcome = welcome_fn(&caller);
        c.send_json(&welcome);
        let pipelined_texts = drain_client_frames(c);
        self.arm_client(ep, fd);
        pipelined_texts
    }

    pub fn client_info(&self, fd: RawFd) -> Option<(u64, CallerContext)> {
        self.clients.get(&fd).map(|c| (c.id, c.caller.clone()))
    }

    pub fn client_fd_by_id(&self, client_id: u64) -> Option<RawFd> {
        self.clients
            .iter()
            .find(|(_, c)| c.id == client_id && c.upgraded && !c.closing && !c.drop_flag)
            .map(|(&fd, _)| fd)
    }

    pub fn send_client_json(&mut self, ep: &Epoll, fd: RawFd, v: &Value) {
        if let Some(c) = self.clients.get_mut(&fd) {
            c.send_json(v);
        }
        self.arm_client(ep, fd);
    }

    pub fn send_client_binary(&mut self, ep: &Epoll, fd: RawFd, payload: &[u8]) {
        if let Some(c) = self.clients.get_mut(&fd) {
            c.send_binary(payload);
        }
        self.arm_client(ep, fd);
    }

    pub fn attach_client_terminal(
        &mut self,
        fd: RawFd,
        sid: SessionId,
        gen: Generation,
        binary_frames: bool,
        stream_id: u64,
    ) {
        if let Some(c) = self.clients.get_mut(&fd) {
            c.pending_frames.remove(&sid);
            c.attached.insert(
                sid,
                AttachedTerm {
                    binary_frames,
                    last_sent: gen,
                    stream_id,
                },
            );
        }
    }

    pub fn detach_client_terminal(&mut self, fd: RawFd, sid: SessionId) {
        if let Some(c) = self.clients.get_mut(&fd) {
            c.pending_frames.remove(&sid);
            c.attached.remove(&sid);
        }
    }

    pub fn remove_terminal_from_all(&mut self, sid: SessionId) {
        for c in self.clients.values_mut() {
            c.pending_frames.remove(&sid);
            c.attached.remove(&sid);
        }
    }

    pub fn resume_ring(&self, req_epoch: u64, req_cursor: u64) -> (bool, Vec<(u64, Rc<Message>)>) {
        let oldest = self.event_ring.front().map(|(s, _)| *s).unwrap_or(0);
        let resync = req_epoch != self.epoch
            || req_cursor > self.cursor
            || (oldest > 0 && req_cursor < oldest.saturating_sub(1));
        if resync {
            return (true, Vec::new());
        }
        let items: Vec<(u64, Rc<Message>)> = self
            .event_ring
            .iter()
            .filter(|(s, _)| *s > req_cursor)
            .cloned()
            .collect();
        (false, items)
    }
}

impl Drop for WsV2State {
    fn drop(&mut self) {
        if let Some(ref p) = self.unix_path {
            let _ = std::fs::remove_file(p);
        }
    }
}

// ---------- JSON Serializers matching `daemon/ws_v2.cpp` ----------

pub fn json_ok_response(id: &Value, payload: Value) -> Value {
    json!({
        "type": "response",
        "id": id,
        "ok": true,
        "payload": payload,
    })
}

pub fn json_err_response(id: &Value, code: &str, msg: &str) -> Value {
    json!({
        "type": "response",
        "id": id,
        "ok": false,
        "error": {
            "code": code,
            "message": msg,
        }
    })
}

pub fn map_problem_code(p: &Problem) -> &'static str {
    if p.message.starts_with("permission_denied") {
        return "permission_denied";
    }
    if p.message == crate::transcript_lookup::AMBIGUOUS_CHAT {
        return "transcript_unverified";
    }
    if p.message.starts_with(side2_core::WATCHER_UNAVAILABLE) {
        return "watcher_unavailable";
    }
    if p.message == IMAGE_STORAGE_FULL {
        return "image_storage_full";
    }
    if p.message == "image_peer_unsupported" {
        return "image_unsupported";
    }
    match p.code {
        ErrorCode::Missing => "not_found",
        ErrorCode::RevisionConflict => "revision_conflict",
        ErrorCode::Io => "io_error",
        _ => "invalid",
    }
}

pub fn agent_state_str(s: AgentState) -> &'static str {
    match s {
        AgentState::Unknown => "unknown",
        AgentState::Working => "working",
        AgentState::Idle => "idle",
        AgentState::Blocked => "blocked",
        AgentState::Exited => "exited",
    }
}

pub fn json_keep(k: &KeepSpec) -> Value {
    json!({
        "enabled": k.enabled,
        "template_name": k.template_name,
        "cwd": k.cwd,
        "argv": k.argv,
        "harness": k.harness,
        "external_session_id": k.external_session_id,
    })
}

pub fn json_labels(labels: &[Label]) -> Value {
    Value::Array(
        labels
            .iter()
            .map(|l| json!({"key": l.key, "value": l.value}))
            .collect(),
    )
}

fn pane_kind_name(kind: PaneKind) -> &'static str {
    match kind {
        PaneKind::Terminal => "terminal",
        PaneKind::Editor => "editor",
        PaneKind::Custom => "custom",
    }
}

pub fn json_split_node(n: &SplitNode) -> Value {
    json!({
        "is_split": n.is_split,
        "vertical": n.vertical,
        "ratio_milli": n.ratio_milli,
        "first": n.first,
        "second": n.second,
        "kind": pane_kind_name(n.kind),
        "session_id": n.session_id.0.to_string(),
        "buffer_id": n.buffer_id.0.to_string(),
        "pane_name": n.pane_name,
        "keep": json_keep(&n.keep),
    })
}

pub fn json_space(s: &SpaceState) -> Value {
    let order: Vec<String> = s.tab_order.iter().map(|t| t.0.to_string()).collect();
    json!({
        "space_id": s.space_id.0.to_string(),
        "name": s.name,
        "cwd": s.cwd,
        "active_tab_id": s.active_tab_id.0.to_string(),
        "tab_order": order,
        "labels": json_labels(&s.labels),
        "meta_json": s.meta_json,
    })
}

pub fn json_tab(t: &TabState) -> Value {
    let mut flat = t.clone();
    flatten_tab_nodes(&mut flat);
    let active_idx = if flat.nodes.is_empty() {
        0
    } else {
        flat.active_leaf.min((flat.nodes.len() - 1) as u32)
    };
    let mut active_sid: Option<u64> = None;
    let mut nodes = Vec::with_capacity(flat.nodes.len());
    let mut shells = Vec::with_capacity(flat.nodes.len());
    for (i, n) in flat.nodes.iter().enumerate() {
        nodes.push(json_split_node(n));
        if i as u32 == active_idx && n.kind == PaneKind::Terminal && n.session_id.0 != 0 {
            active_sid = Some(n.session_id.0);
        }
        shells.push(json!({
            "session_id": n.session_id.0.to_string(),
            "pane_name": n.pane_name,
            "kind": pane_kind_name(n.kind),
            "buffer_id": n.buffer_id.0.to_string(),
            "keep": json_keep(&n.keep),
        }));
    }
    json!({
        "tab_id": flat.tab_id.0.to_string(),
        "space_id": flat.space_id.0.to_string(),
        "title": flat.title,
        "pinned": flat.pinned,
        "active_leaf": active_idx,
        "active_shell_index": active_idx,
        "active_session_id": active_sid.map(|v| json!(v.to_string())).unwrap_or(Value::Null),
        "nodes": nodes,
        "shells": shells,
        "panes": shells,
        "labels": json_labels(&flat.labels),
        "meta_json": flat.meta_json,
    })
}

pub fn json_workspace(ws: &WorkspaceState) -> Value {
    json!({
        "workspace_rev": ws.workspace_rev.to_string(),
        "active_space_id": ws.active_space_id.0.to_string(),
        "spaces": ws.spaces.iter().map(json_space).collect::<Vec<_>>(),
        "tabs": ws.tabs.iter().map(json_tab).collect::<Vec<_>>(),
    })
}

pub fn json_terminal_info(ti: &WsV2TerminalInfo) -> Value {
    let mut obj = json!({
        "session_id": ti.summary.session_id.0.to_string(),
        "cols": ti.summary.cols,
        "rows": ti.summary.rows,
        "alive": ti.summary.alive,
        "exit_status": ti.summary.exit_status,
        "generation": ti.summary.generation.0.to_string(),
        "attention": ti.attention,
        "unread": ti.unread,
        "agent_state": agent_state_str(ti.agent.state),
        "question_pending": question_pending(&ti.agent),
        "detail": ti.agent.detail,
        "harness": ti.agent.harness,
        "external_session_id": ti.agent.external_session_id,
    });
    if ti.created_at_ms > 0 {
        obj["created_at_ms"] = json!(ti.created_at_ms);
    }
    if ti.last_activity_ms > 0 {
        obj["last_activity_ms"] = json!(ti.last_activity_ms);
    }
    obj
}

pub fn json_prompt_v2(p: &PromptV2Opened) -> Value {
    let q0 = p.questions.first();
    let v1_options: Vec<String> = q0
        .map(|q| q.options.iter().map(|o| o.label.clone()).collect())
        .unwrap_or_default();
    let qs: Vec<Value> = p
        .questions
        .iter()
        .map(|q| {
            let opts: Vec<Value> = q
                .options
                .iter()
                .map(|o| {
                    json!({
                        "label": o.label,
                        "description": o.description,
                        "recommended": o.recommended,
                    })
                })
                .collect();
            json!({
                "id": q.id,
                "header": q.header,
                "question": q.question,
                "options": opts,
                "multi_select": q.multi_select,
                "allow_custom": q.allow_custom,
                "custom_placeholder": q.custom_placeholder,
            })
        })
        .collect();
    json!({
        "daemon_id": p.daemon_id.0.to_string(),
        "session_id": p.session_id.0.to_string(),
        "prompt_id": p.prompt_id.to_string(),
        "prompt_epoch": p.prompt_epoch.to_string(),
        "question": q0.map(|q| q.question.as_str()).unwrap_or(&p.title),
        "options": v1_options,
        "schema_version": 2,
        "title": p.title,
        "multi_select": q0.map(|q| q.multi_select).unwrap_or(false),
        "allow_custom": q0.map(|q| q.allow_custom).unwrap_or(true),
        "custom_placeholder": q0.map(|q| q.custom_placeholder.as_str()).unwrap_or(""),
        "questions": qs,
    })
}

pub(crate) fn visible_shell(caller: &CallerContext, space: SpaceId, node: &SplitNode) -> bool {
    node.kind != PaneKind::Terminal || allows_session(caller, node.session_id.0, Some(space.0))
}

pub fn filter_workspace_for_caller(ws: &WorkspaceState, caller: &CallerContext) -> WorkspaceState {
    if caller.allowed_space_ids.is_empty() && caller.allowed_session_ids.is_empty() {
        return ws.clone();
    }
    let mut out = WorkspaceState {
        workspace_rev: ws.workspace_rev,
        active_space_id: SpaceId(0),
        spaces: Vec::new(),
        tabs: Vec::new(),
    };
    let mut kept_spaces = BTreeSet::new();
    for sp in &ws.spaces {
        if allows_space(caller, sp.space_id.0) {
            kept_spaces.insert(sp.space_id.0);
            out.spaces.push(sp.clone());
        }
    }
    let mut kept_tabs = BTreeSet::new();
    for tab in &ws.tabs {
        if !kept_spaces.contains(&tab.space_id.0) {
            continue;
        }
        let mut filtered = tab.clone();
        if !caller.allowed_session_ids.is_empty() {
            flatten_tab_nodes(&mut filtered);
            // Keep the position of the active leaf even when several nodes
            // refer to the same session (or are nonterminal panes).
            let active = filtered.active_leaf as usize;
            let mut visible_active = 0;
            if filtered
                .nodes
                .get(active)
                .is_some_and(|n| visible_shell(caller, tab.space_id, n))
            {
                visible_active = filtered.nodes[..active]
                    .iter()
                    .filter(|n| visible_shell(caller, tab.space_id, n))
                    .count() as u32;
            }
            filtered
                .nodes
                .retain(|n| visible_shell(caller, tab.space_id, n));
            if filtered.nodes.is_empty() {
                continue;
            }
            filtered.active_leaf = visible_active;
        }
        kept_tabs.insert(tab.tab_id.0);
        out.tabs.push(filtered);
    }
    for sp in &mut out.spaces {
        sp.tab_order.retain(|tid| kept_tabs.contains(&tid.0));
        if !kept_tabs.contains(&sp.active_tab_id.0) {
            sp.active_tab_id = sp.tab_order.first().copied().unwrap_or(TabId(0));
        }
    }
    out.active_space_id = if kept_spaces.contains(&ws.active_space_id.0) {
        ws.active_space_id
    } else {
        out.spaces.first().map(|s| s.space_id).unwrap_or(SpaceId(0))
    };
    out
}

pub fn find_session_space_id(ws: &WorkspaceState, sid: SessionId) -> Option<u64> {
    if sid.0 == 0 {
        return None;
    }
    for tab in &ws.tabs {
        for n in &tab.nodes {
            if !n.is_split && n.kind == PaneKind::Terminal && n.session_id == sid {
                return Some(tab.space_id.0);
            }
        }
    }
    None
}

pub fn encode_stream_frame(frame: &TerminalFrame, stream_id: u64) -> Result<Vec<u8>, Problem> {
    let mut bytes = encode_s2f2_frame(frame);
    if stream_id != 0 && bytes.len() >= 5 {
        bytes[4] |= 8;
        bytes.extend_from_slice(&stream_id.to_le_bytes());
    }
    Ok(bytes)
}

pub fn json_terminal_frame(frame: &TerminalFrame) -> Value {
    let rows: Vec<Value> = frame
        .changed
        .iter()
        .map(|r| {
            let mut text = String::new();
            for c in &r.cells {
                if c.wide == 2 {
                    continue;
                }
                if c.grapheme.is_empty() {
                    text.push(' ');
                } else {
                    for &cp in &c.grapheme {
                        if let Some(ch) = char::from_u32(cp) {
                            text.push(ch);
                        }
                    }
                }
            }
            let trimmed = text.trim_end_matches(' ');
            json!({"y": r.y, "text": trimmed})
        })
        .collect();
    json!({
        "session_id": frame.session_id.0.to_string(),
        "generation": frame.generation.0.to_string(),
        "is_snapshot": frame.is_full_snapshot,
        "cols": frame.cols,
        "rows": frame.rows,
        "alt_screen": frame.active_screen != 0,
        "cursor": {
            "x": frame.cursor.x,
            "y": frame.cursor.y,
            "visible": frame.cursor.visible,
            "style": frame.cursor.style,
        },
        "dirty_rows": rows,
    })
}

fn drain_client_frames(c: &mut WsClient) -> Vec<String> {
    let mut texts = Vec::new();
    let mut consumed = 0;
    while !c.drop_flag && !c.closing {
        match decode_ws_client_frame(&c.plain_rx[consumed..]) {
            Ok(Some((frame, size))) => {
                consumed += size;
                c.last_activity_ms = steady_now_ms();
                match frame.opcode {
                    WS_OP_PING => {
                        let pong = encode_ws_frame(WS_OP_PONG, &frame.payload);
                        c.queue_plain_bytes(&pong);
                    }
                    WS_OP_PONG => {
                        if frame.payload.is_empty() {
                            c.ping_sent_ms = None;
                        }
                    }
                    WS_OP_CLOSE => {
                        if frame.payload.len() == 1 {
                            c.send_close(1002, "invalid close payload");
                        } else if frame.payload.len() >= 2 {
                            let code = u16::from_be_bytes([frame.payload[0], frame.payload[1]]);
                            if !matches!(code, 1000..=1003 | 1007..=1014 | 3000..=4999) {
                                c.send_close(1002, "invalid close code");
                            } else if std::str::from_utf8(&frame.payload[2..]).is_err() {
                                c.send_close(1007, "invalid close reason");
                            } else {
                                c.send_close(code, "");
                            }
                        } else {
                            c.send_close(1000, "");
                        }
                        break;
                    }
                    WS_OP_TEXT => {
                        if frame.fin && c.frag_opcode.is_none() {
                            if let Ok(s) = String::from_utf8(frame.payload) {
                                texts.push(s);
                            } else {
                                c.send_close(1007, "invalid utf8");
                                break;
                            }
                        } else if !frame.fin && c.frag_opcode.is_none() {
                            c.frag_opcode = Some(WS_OP_TEXT);
                            c.frag_buf = frame.payload;
                        } else {
                            c.send_close(1002, "unexpected fragment");
                            break;
                        }
                    }
                    WS_OP_BINARY => {
                        if c.frag_opcode.is_some() {
                            c.send_close(1002, "unexpected fragment");
                            break;
                        }
                        if !frame.fin {
                            c.frag_opcode = Some(WS_OP_BINARY);
                            c.frag_buf = frame.payload;
                        }
                    }
                    WS_OP_CONT => {
                        if let Some(op) = c.frag_opcode {
                            if frame.payload.len()
                                > crate::ws_framing::MAX_WS_FRAME_BYTES - c.frag_buf.len()
                            {
                                c.send_close(1009, "message too large");
                                break;
                            }
                            c.frag_buf.extend_from_slice(&frame.payload);
                            if frame.fin {
                                let full = std::mem::take(&mut c.frag_buf);
                                c.frag_opcode = None;
                                if op == WS_OP_TEXT {
                                    if let Ok(s) = String::from_utf8(full) {
                                        texts.push(s);
                                    } else {
                                        c.send_close(1007, "invalid utf8");
                                        break;
                                    }
                                }
                            }
                        } else {
                            c.send_close(1002, "unexpected continuation");
                            break;
                        }
                    }
                    _ => {
                        c.send_close(1002, "unsupported opcode");
                        break;
                    }
                }
            }
            Ok(None) => break,
            Err(code) => {
                c.send_close(code, "protocol error");
                break;
            }
        }
    }
    c.plain_rx.drain(..consumed);
    texts
}

pub fn json_prompt_result_v2(r: &side2_proto::PromptV2Result) -> Value {
    let ans_arr: Vec<Value> = r
        .answers
        .iter()
        .map(|a| {
            json!({
                "id": a.id,
                "question_index": a.question_index,
                "option_index": a.option_index,
                "selected_indices": a.selected_indices,
                "selected_labels": a.selected_labels,
                "custom_text": a.custom_text,
                "answer": a.answer,
            })
        })
        .collect();
    let (sel_indices, custom_text) = match r.answers.first() {
        Some(a) => (a.selected_indices.clone(), a.custom_text.clone()),
        None => (Vec::new(), String::new()),
    };
    json!({
        "prompt_id": r.prompt_id.to_string(),
        "prompt_epoch": r.prompt_epoch.to_string(),
        "status": r.status,
        "option_index": r.option_index,
        "selected_indices": sel_indices,
        "custom_text": custom_text,
        "answers": ans_arr,
    })
}

pub fn serialize_ws_event(msg: &Message, seq: u64, epoch: u64, host: &str) -> Option<Value> {
    let (name, payload) = match msg {
        Message::WorkspaceStateUpdated(w) => ("workspace.updated", json_workspace(&w.state)),
        Message::TerminalStatusUpdate(t) => (
            "terminal.status",
            json!({
                "session_id": t.session_id.0.to_string(),
                "attention": t.attention,
                "unread": t.unread,
                "alive": t.alive,
                "exit_status": t.exit_status,
            }),
        ),
        Message::TerminalLifecycleEvent(e) => {
            let name = match e.kind {
                TerminalLifecycleKind::Created => "terminal.created",
                TerminalLifecycleKind::Exited => "terminal.exited",
                TerminalLifecycleKind::Detached => "terminal.detached",
                TerminalLifecycleKind::Removed => "terminal.removed",
            };
            (
                name,
                json!({
                    "session_id": e.session_id.0.to_string(),
                    "exit_status": e.exit_status,
                    "workspace_rev": e.workspace_rev.to_string(),
                    "cause": e.cause,
                }),
            )
        }
        Message::AgentStatusUpdate(a) => (
            "terminal.status",
            json!({
                "session_id": a.session_id.0.to_string(),
                "agent_state": agent_state_str(a.state),
                "source": activity_source(a),
                "question_pending": question_pending(a),
                "detail": a.detail,
                "harness": a.harness,
                "external_session_id": a.external_session_id,
                "seq": a.seq.to_string(),
            }),
        ),
        Message::PromptV2Opened(p) => ("prompt.created", json_prompt_v2(p)),
        Message::PromptV2Result(r) => ("prompt.resolved", json_prompt_result_v2(r)),
        Message::FleetPeerUpdated(fp) => (
            "fleet.updated",
            crate::ws_v2_mesh::json_fleet_peer_host(&fp.peer),
        ),
        _ => return None,
    };
    Some(json!({
        "type": "event",
        "event": name,
        "cursor": seq.to_string(),
        "epoch": epoch.to_string(),
        "host": host,
        "payload": payload,
    }))
}

pub(crate) fn filter_event_workspace(env: &mut Value, msg: &Message, caller: &CallerContext) {
    if let Message::WorkspaceStateUpdated(w) = msg {
        if caller.resource_scoped() {
            env["payload"] = json_workspace(&filter_workspace_for_caller(&w.state, caller));
        }
    }
}

// A peer's session IDs and prompt IDs belong to the peer. Never look them
// up in the gateway's store, even if the numeric IDs happen to match.
pub(crate) fn event_allowed(
    caller: &CallerContext,
    msg: &Message,
    host: &str,
    local: Option<(&WorkspaceState, &crate::mcp::McpState)>,
) -> bool {
    if let Message::FleetPeerUpdated(fp) = msg {
        return has_scopes(caller, Scope::FLEET_READ) && allows_host(caller, &fp.peer.id);
    }
    if !allows_host(caller, host) {
        return false;
    }
    let visible = |sid: SessionId| {
        !caller.resource_scoped()
            || (sid.0 != 0
                && allows_session(
                    caller,
                    sid.0,
                    local.and_then(|(ws, _)| find_session_space_id(ws, sid)),
                ))
    };
    match msg {
        Message::WorkspaceStateUpdated(_) => has_scopes(caller, Scope::WORKSPACE_READ),
        Message::TerminalStatusUpdate(t) => {
            has_scopes(caller, Scope::TERM_META) && visible(t.session_id)
        }
        Message::TerminalLifecycleEvent(t) => {
            has_scopes(caller, Scope::TERM_META) && visible(t.session_id)
        }
        Message::AgentStatusUpdate(t) => {
            has_scopes(caller, Scope::TERM_META) && visible(t.session_id)
        }
        Message::PromptV2Opened(p) => {
            has_scopes(caller, Scope::PROMPT_READ) && visible(p.session_id)
        }
        Message::PromptV2Result(r) => {
            has_scopes(caller, Scope::PROMPT_READ)
                && visible(local.map_or(SessionId(0), |(_, mcp)| {
                    mcp.prompt_session(r.prompt_id, r.prompt_epoch)
                }))
        }
        _ => false,
    }
}

pub fn json_terminal_summary(s: &TerminalSummary) -> Value {
    json!({
        "session_id": s.session_id.0.to_string(),
        "cols": s.cols,
        "rows": s.rows,
        "alive": s.alive,
        "exit_status": s.exit_status,
        "generation": s.generation.0.to_string(),
        "attention": false,
        "unread": false,
    })
}

pub fn parse_u64_field(req: &Value, key: &str) -> Result<u64, Problem> {
    let v = req
        .get(key)
        .ok_or_else(|| Problem::invalid(format!("missing field: {key}")))?;
    if let Some(n) = v.as_u64() {
        return Ok(n);
    }
    if let Some(s) = v.as_str() {
        if let Ok(n) = s.parse::<u64>() {
            return Ok(n);
        }
    }
    Err(Problem::invalid(format!("invalid u64 field: {key}")))
}

pub fn parse_opt_u64_field(req: &Value, key: &str) -> Result<Option<u64>, Problem> {
    let Some(v) = req.get(key) else {
        return Ok(None);
    };
    if v.is_null() {
        return Ok(None);
    }
    parse_u64_field(req, key).map(Some)
}

pub fn parse_signal_field(req: &Value, default_sig: Option<i32>) -> Result<i32, Problem> {
    let Some(v) = crate::ws_v2_dispatch::lookup_param(req, "signal") else {
        return default_sig.ok_or_else(|| Problem::invalid("missing signal"));
    };
    if v.is_null() {
        return default_sig.ok_or_else(|| Problem::invalid("missing signal"));
    }
    if let Some(n) = v.as_i64() {
        // Workbench uses zero to request the default SIGHUP on close.
        // terminal.signal always requires an actual signal.
        if (n == 0 && default_sig == Some(0)) || (1..=64).contains(&n) {
            return Ok(n as i32);
        }
        return Err(Problem::invalid("invalid signal number"));
    }
    if let Some(s) = v.as_str() {
        let mut low = s.trim().to_ascii_lowercase();
        if let Some(rest) = low.strip_prefix("sig") {
            low = rest.to_string();
        }
        let sig = match low.as_str() {
            "hup" => libc::SIGHUP,
            "int" => libc::SIGINT,
            "quit" => libc::SIGQUIT,
            "kill" => libc::SIGKILL,
            "term" => libc::SIGTERM,
            "stop" => libc::SIGSTOP,
            "cont" => libc::SIGCONT,
            "usr1" => libc::SIGUSR1,
            "usr2" => libc::SIGUSR2,
            "winch" => libc::SIGWINCH,
            _ => return Err(Problem::invalid(format!("unknown signal name: {low}"))),
        };
        return Ok(sig);
    }
    Err(Problem::invalid("invalid signal field"))
}

pub fn parse_ws_key(name: &str, shift: bool) -> Result<(u32, String), Problem> {
    // Exact GhosttyKey enum values from ghostty/vt/key/event.h.
    const GHOSTTY_KEY_DIGIT_0: u32 = 6;
    const GHOSTTY_KEY_DIGIT_1: u32 = 7;
    const GHOSTTY_KEY_A: u32 = 20;
    const GHOSTTY_KEY_BACKSPACE: u32 = 53;
    const GHOSTTY_KEY_ENTER: u32 = 58;
    const GHOSTTY_KEY_SPACE: u32 = 63;
    const GHOSTTY_KEY_TAB: u32 = 64;
    const GHOSTTY_KEY_DELETE: u32 = 68;
    const GHOSTTY_KEY_END: u32 = 69;
    const GHOSTTY_KEY_HOME: u32 = 71;
    const GHOSTTY_KEY_INSERT: u32 = 72;
    const GHOSTTY_KEY_PAGE_DOWN: u32 = 73;
    const GHOSTTY_KEY_PAGE_UP: u32 = 74;
    const GHOSTTY_KEY_ARROW_DOWN: u32 = 75;
    const GHOSTTY_KEY_ARROW_LEFT: u32 = 76;
    const GHOSTTY_KEY_ARROW_RIGHT: u32 = 77;
    const GHOSTTY_KEY_ARROW_UP: u32 = 78;
    const GHOSTTY_KEY_ESCAPE: u32 = 120;
    const GHOSTTY_KEY_F1: u32 = 121;

    let low = name.to_ascii_lowercase();
    let named = match low.as_str() {
        "enter" | "return" => Some((GHOSTTY_KEY_ENTER, String::new())),
        "escape" | "esc" => Some((GHOSTTY_KEY_ESCAPE, String::new())),
        "tab" => Some((GHOSTTY_KEY_TAB, String::new())),
        "backspace" => Some((GHOSTTY_KEY_BACKSPACE, String::new())),
        "delete" | "del" => Some((GHOSTTY_KEY_DELETE, String::new())),
        "insert" => Some((GHOSTTY_KEY_INSERT, String::new())),
        "up" | "arrowup" => Some((GHOSTTY_KEY_ARROW_UP, String::new())),
        "down" | "arrowdown" => Some((GHOSTTY_KEY_ARROW_DOWN, String::new())),
        "left" | "arrowleft" => Some((GHOSTTY_KEY_ARROW_LEFT, String::new())),
        "right" | "arrowright" => Some((GHOSTTY_KEY_ARROW_RIGHT, String::new())),
        "home" => Some((GHOSTTY_KEY_HOME, String::new())),
        "end" => Some((GHOSTTY_KEY_END, String::new())),
        "pageup" | "page_up" => Some((GHOSTTY_KEY_PAGE_UP, String::new())),
        "pagedown" | "page_down" => Some((GHOSTTY_KEY_PAGE_DOWN, String::new())),
        "space" => Some((GHOSTTY_KEY_SPACE, " ".to_string())),
        _ => None,
    };
    if let Some(k) = named {
        return Ok(k);
    }
    if (2..=3).contains(&low.len())
        && low.starts_with('f')
        && low[1..].bytes().all(|b| b.is_ascii_digit())
    {
        if let Ok(n) = low[1..].parse::<u32>() {
            if (1..=12).contains(&n) {
                return Ok((GHOSTTY_KEY_F1 + (n - 1), String::new()));
            }
        }
        return Err(Problem::invalid(format!("unknown key: {name}")));
    }
    if name.len() == 1 {
        let ch = name.chars().next().unwrap();
        if ch.is_ascii_alphabetic() {
            let lc = ch.to_ascii_lowercase();
            let key = GHOSTTY_KEY_A + (lc as u32 - b'a' as u32);
            let out = if shift || ch.is_ascii_uppercase() {
                lc.to_ascii_uppercase().to_string()
            } else {
                lc.to_string()
            };
            return Ok((key, out));
        }
        if ch == '0' {
            return Ok((GHOSTTY_KEY_DIGIT_0, "0".to_string()));
        }
        if ('1'..='9').contains(&ch) {
            return Ok((GHOSTTY_KEY_DIGIT_1 + (ch as u32 - b'1' as u32), ch.to_string()));
        }
        if (ch as u32) >= 0x20 && (ch as u32) < 0x7f {
            return Ok((0, ch.to_string()));
        }
        return Err(Problem::invalid(format!("unknown key: {name}")));
    }
    if !name.is_empty()
        && name.len() <= 4
        && name.as_bytes()[0] >= 0xC0
        && name.chars().count() == 1
    {
        return Ok((0, name.to_string()));
    }
    Err(Problem::invalid(format!("unknown key: {name}")))
}

pub fn parse_ws_mods(v: Option<&Value>) -> Result<u16, Problem> {
    let Some(v) = v else {
        return Ok(0);
    };
    if v.is_null() {
        return Ok(0);
    }
    if let Some(n) = v.as_u64() {
        return Ok(n as u16);
    }
    let mut out = 0u16;
    let mut add = |s: &str| -> Result<(), Problem> {
        match s.trim().to_ascii_lowercase().as_str() {
            "" => Ok(()),
            "shift" => {
                out |= 1 << 0;
                Ok(())
            }
            "ctrl" | "control" => {
                out |= 1 << 1;
                Ok(())
            }
            "alt" | "meta" | "option" => {
                out |= 1 << 2;
                Ok(())
            }
            "super" | "cmd" => {
                out |= 1 << 3;
                Ok(())
            }
            other => Err(Problem::invalid(format!("unknown modifier: {other}"))),
        }
    };
    if let Some(arr) = v.as_array() {
        for el in arr {
            let s = el
                .as_str()
                .ok_or_else(|| Problem::invalid("mods array elements must be strings"))?;
            add(s)?;
        }
        return Ok(out);
    }
    if let Some(s) = v.as_str() {
        if let Ok(n) = s.parse::<u16>() {
            return Ok(n);
        }
        for part in s.split(|c| c == '+' || c == ',') {
            add(part)?;
        }
        return Ok(out);
    }
    Err(Problem::invalid("invalid mods field"))
}

pub fn parse_strict_base64(s: &str) -> Result<Vec<u8>, Problem> {
    if s.is_empty() {
        return Err(Problem::invalid("empty base64 data"));
    }
    let bytes = base64::engine::general_purpose::STANDARD
        .decode(s)
        .map_err(|_| Problem::invalid("invalid base64 data"))?;
    if base64::engine::general_purpose::STANDARD.encode(&bytes) != s {
        return Err(Problem::invalid("invalid base64 image"));
    }
    Ok(bytes)
}

pub fn has_duplicate_top_level_json_key(raw: &str) -> bool {
    let bytes = raw.as_bytes();
    let mut i = 0usize;
    let skip_ws = |idx: &mut usize| {
        while *idx < bytes.len() && bytes[*idx].is_ascii_whitespace() {
            *idx += 1;
        }
    };
    skip_ws(&mut i);
    if i >= bytes.len() || bytes[i] != b'{' {
        return false;
    }
    i += 1;
    let mut keys = BTreeSet::new();
    let mut depth = 1usize;
    let mut expecting_key = true;
    while i < bytes.len() && depth > 0 {
        skip_ws(&mut i);
        if i >= bytes.len() {
            break;
        }
        let b = bytes[i];
        match b {
            b'"' => {
                let start = i;
                i += 1;
                while i < bytes.len() {
                    if bytes[i] == b'\\' {
                        i += 2;
                        continue;
                    }
                    if bytes[i] == b'"' {
                        i += 1;
                        break;
                    }
                    i += 1;
                }
                if depth == 1 && expecting_key {
                    let slice = &raw[start..i.min(raw.len())];
                    if let Ok(k) = serde_json::from_str::<String>(slice) {
                        if !keys.insert(k) {
                            return true;
                        }
                    }
                    expecting_key = false;
                }
            }
            b'{' | b'[' => {
                depth += 1;
                i += 1;
            }
            b'}' | b']' => {
                depth -= 1;
                i += 1;
            }
            b',' => {
                if depth == 1 {
                    expecting_key = true;
                }
                i += 1;
            }
            _ => {
                i += 1;
            }
        }
    }
    false
}

pub fn build_prompt_v2_answer_from_ws(req: &Value) -> Result<PromptV2Answer, Problem> {
    let payload = req.get("payload").filter(|v| v.is_object());
    let get_field = |k: &str| -> Option<&Value> {
        payload.and_then(|p| p.get(k)).or_else(|| req.get(k))
    };
    let get_u64 = |k: &str| -> Result<u64, Problem> {
        let v = get_field(k)
            .ok_or_else(|| Problem::invalid(format!("missing field: {k}")))?;
        if let Some(n) = v.as_u64() {
            return Ok(n);
        }
        if let Some(s) = v.as_str() {
            if let Ok(n) = s.parse::<u64>() {
                return Ok(n);
            }
        }
        Err(Problem::invalid(format!("invalid u64 field: {k}")))
    };
    let prompt_id = get_u64("prompt_id")?;
    let prompt_epoch = get_u64("prompt_epoch")?;
    let request_id = get_field("request_id")
        .and_then(|v| v.as_str())
        .filter(|s| !s.is_empty())
        .unwrap_or("ws-v2")
        .to_string();
    let cancel = get_field("cancel").and_then(|v| v.as_bool()).unwrap_or(false);
    if cancel {
        return Ok(PromptV2Answer {
            prompt_id,
            prompt_epoch,
            request_id,
            cancel: true,
            answers: Vec::new(),
        });
    }
    if let Some(arr) = get_field("answers").and_then(|v| v.as_array()) {
        let mut answers = Vec::with_capacity(arr.len());
        for (i, item) in arr.iter().enumerate() {
            let id = item
                .get("id")
                .and_then(|v| v.as_str())
                .unwrap_or("")
                .to_string();
            let question_index = item
                .get("question_index")
                .and_then(|v| v.as_u64())
                .map(|v| v as u32)
                .unwrap_or(if id.is_empty() { i as u32 } else { 0 });
            let option_index = item
                .get("option_index")
                .and_then(|v| v.as_i64())
                .map(|v| v as i32)
                .unwrap_or(-1);
            let selected_indices: Vec<i32> = item
                .get("selected_indices")
                .and_then(|v| v.as_array())
                .map(|a| {
                    a.iter()
                        .filter_map(|x| x.as_i64().map(|v| v as i32))
                        .collect()
                })
                .unwrap_or_default();
            let custom_text = item
                .get("custom_text")
                .and_then(|v| v.as_str())
                .unwrap_or("")
                .to_string();
            answers.push(PromptQuestionAnswer {
                id,
                question_index,
                option_index,
                selected_indices,
                custom_text,
            });
        }
        return Ok(PromptV2Answer {
            prompt_id,
            prompt_epoch,
            request_id,
            cancel: false,
            answers,
        });
    }
    let option_index = get_field("option_index")
        .and_then(|v| v.as_i64())
        .map(|v| v as i32)
        .unwrap_or(-1);
    let selected_indices: Vec<i32> = get_field("selected_indices")
        .and_then(|v| v.as_array())
        .map(|a| {
            a.iter()
                .filter_map(|x| x.as_i64().map(|v| v as i32))
                .collect()
        })
        .unwrap_or_default();
    let custom_text = get_field("custom_text")
        .and_then(|v| v.as_str())
        .unwrap_or("")
        .to_string();
    let eff_opt = if option_index >= 0 {
        option_index
    } else {
        selected_indices.first().copied().unwrap_or(-1)
    };
    let eff_sel = if !selected_indices.is_empty() {
        selected_indices
    } else if option_index >= 0 {
        vec![option_index]
    } else {
        Vec::new()
    };
    Ok(PromptV2Answer {
        prompt_id,
        prompt_epoch,
        request_id,
        cancel: eff_opt < 0 && eff_sel.is_empty() && custom_text.is_empty(),
        answers: vec![PromptQuestionAnswer {
            id: String::new(),
            question_index: 0,
            option_index: eff_opt,
            selected_indices: eff_sel,
            custom_text,
        }],
    })
}

#[allow(clippy::too_many_arguments)]
pub fn build_welcome_json(
    caller: &CallerContext,
    local_id: &str,
    daemon_id: u64,
    boot_id: &str,
    epoch: u64,
    cursor: u64,
    ws: &WorkspaceState,
    terminals: &[WsV2TerminalInfo],
    listeners: Value,
    fleet_peers: &[FleetPeerInfo],
    unavailable: &[String],
) -> Value {
    let local_ok = allows_host(caller, local_id);
    let ws_json = if local_ok && has_scopes(caller, Scope::WORKSPACE_READ) {
        json_workspace(&filter_workspace_for_caller(ws, caller))
    } else {
        json!({})
    };
    let mut terms_json = Vec::new();
    if local_ok && has_scopes(caller, Scope::TERM_META) {
        for ti in terminals {
            let sp = find_session_space_id(ws, ti.summary.session_id);
            if allows_session(caller, ti.summary.session_id.0, sp) {
                terms_json.push(json_terminal_info(ti));
            }
        }
    }
    let mut caps = vec![
        "binary_frames",
        "stream_id",
        "lifecycle_events",
        "transcript_stream",
        "scrollback",
        "rename",
        "image_upload",
    ];
    let has_agent = (caller.scopes & Scope::AGENT_SCOPES) != 0;
    if has_agent {
        caps.push("agent.v1");
    }
    let mut hosts = Vec::new();
    if has_scopes(caller, Scope::FLEET_READ) {
        if local_ok {
            hosts.push(json!({
                "id": local_id,
                "label": local_id,
                "local": true,
                "state": "connected",
                "daemon_id": daemon_id.to_string(),
                "transport": "local",
                "active_target": "",
                "rtt_ms": 0,
                "error": "",
            }));
        }
        for p in fleet_peers {
            if allows_host(caller, &p.id) {
                hosts.push(crate::ws_v2_mesh::json_fleet_peer_host(p));
            }
        }
    }
    let mut welcome = json!({
        "type": "welcome",
        "protocol": "side2.v2",
        "desktop": caller.auth_kind == "uds_peercred",
        "buffer_review": false,
        "peer_id": local_id,
        "daemon_id": daemon_id.to_string(),
        "boot_id": boot_id,
        "epoch": epoch.to_string(),
        "cursor": cursor.to_string(),
        "capabilities": caps,
        "workspace": ws_json,
        "terminals": terms_json,
        "hosts": hosts,
    });
    if has_agent && has_scopes(caller, Scope::AGENT_OBSERVE) {
        let mut agent_hosts = Vec::new();
        if local_ok {
            agent_hosts.push(json!({"host": local_id, "connected": true, "supported": true}));
        }
        for p in fleet_peers {
            if allows_host(caller, &p.id) {
                agent_hosts.push(json!({
                    "host": p.id,
                    "connected": p.state == FleetPeerState::Connected,
                    "supported": (p.capabilities & WIRE_CAP_AGENT_V1) != 0,
                }));
            }
        }
        welcome["agent_hosts"] = Value::Array(agent_hosts);
    }
    if caller.auth_kind == "uds_peercred" {
        welcome["listeners"] = listeners;
    }
    if !unavailable.is_empty() {
        welcome["unavailable"] = json!(unavailable);
    }
    welcome
}

pub fn check_ws_v2_auth_and_audit(
    caller: &CallerContext,
    method: &str,
    local_host: &str,
    req_host: Option<&str>,
    space_id: Option<u64>,
    session_id: Option<u64>,
    audit: &side2_core::AuditLog,
    target_desc: &str,
) -> Result<OpKind, Problem> {
    let host = req_host.unwrap_or(local_host);
    let remote = host != local_host;
    let spec = authorize_ws_v2_method(caller, method, remote)?;
    enforce_resource(caller, host, space_id, session_id)?;
    if spec.kind != OpKind::Read
        || matches!(
            method,
            "terminal.attach"
                | "terminal.scrollback"
                | "transcript.subscribe"
                | "image.fetch"
                | "token.list"
        )
    {
        audit.record(&AuditEntry {
            ts_ms: wall_now_ms(),
            principal: caller.principal.clone(),
            token_id: caller.token_id.clone(),
            host: host.to_string(),
            op: method.to_string(),
            scope: format_scopes(spec.required_scopes),
            target: target_desc.to_string(),
            decision: "allow".into(),
            outcome: "ok".into(),
            bytes: 0,
        });
    }
    Ok(spec.kind)
}

pub fn make_agent_actor(caller: &CallerContext, local_host: &str) -> AgentActor {
    let subject = if !caller.token_id.is_empty() {
        format!("token:{}", caller.token_id)
    } else {
        format!("local:{local_host}")
    };
    AgentActor {
        grants: caller.clone(),
        subject,
    }
}

pub fn parse_token_issue_from_ws(req: &Value) -> Result<side2_core::TokenIssueRequest, Problem> {
    let label = req
        .get("label")
        .and_then(|v| v.as_str())
        .unwrap_or("")
        .to_string();
    let scopes = if let Some(s) = req.get("scopes").and_then(|v| v.as_str()) {
        parse_scopes(s)
    } else if let Some(n) = req.get("scopes").and_then(|v| v.as_u64()) {
        n
    } else {
        return Err(Problem::invalid("missing scopes"));
    };
    let allowed_hosts = req
        .get("hosts")
        .or_else(|| req.get("allowed_hosts"))
        .and_then(|v| v.as_array())
        .map(|a| {
            a.iter()
                .filter_map(|x| x.as_str().map(str::to_string))
                .collect()
        })
        .unwrap_or_default();
    let parse_id_arr = |k1: &str, k2: &str| -> Vec<u64> {
        req.get(k1)
            .or_else(|| req.get(k2))
            .and_then(|v| v.as_array())
            .map(|a| {
                a.iter()
                    .filter_map(|x| {
                        x.as_u64()
                            .or_else(|| x.as_str().and_then(|s| s.parse::<u64>().ok()))
                    })
                    .collect()
            })
            .unwrap_or_default()
    };
    let allowed_space_ids = parse_id_arr("space_ids", "allowed_space_ids");
    let allowed_session_ids = parse_id_arr("session_ids", "allowed_session_ids");
    let ttl_ms = req
        .get("ttl_ms")
        .and_then(|v| v.as_u64())
        .or_else(|| req.get("ttl_s").and_then(|v| v.as_u64()).map(|s| s * 1000))
        .unwrap_or(0);
    let expires_at_ms = req
        .get("expires_at_ms")
        .and_then(|v| v.as_u64())
        .unwrap_or(0);
    Ok(side2_core::TokenIssueRequest {
        label,
        scopes,
        v1_only: false,
        allowed_hosts,
        allowed_space_ids,
        allowed_session_ids,
        expires_at_ms,
        ttl_ms,
    })
}

pub fn ws_terminal_timestamps_or_default(
    map: &BTreeMap<SessionId, TerminalTimestamps>,
    sid: SessionId,
) -> TerminalTimestamps {
    map.get(&sid).copied().unwrap_or_default()
}

#[cfg(test)]
mod remote_deadline_tests {
    use super::*;
    use std::os::unix::net::UnixStream;

    #[test]
    fn expire_only_the_last_fleet_reader_and_bound_slow_history() {
        let ep = Epoll::new().unwrap();
        let mut ws = WsV2State::new(&ep, &WsV2Config::default()).unwrap();
        let (stream, _other) = UnixStream::pair().unwrap();
        let fd = stream.as_raw_fd();
        ep.add(fd, epoll::EventFlags::IN).unwrap();
        let mut client = WsClient::new(stream.into(), 7, true, None);
        client.upgraded = true;
        ws.clients.insert(fd, client);
        ws.insert_peer_binding(fd, "peer", 42);
        let sid = SessionId(3);
        let rid = ws.next_peer_req_id(fd, "peer");
        let attach = RemoteAttachedTerm {
            binary_frames: false,
            stream_id: 0,
            snapshot_request: rid,
        };
        let pending = PendingRemoteAttach {
            sid,
            req_id: json!("term"),
            deadline_ms: 4000,
        };
        ws.record_remote_attach(fd, "peer", sid, attach, pending)
            .unwrap();
        let watch = |path: &str, deadline_ms| PendingRemoteTranscript {
            req_id: json!("history"),
            sid: sid.0,
            from_epoch: 0,
            from_cursor: 0,
            limit: 250,
            harness: "agy".into(),
            peer: "peer".into(),
            path: path.into(),
            deadline_ms,
        };
        // A silent lookup holds no upstream reference. An existing stream
        // retains its reference even if an additional reader times out.
        for path in ["", "active", "slow"] {
            let id = ws.next_peer_req_id(fd, "peer");
            ws.add_pending_remote_transcript(fd, "peer", id, watch(path, 5000));
            if path == "slow" {
                ws.transcript_started(fd, "peer", id);
                assert!(ws.enqueue_waiting_remote_transcript_path(
                    fd,
                    "peer",
                    path,
                    watch(path, 5100),
                ));
            }
        }
        let key = WsV2State::peer_transcript_key(7, "peer", "active");
        ws.transcript_path_refs.insert(key, 1);
        let detach = ws.tick(&ep, 4000);
        assert_eq!(detach.len(), 1);
        assert_eq!(detach[0].0, 42);
        assert!(matches!(&detach[0].1.message, Message::TerminalDetach(m) if m.session_id == sid));
        assert!(ws.get_remote_attached(fd, "peer", sid).is_none());
        assert!(ws.tick(&ep, 8999).is_empty());
        assert_eq!(ws.pending_remote_transcript_count(fd, "peer"), 2);
        let release = ws.tick(&ep, 9000);
        assert_eq!(release.len(), 1);
        assert_eq!(release[0].0, 42);
        assert!(matches!(&release[0].1.message, Message::TranscriptUnwatch(m) if m.path == "slow"));
        assert_eq!(ws.pending_remote_transcript_count(fd, "peer"), 0);
        assert!(ws.tick(&ep, 10000).is_empty());
    }
}
