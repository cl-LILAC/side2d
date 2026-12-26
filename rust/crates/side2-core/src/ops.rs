//! Declarative operation classification, scopes, and caller authorization.
//! Exact port of `daemon/ops.{hpp,cpp}`.

use side2_proto::{ErrorCode, Message, Problem};

pub struct Scope;

impl Scope {
    pub const NONE: u64 = 0;
    pub const WORKSPACE_READ: u64 = 1 << 0;
    pub const WORKSPACE_WRITE: u64 = 1 << 1;
    pub const TERM_META: u64 = 1 << 2;
    pub const TERM_READ: u64 = 1 << 3;
    pub const TERM_WRITE: u64 = 1 << 4;
    pub const TERM_SIGNAL: u64 = 1 << 5;
    pub const TERM_LIFECYCLE: u64 = 1 << 6;
    pub const BUFFER_READ: u64 = 1 << 7;
    pub const BUFFER_PROPOSE: u64 = 1 << 8;
    pub const BUFFER_WRITE: u64 = 1 << 9;
    pub const TRANSCRIPT_READ: u64 = 1 << 10;
    pub const PROMPT_READ: u64 = 1 << 11;
    pub const PROMPT_ANSWER: u64 = 1 << 12;
    pub const FLEET_READ: u64 = 1 << 13;
    pub const FLEET_ROUTE: u64 = 1 << 14;
    pub const CONFIG_READ: u64 = 1 << 15;
    pub const CONFIG_WRITE: u64 = 1 << 16;
    pub const ADMIN: u64 = 1 << 17;
    pub const ADMIN_TOKENS: u64 = 1 << 18;
    pub const ADMIN_MESH: u64 = 1 << 19;
    pub const ADMIN_UPDATE: u64 = 1 << 20;
    pub const AGENT_OBSERVE: u64 = 1 << 21;
    pub const AGENT_LAUNCH: u64 = 1 << 22;
    pub const AGENT_OWNED: u64 = 1 << 23;
    pub const AGENT_GRANTED: u64 = 1 << 24;
    pub const AGENT_ACTIONS: u64 = Self::AGENT_LAUNCH | Self::AGENT_OWNED | Self::AGENT_GRANTED;
    pub const AGENT_SCOPES: u64 = Self::AGENT_OBSERVE | Self::AGENT_ACTIONS;
    pub const ALL: u64 = !0u64;
}

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum OpKind {
    Read,
    IdempotentWrite,
    NonIdempotentWrite,
    Lifecycle,
    Admin,
}

#[derive(Debug, Clone)]
pub struct CallerContext {
    pub principal: String,
    pub auth_kind: String,
    pub scopes: u64,
    pub conn_generation: u64,
    pub req_id: u64,
    pub op_id: String,
    pub token_id: String,
    pub expires_at_ms: u64,
    pub v1_only: bool,
    pub allowed_hosts: Vec<String>,
    pub allowed_space_ids: Vec<u64>,
    pub allowed_session_ids: Vec<u64>,
}

/// The default caller is nobody and may do nothing. A connection holds it
/// until it has been identified, so a path that forgets to identify the
/// caller fails closed.
impl Default for CallerContext {
    fn default() -> Self {
        Self {
            principal: "unauthenticated".into(),
            auth_kind: "none".into(),
            scopes: Scope::NONE,
            conn_generation: 0,
            req_id: 0,
            op_id: String::new(),
            token_id: String::new(),
            expires_at_ms: 0,
            v1_only: false,
            allowed_hosts: Vec::new(),
            allowed_space_ids: Vec::new(),
            allowed_session_ids: Vec::new(),
        }
    }
}

impl CallerContext {
    /// The owner of this daemon, connected over its Unix socket and
    /// checked by peer credentials. Holds every scope.
    pub fn local_peer() -> Self {
        Self {
            principal: "local".into(),
            auth_kind: "uds_peercred".into(),
            scopes: Scope::ALL,
            ..Self::default()
        }
    }

    pub fn resource_scoped(&self) -> bool {
        !self.allowed_space_ids.is_empty() || !self.allowed_session_ids.is_empty()
    }
}

#[derive(Debug, Clone, Copy)]
pub struct OpSpec {
    pub name: &'static str,
    pub kind: OpKind,
    pub required_scopes: u64,
    pub allowed_from_client: bool,
}

pub fn permission_denied(msg: impl Into<String>) -> Problem {
    Problem::new(ErrorCode::Invalid, msg)
}

