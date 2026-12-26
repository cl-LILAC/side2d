//! Single-threaded raw Linux `epoll` daemon server (`side2d daemon`).
//!
//! Handles UDS binary IPC, detached/in-process terminals, non-destructive holder
//! recovery & auto-reconnect, workspace/tab/space CRUD, wire v5 negotiation +
//! replay ring + compact frames + lag coalescing, agent status + attention/unread
//! indicators, and dead-terminal reaping.

mod resume;

use std::collections::{BTreeMap, BTreeSet, VecDeque};
use std::fs;
use std::io;
use std::os::fd::{AsRawFd, OwnedFd, RawFd};
use std::path::PathBuf;
use std::rc::Rc;
use std::sync::{mpsc, Arc};
use std::time::Instant;

use crate::ws_v2::find_session_space_id;
use rand::RngCore;
use rustix::event::epoll;
use serde_json::{json, Value};
use side2_core::{
    allows_host, allows_session, authorize_message, default_config_dir,
    default_socket, default_state, direct_agent_pid, enforce_resource, flatten_split_nodes, has_scopes,
    hash_file_streaming, holder_pty_child, init_log_from_env, load_agent_profiles,
    load_dead_timestamps, load_terminal_timestamps, log_error, log_info, log_warn,
    parse_auto_close_mode,
    parse_log_format, parse_log_level, parse_reboot_recovery_mode, parse_reboot_recovery_uint,
    parse_ttl_seconds, plan_reap_sweep, probe_foreground_agent, read_config_file,
    read_config_manifest, reconcile_dead_timestamps, reconcile_terminal_timestamps,
    save_dead_timestamps, save_terminal_timestamps, set_log_format, set_log_level, tail_transcript,
    write_config_file, AgentDirectory, AgentLedger, AgentProfile, AuditEntry, AuditLog, AuthStore,
    CallerContext, ForegroundAgent, MeshConfigStore, OpKind, PendingSessionRecovery, ReapCandidate,
    ReapConfig, ReapPaneAction, RebootRecoveryConfig, ReleaseCache, ReleaseTrustStore, Scope,
    SessionRecoveryRecord, TerminalTimestamps, TranscriptWatcher, WorkspaceStore,
    DEFAULT_RELEASE_CACHE_MAX_BYTES, MAX_RELEASE_BINARY_BYTES,
};
use side2_crypto::{HostIdentity, KnownPeersStore};
use side2_proto::{
    decode, downgrade_prompt_v1, downgrade_result_v1, encode, pack_frame, payload_size, valid_utf8,
    Ack, AgentState, AgentStatusListing, AgentStatusUpdate, AgentTurnReport, BufferListing,
    ConfigChanged, DaemonId, ErrorCode, ErrorResponse, EventSeqMarker, FleetPeersListing,
    Generation, KeepSpec, LayoutUpdated, McpNotification, Message, Packet, PaneKind, Pong, Problem,
    PromptV2Result, RequestId, ServerCapabilities, SessionId, SignalKind, SpaceId,
    SplitNode, TabId, TabUpdate, TabUpdateIfRevision, TerminalBlocksRead,
    TerminalCreate, TerminalCreated, TerminalExited, TerminalLifecycleEvent, TerminalLifecycleKind,
    TerminalListing, TerminalRename, TerminalScrollbackRead, TerminalSessionRegister,
    TerminalStatusUpdate, TerminalSummary, Welcome, WorkspaceStateUpdated, CONFIG_SERVER_REVISION,
    LIFECYCLE_SERVER_REVISION, PROTOCOL_VERSION, WIRE_CAP_AGENT_V1, WIRE_CAP_COMPACT_FRAMES,
    WIRE_CAP_EVENT_REPLAY, WIRE_CAP_FLEET_MESH, WIRE_CAP_HEARTBEAT, WIRE_CAP_IMAGE_FETCH,
    WIRE_CAP_IMAGE_UPLOAD, WIRE_CAP_LIFECYCLE_EVENTS, WIRE_CAP_PROMPT_V2,
    WIRE_CAP_TAB_UPDATE_IF_REVISION, WIRE_CAP_TERMINAL_RENAME, WIRE_CAP_TERMINAL_SEND_SIGNAL,
    WIRE_CAP_TRANSCRIPT_PUSH, WIRE_CAP_WORKSPACE_EDITS,
};
use side2_vt::{
    empty_agent_prompt, frame_plain_lines, question_pending, steady_now_ms, visible_agent_harness,
    wall_now_ms, NanocoderScreen, Terminal,
};

use crate::activity_srv::ActivityServer;
use crate::exec_shell::{exec_shell_argv, unwrap_exec_shell_argv};
use crate::fleet::FleetMesh;
use crate::holder::{HeldTerminal, PumpResult, ReplyTo};
use crate::loop_stats::LoopStats;
use crate::mcp::{
    mcp_error, mcp_resources_list, mcp_response, mcp_tool_error, mcp_tool_result, mcp_tools_list,
    parse_prompt_v2_opened, row_text, McpReadStep, McpState, PendingPrompt, PendingTerminalRead,
};
use crate::mesh_server::{MeshServer, MeshServerStores};
use crate::transcript_lookup::{LookupClient, LookupQueue};
use crate::unix_io::{
    accept_unix_nonblock, bind_unix_listener, create_eventfd, create_signalfd, drain_eventfd,
    read_signalfd, signal_eventfd, Epoll,
};
use crate::ws_v2::{WsV2Config, WsV2State, WS_V2_TRANSCRIPT_COOKIE};
use crate::ws_v2_mesh::{MeshAsyncCall, PendingFleetRpc};

const QUEUE_LIMIT: usize = 24 * 1024 * 1024;
const MAX_EVENT_RING: usize = 512;
const SUPPORTED_WIRE_CAPS: u64 = WIRE_CAP_COMPACT_FRAMES
    | WIRE_CAP_EVENT_REPLAY
    | WIRE_CAP_TRANSCRIPT_PUSH
    | WIRE_CAP_FLEET_MESH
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
    | WIRE_CAP_PROMPT_V2
    | WIRE_CAP_AGENT_V1;

fn default_release_root_dir() -> PathBuf {
    if let Ok(env) = std::env::var("SIDE2_RELEASE_ROOT") {
        if !env.is_empty() {
            return PathBuf::from(env);
        }
    }
    let base = std::env::var("XDG_DATA_HOME")
        .ok()
        .filter(|s| !s.is_empty())
        .unwrap_or_else(|| {
            let home = std::env::var("HOME").unwrap_or_default();
            format!("{home}/.local/share")
        });
    PathBuf::from(base).join("side2")
}

fn default_trusted_release_keys_path(config_dir: &std::path::Path) -> PathBuf {
    if let Ok(env) = std::env::var("SIDE2_TRUSTED_RELEASE_KEYS") {
        if !env.is_empty() {
            return PathBuf::from(env);
        }
    }
    config_dir.join("trusted_release_keys.pub")
}

fn parse_auto_update_mode(raw: &str, name: &str) -> Result<String, String> {
    let low = raw.trim().to_ascii_lowercase();
    match low.as_str() {
        "off" | "0" | "false" | "no" => Ok("off".into()),
        "stage" => Ok("stage".into()),
        "apply" => Ok("apply".into()),
        _ => Err(format!("invalid {name} '{raw}' (expected off|stage|apply)")),
    }
}

pub struct DaemonConfig {
    pub socket_path: PathBuf,
    pub state_dir: PathBuf,
    pub use_holders: bool,
    pub allow_mcp_terminal_read: bool,
    pub reap: ReapConfig,
    pub ws_v2: WsV2Config,
    pub disable_ws_unix: bool,
    pub reboot: RebootRecoveryConfig,
    pub mesh_listen: String,
    pub auto_update_mode: String,
    pub update_channel: String,
    pub config_dir: PathBuf,
    pub release_root: PathBuf,
    pub trusted_release_keys_path: PathBuf,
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
        let mut reboot = RebootRecoveryConfig::default();
        if let Ok(v) = std::env::var("SIDE2_REBOOT_RECOVERY") {
            if let Ok(m) = parse_reboot_recovery_mode(&v, "SIDE2_REBOOT_RECOVERY") {
                reboot.mode = m;
            }
        }
        if let Ok(v) = std::env::var("SIDE2_REBOOT_RECOVERY_STAGGER_MS") {
            if let Ok(n) = parse_reboot_recovery_uint(&v, "SIDE2_REBOOT_RECOVERY_STAGGER_MS") {
                reboot.stagger_ms = n;
            }
        }
        if let Ok(v) = std::env::var("SIDE2_REBOOT_RECOVERY_MAX") {
            if let Ok(n) = parse_reboot_recovery_uint(&v, "SIDE2_REBOOT_RECOVERY_MAX") {
                reboot.max_auto = n as usize;
            }
        }
        let config_dir = default_config_dir();
        let release_root = default_release_root_dir();
        let trusted_release_keys_path = default_trusted_release_keys_path(&config_dir);
        let auto_update_mode = std::env::var("SIDE2_AUTO_UPDATE")
            .ok()
            .and_then(|v| parse_auto_update_mode(&v, "SIDE2_AUTO_UPDATE").ok())
            .unwrap_or_else(|| "stage".into());
        let update_channel = std::env::var("SIDE2_UPDATE_CHANNEL")
            .ok()
            .filter(|v| matches!(v.as_str(), "stable" | "canary"))
            .unwrap_or_else(|| "stable".into());
        Self {
            socket_path: default_socket(),
            state_dir: default_state(),
            use_holders,
            allow_mcp_terminal_read: false,
            reap,
            ws_v2: WsV2Config::default(),
            disable_ws_unix: false,
            reboot,
            mesh_listen: String::new(),
            auto_update_mode,
            update_channel,
            config_dir,
            release_root,
            trusted_release_keys_path,
        }
    }
}

struct Client {
    _socket: OwnedFd,
    cookie: u64,
    peer_pid: i32,
    caller: CallerContext,
    bound_session_id: SessionId,
    fleet_bound_peer: Option<String>,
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
    /// Start of the unread part of `incoming`. Requests are consumed by
    /// moving this, and the buffer is compacted once per read.
    incoming_pos: usize,
    outgoing: VecDeque<(Rc<Vec<u8>>, usize)>,
    transcripts: crate::transcript_blocks::TranscriptQueue,
    queued: usize,
    attached: BTreeSet<SessionId>,
    last_sent: BTreeMap<SessionId, Generation>,
    pending_frames: BTreeSet<SessionId>,
}

impl Client {
    fn new(socket: OwnedFd, cookie: u64) -> Self {
        let peer_pid = crate::unix_io::peer_cred(socket.as_raw_fd())
            .map(|(_, pid)| pid)
            .unwrap_or(0);
        Self {
            _socket: socket,
            cookie,
            peer_pid,
            // Only this user's processes reach the socket: the listener
            // checks peer credentials before a client is created.
            caller: CallerContext::local_peer(),
            bound_session_id: SessionId(0),
            fleet_bound_peer: None,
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
            incoming_pos: 0,
            outgoing: VecDeque::new(),
            transcripts: Default::default(),
            queued: 0,
            attached: BTreeSet::new(),
            last_sent: BTreeMap::new(),
            pending_frames: BTreeSet::new(),
        }
    }
}

pub(crate) struct PendingHolder {
    pub(crate) sock_path: PathBuf,
    pub(crate) error: String,
    pub(crate) next_retry_ms: u64,
    pub(crate) in_flight: bool,
}

pub(crate) struct PendingWsTranscriptLookup {
    pub(crate) client_fd: RawFd,
    pub(crate) client_id: u64,
    pub(crate) req_id: Value,
    pub(crate) sid: SessionId,
    pub(crate) from_epoch: u64,
    pub(crate) from_cursor: u64,
    pub(crate) limit: usize,
}

struct LaunchResult {
    sid: SessionId,
    cwd: String,
    sock_path: PathBuf,
    reply: ReplyTo,
    terminal: Result<HeldTerminal, Problem>,
}

struct ReconnectResult {
    sid: SessionId,
    terminal: Option<HeldTerminal>,
    reason: String,
    gone: bool,
    from_late: bool,
}

#[derive(Default)]
pub(crate) struct AgentProbeState {
    pub(crate) previous_state: AgentState,
    pub(crate) has_published: bool,
    pub(crate) published_state: AgentState,
    pub(crate) published_source: String,
    pub(crate) published_detail: String,
    pub(crate) published_harness: String,
    pub(crate) published_external_id: String,
    pub(crate) launch_cwd: String,
    pub(crate) created_ms: u64,
    pub(crate) process: ForegroundAgent,
    // Keep the last recognized agent across shell prompts and foreground tools.
    last_agent: Option<ForegroundAgent>,
    pub(crate) epoch: u64,
    pub(crate) direct: bool,
    pub(crate) screen_harness: String,
    screen_generation: Option<Generation>,
    // Classify once per rendered frame, including screens from older PTY holders.
    nanocoder_screen: Option<(Generation, NanocoderScreen)>,
    nanocoder_working_until: u64,
    pub(crate) discovered_harness: String,
    pub(crate) discovered_external_id: String,
    pub(crate) next_probe_ms: u64,
    pub(crate) next_lookup_ms: u64,
}

impl AgentProbeState {
    fn nanocoder_hook(report: &side2_proto::AgentReport) -> bool {
        report.source == "hook"
            && report.harness == "nanocoder"
            && report.external_session_id.is_empty()
            && report.seq == 0
            && matches!(
                report.state,
                AgentState::Working | AgentState::Idle | AgentState::Unknown
            )
    }

    // A missing process is not an exit signal. A shell, an editor or a
    // temporary /proc failure can all hide a still-running agent.
    fn observe_agent(&mut self, status: &AgentStatusUpdate, owned: bool) -> bool {
        let current = &self.process;
        if current.harness.is_empty() || current.start_time_ms == 0 {
            // Drop the active agent identity once we have positive evidence
            // that the agent process exited back to a live shell (or, for
            // Nanocoder, also when suspended to the shell). Never clear on a
            // failed /proc lookup or while a foreground tool borrows the PTY.
            let agent_gone = match &self.last_agent {
                Some(old) if old.harness == "nanocoder" => old.released_terminal(),
                Some(old) => old.has_exited(),
                None => self.epoch == 0 && status.harness == "nanocoder" && status.source == "hook",
            };
            if current.pid > 0 && current.harness.is_empty() && agent_gone {
                self.last_agent = None;
                self.epoch += 1;
                self.screen_harness.clear();
                self.discovered_harness.clear();
                self.discovered_external_id.clear();
                self.nanocoder_screen = None;
                self.nanocoder_working_until = 0;
                self.previous_state = AgentState::Unknown;
                return true;
            }
            return false;
        }
        let restarted = self.last_agent.as_ref().is_some_and(|old| {
            old.pid != current.pid
                || old.start_time_ms != current.start_time_ms
                || old.harness != current.harness
        });
        self.last_agent = Some(current.clone());
        if restarted {
            self.nanocoder_screen = None;
            self.nanocoder_working_until = 0;
        }
        let (harness, external) = if self.epoch != 0 || status.harness.is_empty() {
            (&self.discovered_harness, &self.discovered_external_id)
        } else {
            (&status.harness, &status.external_session_id)
        };
        let conflict = owned || current.ambiguous;
        let id = if conflict {
            ""
        } else {
            &current.external_session_id
        };
        let changed = restarted
            || ((self.epoch != 0 || !harness.is_empty()) && *harness != current.harness)
            || (conflict && (self.epoch == 0 || !external.is_empty()))
            || (!id.is_empty() && id != external && (self.epoch != 0 || !external.is_empty()));
        if !changed {
            if (!id.is_empty() || current.harness == "nanocoder") && self.epoch == 0 {
                self.discovered_harness.clone_from(&current.harness);
                self.discovered_external_id = id.to_owned();
            }
            return false;
        }
        self.epoch += 1;
        self.discovered_harness.clone_from(&current.harness);
        self.discovered_external_id = id.to_owned();
        self.next_lookup_ms = 0;
        self.previous_state = AgentState::Unknown;
        self.screen_harness.clear();
        true
    }
}

fn random_hex_16() -> String {
    let mut bytes = [0u8; 16];
    rand::rngs::OsRng.fill_bytes(&mut bytes);
    let mut out = String::with_capacity(32);
    for b in bytes {
        use std::fmt::Write;
        let _ = write!(&mut out, "{b:02x}");
    }
    out
}

fn local_hostname() -> String {
    let mut buf = [0u8; 256];
    if unsafe { libc::gethostname(buf.as_mut_ptr().cast::<libc::c_char>(), buf.len() - 1) } == 0 {
        let len = buf.iter().position(|&b| b == 0).unwrap_or(buf.len());
        if let Ok(s) = std::str::from_utf8(&buf[..len]) {
            let t = s.trim();
            if !t.is_empty() {
                return t.to_string();
            }
        }
    }
    "local".to_string()
}

pub(crate) enum TerminalInput {
    Bytes(Vec<u8>),
    Submit(Vec<u8>),
    Key(side2_proto::TerminalKeyEvent),
    Paste(Vec<u8>),
}

impl TerminalInput {
    fn len(&self) -> usize {
        match self {
            Self::Bytes(b) | Self::Submit(b) | Self::Paste(b) => b.len(),
            Self::Key(k) => k.utf8.0.len(),
        }
    }
}

/// What an IPC request acts on, for its audit entry, and the size of its
/// payload when it is terminal input.
fn ipc_audit_target(msg: &Message) -> (String, u64) {
    let session = |sid: SessionId| format!("session:{}", sid.0);
    match msg {
        Message::TerminalInputBytes(m) => (session(m.session_id), m.bytes.0.len() as u64),
        Message::TerminalKeyEvent(m) => (session(m.session_id), m.utf8.0.len() as u64),
        Message::TerminalPaste(m) => (session(m.session_id), m.utf8.0.len() as u64),
        Message::TerminalDetach(m) => (session(m.session_id), 0),
        Message::TerminalResize(m) => (session(m.session_id), 0),
        Message::TerminalClose(m) => (session(m.session_id), 0),
        Message::SpaceUpdate(m) => (format!("space:{}", m.space_id.0), 0),
        Message::SpaceDelete(m) => (format!("space:{}", m.space_id.0), 0),
        Message::SpaceSelect(m) => (format!("space:{}", m.space_id.0), 0),
        Message::TabCreate(m) => (format!("space:{}", m.space_id.0), 0),
        Message::TabUpdate(m) => (format!("tab:{}", m.tab_id.0), 0),
        Message::TabClose(m) => (format!("tab:{}", m.tab_id.0), 0),
        Message::TabSelect(m) => (format!("tab:{}", m.tab_id.0), 0),
        Message::FleetPeerUpsert(m) => (format!("peer:{}", m.spec.id), 0),
        Message::FleetPeerRemove(m) => (format!("peer:{}", m.id), 0),
        Message::FleetPeerReconnect(m) => (format!("peer:{}", m.id), 0),
        _ => (String::new(), 0),
    }
}

/// MCP tools that only read. Calls to the others are audited.
fn mcp_tool_reads_only(name: &str) -> bool {
    matches!(
        name,
        "side2_list_terminals"
            | "side2_terminal_read"
            | "side2_list_spaces"
            | "side2_fleet_status"
            | "side2_workspace_context"
            | "list_buffers"
    )
}

/// One entry of the IPC replay ring. The bytes are the ones first sent, so
/// a replay neither clones nor encodes the message again.
struct ReplayEvent {
    seq: u64,
    lifecycle: bool,
    config: bool,
    bytes: Rc<Vec<u8>>,
}

struct ContextJob {
    owner: u64,
    rid: RequestId,
    rpc_id: Value,
    session: SessionId,
    deadline: u64,
    child: std::process::Child,
    output: Vec<u8>,
}

/// A caller whose reply is held until its input has really been delivered.
pub(crate) struct SubmitWaiter {
    /// Cookie of the IPC client that made the MCP call.
    owner: u64,
    rid: RequestId,
    rpc_id: Value,
    /// Tool result to send once delivery succeeds.
    data: Value,
}

struct QueuedInput {
    input: TerminalInput,
    waiter: Option<SubmitWaiter>,
}

/// Text has been written and its Enter is due shortly. Agent TUIs need the
/// gap to take the text in before the Enter arrives.
struct PendingEnter {
    due: u64,
    /// Told the outcome when the Enter is sent or cannot be.
    waiter: Option<SubmitWaiter>,
    following: VecDeque<QueuedInput>,
}

/// Requests handled for one client before other ready clients get a turn.
const REQUESTS_PER_CLIENT_TURN: usize = 32;
/// WebSocket requests held for later turns, across all clients.
const WS_BACKLOG_MAX: usize = 4096;

const RECONNECT_RETRY_FIRST_MS: u64 = 250;
const RECONNECT_RETRY_MAX_MS: u64 = 5_000;

#[derive(Clone, Copy)]
struct ReconnectRetry {
    due_ms: u64,
    delay_ms: u64,
}

/// Delay before the next reconnect attempt, given the delay used last time.
fn next_reconnect_delay_ms(previous: Option<u64>) -> u64 {
    match previous {
        None => RECONNECT_RETRY_FIRST_MS,
        Some(ms) => ms.saturating_mul(2).min(RECONNECT_RETRY_MAX_MS),
    }
}