const SCOPE_NAMES: [(&str, u64); 25] = [
    ("agent:observe", Scope::AGENT_OBSERVE),
    ("agent:launch", Scope::AGENT_LAUNCH),
    ("agent:message:owned", Scope::AGENT_OWNED),
    ("agent:message:granted", Scope::AGENT_GRANTED),
    ("workspace:read", Scope::WORKSPACE_READ),
    ("workspace:write", Scope::WORKSPACE_WRITE),
    ("term:meta", Scope::TERM_META),
    ("term:read", Scope::TERM_READ),
    ("term:write", Scope::TERM_WRITE),
    ("term:signal", Scope::TERM_SIGNAL),
    ("term:lifecycle", Scope::TERM_LIFECYCLE),
    ("buffer:read", Scope::BUFFER_READ),
    ("buffer:propose", Scope::BUFFER_PROPOSE),
    ("buffer:write", Scope::BUFFER_WRITE),
    ("transcript:read", Scope::TRANSCRIPT_READ),
    ("prompt:read", Scope::PROMPT_READ),
    ("prompt:answer", Scope::PROMPT_ANSWER),
    ("fleet:read", Scope::FLEET_READ),
    ("fleet:route", Scope::FLEET_ROUTE),
    ("config:read", Scope::CONFIG_READ),
    ("config:write", Scope::CONFIG_WRITE),
    ("admin", Scope::ADMIN),
    ("admin:tokens", Scope::ADMIN_TOKENS),
    ("admin:mesh", Scope::ADMIN_MESH),
    ("admin:update", Scope::ADMIN_UPDATE),
];

const SCOPE_WILDCARDS: [(&str, u64); 8] = [
    ("workspace:*", Scope::WORKSPACE_READ | Scope::WORKSPACE_WRITE),
    (
        "term:*",
        Scope::TERM_META
            | Scope::TERM_READ
            | Scope::TERM_WRITE
            | Scope::TERM_SIGNAL
            | Scope::TERM_LIFECYCLE,
    ),
    (
        "buffer:*",
        Scope::BUFFER_READ | Scope::BUFFER_PROPOSE | Scope::BUFFER_WRITE,
    ),
    ("transcript:*", Scope::TRANSCRIPT_READ),
    ("prompt:*", Scope::PROMPT_READ | Scope::PROMPT_ANSWER),
    ("fleet:*", Scope::FLEET_READ | Scope::FLEET_ROUTE),
    ("config:*", Scope::CONFIG_READ | Scope::CONFIG_WRITE),
    (
        "admin:*",
        Scope::ADMIN | Scope::ADMIN_TOKENS | Scope::ADMIN_MESH | Scope::ADMIN_UPDATE,
    ),
];

pub fn effective_scopes(mut scopes: u64) -> u64 {
    if scopes == Scope::ALL {
        return Scope::ALL;
    }
    if (scopes & Scope::TERM_READ) != 0 {
        scopes |= Scope::TERM_META;
    }
    if (scopes & Scope::WORKSPACE_WRITE) != 0 {
        scopes |= Scope::WORKSPACE_READ;
    }
    if (scopes & Scope::BUFFER_WRITE) != 0 {
        scopes |= Scope::BUFFER_PROPOSE | Scope::BUFFER_READ;
    }
    if (scopes & Scope::CONFIG_WRITE) != 0 {
        scopes |= Scope::CONFIG_READ;
    }
    if (scopes & Scope::ADMIN) != 0 {
        scopes |= Scope::ADMIN_TOKENS | Scope::ADMIN_MESH | Scope::ADMIN_UPDATE;
    }
    scopes
}

pub fn parse_scopes(spec: &str) -> u64 {
    let mut mask = Scope::NONE;
    for raw in spec.split(|c: char| matches!(c, ',' | ';' | ' ' | '\t' | '\r' | '\n')) {
        let tok = raw.trim().to_ascii_lowercase();
        if tok.is_empty() || tok == "none" {
            continue;
        }
        if tok == "*" || tok == "all" {
            return Scope::ALL;
        }
        if let Some((_, bit)) = SCOPE_WILDCARDS.iter().find(|(n, _)| *n == tok) {
            mask |= *bit;
            continue;
        }
        if let Some((_, bit)) = SCOPE_NAMES.iter().find(|(n, _)| *n == tok) {
            mask |= *bit;
        }
    }
    mask
}

pub fn default_scopes_from_env(env_var: &str) -> u64 {
    match std::env::var(env_var) {
        Ok(v) if !v.is_empty() => parse_scopes(&v),
        _ => Scope::ALL,
    }
}

pub fn format_scopes(scopes: u64) -> String {
    if scopes == Scope::ALL {
        return "*".into();
    }
    if scopes == Scope::NONE {
        return "none".into();
    }
    let mut out = Vec::new();
    for (name, bit) in SCOPE_NAMES {
        if (scopes & bit) != 0 {
            out.push(name);
        }
    }
    if out.is_empty() {
        "none".into()
    } else {
        out.join(",")
    }
}

pub fn has_scopes(ctx: &CallerContext, required_scopes: u64) -> bool {
    if required_scopes == Scope::NONE {
        return true;
    }
    let eff = effective_scopes(ctx.scopes);
    (eff & required_scopes) == required_scopes
}