pub struct DaemonServer {
    pub(crate) id: DaemonId,
    pub(crate) loop_stats: LoopStats,
    pub(crate) boot_id: String,
    pub(crate) local_host: String,
    pub(crate) agent_issuer: String,
    pub(crate) socket_path: PathBuf,
    pub(crate) state_dir: PathBuf,
    pub(crate) use_holders: bool,
    reap: ReapConfig,
    resumes: resume::ResumeQueue,
    pub(crate) store: WorkspaceStore,
    pub(crate) auth: AuthStore,
    pub(crate) audit: AuditLog,
    pub(crate) host_identity: HostIdentity,
    pub(crate) known_peers: Option<Arc<KnownPeersStore>>,
    pub(crate) mesh_config: Option<Arc<MeshConfigStore>>,
    pub(crate) release_trust: Option<Arc<ReleaseTrustStore>>,
    pub(crate) release_cache: Option<Arc<ReleaseCache>>,
    pub(crate) unavailable: Vec<String>,
    pub(crate) current_exe_sha256: String,
    pub(crate) auto_update_mode: String,
    pub(crate) update_channel: String,
    pub(crate) release_root: PathBuf,
    pub(crate) trusted_release_keys_path: PathBuf,
    pub(crate) fleet: FleetMesh,
    pub(crate) mesh_server: Option<MeshServer>,
    pub(crate) activity: ActivityServer,
    pub(crate) pending_fleet_rpcs: BTreeMap<u64, PendingFleetRpc>,
    pub(crate) ws_peer_cookie_owner: BTreeMap<u64, (RawFd, u64, String)>,
    pub(crate) mesh_call: Option<MeshAsyncCall>,
    pub(crate) mcp: McpState,
    pub(crate) transcript_watcher: TranscriptWatcher,
    pub(crate) session_timestamps: BTreeMap<SessionId, TerminalTimestamps>,
    pub(crate) timestamps_dirty: bool,
    pub(crate) last_timestamps_flush_ms: u64,
    pub(crate) ws_v2: WsV2State,
    pub(crate) agent_dir: AgentDirectory,
    pub(crate) agent_profiles: BTreeMap<String, AgentProfile>,
    pub(crate) agent_ledger: Option<AgentLedger>,
    pub(crate) reboot_cfg: RebootRecoveryConfig,
    pub(crate) pending_recoveries: Vec<PendingSessionRecovery>,
    pub(crate) recovered_sessions: Vec<SessionRecoveryRecord>,
    pub(crate) failed_recoveries: Vec<SessionRecoveryRecord>,
    pub(crate) next_recovery_ms: u64,
    pub(crate) auto_recovered_count: usize,
    pub(crate) lookups: LookupQueue,
    pub(crate) images: crate::background::ImageQueue,
    pub(crate) ep: Epoll,
    signals: OwnedFd,
    listener: OwnedFd,
    wakeup_efd: OwnedFd,
    reconnect_tx: mpsc::Sender<ReconnectResult>,
    reconnect_rx: mpsc::Receiver<ReconnectResult>,
    launching: usize,
    launch_tx: mpsc::Sender<LaunchResult>,
    launch_rx: mpsc::Receiver<LaunchResult>,
    reconnecting: BTreeSet<SessionId>,
    reconnect_queue: VecDeque<SessionId>,
    /// Holders whose last reconnect failed transiently: when to try again,
    /// and the delay that was used (doubled on each further failure).
    reconnect_retry: BTreeMap<SessionId, ReconnectRetry>,
    /// IPC clients with complete requests still to handle.
    ipc_backlog: BTreeSet<RawFd>,
    /// WebSocket requests still to handle: descriptor, client and text.
    ws_backlog: VecDeque<(RawFd, u64, String)>,
    /// Audit entry of the IPC request being handled, written when it ends.
    ipc_audit: Option<AuditEntry>,
    /// Terminals a client has sent a signal to. See `ReapCandidate`.
    signalled_by_client: BTreeSet<SessionId>,
    running: bool,
    next_client_cookie: u64,
    clients: BTreeMap<RawFd, Client>,
    context_jobs: Vec<ContextJob>,
    pending_enters: BTreeMap<SessionId, PendingEnter>,
    pub(crate) terminals: BTreeMap<SessionId, HeldTerminal>,
    masters: BTreeMap<RawFd, SessionId>,
    pub(crate) late_holders: BTreeMap<SessionId, PendingHolder>,
    pub(crate) probes: BTreeMap<SessionId, AgentProbeState>,
    dead_since_ms: BTreeMap<SessionId, u64>,
    exited_local: BTreeMap<SessionId, TerminalExited>,
    next_event_seq: u64,
    /// Events a reconnecting IPC client can be sent again, already encoded.
    event_ring: VecDeque<ReplayEvent>,
    last_reap_ms: u64,
    last_probe_ms: u64,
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
        let auth = AuthStore::open(&abs_state)?;
        let audit = AuditLog::new(&abs_state, 0);
        let transcript_watcher = TranscriptWatcher::new();
        let session_timestamps = load_terminal_timestamps(&abs_state);
        let listener = bind_unix_listener(&abs_socket, 64)?;
        ep.add(listener.as_raw_fd(), epoll::EventFlags::IN)?;
        ep.add(signals.as_raw_fd(), epoll::EventFlags::IN)?;
        ep.add(wakeup_efd.as_raw_fd(), epoll::EventFlags::IN)?;
        if let Some(tfd) = transcript_watcher.raw_fd() {
            ep.add(tfd, epoll::EventFlags::IN)?;
        }

        let mut id_bytes = [0u8; 8];
        rand::rngs::OsRng.fill_bytes(&mut id_bytes);
        let mut did = u64::from_ne_bytes(id_bytes);
        if did == 0 {
            did = 1;
        }

        let mut ws_cfg = cfg.ws_v2;
        if cfg.disable_ws_unix {
            ws_cfg.ws_unix_path = None;
        } else if ws_cfg.ws_unix_path.is_none() {
            if let Some(parent) = abs_socket.parent() {
                ws_cfg.ws_unix_path = Some(parent.join("ws.sock"));
            }
        }
        // Env opt-in SIDE2_WS_V2_TLS_* activates ONLY when --ws-v2-listen is set.
        if !ws_cfg.tcp_listen_addr.is_empty() && ws_cfg.tls_listen_addr.is_empty() {
            if let Ok(addr) = std::env::var("SIDE2_WS_V2_TLS_LISTEN") {
                if !addr.is_empty() {
                    ws_cfg.tls_listen_addr = addr;
                    if ws_cfg.tls_cert_path.as_os_str().is_empty() {
                        if let Ok(c) = std::env::var("SIDE2_WS_V2_TLS_CERT") {
                            ws_cfg.tls_cert_path = PathBuf::from(c);
                        }
                    }
                    if ws_cfg.tls_key_path.as_os_str().is_empty() {
                        if let Ok(k) = std::env::var("SIDE2_WS_V2_TLS_KEY") {
                            ws_cfg.tls_key_path = PathBuf::from(k);
                        }
                    }
                }
            }
        }

        let ws_v2 = WsV2State::new(&ep, &ws_cfg)?;
        let boot_id = random_hex_16();
        let local_host = local_hostname();
        let host_identity = HostIdentity::load_or_create(&abs_state, &local_host)?;
        let agent_issuer = host_identity.fingerprint_hex.clone();

        // Optional-store isolation: damaged mesh/config/updates stores never block local sessions.
        let mut unavailable = Vec::new();
        let known_peers = match KnownPeersStore::open(&abs_state, &host_identity.fingerprint_hex) {
            Ok(s) => Some(Arc::new(s)),
            Err(e) => {
                unavailable.push("mesh".to_string());
                log_warn("server", &format!("disabled mesh: {e}"));
                None
            }
        };
        let mesh_config = match MeshConfigStore::open(&abs_state, &cfg.config_dir) {
            Ok(s) => Some(Arc::new(s)),
            Err(e) => {
                unavailable.push("config".to_string());
                log_warn("server", &format!("disabled config: {e}"));
                None
            }
        };
        let (release_trust, release_cache) = match ReleaseTrustStore::open(&abs_state).and_then(|t| {
            let c = ReleaseCache::new(&abs_state, DEFAULT_RELEASE_CACHE_MAX_BYTES)?;
            Ok((Arc::new(t), Arc::new(c)))
        }) {
            Ok((t, c)) => (Some(t), Some(c)),
            Err(e) => {
                unavailable.push("updates".to_string());
                log_warn("server", &format!("disabled updates: {e}"));
                (None, None)
            }
        };
        let mut current_exe_sha256 = String::new();
        if let Ok(exe) = fs::read_link("/proc/self/exe") {
            if let Ok(dig) = hash_file_streaming(&exe, MAX_RELEASE_BINARY_BYTES) {
                current_exe_sha256 = dig.sha256_hex;
                if let Some(rc) = release_cache.as_ref() {
                    let _ = rc.set_active_sha256(current_exe_sha256.clone());
                }
            }
        }

        let mut fleet = FleetMesh::new();
        fleet.load_default_config(&ep);
        fleet.start(&ep);

        let mesh_server =
            if let (Some(kp), false) = (known_peers.clone(), cfg.mesh_listen.is_empty()) {
                let stores = MeshServerStores {
                    release_cache: release_cache.clone(),
                    release_trust: release_trust.clone(),
                    mesh_config: mesh_config.clone(),
                    default_channel: cfg.update_channel.clone(),
                };
                Some(MeshServer::start(
                    &ep,
                    &cfg.mesh_listen,
                    host_identity.clone(),
                    kp,
                    local_host.clone(),
                    stores,
                )?)
            } else {
                None
            };

        let mut activity = ActivityServer::new(&abs_socket);
        activity.start(&ep);

        let mut agent_dir = AgentDirectory::new(ws_v2.epoch);
        agent_dir.workspace(store.workspace());
        let agent_profiles = load_agent_profiles(&abs_state).unwrap_or_default();
        let agent_ledger = AgentLedger::open(&abs_state).ok();

        let (reconnect_tx, reconnect_rx) = mpsc::channel();
        let (launch_tx, launch_rx) = mpsc::channel();
        let dead_since_ms = load_dead_timestamps(&abs_state);
        let images = crate::background::ImageQueue::new(&wakeup_efd, abs_state.clone())?;
        let mut srv = Self {
            id: DaemonId(did),
            loop_stats: LoopStats::new(),
            boot_id,
            local_host,
            agent_issuer,
            socket_path: abs_socket,
            state_dir: abs_state,
            use_holders: cfg.use_holders,
            reap: cfg.reap,
            resumes: Default::default(),
            store,
            auth,
            audit,
            host_identity,
            known_peers,
            mesh_config,
            release_trust,
            release_cache,
            unavailable,
            current_exe_sha256,
            auto_update_mode: cfg.auto_update_mode,
            update_channel: cfg.update_channel,
            release_root: cfg.release_root,
            trusted_release_keys_path: cfg.trusted_release_keys_path,
            fleet,
            mesh_server,
            activity,
            pending_fleet_rpcs: BTreeMap::new(),
            ws_peer_cookie_owner: BTreeMap::new(),
            mesh_call: None,
            mcp: McpState::new(cfg.allow_mcp_terminal_read),
            transcript_watcher,
            session_timestamps,
            timestamps_dirty: false,
            last_timestamps_flush_ms: 0,
            ws_v2,
            agent_dir,
            agent_profiles,
            agent_ledger,
            reboot_cfg: cfg.reboot,
            pending_recoveries: Vec::new(),
            recovered_sessions: Vec::new(),
            failed_recoveries: Vec::new(),
            next_recovery_ms: 0,
            auto_recovered_count: 0,
            lookups: LookupQueue::new(&wakeup_efd)?,
            images,
            ep,
            signals,
            listener,
            wakeup_efd,
            reconnect_tx,
            reconnect_rx,
            launching: 0,
            launch_tx,
            launch_rx,
            reconnecting: BTreeSet::new(),
            reconnect_queue: VecDeque::new(),
            reconnect_retry: BTreeMap::new(),
            ipc_backlog: BTreeSet::new(),
            ws_backlog: VecDeque::new(),
            ipc_audit: None,
            signalled_by_client: BTreeSet::new(),
            running: true,
            next_client_cookie: 1,
            clients: BTreeMap::new(),
            context_jobs: Vec::new(),
            pending_enters: BTreeMap::new(),
            terminals: BTreeMap::new(),
            masters: BTreeMap::new(),
            late_holders: BTreeMap::new(),
            probes: BTreeMap::new(),
            dead_since_ms,
            exited_local: BTreeMap::new(),
            next_event_seq: 0,
            event_ring: VecDeque::new(),
            last_reap_ms: 0,
            last_probe_ms: 0,
        };
        srv.recover_holders();
        srv.reconcile_dead();
        srv.init_reboot_recovery();
        let keep_ids: BTreeSet<SessionId> = srv
            .terminals
            .keys()
            .copied()
            .chain(srv.late_holders.keys().copied())
            .chain(srv.pending_recoveries.iter().map(|r| r.session_id))
            .collect();
        srv.timestamps_dirty |=
            reconcile_terminal_timestamps(&mut srv.session_timestamps, &keep_ids);
        srv.flush_terminal_timestamps(true);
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

    pub(crate) fn wakeup_efd_raw(&self) -> RawFd {
        self.wakeup_efd.as_raw_fd()
    }

    pub(crate) fn find_ipc_client_by_cookie(&self, cookie: u64) -> Option<RawFd> {
        self.clients
            .iter()
            .find(|(_, c)| c.cookie == cookie && !c.drop_flag)
            .map(|(&fd, _)| fd)
    }

    pub(crate) fn mark_ipc_client_drop(&mut self, fd: RawFd) {
        if let Some(c) = self.clients.get_mut(&fd) {
            c.drop_flag = true;
        }
    }

    pub(crate) fn ipc_client_count(&self) -> usize {
        self.clients.len()
    }