pub fn allows_host(ctx: &CallerContext, host: &str) -> bool {
    if ctx.allowed_hosts.is_empty() {
        return true;
    }
    if host.is_empty() {
        return false;
    }
    ctx.allowed_hosts.iter().any(|h| h == host)
}

pub fn allows_space(ctx: &CallerContext, space_id: u64) -> bool {
    if ctx.allowed_space_ids.is_empty() {
        return true;
    }
    ctx.allowed_space_ids.contains(&space_id)
}

pub fn allows_session(
    ctx: &CallerContext,
    session_id: u64,
    owning_space_id: Option<u64>,
) -> bool {
    if !ctx.allowed_session_ids.is_empty() && !ctx.allowed_session_ids.contains(&session_id) {
        return false;
    }
    if !ctx.allowed_space_ids.is_empty() {
        let Some(spid) = owning_space_id else {
            return false;
        };
        if !allows_space(ctx, spid) {
            return false;
        }
    }
    true
}

pub fn enforce_resource(
    ctx: &CallerContext,
    host: &str,
    space_id: Option<u64>,
    session_id: Option<u64>,
) -> Result<(), Problem> {
    if !allows_host(ctx, host) {
        return Err(permission_denied(format!(
            "permission_denied: host '{host}' is not permitted for this token"
        )));
    }
    if let Some(sp) = space_id {
        if !allows_space(ctx, sp) {
            return Err(permission_denied(format!(
                "permission_denied: space {sp} is not permitted for this token"
            )));
        }
    }
    if let Some(sid) = session_id {
        if !allows_session(ctx, sid, space_id) {
            if !ctx.allowed_space_ids.is_empty() && space_id.is_none() {
                return Err(permission_denied(format!(
                    "permission_denied: session {sid} has unknown owning space"
                )));
            }
            return Err(permission_denied(format!(
                "permission_denied: session {sid} is not permitted for this token"
            )));
        }
    }
    Ok(())
}