    pub(crate) fn holders_dir(&self) -> PathBuf {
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
            if !c.outgoing.is_empty() || !c.transcripts.is_empty() {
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

    pub(crate) fn enqueue_to(&mut self, fd: RawFd, blob: Rc<Vec<u8>>) {
        let Some(c) = self.clients.get_mut(&fd) else {
            return;
        };
        if c.drop_flag {
            return;
        }
        if c.caller.expires_at_ms != 0 && wall_now_ms() >= c.caller.expires_at_ms {
            c.drop_flag = true;
            return;
        }
        if blob.len() > QUEUE_LIMIT.saturating_sub(c.queued + c.transcripts.bytes()) {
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

    fn enqueue_reply(&mut self, fd: RawFd, request_id: RequestId, message: Message) {
        let message = match message {
            Message::TranscriptUpdate(update) => {
                let Some(c) = self.clients.get_mut(&fd) else {
                    return;
                };
                if c.capabilities & side2_proto::WIRE_CAP_TRANSCRIPT_BLOCKS != 0 {
                    let room = QUEUE_LIMIT.saturating_sub(c.queued + c.transcripts.bytes());
                    if c.drop_flag || !c.transcripts.push(request_id, update, room) {
                        c.drop_flag = true;
                        return;
                    }
                    self.arm_client_fd(fd);
                    return;
                }
                Message::TranscriptUpdate(update)
            }
            other => other,
        };
        if let Ok(raw) = encode(&Packet {
            request_id,
            message,
        }) {
            self.enqueue_to(fd, Rc::new(raw));
        }
    }

    fn should_replay_event(msg: &Message) -> bool {
        !matches!(
            msg,
            Message::TerminalFrame(_) | Message::CompactTerminalFrame(_)
        )
    }

    pub(crate) fn emit(&mut self, msg: Message, attached_filter: Option<SessionId>) {
        // The message is encoded once and shared: by every IPC client, by
        // the IPC replay ring, and (as the message) by the WebSocket ring.
        let blob = side2_proto::encode_message(RequestId(0), &msg).ok().map(Rc::new);
        let is_lifecycle = matches!(msg, Message::TerminalLifecycleEvent(_));
        let is_config = matches!(msg, Message::ConfigChanged(_));
        let msg = Rc::new(msg);
        let mut seq = 0u64;
        if Self::should_replay_event(&msg) {
            self.next_event_seq += 1;
            seq = self.next_event_seq;
            if let Some(bytes) = &blob {
                self.event_ring.push_back(ReplayEvent {
                    seq,
                    lifecycle: is_lifecycle,
                    config: is_config,
                    bytes: bytes.clone(),
                });
            }
            while self.event_ring.len() > MAX_EVENT_RING {
                self.event_ring.pop_front();
            }
            let ws_seq = self.ws_v2.record_event(msg.clone());
            self.ws_v2.broadcast_event(
                &self.ep,
                ws_seq,
                &msg,
                &self.local_host,
                self.store.workspace(),
                &self.mcp,
                Some(&self.session_timestamps),
            );
            self.agent_dir.event(&msg);
        }
        let Some(blob) = blob else {
            return;
        };
        let msg: &Message = &msg;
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
        let is_prompt_v2 = matches!(msg, Message::PromptV2Opened(_) | Message::PromptV2Result(_));
        let is_prompt_v1 = matches!(msg, Message::PromptOpened(_) | Message::PromptResult(_));
        let is_fleet = matches!(msg, Message::FleetPeerUpdated(_));

        let fds: Vec<RawFd> = self.clients.keys().copied().collect();
        for fd in fds {
            let (send, wants_seq) = {
                let Some(c) = self.clients.get(&fd) else {
                    continue;
                };
                let ok = c.ready
                    && !c.drop_flag
                    && !c.closing
                    && !c.bridge
                    && c.fleet_bound_peer.is_none()
                    && (!is_lifecycle || c.capabilities & WIRE_CAP_LIFECYCLE_EVENTS != 0)
                    && (!is_fleet || c.capabilities & WIRE_CAP_FLEET_MESH != 0)
                    && (!is_config || c.config_capable)
                    && (!is_prompt_v2 || c.capabilities & WIRE_CAP_PROMPT_V2 != 0)
                    && (!is_prompt_v1 || c.capabilities & WIRE_CAP_PROMPT_V2 == 0)
                    && attached_filter.is_none_or(|sid| c.attached.contains(&sid));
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
            Some(c) if c.ready && !c.bridge && !c.drop_flag && !c.closing => {
                (c.capabilities, c.config_capable)
            }
            _ => return,
        };
        if (caps & WIRE_CAP_EVENT_REPLAY) == 0 || resume_seq == 0 {
            return;
        }
        let mut last_sent_seq = resume_seq;
        let to_send: Vec<(u64, Rc<Vec<u8>>)> = self
            .event_ring
            .iter()
            .filter(|ev| ev.seq > resume_seq)
            .filter(|ev| !ev.lifecycle || (caps & WIRE_CAP_LIFECYCLE_EVENTS) != 0)
            .filter(|ev| !ev.config || config_capable)
            .map(|ev| (ev.seq, ev.bytes.clone()))
            .collect();
        for (seq, bytes) in to_send {
            self.enqueue_to(fd, bytes);
            if let Ok(raw) = encode(&Packet {
                request_id: RequestId(0),
                message: Message::EventSeqMarker(EventSeqMarker { seq }),
            }) {
                self.enqueue_to(fd, Rc::new(raw));
            }
            last_sent_seq = seq;
        }
        if let Some(back_seq) = self.event_ring.back().map(|ev| ev.seq) {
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

    pub(crate) fn note_terminal_activity(&mut self, sid: SessionId) {
        if sid.0 == 0 {
            return;
        }
        let now = wall_now_ms() as i64;
        if now <= 0 {
            return;
        }
        let ts = self.session_timestamps.entry(sid).or_default();
        if let Some(t) = self.terminals.get_mut(&sid) {
            if ts.created_at_ms <= 0 && t.created_at_ms > 0 {
                ts.created_at_ms = t.created_at_ms as i64;
            }
            ts.touch(now);
            if ts.created_at_ms > 0 {
                t.created_at_ms = ts.created_at_ms as u64;
            }
            t.last_activity_ms = ts.last_activity_ms as u64;
        } else {
            ts.touch(now);
        }
        self.timestamps_dirty = true;
    }

    pub(crate) fn flush_terminal_timestamps(&mut self, force: bool) {
        if !self.timestamps_dirty {
            return;
        }
        let now = steady_now_ms();
        if !force
            && self.last_timestamps_flush_ms > 0
            && now.saturating_sub(self.last_timestamps_flush_ms) < 10_000
        {
            return;
        }
        save_terminal_timestamps(&self.state_dir, &self.session_timestamps);
        self.timestamps_dirty = false;
        self.last_timestamps_flush_ms = now;
    }

    pub(crate) fn notify_frame(&mut self, sid: SessionId) {
        self.ws_v2.mark_terminal_dirty(sid);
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

    pub(crate) fn resolved_status(&mut self, sid: SessionId) -> Option<AgentStatusUpdate> {
        let base = self.terminals.get(&sid)?.current_agent_status().clone();
        self.resolved_status_with_override(sid, base)
    }

    fn resolved_status_with_override(
        &mut self,
        sid: SessionId,
        mut ag: AgentStatusUpdate,
    ) -> Option<AgentStatusUpdate> {
        let (is_held, alive, master_fd, local_pid, generation) = {
            let t = self.terminals.get(&sid)?;
            (
                t.is_held(),
                t.summary.alive,
                t.raw_fd(),
                t.local_pid(),
                t.current_screen().generation,
            )
        };
        if ag.source == "exec-shell"
            && ag.detail == "returned_to_shell"
            && ag.harness.is_empty()
            && ag.external_session_id.is_empty()
        {
            let probe = self.probes.entry(sid).or_default();
            probe.last_agent = None;
            probe.epoch += 1;
            probe.screen_harness.clear();
            probe.discovered_harness.clear();
            probe.discovered_external_id.clear();
            probe.nanocoder_screen = None;
            probe.nanocoder_working_until = 0;
            probe.previous_state = AgentState::Unknown;
            if let Some(t) = self.terminals.get_mut(&sid) {
                t.unread = false;
                t.attention = false;
                let _ = t.set_agent_identity("", "");
            }
            for path in self.ws_v2.retire_session_transcripts(sid.0) {
                self.transcript_watcher
                    .unwatch(WS_V2_TRANSCRIPT_COOKIE, &path);
            }
            ag.state = if alive {
                AgentState::Unknown
            } else {
                AgentState::Exited
            };
            ag.source = "unknown".into();
            ag.detail.clear();
            ag.seq = 0;
            return Some(ag);
        }
        let now = steady_now_ms();
        let probe = self.probes.entry(sid).or_default();
        if alive && now >= probe.next_probe_ms {
            probe.next_probe_ms = now + 200;
            let root = if is_held {
                master_fd.map(holder_pty_child).unwrap_or(-1)
            } else {
                local_pid
            };
            let proc_info = probe_foreground_agent(if is_held { None } else { master_fd }, root);
            let allow_exec_shell = self
                .terminals
                .get(&sid)
                .is_some_and(|t| t.supports_exec_shell_submit());
            let direct_pid = direct_agent_pid(root, &proc_info.harness, allow_exec_shell);
            probe.direct = proc_info.harness != "nanocoder"
                && direct_pid.is_some_and(|dp| proc_info.pid == dp);
            probe.process = proc_info;
            let id = probe.process.external_session_id.clone();
            // Do not recursively resolve other terminals while probing. Include
            // process-only owners which have neither a tab nor a hook yet.
            let owned = !id.is_empty()
                && (self
                    .store
                    .workspace()
                    .tabs
                    .iter()
                    .flat_map(|t| &t.nodes)
                    .any(|n| {
                        !n.is_split
                            && n.kind == PaneKind::Terminal
                            && n.session_id != sid
                            && n.keep.external_session_id == id
                    })
                    || self.terminals.iter().any(|(&other, t)| {
                        other != sid
                            && t.summary.alive
                            && (t.current_agent_status().external_session_id == id
                                || self
                                    .probes
                                    .get(&other)
                                    .is_some_and(|p| p.published_external_id == id))
                    }));
            let probe = self.probes.get_mut(&sid)?;
            if probe.observe_agent(&ag, owned) {
                let t = self.terminals.get_mut(&sid)?;
                t.unread = false;
                t.attention = false;
                let _ =
                    t.set_agent_identity(&probe.discovered_harness, &probe.discovered_external_id);
                ag = t.current_agent_status().clone();
                for path in self.ws_v2.retire_session_transcripts(sid.0) {
                    self.transcript_watcher
                        .unwatch(WS_V2_TRANSCRIPT_COOKIE, &path);
                }
            }
        }
        let probe = self.probes.get_mut(&sid)?;
        if alive && probe.process.harness == "nanocoder" {
            // Do this after resolving the process, centrally for both local
            // and held terminals. Existing holders may still report sticky
            // working hooks or a generic question from historical text.
            if ag.harness.is_empty() {
                ag.harness = "nanocoder".into();
            } else if ag.harness != "nanocoder" {
                ag = AgentStatusUpdate {
                    session_id: sid,
                    harness: "nanocoder".into(),
                    source: "process".into(),
                    ..Default::default()
                };
            }
            // Even an older holder's hook key is not a conversation ID.
            ag.external_session_id.clear();
            let activity = match probe.nanocoder_screen {
                Some((seen, activity)) if seen == generation => activity,
                _ => {
                    let activity =
                        NanocoderScreen::read(self.terminals.get(&sid)?.current_screen());
                    probe.nanocoder_screen = Some((generation, activity));
                    activity
                }
            };
            if !matches!(activity, NanocoderScreen::Ready | NanocoderScreen::Unknown) {
                // A visible spinner or dialog has taken over from the hint.
                probe.nanocoder_working_until = 0;
            }
            activity.apply(&mut ag, now < probe.nanocoder_working_until);
            return Some(ag);
        }
        // Holder replies may already be in flight, including from older holders.
        if probe.epoch != 0 {
            if ag.harness != probe.discovered_harness
                || ag.external_session_id != probe.discovered_external_id
                // On return to the shell the last TUI may still be on
                // screen, including old approvals detected by the holder.
                || (probe.discovered_harness.is_empty() && ag.source.starts_with("screen:"))
            {
                ag.harness.clone_from(&probe.discovered_harness);
                ag.external_session_id
                    .clone_from(&probe.discovered_external_id);
                ag.state = if alive {
                    AgentState::Unknown
                } else {
                    AgentState::Exited
                };
                ag.source = "process".into();
                ag.detail.clear();
                ag.seq = 0;
            }
            return Some(ag);
        }
        if ag.harness.is_empty()
            && probe.process.harness.is_empty()
            && probe.screen_generation != Some(generation)
        {
            let screen = self.terminals.get(&sid)?.current_screen();
            probe.screen_harness = visible_agent_harness(&frame_plain_lines(screen));
            probe.screen_generation = Some(generation);
        }
        if ag.harness.is_empty() {
            if !probe.process.harness.is_empty() {
                ag.harness = probe.process.harness.clone();
            } else if !probe.screen_harness.is_empty() {
                ag.harness = probe.screen_harness.clone();
            }
        }
        if ag.external_session_id.is_empty()
            && !probe.process.external_session_id.is_empty()
            && ag.harness == probe.process.harness
        {
            ag.external_session_id = probe.process.external_session_id.clone();
        }
        if ag.harness.is_empty() && !probe.discovered_harness.is_empty() {
            ag.harness = probe.discovered_harness.clone();
        }
        if ag.external_session_id.is_empty()
            && !probe.discovered_external_id.is_empty()
            && ag.harness == probe.discovered_harness
        {
            ag.external_session_id = probe.discovered_external_id.clone();
        }
        Some(ag)
    }

    fn probe_local_agents(&mut self) {
        let now = steady_now_ms();
        if self.last_probe_ms > 0 && now.saturating_sub(self.last_probe_ms) < 200 {
            return;
        }
        self.last_probe_ms = now;
        let sids: Vec<SessionId> = self
            .terminals
            .iter()
            .filter(|(_, t)| t.summary.alive)
            .map(|(&sid, _)| sid)
            .collect();
        for sid in sids {
            self.publish_agent(sid, true);
        }
    }

    pub(crate) fn publish_agent(
        &mut self,
        sid: SessionId,
        only_if_changed: bool,
    ) -> Option<AgentStatusUpdate> {
        self.publish_agent_with_turn(sid, only_if_changed, None, None)
    }

    fn publish_agent_with_turn(
        &mut self,
        sid: SessionId,
        only_if_changed: bool,
        turn: Option<&AgentTurnReport>,
        status_override: Option<AgentStatusUpdate>,
    ) -> Option<AgentStatusUpdate> {
        let exec_shell_clear = status_override
            .as_ref()
            .or_else(|| self.terminals.get(&sid).map(|t| t.current_agent_status()))
            .is_some_and(|st| {
                st.source == "exec-shell"
                    && st.detail == "returned_to_shell"
                    && st.harness.is_empty()
                    && st.external_session_id.is_empty()
            });
        let ag = match status_override {
            Some(ov) => self.resolved_status_with_override(sid, ov)?,
            None => self.resolved_status(sid)?,
        };
        let (alive, exit_status, old_unread, old_attention, supports_sub, supports_v2, has_fd) = {
            let t = self.terminals.get(&sid)?;
            (
                t.summary.alive,
                t.summary.exit_status,
                t.unread,
                t.attention,
                t.supports_submit(),
                t.supports_prompt_v2(),
                t.raw_fd().is_some(),
            )
        };

        // Background unambiguous transcript discovery for live agents without an ID yet.
        let now = steady_now_ms();
        let (cwd, should_lookup) = {
            let p = self.probes.entry(sid).or_default();
            let c = if !p.process.cwd.is_empty() {
                p.process.cwd.clone()
            } else {
                p.launch_cwd.clone()
            };
            let ok = alive
                && !ag.harness.is_empty()
                && ag.harness != "nanocoder"
                && ag.external_session_id.is_empty()
                && !c.is_empty()
                && now >= p.next_lookup_ms;
            if ok {
                p.next_lookup_ms = now + 5000;
            }
            (c, ok)
        };
        if should_lookup {
            let _ = self.queue_lookup(
                side2_proto::TranscriptFind {
                    session_id: sid,
                    harness: ag.harness.clone(),
                    cwd: cwd.clone(),
                    external_session_id: String::new(),
                },
                LookupClient::Probe,
            );
        }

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
        let direct = probe.direct;
        let switched = exec_shell_clear
            || (probe.epoch != 0
                && (!ag.harness.is_empty() || !probe.published_harness.is_empty()));
        let proc_harness = probe.process.harness.clone();

        let status_changed = !probe.has_published
            || ag.state != probe.published_state
            || ag.source != probe.published_source
            || ag.detail != probe.published_detail
            || ag.harness != probe.published_harness
            || ag.external_session_id != probe.published_external_id;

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

        // An empty identity after returning to the shell clears any kept
        // harness/external_session_id so reboot recovers a plain shell until
        // a new harness is launched.
        if switched || (!ag.harness.is_empty() && !ag.external_session_id.is_empty()) {
            let reg = TerminalSessionRegister {
                session_id: sid,
                harness: ag.harness.clone(),
                external_session_id: ag.external_session_id.clone(),
                cwd,
            };
            if let Ok(true) = self.store.register_terminal_session(&reg) {
                let ws = self.store.workspace().clone();
                self.emit(
                    Message::WorkspaceStateUpdated(WorkspaceStateUpdated { state: ws }),
                    None,
                );
            }
        }

        let ready = ag.state == AgentState::Idle
            && direct
            && proc_harness == ag.harness
            && supports_sub
            && has_fd
            && !question_pending(&ag)
            && empty_agent_prompt(
                self.terminals.get(&sid)?.current_screen(),
                &ag.harness,
                supports_v2,
            );
        if let Some(tr) = turn.filter(|tr| side2_vt::matches_report(&ag, &tr.report)) {
            self.agent_dir.status(&ag, ready, &tr.round_id, &tr.outcome);
        } else {
            self.agent_dir.status(&ag, ready, "", "");
        }

        if !only_if_changed || status_changed {
            self.note_terminal_activity(sid);
            let probe = self.probes.entry(sid).or_default();
            probe.has_published = true;
            probe.published_state = ag.state;
            probe.published_source = ag.source.clone();
            probe.published_detail = ag.detail.clone();
            probe.published_harness = ag.harness.clone();
            probe.published_external_id = ag.external_session_id.clone();
            self.emit(Message::AgentStatusUpdate(ag.clone()), None);
        }
        Some(ag)
    }

    pub(crate) fn record_terminal_live(&mut self, sid: SessionId) {
        if self.dead_since_ms.remove(&sid).is_some() {
            save_dead_timestamps(&self.state_dir, &self.dead_since_ms);
        }
    }

    fn record_terminal_dead(&mut self, sid: SessionId) {
        self.fail_pending_submit(sid, "terminal exited");
        if let std::collections::btree_map::Entry::Vacant(entry) = self.dead_since_ms.entry(sid) {
            entry.insert(wall_now_ms());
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
                signalled_by_client: false,
            })
            .collect();
        if reconcile_dead_timestamps(&mut self.dead_since_ms, &cands, wall_now_ms()) {
            save_dead_timestamps(&self.state_dir, &self.dead_since_ms);
        }
    }

    fn apply_pump_result(&mut self, sid: SessionId, res: PumpResult) {
        let mut status_changed = false;
        if res.frame_updated {
            self.note_terminal_activity(sid);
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
        if !res.agent_updates.is_empty() {
            for (upd, turn) in res.agent_updates {
                self.publish_agent_with_turn(sid, false, turn.as_deref(), Some(upd));
            }
        } else if res.agent_updated {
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

    pub(crate) fn send_rpc_replies(&mut self, sid: SessionId, replies: Vec<(ReplyTo, Message)>) {
        for (reply, mut msg) in replies {
            let (cfd, rid) = match reply {
                ReplyTo::LookupCwd {
                    fd,
                    cookie,
                    rid,
                    query,
                } => {
                    if self.live_ipc_client(fd, cookie) {
                        self.resume_lookup(fd, cookie, rid, *query, msg);
                    }
                    continue;
                }
                ReplyTo::McpRead { key, .. } => {
                    self.advance_mcp_terminal_read(key, msg);
                    continue;
                }
                ReplyTo::McpEdit(pending) => {
                    self.complete_mcp_edit(*pending, msg);
                    continue;
                }
                ReplyTo::Agent(pending) => {
                    self.complete_agent(*pending, msg);
                    continue;
                }
                ReplyTo::WebSocket(ws) => {
                    self.complete_ws_request(sid, ws, msg);
                    continue;
                }
                ReplyTo::Ipc { fd, cookie, rid } => {
                    if !self.live_ipc_client(fd, cookie) {
                        continue;
                    }
                    (fd, rid)
                }
            };
            if matches!(msg, Message::AgentStatusUpdate(_)) {
                if let Some(st) = self.resolved_status(sid) {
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

    pub(crate) fn emit_prompt_result(&mut self, res: PromptV2Result) {
        let v1 = downgrade_result_v1(&res);
        self.emit(Message::PromptV2Result(res), None);
        self.emit(Message::PromptResult(v1), None);
    }

    fn advance_mcp_terminal_read(&mut self, key: u64, mut prev: Message) {
        loop {
            let Some(r) = self.mcp.pending_reads.get(&key).cloned() else {
                return;
            };
            if steady_now_ms() >= r.deadline_ms {
                self.mcp.pending_reads.remove(&key);
                let resp = mcp_tool_error(&r.rpc_id, &Problem::io("holder rpc timeout"));
                if let Ok(raw) = encode(&Packet {
                    request_id: r.client_req_id,
                    message: Message::McpResponse(resp),
                }) {
                    self.enqueue_to(r.client_fd, Rc::new(raw));
                }
                return;
            }
            if let Message::ErrorResponse(err) = prev {
                self.mcp.pending_reads.remove(&key);
                let resp = mcp_tool_error(&r.rpc_id, &Problem::new(err.code, err.message));
                if let Ok(raw) = encode(&Packet {
                    request_id: r.client_req_id,
                    message: Message::McpResponse(resp),
                }) {
                    self.enqueue_to(r.client_fd, Rc::new(raw));
                }
                return;
            }
            if let Message::TerminalBlocks(blocks) = prev {
                self.mcp.pending_reads.remove(&key);
                let frame = self
                    .terminals
                    .get(&r.sid)
                    .map(|t| t.attach(Generation(0)));
                let resp = match frame {
                    Some(screen) => {
                        let visible: Vec<String> =
                            screen.changed.iter().map(row_text).collect();
                        let scroll: Vec<String> =
                            r.scrollback.iter().map(row_text).collect();
                        let cmds: Vec<Value> = blocks
                            .blocks
                            .iter()
                            .map(|b| {
                                json!({
                                    "complete": b.complete,
                                    "exit_code": if b.has_exit_code { json!(b.exit_code) } else { Value::Null },
                                    "row": b.command_row_hint,
                                })
                            })
                            .collect();
                        mcp_response(
                            &r.rpc_id,
                            mcp_tool_result(
                                json!({
                                    "session_id": r.sid.0,
                                    "visible_lines": visible,
                                    "scrollback": scroll,
                                    "blocks": cmds,
                                }),
                                false,
                            ),
                        )
                    }
                    None => mcp_tool_error(&r.rpc_id, &Problem::missing("unknown terminal")),
                };
                if let Ok(raw) = encode(&Packet {
                    request_id: r.client_req_id,
                    message: Message::McpResponse(resp),
                }) {
                    self.enqueue_to(r.client_fd, Rc::new(raw));
                }
                return;
            }

            let next_req = match (&prev, r.step) {
                (Message::Ack(_), McpReadStep::Start) => {
                    if let Some(entry) = self.mcp.pending_reads.get_mut(&key) {
                        entry.step = McpReadStep::Count;
                    }
                    Message::TerminalScrollbackRead(TerminalScrollbackRead {
                        session_id: r.sid,
                        start_row: 0,
                        max_rows: 1,
                    })
                }
                (Message::ScrollbackRows(rows), McpReadStep::Count) => {
                    let start = rows.total.saturating_sub(r.max_rows as u64) as u32;
                    if let Some(entry) = self.mcp.pending_reads.get_mut(&key) {
                        entry.step = McpReadStep::History;
                    }
                    Message::TerminalScrollbackRead(TerminalScrollbackRead {
                        session_id: r.sid,
                        start_row: start,
                        max_rows: r.max_rows,
                    })
                }
                (Message::ScrollbackRows(rows), McpReadStep::History) => {
                    if let Some(entry) = self.mcp.pending_reads.get_mut(&key) {
                        entry.scrollback = rows.rows.clone();
                        entry.step = McpReadStep::Blocks;
                    }
                    Message::TerminalBlocksRead(TerminalBlocksRead {
                        session_id: r.sid,
                        max_blocks: 64,
                    })
                }
                _ => {
                    self.mcp.pending_reads.remove(&key);
                    let resp =
                        mcp_tool_error(&r.rpc_id, &Problem::io("unexpected terminal response"));
                    if let Ok(raw) = encode(&Packet {
                        request_id: r.client_req_id,
                        message: Message::McpResponse(resp),
                    }) {
                        self.enqueue_to(r.client_fd, Rc::new(raw));
                    }
                    return;
                }
            };

            let is_held = self.terminals.get(&r.sid).is_some_and(|t| t.is_held());
            if is_held {
                let res = (|| -> Result<(), Problem> {
                    self.require_connection(r.sid)?;
                    let before_fd = self.terminals.get(&r.sid).and_then(|t| t.raw_fd());
                    let t = self
                        .terminals
                        .get_mut(&r.sid)
                        .ok_or_else(|| Problem::missing("unknown terminal"))?;
                    t.start_rpc(
                        next_req,
                        r.deadline_ms,
                        true,
                        ReplyTo::McpRead {
                            fd: r.client_fd,
                            key,
                        },
                    )?;
                    if t.raw_fd().is_none() {
                        if let Some(fd) = before_fd {
                            self.ep.delete(fd);
                            self.masters.remove(&fd);
                        }
                        self.schedule_reconnect_holder(r.sid);
                    } else {
                        self.arm_terminal_fd(r.sid);
                    }
                    Ok(())
                })();
                if let Err(e) = res {
                    self.mcp.pending_reads.remove(&key);
                    let resp = mcp_tool_error(&r.rpc_id, &e);
                    if let Ok(raw) = encode(&Packet {
                        request_id: r.client_req_id,
                        message: Message::McpResponse(resp),
                    }) {
                        self.enqueue_to(r.client_fd, Rc::new(raw));
                    }
                }
                return;
            }

            // Local in-process terminal: execute synchronously and continue loop.
            prev = match next_req {
                Message::TerminalScrollbackRead(req) => match self
                    .terminals
                    .get_mut(&r.sid)
                    .ok_or_else(|| Problem::missing("unknown terminal"))
                    .and_then(|t| t.history(&req))
                {
                    Ok(rows) => Message::ScrollbackRows(rows),
                    Err(e) => Message::ErrorResponse(ErrorResponse {
                        code: e.code,
                        message: e.message,
                    }),
                },
                Message::TerminalBlocksRead(req) => match self
                    .terminals
                    .get_mut(&r.sid)
                    .ok_or_else(|| Problem::missing("unknown terminal"))
                    .and_then(|t| t.blocks(req.max_blocks))
                {
                    Ok(b) => Message::TerminalBlocks(b),
                    Err(e) => Message::ErrorResponse(ErrorResponse {
                        code: e.code,
                        message: e.message,
                    }),
                },
                _ => Message::ErrorResponse(ErrorResponse {
                    code: ErrorCode::Io,
                    message: "unexpected local mcp read".into(),
                }),
            };
        }
    }

    fn workspace_context(
        id: &Value,
        session: SessionId,
        status: &[u8],
    ) -> side2_proto::McpResponse {
        mcp_response(
            id,
            mcp_tool_result(
                json!({
                    "window_id": 0, "focus": "", "buffer_id": 0, "session_id": session.0,
                    "path": "", "cursor_byte_offset": 0, "buffers": [], "diagnostics": [],
                    "git_status": std::str::from_utf8(status).unwrap_or("(non-UTF-8 paths)"),
                }),
                false,
            ),
        )
    }

    fn poll_context_jobs(&mut self, reaped: Option<i32>) {
        use std::io::Read;
        let now = steady_now_ms();
        for i in (0..self.context_jobs.len()).rev() {
            let fd = self.find_ipc_client_by_cookie(self.context_jobs[i].owner);
            let job = &mut self.context_jobs[i];
            let pid = job.child.id() as i32;
            if reaped.is_some() && reaped != Some(pid) {
                continue;
            }
            if let Some(pipe) = job.child.stdout.as_mut() {
                let _ = pipe
                    .take((8192 - job.output.len()) as u64)
                    .read_to_end(&mut job.output);
            }
            if reaped.is_none() {
                if fd.is_some() && now < job.deadline && job.output.len() < 8192 {
                    continue;
                }
                // This loop is the sole child reaper. The process group still
                // belongs to our unreaped child, including helper processes.
                unsafe {
                    libc::kill(-pid, libc::SIGKILL);
                }
            }
            let job = self.context_jobs.swap_remove(i);
            let Some(fd) = fd else { continue };
            let caller = &self.clients[&fd].caller;
            if caller.expires_at_ms != 0 && wall_now_ms() >= caller.expires_at_ms {
                self.mark_ipc_client_drop(fd);
                continue;
            }
            let response = Self::workspace_context(&job.rpc_id, job.session, &job.output);
            if let Ok(raw) = encode(&Packet {
                request_id: job.rid,
                message: Message::McpResponse(response),
            }) {
                self.enqueue_to(fd, Rc::new(raw));
            }
        }
    }

    fn handle_mcp_request(&mut self, cfd: RawFd, rid: RequestId, wire: String) {
        let (owner, caller_sid, mut caller) = match self.clients.get(&cfd) {
            Some(c) => (c.cookie, c.bound_session_id, c.caller.clone()),
            None => return,
        };
        // Peer-forwarded requests use a normal IPC client rather than a
        // dedicated bridge. Apply the destination's MCP policy to both.
        if caller.auth_kind == "uds_peercred" {
            if let Ok(scopes) = std::env::var("SIDE2_MCP_DEFAULT_SCOPES") {
                if !scopes.trim().is_empty() {
                    caller.scopes &= side2_core::parse_scopes(&scopes);
                }
            }
        }
        if caller.expires_at_ms != 0 && wall_now_ms() >= caller.expires_at_ms {
            self.mark_ipc_client_drop(cfd);
            return;
        }
        let reply_msg = |srv: &mut Self, msg: Message| {
            if let Ok(raw) = encode(&Packet {
                request_id: rid,
                message: msg,
            }) {
                srv.enqueue_to(cfd, Rc::new(raw));
            }
        };

        let j: Value = match serde_json::from_str(&wire) {
            Ok(v) => v,
            Err(_) => {
                reply_msg(
                    self,
                    Message::McpResponse(mcp_error(&Value::Null, -32700, "Parse error")),
                );
                return;
            }
        };
        let Some(obj) = j.as_object() else {
            reply_msg(
                self,
                Message::McpResponse(mcp_error(&Value::Null, -32600, "Invalid Request")),
            );
            return;
        };
        if obj.get("jsonrpc").and_then(|v| v.as_str()) != Some("2.0") || !obj.contains_key("method")
        {
            reply_msg(
                self,
                Message::McpResponse(mcp_error(&Value::Null, -32600, "Invalid Request")),
            );
            return;
        }
        let method = obj.get("method").and_then(|v| v.as_str()).unwrap_or("");
        let params = obj.get("params").cloned().unwrap_or_else(|| json!({}));

        // JSON-RPC notifications (no "id")
        if !obj.contains_key("id") {
            if method == "notifications/cancelled" {
                if let Some(req_id) = params.get("requestId") {
                    let (cancelled_read, cancelled_prompt) = self.mcp.cancel_request(owner, req_id);
                    if let Some((rfd, rrid, resp)) = cancelled_read {
                        if let Ok(raw) = encode(&Packet {
                            request_id: rrid,
                            message: Message::McpResponse(resp),
                        }) {
                            self.enqueue_to(rfd, Rc::new(raw));
                        }
                    }
                    if let Some((pres, pfd, prid, resp)) = cancelled_prompt {
                        self.emit_prompt_result(pres);
                        if let Ok(raw) = encode(&Packet {
                            request_id: prid,
                            message: Message::McpResponse(resp),
                        }) {
                            self.enqueue_to(pfd, Rc::new(raw));
                        }
                    }
                }
            }
            reply_msg(self, Message::Ack(Ack {}));
            return;
        }

        let rpc_id = obj.get("id").cloned().unwrap_or(Value::Null);
        match method {
            "initialize" => {
                let ver = params
                    .get("protocolVersion")
                    .and_then(|v| v.as_str())
                    .filter(|v| matches!(*v, "2024-11-05" | "2025-03-26" | "2025-06-18"))
                    .unwrap_or("2025-06-18");
                reply_msg(
                    self,
                    Message::McpResponse(mcp_response(
                        &rpc_id,
                        json!({
                            "protocolVersion": ver,
                            "serverInfo": {"name": "side2d", "version": "1"},
                            "capabilities": {
                                "tools": {"listChanged": true},
                                "resources": {}
                            }
                        }),
                    )),
                );
            }
            "ping" => {
                reply_msg(self, Message::McpResponse(mcp_response(&rpc_id, json!({}))));
            }
            "tools/list" => {
                reply_msg(
                    self,
                    Message::McpResponse(mcp_response(&rpc_id, json!({"tools": mcp_tools_list()}))),
                );
            }
            "resources/list" => {
                reply_msg(
                    self,
                    Message::McpResponse(mcp_response(
                        &rpc_id,
                        json!({"resources": mcp_resources_list()}),
                    )),
                );
            }
            "resources/read" => {
                let uri = params.get("uri").and_then(|v| v.as_str()).unwrap_or("");
                let body = if uri == "side2://workspace/buffers" {
                    if !has_scopes(&caller, Scope::BUFFER_READ) {
                        reply_msg(
                            self,
                            Message::McpResponse(mcp_error(&rpc_id, -32003, "permission_denied")),
                        );
                        return;
                    }
                    json!({"buffers": []})
                } else if uri == "side2://fleet/mcp-directory" {
                    match self.fleet_directory_json(&caller) {
                        Ok(v) => v,
                        Err(e) => {
                            reply_msg(
                                self,
                                Message::McpResponse(mcp_error(&rpc_id, -32003, &e.message)),
                            );
                            return;
                        }
                    }
                } else {
                    reply_msg(
                        self,
                        Message::McpResponse(mcp_error(&rpc_id, -32602, "unknown resource uri")),
                    );
                    return;
                };
                reply_msg(
                    self,
                    Message::McpResponse(mcp_response(
                        &rpc_id,
                        json!({
                            "contents": [{
                                "uri": uri,
                                "mimeType": "application/json",
                                "text": body.to_string(),
                            }]
                        }),
                    )),
                );
            }
            "tools/call" => {
                let name = params.get("name").and_then(|v| v.as_str()).unwrap_or("");
                let args = params.get("arguments").cloned().unwrap_or_else(|| json!({}));
                self.handle_mcp_tool_call(cfd, rid, owner, caller_sid, caller, rpc_id, name, args);
            }
            _ => {
                reply_msg(
                    self,
                    Message::McpResponse(mcp_error(&rpc_id, -32601, "Method not found")),
                );
            }
        }
    }

    #[allow(clippy::too_many_arguments)]
    fn handle_mcp_tool_call(
        &mut self,
        cfd: RawFd,
        rid: RequestId,
        owner: u64,
        caller_sid: SessionId,
        caller: CallerContext,
        rpc_id: Value,
        name: &str,
        args: Value,
    ) {
        let audit_base = (!mcp_tool_reads_only(name)).then(|| AuditEntry {
            ts_ms: wall_now_ms(),
            principal: caller.principal.clone(),
            token_id: caller.token_id.clone(),
            host: match args.get("host").and_then(Value::as_str).map(str::trim) {
                Some(h) if !h.is_empty() => h.to_string(),
                _ => "local".into(),
            },
            op: format!("mcp.{name}"),
            scope: "mcp".into(),
            target: args
                .get("session_id")
                .and_then(|v| v.as_u64().or_else(|| v.as_str()?.parse().ok()))
                .map(|sid| format!("session:{sid}"))
                .unwrap_or_default(),
            decision: "allow".into(),
            outcome: "ok".into(),
            bytes: 0,
        });
        let send_resp = |srv: &mut Self, resp: side2_proto::McpResponse| {
            if let Some(base) = &audit_base {
                let failed = resp.json.contains("\"isError\":true") || resp.json.contains("\"error\":");
                let denied = resp.json.contains("permission_denied");
                srv.audit.record(&AuditEntry {
                    decision: if denied { "deny" } else { "allow" }.into(),
                    outcome: match (denied, failed) {
                        (true, _) => "permission_denied",
                        (false, true) => "error",
                        (false, false) => "ok",
                    }
                    .into(),
                    ..base.clone()
                });
            }
            if let Ok(raw) = encode(&Packet {
                request_id: rid,
                message: Message::McpResponse(resp),
            }) {
                srv.enqueue_to(cfd, Rc::new(raw));
            }
        };

        let host = match args.get("host") {
            None | Some(Value::Null) => "",
            Some(Value::String(s)) => s.trim(),
            _ => {
                send_resp(
                    self,
                    mcp_tool_error(&rpc_id, &Problem::invalid("host must be a string")),
                );
                return;
            }
        };
        if !host.is_empty()
            && !["local", "localhost", &self.local_host]
                .iter()
                .any(|h| h.eq_ignore_ascii_case(host))
        {
            let routed = (|| -> Result<(), Problem> {
                let required = match name {
                    "side2_list_terminals" => Scope::TERM_META,
                    "side2_terminal_read" => Scope::TERM_READ,
                    "side2_terminal_send" => Scope::TERM_WRITE,
                    "side2_list_spaces" => Scope::WORKSPACE_READ,
                    "side2_fleet_status" => Scope::FLEET_READ,
                    "side2_rename_terminal" | "side2_register_session" => Scope::WORKSPACE_WRITE,
                    "side2_create_space" if args["template"] == "none" => Scope::WORKSPACE_WRITE,
                    "side2_close_tab" if args["terminate_terminals"] == false => Scope::WORKSPACE_WRITE,
                    "side2_close_pane" if args["terminate_terminal"] == false => Scope::WORKSPACE_WRITE,
                    "side2_create_space" | "side2_create_tab" | "side2_add_shell"
                    | "side2_split_pane" | "side2_close_tab" | "side2_close_pane" => {
                        Scope::WORKSPACE_WRITE | Scope::TERM_LIFECYCLE
                    }
                    _ => return Err(Problem::invalid("tool does not support host routing")),
                };
                if caller.resource_scoped()
                    || !has_scopes(&caller, Scope::FLEET_ROUTE | required)
                    || (name == "side2_terminal_read" && !self.mcp.allow_terminal_read)
                {
                    return Err(Problem::invalid(
                        "permission_denied: fleet tool outside grant",
                    ));
                }
                let peers = self.fleet.list_peers();
                let peer = peers
                    .iter()
                    .find(|p| p.id == host)
                    .or_else(|| {
                        let mut matches = peers.iter().filter(|p| {
                            p.id.eq_ignore_ascii_case(host) || p.label.eq_ignore_ascii_case(host)
                        });
                        let first = matches.next()?;
                        matches.next().is_none().then_some(first)
                    })
                    .ok_or_else(|| Problem::missing("unknown fleet host or ambiguous label"))?;
                enforce_resource(&caller, &peer.id, None, None)?;
                // A pre-fix Rust peer ignores detach flags and would kill the
                // session. Never forward a request it could silently reinterpret.
                if peer.capabilities & side2_proto::WIRE_CAP_MCP_WORKSPACE == 0
                    && crate::mcp_edits::needs_workspace_capability(name, &args)
                {
                    return Err(Problem::invalid("peer lacks MCP workspace option support"));
                }
                let mut forwarded = args.clone();
                if let Some(o) = forwarded.as_object_mut() {
                    o.remove("host");
                }
                let request = json!({"jsonrpc":"2.0", "id":1, "method":"tools/call",
                    "params":{"name":name, "arguments":forwarded}});
                let key = self.fleet.call_peer(
                    &self.ep,
                    &peer.id,
                    Message::McpRequest(side2_proto::McpRequest {
                        json: request.to_string(),
                    }),
                    15_000,
                )?;
                self.pending_fleet_rpcs.insert(
                    key,
                    PendingFleetRpc::Mcp {
                        owner,
                        rid,
                        rpc_id: rpc_id.clone(),
                        host: peer.id.clone(),
                    },
                );
                self.drain_fleet_actions();
                Ok(())
            })();
            if let Err(e) = routed {
                send_resp(self, mcp_tool_error(&rpc_id, &e));
            }
            return;
        }
        if name != "side2_fleet_status" && !allows_host(&caller, &self.local_host) {
            send_resp(
                self,
                mcp_tool_error(
                    &rpc_id,
                    &Problem::invalid("permission_denied: local host outside grant"),
                ),
            );
            return;
        }

        if name == "side2_ask_user" {
            if !has_scopes(&caller, Scope::PROMPT_READ)
                && !has_scopes(&caller, Scope::PROMPT_ANSWER)
                && !has_scopes(&caller, Scope::TERM_WRITE)
            {
                send_resp(
                    self,
                    mcp_tool_error(
                        &rpc_id,
                        &Problem::invalid("permission_denied: side2_ask_user requires prompt scope"),
                    ),
                );
                return;
            }
            let explicit_sid = args
                .get("session_id")
                .and_then(|v| {
                    v.as_u64()
                        .or_else(|| v.as_str().and_then(|s| s.parse().ok()))
                })
                .unwrap_or(0);
            let ext_id = args
                .get("external_session_id")
                .or_else(|| args.get("thread_id"))
                .and_then(|v| v.as_str())
                .unwrap_or("")
                .trim()
                .to_string();
            let harness = args
                .get("harness")
                .and_then(|v| v.as_str())
                .unwrap_or("")
                .trim()
                .to_string();
            let peer_pid = self.clients.get(&cfd).map(|c| c.peer_pid).unwrap_or(0);
            let shared_codex_daemon = is_shared_codex_daemon_mcp_client(peer_pid);
            let sid = if explicit_sid != 0 {
                SessionId(explicit_sid)
            } else if !ext_id.is_empty() {
                let resolved =
                    self.resolve_session_by_external_id(&caller, SessionId(0), &harness, &ext_id);
                if resolved.0 != 0 {
                    resolved
                } else if shared_codex_daemon {
                    send_resp(
                        self,
                        mcp_tool_error(
                            &rpc_id,
                            &Problem::missing(format!(
                                "unknown external_session_id/thread_id: {ext_id}"
                            )),
                        ),
                    );
                    return;
                } else {
                    caller_sid
                }
            } else if shared_codex_daemon && self.alive_codex_session_count() > 1 {
                send_resp(
                    self,
                    mcp_tool_error(
                        &rpc_id,
                        &Problem::invalid(
                            "ambiguous_session: MCP client is hosted by a shared codex app-server daemon while multiple Codex sessions are active, so inherited SIDE2_SESSION_ID cannot identify the calling agent. Retry side2_ask_user with external_session_id (or thread_id) or explicit session_id, or restart Codex with --no-daemon.",
                        ),
                    ),
                );
                return;
            } else {
                caller_sid
            };
            if sid.0 != 0 && !self.terminals.contains_key(&sid) {
                send_resp(self, mcp_tool_error(&rpc_id, &Problem::missing("unknown session")));
                return;
            }
            if sid.0 != 0 && caller.resource_scoped() {
                let sp = find_session_space_id(self.store.workspace(), sid);
                if let Err(e) = enforce_resource(&caller, &self.local_host, sp, Some(sid.0)) {
                    send_resp(self, mcp_tool_error(&rpc_id, &e));
                    return;
                }
            }
            if self.mcp.pending_prompts.len() >= 64 {
                send_resp(
                    self,
                    mcp_tool_error(&rpc_id, &Problem::invalid("too many pending prompts")),
                );
                return;
            }
            let pid = self.mcp.next_prompt + 1;
            let epoch = self.mcp.epoch + 1;
            match parse_prompt_v2_opened(self.id, sid, pid, epoch, &args, &caller) {
                Ok(opened) => {
                    self.mcp.next_prompt = pid;
                    self.mcp.epoch = epoch;
                    let v1 = downgrade_prompt_v1(&opened);
                    self.mcp.pending_prompts.insert(
                        pid,
                        PendingPrompt {
                            prompt: opened.clone(),
                            owner,
                            client_fd: cfd,
                            client_req_id: rid,
                            rpc_id,
                        },
                    );
                    self.emit(Message::PromptV2Opened(opened), None);
                    self.emit(Message::PromptOpened(v1), None);
                }
                Err(e) => send_resp(self, mcp_tool_error(&rpc_id, &e)),
            }
            return;
        }

        if name == "side2_workspace_context" {
            if !has_scopes(&caller, Scope::WORKSPACE_READ) || caller.resource_scoped() {
                send_resp(self, mcp_tool_error(&rpc_id,
                    &Problem::invalid("permission_denied: workspace context requires unrestricted workspace:read")));
            } else if self.context_jobs.len() >= 4 {
                send_resp(
                    self,
                    mcp_tool_error(&rpc_id, &Problem::limit("workspace context busy")),
                );
            } else {
                use std::os::unix::process::CommandExt;
                use std::process::{Command, Stdio};
                // Keep git off the reactor. The normal SIGCHLD handler reaps it.
                let child = Command::new("git")
                    .args([
                        "--no-optional-locks",
                        "status",
                        "--porcelain=v1",
                        "--untracked-files=normal",
                    ])
                    .stdin(Stdio::null())
                    .stderr(Stdio::null())
                    .stdout(Stdio::piped())
                    .process_group(0)
                    .spawn();
                match child {
                    Ok(child)
                        if child.stdout.as_ref().is_some_and(|pipe| {
                            crate::unix_io::set_nonblock(pipe.as_raw_fd()).is_ok()
                        }) =>
                    {
                        self.context_jobs.push(ContextJob {
                            owner,
                            rid,
                            rpc_id,
                            session: caller_sid,
                            child,
                            deadline: steady_now_ms() + 500,
                            output: Vec::new(),
                        });
                    }
                    other => {
                        if let Ok(mut child) = other {
                            let _ = child.kill();
                        }
                        send_resp(self, Self::workspace_context(&rpc_id, caller_sid, &[]));
                    }
                }
            }
            return;
        }

        if name == "side2_terminal_read" {
            if !has_scopes(&caller, Scope::TERM_READ) {
                send_resp(
                    self,
                    mcp_tool_error(&rpc_id, &Problem::invalid("permission_denied: missing term:read")),
                );
                return;
            }
            if !self.mcp.allow_terminal_read {
                send_resp(
                    self,
                    mcp_tool_error(
                        &rpc_id,
                        &Problem::invalid("permission_denied: terminal read disabled by daemon"),
                    ),
                );
                return;
            }
            let Some(sid_raw) = args.get("session_id").and_then(|v| v.as_u64()) else {
                send_resp(self, mcp_tool_error(&rpc_id, &Problem::invalid("missing session_id")));
                return;
            };
            let sid = SessionId(sid_raw);
            let sp = self.session_space_id(sid);
            if !allows_session(&caller, sid.0, sp) {
                send_resp(
                    self,
                    mcp_tool_error(
                        &rpc_id,
                        &Problem::invalid("permission_denied: session not allowed"),
                    ),
                );
                return;
            }
            if !self.terminals.contains_key(&sid) {
                send_resp(self, mcp_tool_error(&rpc_id, &Problem::missing("unknown terminal")));
                return;
            }
            let max_rows = args
                .get("max_rows")
                .and_then(|v| v.as_u64())
                .map(|v| (v as u32).clamp(1, 128))
                .unwrap_or(32);
            if self.mcp.pending_reads.len() >= 128 {
                send_resp(
                    self,
                    mcp_tool_error(&rpc_id, &Problem::limit("too many pending terminal reads")),
                );
                return;
            }
            self.mcp.next_read += 1;
            let key = self.mcp.next_read;
            self.mcp.pending_reads.insert(
                key,
                PendingTerminalRead {
                    owner,
                    client_fd: cfd,
                    client_req_id: rid,
                    rpc_id,
                    deadline_ms: steady_now_ms() + 2500,
                    sid,
                    max_rows,
                    step: McpReadStep::Start,
                    scrollback: Vec::new(),
                },
            );
            self.advance_mcp_terminal_read(key, Message::Ack(Ack {}));
            return;
        }

        if matches!(name, "side2_create_space" | "side2_create_tab" | "side2_add_shell" | "side2_split_pane") {
            match self.start_mcp_edit(owner, rid, rpc_id.clone(), &caller, caller_sid, name, &args) {
                Ok(Some(data)) => send_resp(self, mcp_response(&rpc_id, mcp_tool_result(data, false))),
                Ok(None) => {} // Completion follows the holder handshake.
                Err(e) => send_resp(self, mcp_tool_error(&rpc_id, &e)),
            }
            return;
        }

        let mut reply_deferred = false;
        let res: Result<Value, Problem> = (|| match name {
            "side2_fleet_status" => self.fleet_directory_json(&caller),
            "list_buffers" => {
                if !has_scopes(&caller, Scope::BUFFER_READ) {
                    return Err(Problem::invalid("permission_denied: list_buffers requires buffer:read"));
                }
                Ok(json!({"buffers": []}))
            }
            "side2_propose_edit" => {
                if !has_scopes(&caller, Scope::BUFFER_PROPOSE) {
                    return Err(Problem::invalid(
                        "permission_denied: side2_propose_edit requires buffer:propose",
                    ));
                }
                Err(Problem::invalid("editor subsystem removed in Rust side2d"))
            }
            "side2_read_buffer" | "side2_navigate" | "side2_annotate" => {
                Err(Problem::invalid("editor subsystem removed in Rust side2d"))
            }
            "side2_list_terminals" => {
                if !has_scopes(&caller, Scope::TERM_META) && !has_scopes(&caller, Scope::TERM_READ) {
                    return Err(Problem::invalid(
                        "permission_denied: side2_list_terminals requires term:meta",
                    ));
                }
                Ok(self.mcp_list_terminals(&caller))
            }
            "side2_terminal_send" => {
                if !has_scopes(&caller, Scope::TERM_WRITE) {
                    return Err(Problem::invalid(
                        "permission_denied: side2_terminal_send requires term:write",
                    ));
                }
                let sid = SessionId(
                    args.get("session_id")
                        .and_then(|v| v.as_u64())
                        .ok_or_else(|| Problem::invalid("missing session_id"))?,
                );
                let sp = self.session_space_id(sid);
                if !allows_session(&caller, sid.0, sp) {
                    return Err(Problem::invalid("permission_denied: session not allowed"));
                }
                let text = args
                    .get("text")
                    .and_then(|v| v.as_str())
                    .ok_or_else(|| Problem::invalid("missing text"))?;
                let submit = args.get("submit").and_then(|v| v.as_bool()).unwrap_or(false);
                let safe = args.get("safe").and_then(|v| v.as_bool()).unwrap_or(false);
                if text.len() > 65536 {
                    return Err(Problem::invalid("oversized terminal text"));
                }
                if safe && args.get("force").and_then(Value::as_bool) != Some(true) {
                    let ag = self
                        .resolved_status(sid)
                        .ok_or_else(|| Problem::missing("unknown terminal"))?;
                    if matches!(
                        ag.state,
                        AgentState::Blocked | AgentState::Unknown | AgentState::Exited
                    ) {
                        return Err(Problem::invalid(format!(
                            "refusing safe send to unavailable session {}",
                            sid.0
                        )));
                    }
                }
                let append = submit && !text.ends_with('\r');
                let sent = text.len() + usize::from(append);
                let bytes = text.as_bytes().to_vec();
                // The reply waits for delivery: a submit's Enter is sent a
                // little after its text, and either can queue behind an
                // earlier submit to the same terminal.
                let waiter = SubmitWaiter {
                    owner,
                    rid,
                    rpc_id: rpc_id.clone(),
                    data: json!({
                        "session_id": sid.0,
                        "bytes_sent": sent,
                        "submitted": submit,
                    }),
                };
                let input = if append {
                    TerminalInput::Submit(bytes)
                } else {
                    TerminalInput::Bytes(bytes)
                };
                match self.terminal_input_for(sid, input, Some(waiter)) {
                    Ok(Some(done)) => Ok(done.data),
                    Ok(None) => {
                        reply_deferred = true;
                        Ok(Value::Null)
                    }
                    Err((e, _)) => Err(e),
                }
            }
            "side2_register_session" => {
                if !has_scopes(&caller, Scope::WORKSPACE_WRITE) {
                    return Err(Problem::invalid(
                        "permission_denied: side2_register_session requires workspace:write",
                    ));
                }
                // Never default to the focused session of another user or
                // daemon. The bridge binds the owning session during Hello.
                let sid = match args.get("session_id") {
                    None if caller_sid.0 != 0 => caller_sid,
                    Some(v) => SessionId(
                        v.as_u64()
                            .filter(|id| *id != 0)
                            .ok_or_else(|| Problem::invalid("invalid session_id"))?,
                    ),
                    _ => return Err(Problem::invalid("missing session_id")),
                };
                let sp = self.session_space_id(sid);
                if !allows_session(&caller, sid.0, sp) {
                    return Err(Problem::invalid("permission_denied: session not allowed"));
                }
                let harness = args
                    .get("harness")
                    .and_then(|v| v.as_str())
                    .ok_or_else(|| Problem::invalid("missing harness"))?
                    .to_string();
                let ext = args
                    .get("external_session_id")
                    .and_then(|v| v.as_str())
                    .ok_or_else(|| Problem::invalid("missing external_session_id"))?
                    .to_string();
                let cwd = args
                    .get("cwd")
                    .and_then(|v| v.as_str())
                    .unwrap_or("")
                    .to_string();
                let reg = TerminalSessionRegister {
                    session_id: sid,
                    harness: harness.clone(),
                    external_session_id: ext.clone(),
                    cwd: cwd.clone(),
                };
                self.register_agent(&reg)?;
                Ok(json!({
                    "session_id": sid.0,
                    "harness": harness,
                    "external_session_id": ext,
                    "cwd": cwd,
                }))
            }
            "side2_list_spaces" => {
                if !has_scopes(&caller, Scope::WORKSPACE_READ) {
                    return Err(Problem::invalid(
                        "permission_denied: side2_list_spaces requires workspace:read",
                    ));
                }
                Ok(self.mcp_list_spaces(&caller, caller_sid))
            }
            "side2_close_tab" | "side2_close_pane" => {
                self.close_mcp_target(&caller, name == "side2_close_tab", &args)
            }
            "side2_rename_terminal" => {
                if !has_scopes(&caller, Scope::WORKSPACE_WRITE) {
                    return Err(Problem::invalid(
                        "permission_denied: side2_rename_terminal requires workspace:write",
                    ));
                }
                let sid = SessionId(
                    args.get("session_id")
                        .and_then(|v| v.as_u64())
                        .ok_or_else(|| Problem::invalid("missing session_id"))?,
                );
                let sp = self.session_space_id(sid);
                if !allows_session(&caller, sid.0, sp) {
                    return Err(Problem::invalid("permission_denied: session not allowed"));
                }
                let new_name = args
                    .get("name")
                    .and_then(|v| v.as_str())
                    .unwrap_or("")
                    .to_string();
                if self.store.terminal_rename(&TerminalRename {
                    session_id: sid,
                    name: new_name.clone(),
                })? {
                    let ws = self.store.workspace().clone();
                    self.emit(
                        Message::WorkspaceStateUpdated(WorkspaceStateUpdated { state: ws }),
                        None,
                    );
                }
                Ok(json!({"session_id": sid.0, "name": new_name}))
            }
            _ => Err(Problem::invalid(format!("unknown tool: {name}"))),
        })();

        if reply_deferred {
            // The reply follows once the input is delivered.
            if let Some(base) = &audit_base {
                self.audit.record(&AuditEntry {
                    outcome: "accepted".into(),
                    ..base.clone()
                });
            }
            return;
        }
        match res {
            Ok(data) => send_resp(self, mcp_response(&rpc_id, mcp_tool_result(data, false))),
            Err(e) => send_resp(self, mcp_tool_error(&rpc_id, &e)),
        }
    }

    pub(crate) fn drop_ipc_clients_for_token(&mut self, token_id: &str) {
        if token_id.is_empty() {
            return;
        }
        for (&fd, c) in &mut self.clients {
            if !c.caller.token_id.is_empty() && c.caller.token_id == token_id {
                c.drop_flag = true;
                unsafe {
                    libc::shutdown(fd, libc::SHUT_RDWR);
                }
            }
        }
    }

    fn session_space_id(&self, sid: SessionId) -> Option<u64> {
        self.store
            .workspace()
            .tabs
            .iter()
            .find(|t| t.nodes.iter().any(|n| n.session_id == sid))
            .map(|t| t.space_id.0)
    }

    fn fleet_directory_json(&self, caller: &CallerContext) -> Result<Value, Problem> {
        if !has_scopes(caller, Scope::FLEET_READ) {
            return Err(Problem::invalid(
                "permission_denied: side2_fleet_status requires fleet:read",
            ));
        }
        let peers: Vec<Value> = self
            .fleet
            .list_peers()
            .into_iter()
            .filter(|fp| allows_host(caller, &fp.id))
            .map(|fp| {
                json!({
                    "id": fp.id,
                    "label": fp.label,
                    "state": match fp.state {
                        side2_proto::FleetPeerState::Disconnected => "disconnected",
                        side2_proto::FleetPeerState::Connecting => "connecting",
                        side2_proto::FleetPeerState::Connected => "connected",
                        side2_proto::FleetPeerState::Reconnecting => "reconnecting",
                    },
                    "transport": fp.transport,
                    "active_target": fp.active_target,
                    "rtt_ms": fp.rtt_ms,
                    "error": fp.error,
                    "terminal_count": fp.terminals.len(),
                    "capabilities": fp.capabilities,
                })
            })
            .collect();
        Ok(json!({
            "local_host": self.local_host,
            "daemon_id": self.id.0.to_string(),
            "allow_terminal_read": self.mcp.allow_terminal_read,
            "peers": peers,
        }))
    }

    fn alive_codex_session_count(&mut self) -> usize {
        let sids: Vec<SessionId> = self
            .terminals
            .iter()
            .filter(|(_, t)| t.summary.alive)
            .map(|(&sid, _)| sid)
            .collect();
        let mut count = 0usize;
        for sid in sids {
            let mut is_codex = self
                .resolved_status(sid)
                .is_some_and(|ag| ag.harness == "codex");
            if !is_codex {
                'ws: for tab in &self.store.workspace().tabs {
                    for node in &tab.nodes {
                        if !node.is_split && node.session_id == sid && node.keep.harness == "codex"
                        {
                            is_codex = true;
                            break 'ws;
                        }
                    }
                }
            }
            if is_codex {
                count += 1;
            }
        }
        count
    }

    fn resolve_session_by_external_id(
        &mut self,
        caller: &CallerContext,
        fallback: SessionId,
        harness: &str,
        external_session_id: &str,
    ) -> SessionId {
        if external_session_id.is_empty() {
            return fallback;
        }
        if fallback.0 != 0 && self.terminals.get(&fallback).is_some_and(|cur| cur.summary.alive) {
            if let Some(cur_ag) = self.resolved_status(fallback) {
                if cur_ag.external_session_id == external_session_id
                    && (harness.is_empty() || cur_ag.harness.is_empty() || cur_ag.harness == harness)
                {
                    return fallback;
                }
            }
        }
        let candidates: Vec<SessionId> = self
            .terminals
            .iter()
            .filter(|(&sid, t)| sid != fallback && t.summary.alive)
            .map(|(&sid, _)| sid)
            .collect();
        for other in candidates {
            let mut matched = false;
            if let Some(ag) = self.resolved_status(other) {
                if ag.external_session_id == external_session_id
                    && (harness.is_empty() || ag.harness.is_empty() || ag.harness == harness)
                {
                    matched = true;
                }
            }
            if !matched {
                for tab in &self.store.workspace().tabs {
                    for node in &tab.nodes {
                        if !node.is_split
                            && node.session_id == other
                            && node.keep.external_session_id == external_session_id
                            && (harness.is_empty()
                                || node.keep.harness.is_empty()
                                || node.keep.harness == harness)
                        {
                            matched = true;
                            break;
                        }
                    }
                    if matched {
                        break;
                    }
                }
            }
            if matched {
                let sp = find_session_space_id(self.store.workspace(), other);
                if enforce_resource(caller, &self.local_host, sp, Some(other.0)).is_ok() {
                    return other;
                }
                return fallback;
            }
        }
        fallback
    }

    fn validate_turn(&self, m: &AgentTurnReport) -> Result<(), Problem> {
        if m.round_id.is_empty()
            || m.round_id.len() > 128
            || !valid_utf8(m.round_id.as_bytes())
            || (!m.outcome.is_empty()
                && ((m.report.state != AgentState::Idle && m.report.state != AgentState::Exited)
                    || !matches!(m.outcome.as_str(), "completed" | "cancelled" | "failed")))
        {
            return Err(Problem::invalid("invalid round metadata"));
        }
        let sid = m.report.session_id;
        if let Some(s) = self.agent_dir.find(sid.0) {
            if !s.reported_round.is_empty()
                && ((m.report.state != AgentState::Working && s.reported_round != m.round_id)
                    || (m.report.state == AgentState::Working
                        && !s.active
                        && s.reported_round == m.round_id))
            {
                return Err(Problem::invalid("stale round report"));
            }
        }
        Ok(())
    }

    fn register_agent(&mut self, m: &TerminalSessionRegister) -> Result<(), Problem> {
        let updated = self.store.register_terminal_session(m)?;
        if let Some(p) = self.probes.get_mut(&m.session_id) {
            p.discovered_harness.clone_from(&m.harness);
            p.discovered_external_id.clone_from(&m.external_session_id);
        }
        if updated {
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
        Ok(())
    }

    // Route shared-server reports first. A late report must never reach a
    // replacement holder, even while the replacement has no verified ID.
    fn stale_hook(&self, report: &side2_proto::AgentReport) -> bool {
        report.source.eq_ignore_ascii_case("hook")
            && self.probes.get(&report.session_id).is_some_and(|p| {
                p.epoch != 0
                    && (p.discovered_external_id.is_empty()
                        || report.external_session_id != p.discovered_external_id
                        || (!report.harness.is_empty() && report.harness != p.discovered_harness))
            })
    }

    fn resolve_hook_report_target(
        &mut self,
        caller: &CallerContext,
        r: &side2_proto::AgentReport,
    ) -> SessionId {
        if r.source != "hook" || r.external_session_id.is_empty() {
            return r.session_id;
        }
        if self.terminals.get(&r.session_id).is_some_and(|cur| cur.summary.alive) {
            if let Some(cur_ag) = self.resolved_status(r.session_id) {
                if cur_ag.external_session_id == r.external_session_id {
                    return r.session_id;
                }
            }
        }
        let others: Vec<SessionId> = self
            .terminals
            .iter()
            .filter(|(&other, t)| other != r.session_id && t.summary.alive)
            .map(|(&other, _)| other)
            .collect();
        for other in others {
            let Some(ag) = self.resolved_status(other) else {
                continue;
            };
            if ag.external_session_id != r.external_session_id {
                continue;
            }
            if !r.harness.is_empty() && !ag.harness.is_empty() && ag.harness != r.harness {
                continue;
            }
            let mut check = r.clone();
            check.session_id = other;
            if authorize_message(caller, &Message::AgentReport(check)).is_ok() {
                return other;
            }
            return r.session_id;
        }
        r.session_id
    }

    pub(crate) fn adopt_holder(&mut self, sid: SessionId, ht: HeldTerminal) {
        if let Some(fd) = ht.raw_fd() {
            let _ = self.ep.add(fd, epoll::EventFlags::IN);
            self.masters.insert(fd, sid);
        }
        let alive = ht.summary.alive;
        let mut ht = ht;
        let res = ht.drain_pushes();
        if let Some(probe) = self.probes.get_mut(&sid) {
            probe.screen_generation = None;
            probe.nanocoder_screen = None;
            probe.next_probe_ms = 0;
        }
        self.terminals.insert(sid, ht);
        self.apply_pump_result(sid, res);
        if !alive || self.terminals.get(&sid).is_some_and(|t| !t.summary.alive) {
            self.record_terminal_dead(sid);
        }
    }

    fn restore_holder(&mut self, sid: SessionId, mut ht: HeldTerminal) {
        use std::os::unix::fs::MetadataExt;
        let ts = self.session_timestamps.entry(sid).or_default();
        if ts.created_at_ms <= 0 {
            ts.created_at_ms = fs::symlink_metadata(ht.sock_path())
                .ok()
                .map(|st| {
                    st.mtime()
                        .saturating_mul(1000)
                        .saturating_add(st.mtime_nsec() / 1_000_000)
                })
                .filter(|&ms| ms > 0)
                .unwrap_or_else(|| wall_now_ms() as i64);
        }
        ts.last_activity_ms = ts.last_activity_ms.max(ts.created_at_ms);
        ht.created_at_ms = ts.created_at_ms as u64;
        ht.last_activity_ms = ts.last_activity_ms as u64;
        self.timestamps_dirty = true;

        // Seed the foreground identity before the first probe. Otherwise it
        // can invalidate a persisted association and guess by directory.
        let probe = self.probes.entry(sid).or_default();
        probe.created_ms = ht.created_at_ms;
        let root = ht.raw_fd().map(holder_pty_child).unwrap_or(-1);
        probe.process = probe_foreground_agent(None, root);
        if let Some(node) = self
            .store
            .workspace()
            .tabs
            .iter()
            .flat_map(|t| &t.nodes)
            .filter(|n| !n.is_split && n.kind == PaneKind::Terminal && n.session_id == sid)
            .max_by_key(|n| !n.keep.external_session_id.is_empty())
        {
            probe.launch_cwd.clone_from(&node.keep.cwd);
            if !node.keep.external_session_id.is_empty() {
                probe.discovered_harness.clone_from(&node.keep.harness);
                probe
                    .discovered_external_id
                    .clone_from(&node.keep.external_session_id);
            }
        }
        let alive = ht.summary.alive;
        let exit_status = ht.summary.exit_status;
        self.adopt_holder(sid, ht);
        if let Some(status) = self.resolved_status(sid) {
            self.agent_dir.status(&status, false, "", "");
            let probe = self.probes.entry(sid).or_default();
            probe.has_published = true;
            probe.previous_state = status.state;
            probe.published_state = status.state;
            probe.published_source = status.source;
            probe.published_detail = status.detail;
            probe.published_harness = status.harness;
            probe.published_external_id = status.external_session_id;
        }
        if !alive {
            self.agent_dir
                .event(&Message::TerminalStatusUpdate(TerminalStatusUpdate {
                    session_id: sid,
                    attention: false,
                    unread: false,
                    alive,
                    exit_status,
                }));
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
            let (maybe_ht, reason, _gone) = HeldTerminal::reconnect_held(sid, sock_path.clone());
            if let Some(ht) = maybe_ht {
                self.store.reserve_session_id(raw_id);
                self.restore_holder(sid, ht);
            } else if fs::symlink_metadata(&sock_path).is_ok() {
                self.store.reserve_session_id(raw_id);
                self.late_holders.insert(
                    sid,
                    PendingHolder {
                        sock_path,
                        error: if reason.is_empty() {
                            "holder reconnect pending".into()
                        } else {
                            reason
                        },
                        next_retry_ms: steady_now_ms() + 250,
                        in_flight: false,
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
        // At most one late adoption. Choose the oldest deadline for fairness.
        if self.late_holders.values().any(|p| p.in_flight) {
            return;
        }
        let due = self
            .late_holders
            .iter()
            .filter(|(_, p)| now >= p.next_retry_ms)
            .min_by_key(|(_, p)| p.next_retry_ms)
            .map(|(&sid, _)| sid);
        if let Some(sid) = due {
            let Some(sock_path) = self.late_holders.get_mut(&sid).map(|p| {
                p.in_flight = true;
                p.sock_path.clone()
            }) else {
                return;
            };
            if let Err(e) = self.start_reconnect(sid, sock_path, true) {
                if let Some(p) = self.late_holders.get_mut(&sid) {
                    p.in_flight = false;
                    p.error = e.message;
                    p.next_retry_ms = now + 500;
                }
            }
        }
    }

    fn start_reconnect(
        &self,
        sid: SessionId,
        sock_path: PathBuf,
        from_late: bool,
    ) -> Result<(), Problem> {
        let tx = self.reconnect_tx.clone();
        let wake = self
            .wakeup_efd
            .try_clone()
            .map_err(|e| Problem::io(e.to_string()))?;
        std::thread::Builder::new()
            .name("holder-reconnect".into())
            .spawn(move || {
                let (terminal, reason, gone) = HeldTerminal::reconnect_held(sid, sock_path);
                let _ = tx.send(ReconnectResult {
                    sid,
                    terminal,
                    reason,
                    gone,
                    from_late,
                });
                signal_eventfd(wake.as_raw_fd());
            })
            .map_err(|e| Problem::io(format!("holder reconnect: {e}")))?;
        Ok(())
    }

    fn schedule_reconnect_holder(&mut self, sid: SessionId) {
        self.fail_pending_submit(sid, "holder disconnected");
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
            match self.start_reconnect(sid, sock_path, false) {
                Ok(()) => {
                    self.reconnecting.insert(sid);
                }
                Err(e) => {
                    if let Some(t) = self.terminals.get_mut(&sid) {
                        let failed = t.fail_pending_rpcs(ErrorCode::Io, &e.message);
                        self.send_rpc_replies(sid, failed);
                    }
                    self.schedule_reconnect_retry(sid);
                }
            }
        }
    }

    /// A transient reconnect failure leaves the terminal alive with no
    /// connection, so nothing else would ever trigger another attempt.
    fn schedule_reconnect_retry(&mut self, sid: SessionId) {
        let waiting = self
            .terminals
            .get(&sid)
            .is_some_and(|t| t.is_held() && t.raw_fd().is_none() && t.summary.alive);
        if !waiting {
            self.reconnect_retry.remove(&sid);
            return;
        }
        let delay_ms = next_reconnect_delay_ms(self.reconnect_retry.get(&sid).map(|r| r.delay_ms));
        self.reconnect_retry.insert(
            sid,
            ReconnectRetry {
                due_ms: steady_now_ms() + delay_ms,
                delay_ms,
            },
        );
    }

    fn retry_reconnects(&mut self, now: u64) {
        if self.reconnect_retry.is_empty() {
            return;
        }
        let due: Vec<SessionId> = self
            .reconnect_retry
            .iter()
            .filter(|(_, r)| now >= r.due_ms)
            .map(|(&sid, _)| sid)
            .collect();
        for sid in due {
            let waiting = self
                .terminals
                .get(&sid)
                .is_some_and(|t| t.is_held() && t.raw_fd().is_none() && t.summary.alive);
            if !waiting {
                self.reconnect_retry.remove(&sid);
                continue;
            }
            // Keep the entry (and its delay) until an attempt succeeds, but
            // do not fire again while this attempt is running.
            if let Some(r) = self.reconnect_retry.get_mut(&sid) {
                r.due_ms = u64::MAX;
            }
            if !self.reconnecting.contains(&sid) && !self.reconnect_queue.contains(&sid) {
                self.reconnect_queue.push_back(sid);
            }
        }
        self.pump_reconnect_queue();
    }

    fn poll_reconnects(&mut self) {
        while let Ok(res) = self.reconnect_rx.try_recv() {
            let sid = res.sid;
            if res.from_late {
                if let Some(ht) = res.terminal {
                    self.late_holders.remove(&sid);
                    if !self.terminals.contains_key(&sid) {
                        self.restore_holder(sid, ht);
                        let (sp_id, tab_id, pane_name, keep) = self
                            .store
                            .workspace()
                            .tabs
                            .iter()
                            .find_map(|t| {
                                t.nodes.iter().find_map(|n| {
                                    if !n.is_split && n.kind == PaneKind::Terminal && n.session_id == sid {
                                        Some((t.space_id, t.tab_id, n.pane_name.clone(), n.keep.clone()))
                                    } else {
                                        None
                                    }
                                })
                            })
                            .unwrap_or((SpaceId(0), TabId(0), String::new(), KeepSpec::default()));
                        self.recovered_sessions.push(SessionRecoveryRecord {
                            session_id: sid,
                            space_id: sp_id,
                            tab_id,
                            pane_name,
                            template_name: keep.template_name,
                            harness: keep.harness,
                            external_session_id: keep.external_session_id,
                            cwd: keep.cwd,
                            error: String::new(),
                        });
                    }
                } else {
                    let remove_now = res.gone
                        || self
                            .late_holders
                            .get(&sid)
                            .is_some_and(|p| fs::symlink_metadata(&p.sock_path).is_err());
                    if remove_now {
                        self.late_holders.remove(&sid);
                    } else if let Some(p) = self.late_holders.get_mut(&sid) {
                        p.in_flight = false;
                        if !res.reason.is_empty() {
                            p.error = res.reason;
                        }
                        p.next_retry_ms = steady_now_ms() + 250;
                    }
                }
                continue;
            }
            self.reconnecting.remove(&sid);
            if let Some(mut fresh) = res.terminal {
                self.reconnect_retry.remove(&sid);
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
                self.schedule_reconnect_retry(sid);
            }
        }
        self.pump_reconnect_queue();
    }

    fn mark_holder_gone(&mut self, sid: SessionId) {
        self.reconnect_retry.remove(&sid);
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

    pub(crate) fn destroy_terminal(
        &mut self,
        sid: SessionId,
        pane_action: ReapPaneAction,
        cause: &str,
    ) {
        self.fail_pending_submit(sid, "terminal closed");
        self.reconnect_retry.remove(&sid);
        self.signalled_by_client.remove(&sid);
        self.audit.flush_input_for_target(&format!("session:{}", sid.0));
        if let Some(mut t) = self.terminals.remove(&sid) {
            if let Some(fd) = t.raw_fd() {
                self.ep.delete(fd);
                self.masters.remove(&fd);
            }
            t.close_holder();
            let exit_status = t.summary.exit_status;
            self.probes.remove(&sid);
            self.exited_local.remove(&sid);
            self.ws_v2.remove_terminal_from_all(sid);
            for path in self.ws_v2.retire_session_transcripts(sid.0) {
                self.transcript_watcher
                    .unwatch(WS_V2_TRANSCRIPT_COOKIE, &path);
            }
            self.record_terminal_live(sid);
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

    pub(crate) fn emit_detached_terminals(&mut self, before: &BTreeSet<SessionId>, cause: &str) {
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
        // Processes dying around a shutdown are not exits to act on.
        if !self.running {
            return;
        }
        let now = steady_now_ms();
        if self.last_reap_ms > 0 && now.saturating_sub(self.last_reap_ms) < 500 {
            return;
        }
        self.last_reap_ms = now;
        self.queue_resumes(now);
        let cands: Vec<ReapCandidate> = self
            .terminals
            .values()
            .map(|t| ReapCandidate {
                session_id: t.summary.session_id,
                alive: t.summary.alive,
                exit_status: t.summary.exit_status,
                signalled_by_client: self.signalled_by_client.contains(&t.summary.session_id),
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

    pub(crate) fn with_holder_rpc<T>(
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
    // TUIs use input timing to distinguish paste from Enter. While waiting,
    // preserve the order of subsequent MCP, native and WebSocket writes.
    pub(crate) fn terminal_input(
        &mut self,
        sid: SessionId,
        input: TerminalInput,
    ) -> Result<(), Problem> {
        self.terminal_input_for(sid, input, None)
            .map(|_| ())
            .map_err(|(e, _)| e)
    }

    /// Send input on behalf of an optional waiting caller.
    ///
    /// `Ok(Some(waiter))` means the input was delivered and the caller can be
    /// answered now. `Ok(None)` means either there was no waiter, or delivery
    /// is still pending (a deferred Enter, or a queue behind one) and the
    /// waiter will be answered later by `finish_submit`. An error hands the
    /// waiter back.
    fn terminal_input_for(
        &mut self,
        sid: SessionId,
        input: TerminalInput,
        waiter: Option<SubmitWaiter>,
    ) -> Result<Option<SubmitWaiter>, (Problem, Option<SubmitWaiter>)> {
        if let Some(wait) = self.pending_enters.get_mut(&sid) {
            if wait.following.len() >= 256
                || wait.following.iter().map(|q| q.input.len()).sum::<usize>() + input.len()
                    > 4 * 1024 * 1024
            {
                return Err((Problem::limit("terminal submit queue full"), waiter));
            }
            wait.following.push_back(QueuedInput { input, waiter });
            return Ok(None);
        }
        let delayed = matches!(&input, TerminalInput::Submit(b) if !b.is_empty());
        if let Err(e) = self.with_holder_write(sid, |t| match input {
            TerminalInput::Submit(b) if b.is_empty() => t.queue(b"\r"),
            TerminalInput::Submit(b) | TerminalInput::Bytes(b) => t.queue(&b),
            TerminalInput::Key(k) => t.key(&k),
            TerminalInput::Paste(b) => t.paste(&b),
        }) {
            return Err((e, waiter));
        }
        self.note_terminal_activity(sid);
        if delayed {
            self.pending_enters.insert(
                sid,
                PendingEnter {
                    due: steady_now_ms() + 60,
                    waiter,
                    following: VecDeque::new(),
                },
            );
            return Ok(None);
        }
        Ok(waiter)
    }

    /// Answer a caller whose reply was held for delivery.
    fn finish_submit(&mut self, waiter: SubmitWaiter, outcome: Result<(), &Problem>) {
        let Some(fd) = self.find_ipc_client_by_cookie(waiter.owner) else {
            return;
        };
        let resp = match outcome {
            Ok(()) => mcp_response(&waiter.rpc_id, mcp_tool_result(waiter.data, false)),
            Err(e) => mcp_tool_error(&waiter.rpc_id, e),
        };
        if let Ok(raw) = encode(&Packet {
            request_id: waiter.rid,
            message: Message::McpResponse(resp),
        }) {
            self.enqueue_to(fd, Rc::new(raw));
        }
    }

    /// The terminal can no longer take the Enter that was due, or the input
    /// queued behind it. Nothing is retried: callers that are still waiting
    /// are told, and the rest is logged.
    fn fail_pending_submit(&mut self, sid: SessionId, reason: &str) {
        let Some(wait) = self.pending_enters.remove(&sid) else {
            return;
        };
        self.fail_submit_wait(sid, wait, reason);
    }

    fn fail_submit_wait(&mut self, sid: SessionId, wait: PendingEnter, reason: &str) {
        let unsent = wait.following.len();
        log_warn(
            "server",
            &format!(
                "terminal {}: text was written but its Enter was not sent ({reason}); {unsent} queued input(s) dropped",
                sid.0
            ),
        );
        if let Some(waiter) = wait.waiter {
            let e = Problem::io(format!(
                "outcome_unknown: the text was written but Enter was not sent ({reason})"
            ));
            self.finish_submit(waiter, Err(&e));
        }
        for queued in wait.following {
            if let Some(waiter) = queued.waiter {
                let e = Problem::io(format!("not sent: an earlier submit did not complete ({reason})"));
                self.finish_submit(waiter, Err(&e));
            }
        }
    }

    fn drain_submits(&mut self, now: u64) {
        let ready: Vec<_> = self
            .pending_enters
            .iter()
            .filter(|(_, wait)| wait.due <= now)
            .map(|(&sid, _)| sid)
            .collect();
        for sid in ready {
            let Some(mut wait) = self.pending_enters.remove(&sid) else {
                continue;
            };
            if let Err(e) = self.with_holder_write(sid, |t| t.queue(b"\r")) {
                self.fail_submit_wait(sid, wait, &e.message);
                continue;
            }
            self.note_terminal_activity(sid);
            if let Some(waiter) = wait.waiter.take() {
                self.finish_submit(waiter, Ok(()));
            }
            while let Some(queued) = wait.following.pop_front() {
                match self.terminal_input_for(sid, queued.input, queued.waiter) {
                    Ok(Some(waiter)) => self.finish_submit(waiter, Ok(())),
                    Ok(None) => {}
                    Err((e, waiter)) => {
                        if let Some(waiter) = waiter {
                            self.finish_submit(waiter, Err(&e));
                        }
                        self.fail_submit_wait(sid, wait, &e.message);
                        break;
                    }
                }
                if let Some(next) = self.pending_enters.get_mut(&sid) {
                    next.following = wait.following;
                    break;
                }
            }
        }
    }

    /// Deliver a signal a client asked for, and remember that it was asked
    /// for so the reaper can tell a requested close from an outside kill.
    pub(crate) fn signal_terminal(&mut self, sid: SessionId, sig: i32) -> Result<(), Problem> {
        self.signalled_by_client.insert(sid);
        self.with_holder_write(sid, |t| t.send_signal(sig))
    }

    pub(crate) fn with_holder_write<T>(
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

    pub(crate) fn submit_pending(&self, sid: SessionId) -> bool {
        self.pending_enters.contains_key(&sid)
    }

    pub(crate) fn live_ipc_client(&self, fd: RawFd, cookie: u64) -> bool {
        self.clients.get(&fd).is_some_and(|c| {
            c.cookie == cookie && !c.drop_flag && !c.closing && c.fleet_bound_peer.is_none()
        })
    }

    pub(crate) fn dispatch_async_holder(
        &mut self,
        reply: ReplyTo,
        msg: &Message,
    ) -> Result<bool, Problem> {
        let (sid, req, retry_on_io) = match msg {
            Message::TerminalResize(m) => (m.session_id, msg.clone(), true),
            Message::TerminalScrollbackRead(m) => (m.session_id, msg.clone(), true),
            Message::TerminalBlocksRead(m) => (m.session_id, msg.clone(), true),
            // The daemon consumes these short-lived hints directly, even
            // when the terminal belongs to a holder running an older build.
            Message::AgentReport(m) if AgentProbeState::nanocoder_hook(m) => return Ok(false),
            Message::AgentReport(m) => {
                let ReplyTo::Ipc { fd, .. } = &reply else {
                    return Ok(false);
                };
                let caller = self.clients[fd].caller.clone();
                let mut report = m.clone();
                report.session_id = self.resolve_hook_report_target(&caller, m);
                if self.stale_hook(&report) {
                    // Use synchronous dispatch to acknowledge with current status.
                    return Ok(false);
                }
                (report.session_id, Message::AgentReport(report), true)
            }
            Message::AgentTurnReport(m) => {
                let ReplyTo::Ipc { fd, .. } = &reply else {
                    return Ok(false);
                };
                let caller = self.clients[fd].caller.clone();
                let mut turn = m.clone();
                turn.report.session_id = self.resolve_hook_report_target(&caller, &m.report);
                if self.stale_hook(&turn.report) {
                    // Use synchronous dispatch to acknowledge with current status.
                    return Ok(false);
                }
                self.validate_turn(&turn)?;
                (
                    turn.report.session_id,
                    Message::AgentTurnReport(turn),
                    false,
                )
            }
            // Never replay a submitted command, even if the acknowledgement was lost.
            Message::AgentSubmit(m) if matches!(reply, ReplyTo::Agent(_)) => {
                (m.session_id, msg.clone(), false)
            }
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
        if let ReplyTo::Ipc { fd, .. } = &reply {
            authorize_message(&self.clients[fd].caller, &req)?;
        }
        self.require_connection(sid)?;
        let before_fd = self.terminals.get(&sid).and_then(|t| t.raw_fd());
        let budget = if matches!(reply, ReplyTo::LookupCwd { .. }) {
            40
        } else {
            2500
        };
        let due_ms = steady_now_ms() + budget;
        let t = self
            .terminals
            .get_mut(&sid)
            .ok_or_else(|| Problem::missing("unknown terminal"))?;
        t.start_rpc(req, due_ms, retry_on_io, reply)?;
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

    fn check_terminal_command(req: &TerminalCreate) -> Result<(), Problem> {
        // A missing starter would otherwise create a pane that immediately
        // exits with 127. Check on the destination, including Fleet launches.
        if unwrap_exec_shell_argv(&req.argv) == ["nanocoder"]
            && !side2_core::is_executable_command("nanocoder")
        {
            return Err(Problem::missing(
                "nanocoder is missing from this host's side2d PATH",
            ));
        }
        Ok(())
    }

    pub(crate) fn create_terminal(
        &mut self,
        req: &TerminalCreate,
        attach_client_fd: Option<RawFd>,
    ) -> Result<TerminalCreated, Problem> {
        if self.terminals.len() + self.late_holders.len() + self.launching >= 128 {
            return Err(Problem::limit("terminal limit reached"));
        }
        Self::check_terminal_command(req)?;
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
        Ok(self.finish_create(sid, obj, req.cwd.clone(), attach_client_fd))
    }

    fn finish_create(
        &mut self,
        sid: SessionId,
        obj: HeldTerminal,
        cwd: String,
        attach_client_fd: Option<RawFd>,
    ) -> TerminalCreated {
        let frame = obj.attach(Generation(0));
        let gen = frame.generation;
        let created_ms = wall_now_ms();
        self.adopt_holder(sid, obj);
        {
            let probe = self.probes.entry(sid).or_default();
            probe.launch_cwd = cwd;
            probe.created_ms = created_ms;
            probe.has_published = true;
            probe.published_state = AgentState::Unknown;
            probe.published_source = "unknown".into();
        }
        let mut ts = TerminalTimestamps::default();
        ts.touch(created_ms as i64);
        self.session_timestamps.insert(sid, ts);
        save_terminal_timestamps(&self.state_dir, &self.session_timestamps);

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
        TerminalCreated {
            session_id: sid,
            frame,
        }
    }

    pub(crate) fn start_async_holder_create(
        &mut self,
        reply: ReplyTo,
        req: &TerminalCreate,
    ) -> Result<(), Problem> {
        if self.launching >= 4
            || self.terminals.len() + self.late_holders.len() + self.launching >= 128
        {
            return Err(Problem::limit("terminal launch limit reached"));
        }
        Self::check_terminal_command(req)?;
        let sid = SessionId(self.store.allocate_session_id()?);
        let cwd = req.cwd.clone();
        let tx = self.launch_tx.clone();
        let wake = self
            .wakeup_efd
            .try_clone()
            .map_err(|e| Problem::io(e.to_string()))?;
        // Reserve the waiter before creating a process. If launch fails the
        // sender drops, so no worker or untracked holder is left behind.
        let (send, recv) = mpsc::channel::<PathBuf>();
        std::thread::Builder::new()
            .spawn(move || {
                let Ok(sock_path) = recv.recv() else { return };
                let terminal = HeldTerminal::await_holder(sid, sock_path.clone());
                let _ = tx.send(LaunchResult {
                    sid,
                    cwd,
                    sock_path,
                    reply,
                    terminal,
                });
                signal_eventfd(wake.as_raw_fd());
            })
            .map_err(|e| Problem::io(format!("start holder waiter: {e}")))?;
        let sock =
            HeldTerminal::launch_holder(sid, req, self.id, &self.socket_path, &self.holders_dir())?;
        send.send(sock)
            .map_err(|_| Problem::io("holder waiter stopped"))?;
        self.launching += 1;
        Ok(())
    }

    fn poll_launches(&mut self) {
        while let Ok(res) = self.launch_rx.try_recv() {
            self.launching -= 1;
            let attach_fd = match &res.reply {
                ReplyTo::Ipc { fd, cookie, .. } if self.live_ipc_client(*fd, *cookie) => Some(*fd),
                _ => None,
            };
            let reply_msg = match res.terminal {
                Ok(obj) => {
                    let created = self.finish_create(res.sid, obj, res.cwd, attach_fd);
                    self.publish_agent(res.sid, false);
                    Message::TerminalCreated(created)
                }
                Err(e) => {
                    if !self.terminals.contains_key(&res.sid)
                        && fs::symlink_metadata(&res.sock_path).is_ok()
                    {
                        self.late_holders.insert(
                            res.sid,
                            PendingHolder {
                                sock_path: res.sock_path,
                                error: e.message.clone(),
                                next_retry_ms: steady_now_ms() + 250,
                                in_flight: false,
                            },
                        );
                    }
                    Message::ErrorResponse(ErrorResponse {
                        code: e.code,
                        message: e.message,
                    })
                }
            };
            self.send_rpc_replies(res.sid, vec![(res.reply, reply_msg)]);
        }
    }

    fn seed_pane_identities(&mut self, nodes: &mut [SplitNode]) {
        for n in nodes.iter_mut() {
            if n.is_split || n.kind != PaneKind::Terminal || n.session_id.0 == 0 {
                continue;
            }
            if let Some(ag) = self.resolved_status(n.session_id) {
                if n.keep.harness.is_empty() && !ag.harness.is_empty() {
                    n.keep.harness = ag.harness;
                }
                if n.keep.external_session_id.is_empty() && !ag.external_session_id.is_empty() {
                    n.keep.external_session_id = ag.external_session_id;
                }
            }
            if n.keep.cwd.is_empty() {
                if let Some(p) = self.probes.get(&n.session_id) {
                    let c = if !p.process.cwd.is_empty() {
                        &p.process.cwd
                    } else {
                        &p.launch_cwd
                    };
                    if !c.is_empty() {
                        n.keep.cwd = c.clone();
                    }
                }
            }
        }
    }

    /// Write the audit entry of the request that has just been handled.
    fn finish_ipc_audit(&mut self, error: Option<&Problem>) {
        let Some(mut entry) = self.ipc_audit.take() else {
            return;
        };
        if let Some(e) = error {
            let code = crate::ws_v2::map_problem_code(e);
            if code == "permission_denied" {
                entry.decision = "deny".into();
            }
            entry.outcome = code.into();
        }
        self.audit.record(&entry);
    }

    fn handle_request(&mut self, cfd: RawFd, msg: Message) -> Result<(Message, Option<u64>), Problem> {
        if let Message::FleetBind(fb) = msg {
            let (ready, cookie) = self
                .clients
                .get(&cfd)
                .map(|c| (c.ready, c.cookie))
                .ok_or_else(|| Problem::io("client gone"))?;
            if ready {
                return Err(Problem::invalid("FleetBind must precede Hello"));
            }
            self.fleet.bind_client(cookie, &fb.peer_id)?;
            if let Some(c) = self.clients.get_mut(&cfd) {
                c.fleet_bound_peer = Some(fb.peer_id);
            }
            return Ok((Message::Ack(Ack {}), None));
        }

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
            c.bound_session_id = h
                .client_name
                .strip_prefix("side2-mcp:sid=")
                .and_then(|s| s.parse::<u64>().ok())
                .map(SessionId)
                .unwrap_or(SessionId(0));
            c.config_capable = h.version >= CONFIG_SERVER_REVISION;
            c.ready = true;
            // A bridge authenticates after Hello and consumes only MCP.
            let bridge = c.bridge;
            return Ok((
                Message::Welcome(Welcome {
                    daemon_id: self.id,
                    version: LIFECYCLE_SERVER_REVISION,
                    terminals: if bridge {
                        Vec::new()
                    } else {
                        self.list_terminals()
                    },
                    buffers: Vec::new(),
                    layout: if bridge {
                        Default::default()
                    } else {
                        self.store.layout().clone()
                    },
                }),
                None,
            ));
        }

        let is_ready = self.clients.get(&cfd).is_some_and(|c| c.ready);
        if !is_ready {
            return Err(Problem::new(ErrorCode::Version, "send Hello first"));
        }

        let caller = self
            .clients
            .get(&cfd)
            .map(|c| c.caller.clone())
            .unwrap_or_default();
        let spec = match authorize_message(&caller, &msg) {
            Ok(spec) => spec,
            Err(e) => {
                if e.message.starts_with("permission_denied") {
                    let spec = side2_core::classify_message(&msg);
                    self.audit.record(&AuditEntry {
                        ts_ms: wall_now_ms(),
                        principal: caller.principal.clone(),
                        token_id: caller.token_id.clone(),
                        host: "local".into(),
                        op: spec.name.to_string(),
                        scope: side2_core::format_scopes(spec.required_scopes),
                        target: ipc_audit_target(&msg).0,
                        decision: "deny".into(),
                        outcome: "permission_denied".into(),
                        bytes: 0,
                    });
                }
                return Err(e);
            }
        };
        self.loop_stats.set_detail(spec.name);
        // Written by `finish_ipc_audit` once the outcome is known. A request
        // that is carried out through another request keeps the outer entry.
        if spec.kind != OpKind::Read
            && !matches!(msg, Message::AuthenticateToken(_))
            && self.ipc_audit.is_none()
        {
            let (target, bytes) = ipc_audit_target(&msg);
            self.ipc_audit = Some(AuditEntry {
                ts_ms: wall_now_ms(),
                principal: caller.principal.clone(),
                token_id: caller.token_id.clone(),
                host: "local".into(),
                op: spec.name.to_string(),
                scope: side2_core::format_scopes(spec.required_scopes),
                target,
                decision: "allow".into(),
                outcome: "ok".into(),
                bytes,
            });
        }

        let reply = match msg {
            Message::AuthenticateToken(m) => {
                let now = wall_now_ms();
                let c = self
                    .clients
                    .get_mut(&cfd)
                    .ok_or_else(|| Problem::io("client gone"))?;
                let fresh = c.bridge && c.caller.token_id.is_empty();
                let ctx = fresh
                    .then(|| self.auth.verify_token(&m.token, now, true))
                    .flatten();
                self.audit.record(&AuditEntry {
                    ts_ms: now,
                    principal: c.caller.principal.clone(),
                    token_id: ctx.as_ref().map(|x| x.token_id.clone()).unwrap_or_default(),
                    host: "local".into(),
                    op: "AuthenticateToken".into(),
                    scope: "auth".into(),
                    target: "ipc".into(),
                    decision: if ctx.is_some() { "allow" } else { "deny" }.into(),
                    outcome: if ctx.is_some() { "ok" } else { "invalid_token" }.into(),
                    bytes: 0,
                });
                let Some(mut ctx) = ctx else {
                    // Flush the error and stop consuming pipelined requests.
                    c.caller.scopes = Scope::NONE;
                    c.closing = true;
                    return Err(Problem::invalid("invalid or revoked token"));
                };
                ctx.conn_generation = c.cookie;
                c.caller = ctx;
                Message::Ack(Ack {})
            }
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
                let oldest = self.event_ring.front().map(|ev| ev.seq).unwrap_or(0);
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
                self.recover_for_attach(&caller, sid)?;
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
                self.terminal_input(m.session_id, TerminalInput::Bytes(m.bytes.0))?;
                Message::Ack(Ack {})
            }
            Message::TerminalKeyEvent(m) => {
                self.terminal_input(m.session_id, TerminalInput::Key(m))?;
                Message::Ack(Ack {})
            }
            Message::TerminalPaste(m) => {
                self.terminal_input(m.session_id, TerminalInput::Paste(m.utf8.0))?;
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
            Message::TerminalBlocksRead(m) => Message::TerminalBlocks(
                self.with_holder_rpc(m.session_id, |t| t.blocks(m.max_blocks))?,
            ),
            Message::TerminalScrollbackRead(m) => {
                Message::ScrollbackRows(self.with_holder_rpc(m.session_id, |t| t.history(&m))?)
            }
            Message::TerminalSendSignal(m) => {
                if m.signal <= 0 || m.signal > 64 {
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
                self.signal_terminal(sid, m.signal)?;
                Message::Ack(Ack {})
            }
            Message::TerminalClose(m) => {
                if m.signal < 0 || m.signal > 64 {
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
                    if let Err(e) = self.signal_terminal(sid, sig) {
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
                self.register_agent(&m)?;
                Message::Ack(Ack {})
            }
            Message::AgentReport(m) if AgentProbeState::nanocoder_hook(&m) => {
                // Nanocoder 1.32.0 has no end-of-turn hook. A fast reply
                // can finish between screen samples. Start an observed
                // round now, then let the current PTY settle it. Never
                // latch a hook or attach a chat id to the holder.
                let sid = m.session_id;
                if let Some(probe) = self.probes.get_mut(&sid) {
                    probe.next_probe_ms = 0;
                }
                let status = self
                    .resolved_status(sid)
                    .ok_or_else(|| Problem::missing("unknown terminal"))?;
                if let Some(probe) = self
                    .probes
                    .get_mut(&sid)
                    .filter(|p| p.process.harness == "nanocoder")
                {
                    probe.nanocoder_working_until = if m.state == AgentState::Working {
                        steady_now_ms() + 150
                    } else {
                        0
                    };
                    Message::AgentStatusUpdate(self.publish_agent(sid, true).unwrap_or(status))
                } else {
                    Message::AgentStatusUpdate(status)
                }
            }
            Message::AgentReport(mut m) => {
                let target = self.resolve_hook_report_target(&caller, &m);
                m.session_id = target;
                if self.stale_hook(&m) {
                    return self
                        .resolved_status(target)
                        .map(|st| (Message::AgentStatusUpdate(st), None))
                        .ok_or_else(|| Problem::missing("unknown terminal"));
                }
                let sid = m.session_id;
                self.with_holder_rpc(sid, |t| t.apply_agent_report(m.clone()))?;
                let st = self
                    .publish_agent(sid, false)
                    .ok_or_else(|| Problem::missing("unknown terminal"))?;
                Message::AgentStatusUpdate(st)
            }
            Message::AgentTurnReport(mut m) => {
                let target = self.resolve_hook_report_target(&caller, &m.report);
                m.report.session_id = target;
                if self.stale_hook(&m.report) {
                    return self
                        .resolved_status(target)
                        .map(|st| (Message::AgentStatusUpdate(st), None))
                        .ok_or_else(|| Problem::missing("unknown terminal"));
                }
                self.validate_turn(&m)?;
                let sid = m.report.session_id;
                self.with_holder_rpc(sid, |t| t.apply_agent_report(m.report.clone()))?;
                let st = self
                    .publish_agent_with_turn(sid, false, Some(&m), None)
                    .ok_or_else(|| Problem::missing("unknown terminal"))?;
                Message::AgentStatusUpdate(st)
            }
            Message::AgentStatusList(_) => {
                let sids: Vec<SessionId> = self.terminals.keys().copied().collect();
                let mut items = Vec::with_capacity(sids.len());
                for sid in sids {
                    if let Some(st) = self.resolved_status(sid) {
                        items.push(st);
                    }
                }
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
                self.seed_pane_identities(&mut m.nodes);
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
                self.seed_pane_identities(&mut m.nodes);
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
                let spawn_argv = if m.keep.enabled && !m.keep.argv.is_empty() {
                    exec_shell_argv(&m.keep.argv)
                } else {
                    m.keep.argv.clone()
                };
                let create = TerminalCreate {
                    cols: m.cols,
                    rows: m.rows,
                    cwd: m.keep.cwd.clone(),
                    argv: spawn_argv,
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
                let tid = m.tab_id;
                let s = self.store.tab_select(&m)?;
                let ws = self.store.workspace().clone();
                self.emit(
                    Message::WorkspaceStateUpdated(WorkspaceStateUpdated { state: ws }),
                    None,
                );
                self.recover_pending_for_tab(tid);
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
            Message::TranscriptTail(m) => Message::TranscriptChunk(tail_transcript(&m)?),
            Message::TranscriptWatch(m) => {
                let cookie = self
                    .clients
                    .get(&cfd)
                    .map(|c| c.cookie)
                    .ok_or_else(|| Problem::io("client gone"))?;
                let upd = self.watch_transcript(cookie, &m.path, m.offset, m.max_bytes)?;
                Message::TranscriptUpdate(upd)
            }
            Message::TranscriptUnwatch(m) => {
                if let Some(cookie) = self.clients.get(&cfd).map(|c| c.cookie) {
                    self.transcript_watcher.unwatch(cookie, &m.path);
                }
                Message::Ack(Ack {})
            }
            Message::PromptsRead(_) => Message::PromptListing(self.mcp.prompts_v1()),
            Message::PromptsV2Read(_) => Message::PromptV2Listing(self.mcp.prompts_v2()),
            Message::PromptAnswer(m) => {
                let (res, notify) = self.mcp.answer_v1(&m)?;
                if let Some((pfd, prid, resp, v2res)) = notify {
                    self.emit_prompt_result(v2res);
                    if let Ok(raw) = encode(&Packet {
                        request_id: prid,
                        message: Message::McpResponse(resp),
                    }) {
                        self.enqueue_to(pfd, Rc::new(raw));
                    }
                }
                Message::PromptResult(res)
            }
            Message::PromptV2Answer(m) => {
                let (res, notify) = self.mcp.answer_v2(&m)?;
                if let Some((pfd, prid, resp, v2res)) = notify {
                    self.emit_prompt_result(v2res);
                    if let Ok(raw) = encode(&Packet {
                        request_id: prid,
                        message: Message::McpResponse(resp),
                    }) {
                        self.enqueue_to(pfd, Rc::new(raw));
                    }
                }
                Message::PromptV2Result(res)
            }
            Message::DaemonReload(_) => {
                let note = McpNotification {
                    json: json!({"jsonrpc": "2.0", "method": "notifications/tools/list_changed"})
                        .to_string(),
                };
                if let Ok(raw) = encode(&Packet {
                    request_id: RequestId(0),
                    message: Message::McpNotification(note),
                }) {
                    let blob = Rc::new(raw);
                    let targets: Vec<RawFd> = self
                        .clients
                        .iter()
                        .filter(|(_, c)| c.ready && c.bridge && !c.drop_flag && !c.closing)
                        .map(|(&fd, _)| fd)
                        .collect();
                    for tfd in targets {
                        self.enqueue_to(tfd, blob.clone());
                    }
                }
                Message::Ack(Ack {})
            }
            Message::FleetPeersList(_) => Message::FleetPeersListing(FleetPeersListing {
                peers: self.fleet.list_peers(),
            }),
            Message::FleetPeerUpsert(m) => {
                let _ = self.fleet.upsert_peer(&self.ep, m.spec)?;
                Message::Ack(Ack {})
            }
            Message::FleetPeerRemove(m) => {
                self.fleet.remove_peer(&self.ep, &m.id)?;
                Message::Ack(Ack {})
            }
            Message::FleetPeerReconnect(m) => {
                self.fleet.reconnect_peer(&self.ep, &m.id)?;
                Message::Ack(Ack {})
            }
            // Clean compatibility stubs for dropped editor/buffer/LSP/syntax subsystem (Step 0 cut)
            Message::BufferList(_) => Message::BufferListing(BufferListing { buffers: Vec::new() }),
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
                if c.outgoing.is_empty() && c.transcripts.is_empty() {
                    c.drop_flag = true;
                }
            }
            self.arm_client_fd(cfd);
            return;
        }

        if let Some(c) = self.clients.get_mut(&cfd) {
            if c.incoming_pos > 0 {
                c.incoming.drain(..c.incoming_pos);
                c.incoming_pos = 0;
            }
            c.incoming.extend_from_slice(&buf[..n as usize]);
        }
        self.process_client_requests(cfd);
    }

    /// Handle the requests a client has sent, at most
    /// `REQUESTS_PER_CLIENT_TURN` of them. A client with more waiting goes
    /// on the backlog and continues after every other ready client has had
    /// its turn, so one busy client cannot hold up the rest.
    fn process_client_requests(&mut self, cfd: RawFd) {
        let mut handled = 0usize;
        loop {
            if handled >= REQUESTS_PER_CLIENT_TURN {
                self.ipc_backlog.insert(cfd);
                break;
            }
            handled += 1;
            let step = {
                let Some(c) = self.clients.get_mut(&cfd) else {
                    return;
                };
                let unread = &c.incoming[c.incoming_pos..];
                if c.drop_flag || c.closing || unread.len() < 4 {
                    None
                } else {
                    match payload_size(&unread[..4]) {
                        Ok(s) => {
                            let sz = s as usize;
                            if unread.len() - 4 < sz {
                                None
                            } else {
                                let decoded = decode(&unread[4..4 + sz]);
                                c.incoming_pos += 4 + sz;
                                Some(Ok(decoded))
                            }
                        }
                        Err(e) => {
                            c.incoming_pos = 0;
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
            if let Some(cookie) = self
                .clients
                .get(&cfd)
                .filter(|c| c.fleet_bound_peer.is_some())
                .map(|c| c.cookie)
            {
                self.fleet.forward_from_client(&self.ep, cookie, pkt);
                self.drain_fleet_actions();
                continue;
            }
            let is_ready = self.clients.get(&cfd).is_some_and(|c| c.ready);
            if is_ready {
                let c = &self.clients[&cfd];
                if c.caller.expires_at_ms != 0 && wall_now_ms() >= c.caller.expires_at_ms {
                    self.mark_ipc_client_drop(cfd);
                    return;
                }
                // MCP grants are interpreted by the tool dispatcher only.
                if c.bridge
                    && !matches!(
                        pkt.message,
                        Message::AuthenticateToken(_) | Message::McpRequest(_)
                    )
                {
                    if let Ok(raw) = encode(&Packet {
                        request_id: rid,
                        message: Message::ErrorResponse(ErrorResponse {
                            code: ErrorCode::Invalid,
                            message: "expected MCP request".into(),
                        }),
                    }) {
                        self.enqueue_to(cfd, Rc::new(raw));
                    }
                    continue;
                }
                if let Message::AgentRpc(rpc) = pkt.message {
                    self.handle_agent_rpc(cfd, c.cookie, rid, &rpc);
                    continue;
                }
                if let Message::McpRequest(m) = pkt.message {
                    self.handle_mcp_request(cfd, rid, m.json);
                    continue;
                }
                if matches!(
                    pkt.message,
                    Message::ImageFetch(_) | Message::ImageUpload(_)
                ) {
                    let cookie = c.cookie;
                    let reply = ReplyTo::Ipc {
                        fd: cfd,
                        cookie,
                        rid,
                    };
                    if let Err(e) = authorize_message(&c.caller, &pkt.message)
                        .and_then(|_| self.queue_image(reply.clone(), pkt.message))
                    {
                        self.send_rpc_replies(
                            SessionId(0),
                            vec![(
                                reply,
                                Message::ErrorResponse(ErrorResponse {
                                    code: e.code,
                                    message: e.message,
                                }),
                            )],
                        );
                    }
                    continue;
                }
                if let Message::TranscriptFind(ref query) = pkt.message {
                    let cookie = c.cookie;
                    if let Err(e) = authorize_message(&c.caller, &pkt.message).and_then(|_| {
                        self.queue_lookup(
                            query.clone(),
                            LookupClient::Ipc {
                                fd: cfd,
                                cookie,
                                rid,
                            },
                        )
                    }) {
                        self.send_rpc_replies(
                            query.session_id,
                            vec![(
                                ReplyTo::Ipc {
                                    fd: cfd,
                                    cookie,
                                    rid,
                                },
                                Message::ErrorResponse(ErrorResponse {
                                    code: e.code,
                                    message: e.message,
                                }),
                            )],
                        );
                    }
                    continue;
                }
                let reply = ReplyTo::Ipc {
                    fd: cfd,
                    cookie: c.cookie,
                    rid,
                };
                if self.use_holders {
                    if let Message::TerminalCreate(ref tc) = pkt.message {
                        let caller = self
                            .clients
                            .get(&cfd)
                            .map(|c| c.caller.clone())
                            .unwrap_or_default();
                        match authorize_message(&caller, &pkt.message)
                            .and_then(|_| self.start_async_holder_create(reply, tc))
                        {
                            Ok(()) => continue,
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
                }
                match self.dispatch_async_holder(reply, &pkt.message) {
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
            let request_start = Instant::now();
            self.ipc_audit = None;
            let handled = self.handle_request(cfd, pkt.message);
            self.finish_ipc_audit(handled.as_ref().err());
            self.loop_stats.section("ipc.request", request_start);
            match handled {
                Ok((reply, replay_from)) => {
                    self.enqueue_reply(cfd, rid, reply);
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
            // Never interrupt a partially written frame. Stage at most one
            // history block per writable event, behind interactive traffic.
            if c.outgoing.is_empty() && !c.transcripts.is_empty() {
                if c.caller.expires_at_ms != 0 && wall_now_ms() >= c.caller.expires_at_ms {
                    c.drop_flag = true;
                    return;
                }
                if let Some(packet) = c.transcripts.next_packet() {
                    let Ok(raw) = encode(&packet) else {
                        c.drop_flag = true;
                        return;
                    };
                    c.queued += raw.len();
                    c.outgoing.push_back((Rc::new(raw), 0));
                }
            }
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
            if c.closing && c.outgoing.is_empty() && c.transcripts.is_empty() {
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
            log_info("server", &format!("stopping on signal {sig}"));
            self.running = false;
            return;
        }
        loop {
            let mut status: libc::c_int = 0;
            let pid = unsafe { libc::waitpid(-1, &mut status, libc::WNOHANG) };
            if pid <= 0 {
                break;
            }
            if self
                .context_jobs
                .iter()
                .any(|job| job.child.id() == pid as u32)
            {
                self.poll_context_jobs(Some(pid));
                continue;
            }
            if self.fleet.reaped(&self.ep, pid) {
                self.drain_fleet_actions();
                continue;
            }
            if self.activity.reaped(pid, status) {
                continue;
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
            } else {
                crate::ws_v2_mesh::note_reaped_child(pid, status);
            }
        }
    }

    /// Handle a client's WebSocket requests, at most
    /// `REQUESTS_PER_CLIENT_TURN` now and the rest from the backlog.
    fn run_ws_requests(&mut self, fd: RawFd, texts: Vec<String>) {
        if texts.is_empty() {
            return;
        }
        let Some((client_id, _)) = self.ws_v2.client_info(fd) else {
            return;
        };
        // Requests already waiting for this client run first.
        let queued = self.ws_backlog.iter().any(|(_, id, _)| *id == client_id);
        // A flood is handled as it arrives once the backlog is large:
        // holding more of it in memory would not make anyone wait less.
        let limit = if queued {
            0
        } else if self.ws_backlog.len() >= WS_BACKLOG_MAX {
            usize::MAX
        } else {
            REQUESTS_PER_CLIENT_TURN
        };
        let mut texts = texts.into_iter();
        for txt in texts.by_ref().take(limit) {
            let request_start = Instant::now();
            self.handle_ws_v2_message(fd, &txt);
            self.loop_stats.section("ws_v2.request", request_start);
        }
        self.ws_backlog.extend(texts.map(|txt| (fd, client_id, txt)));
    }

    /// Give each client with requests waiting one more turn.
    fn drain_request_backlog(&mut self) {
        for cfd in std::mem::take(&mut self.ipc_backlog) {
            if self.clients.contains_key(&cfd) {
                self.process_client_requests(cfd);
            }
        }
        let mut turns: BTreeMap<u64, usize> = BTreeMap::new();
        let mut later = VecDeque::new();
        for (fd, client_id, txt) in std::mem::take(&mut self.ws_backlog) {
            // The descriptor may now belong to another client.
            if self.ws_v2.client_info(fd).map(|(id, _)| id) != Some(client_id) {
                continue;
            }
            let turn = turns.entry(client_id).or_insert(0);
            if *turn >= REQUESTS_PER_CLIENT_TURN {
                later.push_back((fd, client_id, txt));
                continue;
            }
            *turn += 1;
            let request_start = Instant::now();
            self.handle_ws_v2_message(fd, &txt);
            self.loop_stats.section("ws_v2.request", request_start);
        }
        // Requests that arrived while draining are behind the ones kept.
        later.extend(std::mem::take(&mut self.ws_backlog));
        self.ws_backlog = later;
    }

    fn next_timeout_ms(&self) -> i32 {
        if !self.ipc_backlog.is_empty() || !self.ws_backlog.is_empty() {
            return 0;
        }
        let now = steady_now_ms();
        let mut soonest = now + 500;
        if !self.context_jobs.is_empty() {
            soonest = soonest.min(now + 20);
        }
        for wait in self.pending_enters.values() {
            soonest = soonest.min(wait.due);
        }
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
        if !self.late_holders.values().any(|p| p.in_flight) {
            for p in self.late_holders.values() {
                soonest = soonest.min(p.next_retry_ms);
            }
        }
        for r in self.reconnect_retry.values() {
            soonest = soonest.min(r.due_ms);
        }
        let ws_t = self.ws_v2.next_timeout_ms(now);
        soonest = soonest.min(now + ws_t);
        if let Some(ft) = self.fleet.next_timeout_ms(now) {
            soonest = soonest.min(now + ft);
        }
        if let Some(mt) = self.mesh_server.as_ref().and_then(|m| m.next_timeout_ms(now)) {
            soonest = soonest.min(now + mt);
        }
        if let Some(at) = self.activity.next_timeout_ms(now) {
            soonest = soonest.min(now + at);
        }
        if self.reboot_cfg.mode == side2_core::RebootRecoveryMode::Eager
            && !self.pending_recoveries.is_empty()
            && self.auto_recovered_count < self.reboot_cfg.max_auto
        {
            soonest = soonest.min(self.next_recovery_ms);
        }
        if soonest <= now {
            0
        } else {
            (soonest - now).min(500) as i32
        }
    }

    pub(crate) fn watch_transcript(
        &mut self,
        cookie: u64,
        path: &str,
        offset: u64,
        max_bytes: u32,
    ) -> Result<side2_proto::TranscriptUpdate, Problem> {
        self.transcript_watcher
            .ensure_registered(|fd| self.ep.add(fd, epoll::EventFlags::IN))?;
        self.transcript_watcher
            .watch(cookie, path, offset, max_bytes)
    }

    fn drain_transcript_watcher(&mut self, poll_inotify: bool) {
        let updates = if poll_inotify {
            self.transcript_watcher.drain()
        } else {
            self.transcript_watcher.drain_pending(side2_core::DEFAULT_TICK_BUDGET_BYTES)
        };
        for (cookie, upd) in updates {
            if cookie == WS_V2_TRANSCRIPT_COOKIE {
                let ws = self.store.workspace().clone();
                self.ws_v2
                    .on_transcript_update(&self.ep, &upd, &self.local_host, &ws);
                continue;
            }
            let target_fd = self
                .clients
                .iter()
                .find(|(_, c)| c.cookie == cookie && c.ready && !c.drop_flag && !c.closing)
                .map(|(&fd, _)| fd);
            if let Some(cfd) = target_fd {
                self.enqueue_reply(cfd, RequestId(0), Message::TranscriptUpdate(upd));
            }
        }
    }

    /// Run until a termination signal arrives. Returns the process exit
    /// code: zero for a requested stop, non-zero when the loop itself failed,
    /// so that a service manager restarts the daemon.
    pub fn run(&mut self) -> i32 {
        let mut exit_code = 0;
        let mut events = epoll::EventVec::with_capacity(64);
        while self.running {
            let timeout = if self.transcript_watcher.has_pending_work() {
                0
            } else {
                self.next_timeout_ms()
            };
            if let Err(e) = self.ep.wait(&mut events, timeout) {
                log_error("server", &format!("event loop failed: {}", e.message));
                exit_code = 1;
                break;
            }
            let iteration_start = Instant::now();
            let list: Vec<(RawFd, epoll::EventFlags)> = events
                .iter()
                .map(|ev| (ev.data.u64() as RawFd, ev.flags))
                .collect();
            let tw_fd = self.transcript_watcher.raw_fd();
            for (efd, flags) in list {
                if !self.running {
                    break;
                }
                let section_start = Instant::now();
                let section;
                if efd == self.listener.as_raw_fd() {
                    section = "ipc_accept";
                    while let Some(sock) =
                        accept_unix_nonblock(&self.ep, self.listener.as_raw_fd(), "ipc accept")
                    {
                        let fd = sock.as_raw_fd();
                        if self
                            .ep
                            .add(fd, epoll::EventFlags::IN | epoll::EventFlags::RDHUP)
                            .is_ok()
                        {
                            let cookie = self.next_client_cookie;
                            self.next_client_cookie += 1;
                            self.clients.insert(fd, Client::new(sock, cookie));
                        }
                    }
                } else if self.ws_v2.accept_if_listener(&self.ep, efd) {
                    // Accepted incoming WS / WSS connection(s)
                    section = "ws_accept";
                } else if efd == self.signals.as_raw_fd() {
                    section = "signal";
                    self.handle_signal();
                } else if efd == self.wakeup_efd.as_raw_fd() {
                    section = "worker_results";
                    drain_eventfd(self.wakeup_efd.as_raw_fd());
                    self.poll_lookups();
                    self.poll_resumes();
                    self.poll_images();
                    self.poll_reconnects();
                    self.poll_launches();
                    self.poll_mesh_async();
                } else if tw_fd == Some(efd) {
                    section = "transcript_watch";
                    self.drain_transcript_watcher(true);
                } else if self.fleet.owns_fd(efd) {
                    section = "fleet";
                    self.fleet.on_event(&self.ep, efd, flags);
                    self.drain_fleet_actions();
                } else if self.mesh_server.as_ref().is_some_and(|m| m.owns_fd(efd)) {
                    section = "mesh_server";
                    if let Some(mut ms) = self.mesh_server.take() {
                        ms.handle_fd(&self.ep, efd, flags, &mut self.audit);
                        self.mesh_server = Some(ms);
                    }
                } else if self.activity.owns_fd(efd) {
                    section = "activity";
                    let snap = if self.activity.is_listener(efd) {
                        self.build_activity_snapshot()
                    } else {
                        String::new()
                    };
                    self.activity
                        .on_event(&self.ep, efd, flags, &|| snap.clone());
                } else if self.masters.contains_key(&efd) {
                    section = "terminal_io";
                    self.handle_terminal_fd(efd, flags);
                } else if self.ws_v2.owns_fd(efd) {
                    section = "ws_v2";
                    let (needs_upgrade, mut texts, _alive) =
                        self.ws_v2.pump_client_io(&self.ep, efd, flags);
                    if needs_upgrade {
                        let terms = self.collect_ws_terminal_infos();
                        let ws = self.store.workspace().clone();
                        let listeners = self.ws_v2.listeners_json();
                        let local_host = self.local_host.clone();
                        let did = self.id.0;
                        let boot_id = self.boot_id.clone();
                        let epoch = self.ws_v2.epoch;
                        let cursor = self.ws_v2.cursor;
                        let fleet_peers = self.fleet.list_peers();
                        let unavailable = self.unavailable.clone();
                        let pipelined = self.ws_v2.try_upgrade_client(
                            &self.ep,
                            efd,
                            &mut self.auth,
                            |caller| {
                                crate::ws_v2::build_welcome_json(
                                    caller,
                                    &local_host,
                                    did,
                                    &boot_id,
                                    epoch,
                                    cursor,
                                    &ws,
                                    &terms,
                                    listeners,
                                    &fleet_peers,
                                    &unavailable,
                                )
                            },
                        );
                        texts.extend(pipelined);
                    }
                    self.run_ws_requests(efd, texts);
                } else if self.clients.contains_key(&efd) {
                    section = "ipc";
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
                } else {
                    // Event for an fd that was closed earlier in this batch.
                    section = "stale_fd";
                }
                self.loop_stats.section(section, section_start);
            }

            if self.running && (!self.ipc_backlog.is_empty() || !self.ws_backlog.is_empty()) {
                let start = Instant::now();
                self.drain_request_backlog();
                self.loop_stats.section("request_backlog", start);
            }

            // Sections named `housekeeping.*` are parts of `housekeeping`.
            let housekeeping_start = Instant::now();
            if self.transcript_watcher.has_pending_work() {
                let start = Instant::now();
                self.drain_transcript_watcher(false);
                self.loop_stats.section("housekeeping.transcript_drain", start);
            }
            self.poll_reconnects();
            self.poll_launches();
            self.poll_mesh_async();
            let start = Instant::now();
            self.probe_local_agents();
            self.loop_stats.section("housekeeping.agent_probe", start);
            let start = Instant::now();
            self.tick_reboot_recovery();
            self.loop_stats.section("housekeeping.reboot_recovery", start);

            // Expire timed-out pending holder RPCs, fleet, mesh, activity & WS idle pings
            let now = steady_now_ms();
            self.poll_context_jobs(None);
            self.drain_submits(now);
            self.fleet.tick(&self.ep, now);
            self.drain_fleet_actions();
            if let Some(ms) = self.mesh_server.as_mut() {
                ms.tick(&self.ep, now);
            }
            if self.activity.push_due(now) {
                let snap = self.build_activity_snapshot();
                self.activity.push(now, snap);
            }
            for (cookie, packet) in self.ws_v2.tick(&self.ep, now) {
                self.fleet.forward_from_client(&self.ep, cookie, packet);
            }
            self.drain_fleet_actions();
            let start = Instant::now();
            self.ws_v2.flush_terminal_frames(
                &self.ep,
                &self.terminals,
                &self.local_host,
                self.store.workspace(),
            );
            self.loop_stats.section("housekeeping.ws_frame_flush", start);
            let (dropped, unwatch_paths, dropped_peer_cookies) =
                self.ws_v2.cleanup_dropped(&self.ep);
            if !dropped.is_empty() {
                self.lookups.forget_web_clients(&dropped);
                for terminal in self.terminals.values_mut() {
                    terminal.forget_web_clients(&dropped);
                }
            }
            self.poll_mesh_async();
            for p in unwatch_paths {
                self.transcript_watcher.unwatch(WS_V2_TRANSCRIPT_COOKIE, &p);
            }
            for pcookie in dropped_peer_cookies {
                self.ws_peer_cookie_owner.remove(&pcookie);
                self.fleet.unbind_client(&self.ep, pcookie);
            }
            self.drain_fleet_actions();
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
                if let Some(c) = self.clients.remove(&cfd) {
                    for t in self.terminals.values_mut() {
                        t.forget_client(cfd);
                    }
                    if c.fleet_bound_peer.is_some() {
                        self.fleet.unbind_client(&self.ep, c.cookie);
                    }
                    self.transcript_watcher.remove_client(c.cookie);
                    self.lookups.forget_ipc(c.cookie);
                    for res in self.mcp.disconnected(c.cookie) {
                        self.emit_prompt_result(res);
                    }
                }
            }
            self.drain_fleet_actions();

            self.retry_late_holders();
            self.retry_reconnects(now);
            self.audit.flush_idle_input(wall_now_ms());
            self.store.flush_focus(false);
            let start = Instant::now();
            self.sweep_reaper();
            self.loop_stats.section("housekeeping.reaper", start);
            let start = Instant::now();
            self.flush_terminal_timestamps(false);
            self.loop_stats.section("housekeeping.timestamps_flush", start);
            self.loop_stats.section("housekeeping", housekeeping_start);
            self.loop_stats.iteration(iteration_start);
        }
        self.flush_terminal_timestamps(true);
        self.store.flush_focus(true);
        self.audit.flush_input();
        exit_code
    }
}

impl Drop for DaemonServer {
    fn drop(&mut self) {
        self.flush_terminal_timestamps(true);
        for job in &mut self.context_jobs {
            unsafe {
                libc::kill(-(job.child.id() as i32), libc::SIGKILL);
            }
            let _ = job.child.wait();
        }
        self.fleet.stop(&self.ep);
        if let Some(ms) = self.mesh_server.as_mut() {
            ms.stop(&self.ep);
        }
        self.activity.stop(&self.ep);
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
                "--no-ws-unix" => cfg.disable_ws_unix = true,
                "--allow-cleartext-ws" => cfg.ws_v2.allow_cleartext_ws = true,
                "--ws-v2-tls" => cfg.ws_v2.ws_v2_tls = true,
                "--no-auto-update" => cfg.auto_update_mode = "off".into(),
                "--mesh-listen" => {
                    cfg.mesh_listen = next_val(&mut i, "--mesh-listen")?;
                }
                "--auto-update" => {
                    cfg.auto_update_mode =
                        parse_auto_update_mode(&next_val(&mut i, "--auto-update")?, "--auto-update")?;
                }
                "--update-channel" => {
                    let ch = next_val(&mut i, "--update-channel")?;
                    if !matches!(ch.as_str(), "stable" | "canary") {
                        return Err(format!("invalid --update-channel '{ch}'"));
                    }
                    cfg.update_channel = ch;
                }
                "--lsp-cmd" => {
                    let _ = next_val(&mut i, opt)?;
                }
                "--socket" => cfg.socket_path = PathBuf::from(next_val(&mut i, "--socket")?),
                "--state-dir" => cfg.state_dir = PathBuf::from(next_val(&mut i, "--state-dir")?),
                "--ws-unix" => {
                    cfg.disable_ws_unix = false;
                    cfg.ws_v2.ws_unix_path = Some(PathBuf::from(next_val(&mut i, "--ws-unix")?));
                }
                "--ws-v2-listen" => {
                    cfg.ws_v2.tcp_listen_addr = next_val(&mut i, "--ws-v2-listen")?;
                }
                "--ws-v2-tls-listen" => {
                    cfg.ws_v2.tls_listen_addr = next_val(&mut i, "--ws-v2-tls-listen")?;
                }
                "--ws-v2-tls-cert" => {
                    cfg.ws_v2.tls_cert_path = PathBuf::from(next_val(&mut i, "--ws-v2-tls-cert")?);
                }
                "--ws-v2-tls-key" => {
                    cfg.ws_v2.tls_key_path = PathBuf::from(next_val(&mut i, "--ws-v2-tls-key")?);
                }
                "--ws-v2-idle-ping-ms" => {
                    let raw = next_val(&mut i, "--ws-v2-idle-ping-ms")?;
                    cfg.ws_v2.idle_ping_ms = parse_reboot_recovery_uint(&raw, "--ws-v2-idle-ping-ms")?;
                }
                "--reboot-recovery" => {
                    cfg.reboot.mode = parse_reboot_recovery_mode(
                        &next_val(&mut i, "--reboot-recovery")?,
                        "--reboot-recovery",
                    )?;
                }
                "--reboot-recovery-stagger-ms" => {
                    cfg.reboot.stagger_ms = parse_reboot_recovery_uint(
                        &next_val(&mut i, "--reboot-recovery-stagger-ms")?,
                        "--reboot-recovery-stagger-ms",
                    )?;
                }
                "--reboot-recovery-max" => {
                    cfg.reboot.max_auto = parse_reboot_recovery_uint(
                        &next_val(&mut i, "--reboot-recovery-max")?,
                        "--reboot-recovery-max",
                    )? as usize;
                }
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
                other => {
                    if let Some(v) = other.strip_prefix("--socket=") {
                        cfg.socket_path = PathBuf::from(v);
                    } else if let Some(v) = other.strip_prefix("--state-dir=") {
                        cfg.state_dir = PathBuf::from(v);
                    } else if let Some(v) = other.strip_prefix("--ws-unix=") {
                        cfg.disable_ws_unix = false;
                        cfg.ws_v2.ws_unix_path = Some(PathBuf::from(v));
                    } else if let Some(v) = other.strip_prefix("--ws-v2-listen=") {
                        cfg.ws_v2.tcp_listen_addr = v.to_string();
                    } else if let Some(v) = other.strip_prefix("--ws-v2-tls-listen=") {
                        cfg.ws_v2.tls_listen_addr = v.to_string();
                    } else if let Some(v) = other.strip_prefix("--ws-v2-tls-cert=") {
                        cfg.ws_v2.tls_cert_path = PathBuf::from(v);
                    } else if let Some(v) = other.strip_prefix("--ws-v2-tls-key=") {
                        cfg.ws_v2.tls_key_path = PathBuf::from(v);
                    } else if let Some(v) = other.strip_prefix("--ws-v2-idle-ping-ms=") {
                        cfg.ws_v2.idle_ping_ms =
                            parse_reboot_recovery_uint(v, "--ws-v2-idle-ping-ms")?;
                    } else if let Some(v) = other.strip_prefix("--reboot-recovery=") {
                        cfg.reboot.mode = parse_reboot_recovery_mode(v, "--reboot-recovery")?;
                    } else if let Some(v) = other.strip_prefix("--reboot-recovery-stagger-ms=") {
                        cfg.reboot.stagger_ms =
                            parse_reboot_recovery_uint(v, "--reboot-recovery-stagger-ms")?;
                    } else if let Some(v) = other.strip_prefix("--reboot-recovery-max=") {
                        cfg.reboot.max_auto =
                            parse_reboot_recovery_uint(v, "--reboot-recovery-max")? as usize;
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
                    } else if let Some(v) = other.strip_prefix("--mesh-listen=") {
                        cfg.mesh_listen = v.to_string();
                    } else if let Some(v) = other.strip_prefix("--auto-update=") {
                        cfg.auto_update_mode = parse_auto_update_mode(v, "--auto-update")?;
                    } else if let Some(v) = other.strip_prefix("--update-channel=") {
                        if !matches!(v, "stable" | "canary") {
                            return Err(format!("invalid --update-channel '{v}'"));
                        }
                        cfg.update_channel = v.to_string();
                    } else if other.starts_with("--lsp-cmd=") {
                        // Dropped editor LSP flag accepted cleanly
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

    if !(100..=86_400_000).contains(&cfg.ws_v2.idle_ping_ms) {
        eprintln!("side2d: --ws-v2-idle-ping-ms must be between 100 and 86400000");
        return 1;
    }
    match DaemonServer::new(cfg) {
        Ok(mut srv) => srv.run(),
        Err(e) => {
            eprintln!("side2d: {e}");
            1
        }
    }
}

fn parse_proc_stat_ppid(stat: &str) -> Option<i32> {
    let close = stat.rfind(')')?;
    let rest = stat.get(close + 1..)?.trim_start();
    let mut parts = rest.split_whitespace();
    let _state = parts.next()?;
    let ppid_str = parts.next()?;
    ppid_str.parse::<i32>().ok().filter(|&p| p > 0)
}

fn is_shared_codex_daemon_cmdline(argv: &[&str]) -> bool {
    let has_app_server = argv.contains(&"app-server");
    let has_managed_daemon = argv.contains(&"--managed-daemon");
    let has_codex = argv
        .iter()
        .any(|a| *a == "codex" || a.ends_with("/codex") || a.contains("codex"));
    has_app_server && has_managed_daemon && has_codex
}

fn is_shared_codex_daemon_mcp_client(peer_pid: i32) -> bool {
    if peer_pid <= 1 {
        return false;
    }
    let mut cur = peer_pid;
    for _ in 0..4 {
        let Ok(stat) = std::fs::read_to_string(format!("/proc/{cur}/stat")) else {
            break;
        };
        let Some(ppid) = parse_proc_stat_ppid(&stat) else {
            break;
        };
        if ppid <= 1 || ppid == cur {
            break;
        }
        if let Ok(raw) = std::fs::read(format!("/proc/{ppid}/cmdline")) {
            let parts: Vec<&str> = raw
                .split(|&b| b == 0)
                .filter(|s| !s.is_empty())
                .filter_map(|s| std::str::from_utf8(s).ok())
                .collect();
            if is_shared_codex_daemon_cmdline(&parts) {
                return true;
            }
        }
        cur = ppid;
    }
    false
}

#[cfg(test)]
mod reconnect_retry_tests {
    use super::*;

    #[test]
    fn retry_delay_doubles_up_to_the_cap() {
        let mut delay = next_reconnect_delay_ms(None);
        assert_eq!(delay, RECONNECT_RETRY_FIRST_MS);
        let mut seen = vec![delay];
        for _ in 0..8 {
            delay = next_reconnect_delay_ms(Some(delay));
            seen.push(delay);
        }
        assert_eq!(&seen[..6], &[250, 500, 1000, 2000, 4000, 5000]);
        assert_eq!(*seen.last().unwrap(), RECONNECT_RETRY_MAX_MS);
    }
}

#[cfg(test)]
mod prompt_routing_tests {
    use super::{is_shared_codex_daemon_cmdline, parse_proc_stat_ppid};

    #[test]
    fn parses_proc_stat_ppid_with_parens_in_comm() {
        let stat = "23720 (side2ctl (mcp)) S 26778 26778 26778 0 -1 4194304";
        assert_eq!(parse_proc_stat_ppid(stat), Some(26778));
    }

    #[test]
    fn detects_shared_codex_managed_daemon_only() {
        let shared = [
            "/home/example/.codex/packages/app-server-daemon/releases/0.179.0/bin/codex",
            "app-server",
            "--listen",
            "unix://",
            "--managed-daemon",
        ];
        assert!(is_shared_codex_daemon_cmdline(&shared));

        let no_daemon = [
            "/home/example/.local/bin/codex",
            "--no-daemon",
            "resume",
            "abc",
        ];
        assert!(!is_shared_codex_daemon_cmdline(&no_daemon));

        let agy = ["agy", "--resume", "abc"];
        assert!(!is_shared_codex_daemon_cmdline(&agy));
    }
}

#[cfg(test)]
mod foreground_tests {
    use super::*;

    #[test]
    fn nanocoder_reattached_stale_hook() {
        let mut probe = AgentProbeState::default();
        let status = AgentStatusUpdate {
            source: "hook".into(),
            harness: "nanocoder".into(),
            state: AgentState::Idle,
            ..Default::default()
        };
        assert!(!probe.observe_agent(&status, false));
        probe.process.pid = 1;
        assert!(probe.observe_agent(&status, false));
        assert!(!probe.observe_agent(&status, false));
    }

    #[test]
    fn nanocoder_shell_then_another_agent_without_a_resume_id() {
        let mut probe = AgentProbeState::default();
        let mut status = AgentStatusUpdate::default();
        probe.process = ForegroundAgent {
            harness: "nanocoder".into(),
            pid: i32::MAX,
            start_time_ms: 1,
            ..Default::default()
        };
        assert!(!probe.observe_agent(&status, false));
        assert_eq!(probe.discovered_harness, "nanocoder");
        status.harness = "nanocoder".into();
        probe.process = ForegroundAgent::default();
        assert!(!probe.observe_agent(&status, false)); // Inconclusive /proc sample.
        probe.process.pid = 1;
        assert!(probe.observe_agent(&status, false));
        assert!(probe.discovered_harness.is_empty());
        assert!(!probe.observe_agent(&status, false));
        probe.process.harness = "agy".into();
        probe.process.start_time_ms = 10;
        assert!(probe.observe_agent(&status, false));
        assert_eq!(probe.discovered_harness, "agy");
        assert!(!probe.observe_agent(&status, false));
    }

    #[test]
    fn temporary_command_then_reused_pid_and_resume() {
        let mut probe = AgentProbeState::default();
        let mut status = AgentStatusUpdate::default();
        status.harness = "codex".into();
        status.external_session_id = "old".into();
        let mut agent = ForegroundAgent {
            pid: 42,
            start_time_ms: 1000,
            harness: "codex".into(),
            ..Default::default()
        };
        probe.process = agent.clone();
        assert!(!probe.observe_agent(&status, false));
        probe.process = ForegroundAgent::default();
        assert!(!probe.observe_agent(&status, false));
        probe.process = agent.clone();
        assert!(!probe.observe_agent(&status, false));
        agent.start_time_ms += 500;
        probe.process = agent.clone();
        assert!(probe.observe_agent(&status, false));
        assert!(probe.discovered_external_id.is_empty());
        agent.external_session_id = "resume".into();
        probe.process = agent;
        assert!(!probe.observe_agent(&status, true));
        assert!(probe.observe_agent(&status, false));
        assert_eq!(probe.discovered_external_id, "resume");
        assert!(!probe.observe_agent(&status, false));
    }

    #[test]
    fn exit_codex_to_shell_then_launch_claude_updates_target() {
        let mut probe = AgentProbeState::default();
        let mut status = AgentStatusUpdate {
            harness: "codex".into(),
            external_session_id: "codex-1".into(),
            state: AgentState::Idle,
            ..Default::default()
        };
        // Codex running at a fake exited PID (i32::MAX does not exist -> has_exited() is true
        // once foreground switches back to shell, while still observing it when foreground).
        probe.process = ForegroundAgent {
            pid: i32::MAX,
            start_time_ms: 1000,
            harness: "codex".into(),
            external_session_id: "codex-1".into(),
            ..Default::default()
        };
        assert!(!probe.observe_agent(&status, false));

        // Failed /proc sample must NOT clear codex.
        probe.process = ForegroundAgent::default();
        assert!(!probe.observe_agent(&status, false));

        // Confirmed exit back to live shell (pid=1, harness="") clears harness & ext id.
        probe.process = ForegroundAgent {
            pid: 1,
            ..Default::default()
        };
        assert!(probe.observe_agent(&status, false));
        assert!(probe.discovered_harness.is_empty());
        assert!(probe.discovered_external_id.is_empty());
        assert!(!probe.observe_agent(&status, false));

        // Launching claude in the same shell sets claude as the new resume target.
        status.harness.clear();
        status.external_session_id.clear();
        probe.process = ForegroundAgent {
            pid: std::process::id() as i32,
            start_time_ms: 2000,
            harness: "claude".into(),
            external_session_id: "claude-2".into(),
            ..Default::default()
        };
        assert!(probe.observe_agent(&status, false));
        assert_eq!(probe.discovered_harness, "claude");
        assert_eq!(probe.discovered_external_id, "claude-2");
    }
}