pub fn classify_message(msg: &Message) -> OpSpec {
    use OpKind::*;
    let op = |name, kind, required_scopes, allowed_from_client| OpSpec {
        name,
        kind,
        required_scopes,
        allowed_from_client,
    };
    match msg {
        Message::Hello(_) => op("Hello", Read, Scope::NONE, true),
        Message::Welcome(_) => op("Welcome", Read, Scope::ALL, false),
        Message::ClientNegotiate(_) => op("ClientNegotiate", Read, Scope::NONE, true),
        Message::ServerCapabilities(_) => op("ServerCapabilities", Read, Scope::ALL, false),
        Message::EventSeqMarker(_) => op("EventSeqMarker", Read, Scope::ALL, false),
        Message::Ping(_) => op("Ping", Read, Scope::NONE, true),
        Message::Pong(_) => op("Pong", Read, Scope::ALL, false),
        Message::Ack(_) => op("Ack", Read, Scope::ALL, false),
        Message::ErrorResponse(_) => op("ErrorResponse", Read, Scope::ALL, false),

        Message::TerminalCreate(_) => op("TerminalCreate", Lifecycle, Scope::TERM_LIFECYCLE, true),
        Message::TerminalCreated(_) => op("TerminalCreated", Lifecycle, Scope::ALL, false),
        Message::TerminalList(_) => op("TerminalList", Read, Scope::TERM_META, true),
        Message::TerminalListing(_) => op("TerminalListing", Read, Scope::ALL, false),
        Message::TerminalAttach(_) => op("TerminalAttach", Read, Scope::TERM_READ, true),
        Message::TerminalDetach(_) => op("TerminalDetach", IdempotentWrite, Scope::TERM_READ, true),
        Message::TerminalInputBytes(_) => {
            op("TerminalInputBytes", NonIdempotentWrite, Scope::TERM_WRITE, true)
        }
        Message::TerminalKeyEvent(_) => {
            op("TerminalKeyEvent", NonIdempotentWrite, Scope::TERM_WRITE, true)
        }
        Message::TerminalPaste(_) => {
            op("TerminalPaste", NonIdempotentWrite, Scope::TERM_WRITE, true)
        }
        Message::TerminalResize(_) => op("TerminalResize", IdempotentWrite, Scope::TERM_WRITE, true),
        Message::TerminalScrollbackRead(_) => {
            op("TerminalScrollbackRead", Read, Scope::TERM_READ, true)
        }
        Message::ScrollbackRows(_) => op("ScrollbackRows", Read, Scope::ALL, false),
        Message::TerminalBlocksRead(_) => op("TerminalBlocksRead", Read, Scope::TERM_READ, true),
        Message::TerminalBlocks(_) => op("TerminalBlocks", Read, Scope::ALL, false),
        Message::TerminalSendSignal(_) => {
            op("TerminalSendSignal", NonIdempotentWrite, Scope::TERM_SIGNAL, true)
        }
        Message::TerminalClose(_) => op("TerminalClose", Lifecycle, Scope::TERM_LIFECYCLE, true),
        Message::TerminalFrame(_) => op("TerminalFrame", Read, Scope::ALL, false),
        Message::CompactTerminalFrame(_) => op("CompactTerminalFrame", Read, Scope::ALL, false),
        Message::TerminalSignal(_) => op("TerminalSignal", Read, Scope::ALL, false),
        Message::TerminalExited(_) => op("TerminalExited", Lifecycle, Scope::ALL, false),
        Message::TerminalLifecycleEvent(_) => {
            op("TerminalLifecycleEvent", Lifecycle, Scope::ALL, false)
        }
        Message::TerminalSessionRegister(_) => op(
            "TerminalSessionRegister",
            IdempotentWrite,
            Scope::WORKSPACE_WRITE,
            true,
        ),
        Message::TerminalStatusUpdate(_) => op("TerminalStatusUpdate", Read, Scope::ALL, false),
        Message::TerminalClearFlags(_) => {
            op("TerminalClearFlags", IdempotentWrite, Scope::TERM_WRITE, true)
        }
        Message::TerminalRename(_) => {
            op("TerminalRename", IdempotentWrite, Scope::WORKSPACE_WRITE, true)
        }

        Message::AgentRpc(_) => op("AgentRpc", NonIdempotentWrite, Scope::ALL, true),
        Message::AgentRpcResult(_) => op("AgentRpcResult", Read, Scope::ALL, false),
        Message::AgentSubmit(_) => op("AgentSubmit", NonIdempotentWrite, Scope::ALL, false),
        Message::AgentTurnReport(_) => {
            op("AgentTurnReport", IdempotentWrite, Scope::TERM_WRITE, true)
        }
        Message::AgentReport(_) => op("AgentReport", IdempotentWrite, Scope::TERM_WRITE, true),
        Message::AgentStatusUpdate(_) => op("AgentStatusUpdate", Read, Scope::ALL, false),
        Message::AgentStatusList(_) => op("AgentStatusList", Read, Scope::TERM_META, true),
        Message::AgentStatusListing(_) => op("AgentStatusListing", Read, Scope::ALL, false),

        Message::BufferOpen(_) => op("BufferOpen", IdempotentWrite, Scope::BUFFER_WRITE, true),
        Message::BufferList(_) => op("BufferList", Read, Scope::BUFFER_READ, true),
        Message::BufferListing(_) => op("BufferListing", Read, Scope::ALL, false),
        Message::BufferGet(_) => op("BufferGet", Read, Scope::BUFFER_READ, true),
        Message::BufferSnapshot(_) => op("BufferSnapshot", Read, Scope::ALL, false),
        Message::BufferEdit(_) => op("BufferEdit", NonIdempotentWrite, Scope::BUFFER_WRITE, true),
        Message::BufferEditResult(_) => op("BufferEditResult", Read, Scope::ALL, false),
        Message::BufferSave(_) => op("BufferSave", IdempotentWrite, Scope::BUFFER_WRITE, true),
        Message::BufferClose(_) => op("BufferClose", Lifecycle, Scope::BUFFER_WRITE, true),
        Message::BufferUpdated(_) => op("BufferUpdated", Read, Scope::ALL, false),
        Message::BufferUndo(_) => op("BufferUndo", NonIdempotentWrite, Scope::BUFFER_WRITE, true),
        Message::BufferRedo(_) => op("BufferRedo", NonIdempotentWrite, Scope::BUFFER_WRITE, true),
        Message::BufferPosition(_) => op("BufferPosition", Read, Scope::BUFFER_READ, true),
        Message::BufferOffset(_) => op("BufferOffset", Read, Scope::ALL, false),
        Message::HistoryCheckpoint(_) => op("HistoryCheckpoint", Admin, Scope::ALL, false),
        Message::HistoryDelta(_) => op("HistoryDelta", Admin, Scope::ALL, false),
        Message::BufferHighlightsRead(_) => {
            op("BufferHighlightsRead", Read, Scope::BUFFER_READ, true)
        }
        Message::BufferHighlights(_) => op("BufferHighlights", Read, Scope::ALL, false),
        Message::BufferFoldsRead(_) => op("BufferFoldsRead", Read, Scope::BUFFER_READ, true),
        Message::BufferFolds(_) => op("BufferFolds", Read, Scope::ALL, false),
        Message::BufferAstMove(_) => op("BufferAstMove", Read, Scope::BUFFER_READ, true),
        Message::BufferAstRange(_) => op("BufferAstRange", Read, Scope::BUFFER_READ, true),
        Message::BufferRange(_) => op("BufferRange", Read, Scope::ALL, false),
        Message::BufferSetCursor(_) => {
            op("BufferSetCursor", IdempotentWrite, Scope::BUFFER_WRITE, true)
        }
        Message::BufferProposeDiff(_) => op(
            "BufferProposeDiff",
            NonIdempotentWrite,
            Scope::BUFFER_PROPOSE,
            true,
        ),
        Message::ProposalCreated(_) => op("ProposalCreated", Read, Scope::ALL, false),
        Message::BufferListProposals(_) => op("BufferListProposals", Read, Scope::BUFFER_READ, true),
        Message::ProposalListing(_) => op("ProposalListing", Read, Scope::ALL, false),
        Message::BufferResolveHunk(_) => op(
            "BufferResolveHunk",
            NonIdempotentWrite,
            Scope::BUFFER_WRITE,
            true,
        ),
        Message::ProposalsUpdated(_) => op("ProposalsUpdated", Read, Scope::ALL, false),
        Message::DiskReload(_) => op("DiskReload", Admin, Scope::ALL, false),
        Message::BufferDiagnostics(_) => op("BufferDiagnostics", Read, Scope::ALL, false),
        Message::DiagnosticsRead(_) => op("DiagnosticsRead", Read, Scope::BUFFER_READ, true),
        Message::LspHover(_) => op("LspHover", Read, Scope::BUFFER_READ, true),
        Message::LspHoverResult(_) => op("LspHoverResult", Read, Scope::ALL, false),
        Message::LspDefinition(_) => op("LspDefinition", Read, Scope::BUFFER_READ, true),
        Message::LspLocations(_) => op("LspLocations", Read, Scope::ALL, false),
        Message::LspComplete(_) => op("LspComplete", Read, Scope::BUFFER_READ, true),
        Message::LspCompletions(_) => op("LspCompletions", Read, Scope::ALL, false),
        Message::EditorContext(_) => {
            op("EditorContext", IdempotentWrite, Scope::BUFFER_WRITE, true)
        }
        Message::NavigateEditor(_) => op("NavigateEditor", Read, Scope::ALL, false),
        Message::AnnotationsUpdated(_) => op("AnnotationsUpdated", Read, Scope::ALL, false),
        Message::AnnotationsRead(_) => op("AnnotationsRead", Read, Scope::BUFFER_READ, true),

        Message::LayoutGet(_) => op("LayoutGet", Read, Scope::WORKSPACE_READ, true),
        Message::LayoutSnapshot(_) => op("LayoutSnapshot", Read, Scope::ALL, false),
        Message::LayoutSet(_) => op("LayoutSet", IdempotentWrite, Scope::WORKSPACE_WRITE, true),
        Message::LayoutUpdated(_) => op("LayoutUpdated", Read, Scope::ALL, false),
        Message::WorkspaceSearch(_) => op("WorkspaceSearch", Read, Scope::WORKSPACE_READ, true),
        Message::WorkspaceSearchResult(_) => op("WorkspaceSearchResult", Read, Scope::ALL, false),
        Message::WorkspaceState(_) => op("WorkspaceState", Read, Scope::ALL, false),
        Message::WorkspaceGet(_) => op("WorkspaceGet", Read, Scope::WORKSPACE_READ, true),
        Message::WorkspaceStateUpdated(_) => op("WorkspaceStateUpdated", Read, Scope::ALL, false),
        Message::SpaceCreate(_) => op("SpaceCreate", Lifecycle, Scope::WORKSPACE_WRITE, true),
        Message::SpaceUpdateIfRevision(_) => op(
            "SpaceUpdateIfRevision",
            IdempotentWrite,
            Scope::WORKSPACE_WRITE,
            true,
        ),
        Message::SpaceUpdate(_) => op("SpaceUpdate", IdempotentWrite, Scope::WORKSPACE_WRITE, true),
        Message::SpaceDelete(_) => op("SpaceDelete", Lifecycle, Scope::WORKSPACE_WRITE, true),
        Message::SpaceSelect(_) => op("SpaceSelect", IdempotentWrite, Scope::WORKSPACE_WRITE, true),
        Message::SpaceState(_) => op("SpaceState", Read, Scope::ALL, false),
        Message::TabCreate(_) => op("TabCreate", Lifecycle, Scope::WORKSPACE_WRITE, true),
        Message::TabUpdate(_) => op("TabUpdate", IdempotentWrite, Scope::WORKSPACE_WRITE, true),
        Message::TabAddShellIfRevision(_) => op(
            "TabAddShellIfRevision",
            Lifecycle,
            Scope::WORKSPACE_WRITE | Scope::TERM_LIFECYCLE,
            true,
        ),
        Message::TabCloseIfRevision(_) => {
            op("TabCloseIfRevision", Lifecycle, Scope::WORKSPACE_WRITE, true)
        }
        Message::TabUpdateIfRevision(_) => op(
            "TabUpdateIfRevision",
            IdempotentWrite,
            Scope::WORKSPACE_WRITE,
            true,
        ),
        Message::TabReorder(_) => op("TabReorder", IdempotentWrite, Scope::WORKSPACE_WRITE, true),
        Message::TabClose(_) => op("TabClose", Lifecycle, Scope::WORKSPACE_WRITE, true),
        Message::TabSelect(_) => op("TabSelect", IdempotentWrite, Scope::WORKSPACE_WRITE, true),
        Message::TabState(_) => op("TabState", Read, Scope::ALL, false),

        Message::PromptOpened(_) => op("PromptOpened", Read, Scope::ALL, false),
        Message::PromptsRead(_) => op("PromptsRead", Read, Scope::PROMPT_READ, true),
        Message::PromptListing(_) => op("PromptListing", Read, Scope::ALL, false),
        Message::PromptAnswer(_) => {
            op("PromptAnswer", NonIdempotentWrite, Scope::PROMPT_ANSWER, true)
        }
        Message::PromptResult(_) => op("PromptResult", Read, Scope::ALL, false),
        Message::PromptV2Opened(_) => op("PromptV2Opened", Read, Scope::PROMPT_READ, false),
        Message::PromptsV2Read(_) => op("PromptsV2Read", Read, Scope::PROMPT_READ, true),
        Message::PromptV2Listing(_) => op("PromptV2Listing", Read, Scope::PROMPT_READ, false),
        Message::PromptV2Answer(_) => op(
            "PromptV2Answer",
            NonIdempotentWrite,
            Scope::PROMPT_ANSWER,
            true,
        ),
        Message::PromptV2Result(_) => op("PromptV2Result", Read, Scope::PROMPT_READ, false),

        Message::TranscriptFind(_) => op("TranscriptFind", Read, Scope::TRANSCRIPT_READ, true),
        Message::TranscriptPath(_) => op("TranscriptPath", Read, Scope::ALL, false),
        Message::TranscriptTail(_) => op("TranscriptTail", Read, Scope::TRANSCRIPT_READ, true),
        Message::TranscriptChunk(_) => op("TranscriptChunk", Read, Scope::ALL, false),
        Message::TranscriptWatch(_) => op("TranscriptWatch", Read, Scope::TRANSCRIPT_READ, true),
        Message::TranscriptUnwatch(_) => op(
            "TranscriptUnwatch",
            IdempotentWrite,
            Scope::TRANSCRIPT_READ,
            true,
        ),
        Message::TranscriptUpdate(_) => op("TranscriptUpdate", Read, Scope::ALL, false),
        Message::TranscriptBlock(_) => op("TranscriptBlock", Read, Scope::ALL, false),
        Message::ImageFetch(_) => op("ImageFetch", Read, Scope::TRANSCRIPT_READ, true),
        Message::ImageData(_) => op("ImageData", Read, Scope::ALL, false),
        Message::ImageUpload(_) => op("ImageUpload", NonIdempotentWrite, Scope::TERM_WRITE, true),
        Message::ImageUploaded(_) => op("ImageUploaded", Read, Scope::ALL, false),

        Message::ConfigFileMeta(_) => op("ConfigFileMeta", Read, Scope::ALL, false),
        Message::ConfigManifestGet(_) => op("ConfigManifestGet", Read, Scope::CONFIG_READ, true),
        Message::ConfigManifest(_) => op("ConfigManifest", Read, Scope::ALL, false),
        Message::ConfigFileGet(_) => op("ConfigFileGet", Read, Scope::CONFIG_READ, true),
        Message::ConfigFileData(_) => op("ConfigFileData", Read, Scope::ALL, false),
        Message::ConfigFilePut(_) => {
            op("ConfigFilePut", IdempotentWrite, Scope::CONFIG_WRITE, true)
        }
        Message::ConfigChanged(_) => op("ConfigChanged", Read, Scope::ALL, false),

        Message::FleetPeersList(_) => op("FleetPeersList", Read, Scope::FLEET_READ, true),
        Message::FleetPeersListing(_) => op("FleetPeersListing", Read, Scope::ALL, false),
        Message::FleetPeerUpsert(_) => op("FleetPeerUpsert", Admin, Scope::ADMIN, true),
        Message::FleetPeerRemove(_) => op("FleetPeerRemove", Admin, Scope::ADMIN, true),
        Message::FleetPeerReconnect(_) => op("FleetPeerReconnect", Admin, Scope::ADMIN, true),
        Message::FleetPeerUpdated(_) => op("FleetPeerUpdated", Read, Scope::ALL, false),
        Message::FleetBind(_) => op("FleetBind", Read, Scope::ALL, true),

        Message::DaemonReload(_) => op("DaemonReload", Admin, Scope::ADMIN, true),
        Message::AuthenticateToken(_) => op("AuthenticateToken", Admin, Scope::NONE, true),
        Message::McpRequest(_) => op("McpRequest", NonIdempotentWrite, Scope::NONE, true),
        Message::McpResponse(_) => op("McpResponse", Read, Scope::ALL, false),
        Message::McpNotification(_) => op("McpNotification", Read, Scope::ALL, false),
    }
}

pub fn classify_ws_v2_method(method: &str) -> Option<OpSpec> {
    use OpKind::*;
    let op = |name, kind, required_scopes| {
        Some(OpSpec {
            name,
            kind,
            required_scopes,
            allowed_from_client: true,
        })
    };
    match method {
        "ping" => op("ping", Read, Scope::NONE),
        "resume" => op("resume", Read, Scope::NONE),
        "workspace.get" => op("workspace.get", Read, Scope::WORKSPACE_READ),
        "workspace.recover_sessions" => {
            op("workspace.recover_sessions", Lifecycle, Scope::TERM_LIFECYCLE)
        }
        "space.select" => op("space.select", IdempotentWrite, Scope::WORKSPACE_WRITE),
        "tab.select" => op("tab.select", IdempotentWrite, Scope::WORKSPACE_WRITE),
        "tab.update" => op("tab.update", IdempotentWrite, Scope::WORKSPACE_WRITE),
        "agent.snapshot" => op("agent.snapshot", Read, Scope::AGENT_OBSERVE),
        "agent.watch" => op("agent.watch", Read, Scope::AGENT_OBSERVE),
        "agent.launch" => op("agent.launch", Lifecycle, Scope::AGENT_LAUNCH),
        "agent.message" => op("agent.message", NonIdempotentWrite, Scope::AGENT_OWNED),
        "agent.request.get" => op("agent.request.get", Read, Scope::AGENT_ACTIONS),
        "agent.list" => op("agent.list", Read, Scope::TERM_META),
        "fleet.peer.upsert" => op("fleet.peer.upsert", Admin, Scope::ADMIN),
        "fleet.peer.remove" => op("fleet.peer.remove", Admin, Scope::ADMIN),
        "fleet.peer.reconnect" => op("fleet.peer.reconnect", Admin, Scope::ADMIN),
        "buffer.list" => op("buffer.list", Read, Scope::BUFFER_READ),
        "buffer.get" => op("buffer.get", Read, Scope::BUFFER_READ),
        "buffer.highlights" => op("buffer.highlights", Read, Scope::BUFFER_READ),
        "buffer.proposals" => op("buffer.proposals", Read, Scope::BUFFER_READ),
        "buffer.annotations" => op("buffer.annotations", Read, Scope::BUFFER_READ),
        "buffer.diagnostics" => op("buffer.diagnostics", Read, Scope::BUFFER_READ),
        "buffer.open" => op("buffer.open", IdempotentWrite, Scope::BUFFER_WRITE),
        "buffer.resolve" => op("buffer.resolve", NonIdempotentWrite, Scope::BUFFER_WRITE),
        "space.create" => op("space.create", Lifecycle, Scope::WORKSPACE_WRITE),
        "space.rename" => op("space.rename", IdempotentWrite, Scope::WORKSPACE_WRITE),
        "space.delete" => op("space.delete", Lifecycle, Scope::WORKSPACE_WRITE),
        "tab.create" => op("tab.create", Lifecycle, Scope::WORKSPACE_WRITE),
        "tab.rename" => op("tab.rename", IdempotentWrite, Scope::WORKSPACE_WRITE),
        "tab.close" => op("tab.close", Lifecycle, Scope::WORKSPACE_WRITE),
        "tab.add_shell" => op(
            "tab.add_shell",
            Lifecycle,
            Scope::WORKSPACE_WRITE | Scope::TERM_LIFECYCLE,
        ),
        "tab.select_shell" => op("tab.select_shell", IdempotentWrite, Scope::WORKSPACE_WRITE),
        "terminal.list" => op("terminal.list", Read, Scope::TERM_META),
        "terminal.create" => op("terminal.create", Lifecycle, Scope::TERM_LIFECYCLE),
        "terminal.attach" => op("terminal.attach", Read, Scope::TERM_READ),
        "terminal.detach" => op("terminal.detach", IdempotentWrite, Scope::TERM_READ),
        "terminal.input" => op("terminal.input", NonIdempotentWrite, Scope::TERM_WRITE),
        "terminal.key" => op("terminal.key", NonIdempotentWrite, Scope::TERM_WRITE),
        "terminal.paste" => op("terminal.paste", NonIdempotentWrite, Scope::TERM_WRITE),
        "terminal.resize" => op("terminal.resize", IdempotentWrite, Scope::TERM_WRITE),
        "terminal.signal" => op("terminal.signal", NonIdempotentWrite, Scope::TERM_SIGNAL),
        "terminal.rename" => op("terminal.rename", IdempotentWrite, Scope::WORKSPACE_WRITE),
        "terminal.close" => op("terminal.close", Lifecycle, Scope::TERM_LIFECYCLE),
        "terminal.clear_flags" => op("terminal.clear_flags", IdempotentWrite, Scope::TERM_WRITE),
        "terminal.scrollback" => op("terminal.scrollback", Read, Scope::TERM_READ),
        "prompt.list" => op("prompt.list", Read, Scope::PROMPT_READ),
        "prompt.answer" => op("prompt.answer", NonIdempotentWrite, Scope::PROMPT_ANSWER),
        "image.fetch" => op("image.fetch", Read, Scope::TRANSCRIPT_READ),
        "image.upload" => op("image.upload", NonIdempotentWrite, Scope::TERM_WRITE),
        "fleet.status" => op("fleet.status", Read, Scope::FLEET_READ),
        "daemon.stats" => op("daemon.stats", Read, Scope::FLEET_READ),
        "transcript.subscribe" => op("transcript.subscribe", Read, Scope::TRANSCRIPT_READ),
        "transcript.unsubscribe" => {
            op("transcript.unsubscribe", IdempotentWrite, Scope::TRANSCRIPT_READ)
        }
        "token.issue" => op("token.issue", Admin, Scope::ADMIN_TOKENS),
        "token.list" => op("token.list", Read, Scope::ADMIN_TOKENS),
        "token.revoke" => op("token.revoke", Admin, Scope::ADMIN_TOKENS),
        "mesh.identity" => op("mesh.identity", Read, Scope::ADMIN_MESH),
        "mesh.invite" => op("mesh.invite", Admin, Scope::ADMIN_MESH),
        "mesh.join" => op("mesh.join", Admin, Scope::ADMIN_MESH),
        "mesh.list" => op("mesh.list", Read, Scope::ADMIN_MESH),
        "mesh.revoke" => op("mesh.revoke", Admin, Scope::ADMIN_MESH),
        "mesh.ping" => op("mesh.ping", Read, Scope::ADMIN_MESH),
        "mesh.publish_release" => op("mesh.publish_release", Admin, Scope::ADMIN_UPDATE),
        "mesh.sync_release" => op("mesh.sync_release", Admin, Scope::ADMIN_UPDATE),
        "mesh.update_status" => op("mesh.update_status", Read, Scope::ADMIN_UPDATE),
        "mesh.config_publish" => op("mesh.config_publish", IdempotentWrite, Scope::CONFIG_WRITE),
        "mesh.config_sync" => op("mesh.config_sync", IdempotentWrite, Scope::CONFIG_WRITE),
        "mesh.config_status" => op("mesh.config_status", Read, Scope::CONFIG_READ),
        "mesh.config_rollback" => op("mesh.config_rollback", IdempotentWrite, Scope::CONFIG_WRITE),
        _ => None,
    }
}

pub fn is_agent_method(method: &str) -> bool {
    matches!(
        method,
        "agent.snapshot"
            | "agent.watch"
            | "agent.launch"
            | "agent.message"
            | "agent.request.get"
    )
}

pub fn authorize_message(ctx: &CallerContext, msg: &Message) -> Result<OpSpec, Problem> {
    let spec = classify_message(msg);
    if !spec.allowed_from_client {
        return Err(Problem::invalid(format!(
            "expected request opcode: {}",
            spec.name
        )));
    }
    if !has_scopes(ctx, spec.required_scopes) {
        return Err(permission_denied(format!(
            "permission_denied: missing scope [{}] for {}",
            format_scopes(spec.required_scopes),
            spec.name
        )));
    }
    Ok(spec)
}

pub fn authorize_ws_v2_method(
    ctx: &CallerContext,
    method: &str,
    remote_host: bool,
) -> Result<OpSpec, Problem> {
    if ctx.v1_only {
        return Err(permission_denied(
            "legacy v1 token is not permitted on side2.v2",
        ));
    }
    if remote_host && ctx.resource_scoped() {
        let direct = matches!(
            method,
            "terminal.attach"
                | "terminal.detach"
                | "terminal.input"
                | "terminal.key"
                | "terminal.resize"
                | "terminal.scrollback"
                | "terminal.list"
                | "image.upload"
        );
        if ctx.allowed_hosts.len() != 1
            || (!is_agent_method(method) && (!direct || !ctx.allowed_space_ids.is_empty()))
        {
            return Err(permission_denied(
                "permission_denied: cannot establish peer resource ownership",
            ));
        }
    }
    let mut spec = classify_ws_v2_method(method).ok_or_else(|| {
        permission_denied(format!(
            "permission_denied: unknown or disallowed method: {method}"
        ))
    })?;
    if !spec.allowed_from_client {
        return Err(permission_denied(format!(
            "permission_denied: unknown or disallowed method: {method}"
        )));
    }
    if method == "agent.message" || method == "agent.request.get" {
        let mut alternatives = Scope::AGENT_OWNED | Scope::AGENT_GRANTED;
        if method == "agent.request.get" {
            alternatives |= Scope::AGENT_LAUNCH;
        }
        spec.required_scopes = ctx.scopes & alternatives;
        if spec.required_scopes == 0 {
            return Err(permission_denied(
                "permission_denied: missing agent action grant",
            ));
        }
    }
    let mut need = spec.required_scopes;
    if remote_host {
        need |= Scope::FLEET_ROUTE;
    }
    if !has_scopes(ctx, need) {
        return Err(permission_denied(format!(
            "permission_denied: missing scope [{}] for {}",
            format_scopes(need),
            spec.name
        )));
    }
    Ok(spec)
}
