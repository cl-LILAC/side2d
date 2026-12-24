//! All wire structs, IDs, enums, and the `Message` enum.

use crate::{ErrorCode, Problem, Reader, WireBytes, WireDecode, WireEncode, WireResult, Writer};

macro_rules! wire_id {
    ($name:ident) => {
        #[derive(Debug, Clone, Copy, PartialEq, Eq, PartialOrd, Ord, Hash, Default)]
        pub struct $name(pub u64);

        impl WireEncode for $name {
            fn wire_encode(&self, w: &mut Writer) -> WireResult<()> {
                w.put_u64(self.0)
            }
        }
        impl WireDecode for $name {
            fn wire_decode(r: &mut Reader<'_>) -> WireResult<Self> {
                Ok(Self(r.get_u64()?))
            }
        }
    };
}

macro_rules! wire_u8_enum {
    ($name:ident { $($variant:ident = $val:expr),* $(,)? }) => {
        #[derive(Debug, Clone, Copy, PartialEq, Eq, Hash)]
        #[repr(u8)]
        pub enum $name {
            $($variant = $val),*
        }

        impl Default for $name {
            fn default() -> Self {
                Self::try_from(0u8).unwrap()
            }
        }

        impl TryFrom<u8> for $name {
            type Error = Problem;
            fn try_from(v: u8) -> Result<Self, Self::Error> {
                match v {
                    $($val => Ok(Self::$variant),)*
                    _ => Err(Problem::invalid(concat!("invalid ", stringify!($name)))),
                }
            }
        }

        impl WireEncode for $name {
            fn wire_encode(&self, w: &mut Writer) -> WireResult<()> {
                w.put_u8(*self as u8)
            }
        }
        impl WireDecode for $name {
            fn wire_decode(r: &mut Reader<'_>) -> WireResult<Self> {
                Self::try_from(r.get_u8()?)
            }
        }
    };
}

macro_rules! wire_struct {
    ($(#[$meta:meta])* $name:ident { $($field:ident : $ty:ty),* $(,)? }) => {
        $(#[$meta])*
        #[derive(Debug, Clone, PartialEq, Eq, Default)]
        pub struct $name {
            $(pub $field: $ty),*
        }

        impl WireEncode for $name {
            fn wire_encode(&self, _w: &mut Writer) -> WireResult<()> {
                $(self.$field.wire_encode(_w)?;)*
                Ok(())
            }
        }

        impl WireDecode for $name {
            fn wire_decode(_r: &mut Reader<'_>) -> WireResult<Self> {
                Ok(Self {
                    $($field: <$ty as WireDecode>::wire_decode(_r)?),*
                })
            }
        }
    };
}

wire_id!(DaemonId);
wire_id!(SessionId);
wire_id!(BufferId);
wire_id!(Generation);
wire_id!(BufferRev);
wire_id!(RequestId);
wire_id!(SpaceId);
wire_id!(TabId);

wire_u8_enum!(ColorTag {
    Default = 0,
    Palette = 1,
    Rgb = 2,
});

#[derive(Debug, Clone, Copy, PartialEq, Eq, Default)]
pub struct Color {
    pub tag: ColorTag,
    pub index: u8,
    pub r: u8,
    pub g: u8,
    pub b: u8,
}

impl WireEncode for Color {
    fn wire_encode(&self, w: &mut Writer) -> WireResult<()> {
        self.tag.wire_encode(w)?;
        w.put_u8(self.index)?;
        w.put_u8(self.r)?;
        w.put_u8(self.g)?;
        w.put_u8(self.b)
    }
}
impl WireDecode for Color {
    fn wire_decode(r: &mut Reader<'_>) -> WireResult<Self> {
        Ok(Self {
            tag: ColorTag::wire_decode(r)?,
            index: r.get_u8()?,
            r: r.get_u8()?,
            g: r.get_u8()?,
            b: r.get_u8()?,
        })
    }
}

pub const ATTR_BOLD: u8 = 1;
pub const ATTR_ITALIC: u8 = 2;
pub const ATTR_INVERSE: u8 = 4;
pub const ATTR_STRIKE: u8 = 8;
pub const ATTR_FAINT: u8 = 16;

wire_struct!(Cell {
    grapheme: Vec<u32>,
    fg: Color,
    bg: Color,
    attrs: u8,
    underline: u8,
    wide: u8,
});

wire_struct!(Row {
    y: u32,
    cells: Vec<Cell>,
});

#[derive(Debug, Clone, Copy, PartialEq, Eq, Default)]
pub struct Cursor {
    pub x: u16,
    pub y: u16,
    pub visible: bool,
    pub style: u8,
}

impl WireEncode for Cursor {
    fn wire_encode(&self, w: &mut Writer) -> WireResult<()> {
        w.put_u16(self.x)?;
        w.put_u16(self.y)?;
        w.put_bool(self.visible)?;
        w.put_u8(self.style)
    }
}
impl WireDecode for Cursor {
    fn wire_decode(r: &mut Reader<'_>) -> WireResult<Self> {
        Ok(Self {
            x: r.get_u16()?,
            y: r.get_u16()?,
            visible: r.get_bool()?,
            style: r.get_u8()?,
        })
    }
}

wire_struct!(TerminalSummary {
    session_id: SessionId,
    cols: u16,
    rows: u16,
    alive: bool,
    exit_status: i32,
    generation: Generation,
});

wire_struct!(BufferSummary {
    buffer_id: BufferId,
    path: String,
    buffer_rev: BufferRev,
    dirty: bool,
});

wire_struct!(LayoutSnapshot {
    layout_rev: u64,
    blob: String,
});

wire_struct!(Hello {
    version: u16,
    client_name: String,
});

wire_struct!(Welcome {
    daemon_id: DaemonId,
    version: u16,
    terminals: Vec<TerminalSummary>,
    buffers: Vec<BufferSummary>,
    layout: LayoutSnapshot,
});

wire_struct!(TerminalCreate {
    cols: u16,
    rows: u16,
    cwd: String,
    argv: Vec<String>,
});

wire_struct!(TerminalFrame {
    session_id: SessionId,
    generation: Generation,
    is_full_snapshot: bool,
    cols: u16,
    rows: u16,
    active_screen: u8,
    cursor: Cursor,
    changed: Vec<Row>,
});

wire_struct!(TerminalCreated {
    session_id: SessionId,
    frame: TerminalFrame,
});

wire_struct!(TerminalList {});

wire_struct!(TerminalListing {
    terminals: Vec<TerminalSummary>,
});

wire_struct!(TerminalAttach {
    session_id: SessionId,
    last_seen_generation: Generation,
});

wire_struct!(TerminalDetach {
    session_id: SessionId,
});

wire_struct!(TerminalInputBytes {
    session_id: SessionId,
    bytes: WireBytes,
});

wire_struct!(TerminalKeyEvent {
    session_id: SessionId,
    key: u32,
    action: u8,
    mods: u16,
    utf8: WireBytes,
});

wire_struct!(TerminalResize {
    session_id: SessionId,
    cols: u16,
    rows: u16,
    cell_w_px: u16,
    cell_h_px: u16,
});

wire_struct!(TerminalScrollbackRead {
    session_id: SessionId,
    start_row: u32,
    max_rows: u32,
});

wire_struct!(ScrollbackRows {
    session_id: SessionId,
    total: u64,
    rows: Vec<Row>,
});

wire_struct!(TerminalClose {
    session_id: SessionId,
    signal: i32,
});

wire_struct!(TerminalSendSignal {
    session_id: SessionId,
    signal: i32,
});

wire_u8_enum!(SignalKind {
    PromptStart = 0,
    InputStart = 1,
    OutputStart = 2,
    CommandEnd = 3,
    Notification = 4,
    Bell = 5,
});

wire_struct!(TerminalSignal {
    session_id: SessionId,
    generation: Generation,
    kind: SignalKind,
    exit_code: Option<i32>,
    title: String,
    body: String,
});

wire_struct!(TerminalExited {
    session_id: SessionId,
    exit_code: i32,
    term_signal: i32,
});

// Legacy editor/buffer/LSP types preserved strictly for wire discriminant & C++ mesh compat.
wire_struct!(BufferOpen { path: String });
wire_struct!(BufferList {});
wire_struct!(BufferListing { buffers: Vec<BufferSummary> });
wire_struct!(BufferGet { buffer_id: BufferId });
wire_struct!(BufferSnapshot {
    buffer_id: BufferId,
    path: String,
    text: WireBytes,
    buffer_rev: BufferRev,
    dirty: bool,
    cursor_byte_offset: u64,
});
wire_struct!(BufferEdit {
    buffer_id: BufferId,
    base_rev: BufferRev,
    start_byte: u64,
    end_byte: u64,
    replacement_utf8: WireBytes,
    new_cursor_byte_offset: u64,
});
wire_struct!(BufferEditResult {
    ok: bool,
    buffer_rev: BufferRev,
    error: Option<ErrorCode>,
});
wire_struct!(BufferSave {
    buffer_id: BufferId,
    path: String,
});
wire_struct!(BufferClose { buffer_id: BufferId });
wire_struct!(BufferUpdated {
    buffer_id: BufferId,
    buffer_rev: BufferRev,
    dirty: bool,
    cursor_byte_offset: u64,
    start_byte: u64,
    end_byte: u64,
    replacement_utf8: WireBytes,
});
wire_struct!(LayoutGet {});
wire_struct!(LayoutSet { blob: String });
wire_struct!(LayoutUpdated { layout: LayoutSnapshot });
wire_struct!(Ack {});
wire_struct!(ErrorResponse {
    code: ErrorCode,
    message: String,
});
wire_struct!(TerminalBlocksRead {
    session_id: SessionId,
    max_blocks: u32,
});
wire_struct!(CommandBlockInfo {
    start_gen: Generation,
    end_gen: Generation,
    has_exit_code: bool,
    exit_code: i32,
    complete: bool,
    command_row_hint: i32,
});
wire_struct!(TerminalBlocks {
    session_id: SessionId,
    blocks: Vec<CommandBlockInfo>,
    cwd: String,
});
wire_struct!(BufferUndo {
    buffer_id: BufferId,
    base_rev: BufferRev,
});
wire_struct!(BufferRedo {
    buffer_id: BufferId,
    base_rev: BufferRev,
});
wire_struct!(BufferPosition {
    buffer_id: BufferId,
    line: u64,
    column: u64,
});
wire_struct!(BufferOffset {
    buffer_rev: BufferRev,
    offset: u64,
});
wire_struct!(HistoryCheckpoint {
    buffer_id: BufferId,
    content: BufferRev,
    saved: BufferRev,
});
wire_struct!(HistoryDelta {
    buffer_id: BufferId,
    redo: bool,
    content: BufferRev,
    start: u64,
    end: u64,
    cursor: u64,
    replacement: WireBytes,
});
wire_u8_enum!(HighlightKind {
    Keyword = 0,
    Type = 1,
    Function = 2,
    String = 3,
    Comment = 4,
    Number = 5,
    Operator = 6,
    Property = 7,
    Constant = 8,
});
wire_struct!(HighlightSpan {
    start_byte: u32,
    end_byte: u32,
    kind: HighlightKind,
});
wire_struct!(BufferHighlightsRead {
    buffer_id: BufferId,
    start_line: u32,
    line_count: u32,
});
wire_struct!(BufferHighlights {
    buffer_id: BufferId,
    buffer_rev: BufferRev,
    spans: Vec<HighlightSpan>,
});
wire_u8_enum!(FoldKind {
    Function = 0,
    Type = 1,
    Block = 2,
    Collection = 3,
    Import = 4,
    Heading = 5,
    Indent = 6,
});
wire_struct!(FoldRange {
    start_line: u32,
    end_line: u32,
    kind: FoldKind,
});
wire_struct!(BufferFoldsRead { buffer_id: BufferId });
wire_struct!(BufferFolds {
    buffer_id: BufferId,
    buffer_rev: BufferRev,
    ranges: Vec<FoldRange>,
});
wire_u8_enum!(AstOp {
    NextDef = 0,
    PrevDef = 1,
    ParentNode = 2,
    NextSibling = 3,
    PrevSibling = 4,
});
wire_struct!(BufferAstMove {
    buffer_id: BufferId,
    cursor_byte: u64,
    op: AstOp,
});
wire_u8_enum!(SearchMode {
    Files = 0,
    Grep = 1,
    Symbols = 2,
    Buffers = 3,
    Sessions = 4,
});
wire_struct!(WorkspaceSearch {
    root_dir: String,
    mode: SearchMode,
    query: String,
    max_results: u32,
    scan_workspace: bool,
});
wire_struct!(SearchItem {
    label: String,
    detail: String,
    path: String,
    line: u32,
    col: u32,
    session_id: SessionId,
    buffer_id: BufferId,
    score: i32,
});
wire_struct!(WorkspaceSearchResult {
    items: Vec<SearchItem>,
});
wire_struct!(DiffHunk {
    start_byte: u64,
    end_byte: u64,
    replacement_utf8: WireBytes,
    index: u32,
});
wire_struct!(BufferProposeDiff {
    buffer_id: BufferId,
    base_rev: BufferRev,
    label: String,
    hunks: Vec<DiffHunk>,
});
wire_struct!(ProposalCreated {
    proposal_id: u64,
    label: String,
    hunks: Vec<DiffHunk>,
});
wire_struct!(BufferListProposals { buffer_id: BufferId });
wire_struct!(ProposalListing {
    buffer_id: BufferId,
    proposals: Vec<ProposalCreated>,
});
wire_struct!(BufferResolveHunk {
    buffer_id: BufferId,
    proposal_id: u64,
    hunk_index: u32,
    accept: bool,
});
wire_struct!(ProposalsUpdated { listing: ProposalListing });
wire_struct!(DiskReload {
    buffer_id: BufferId,
    text: WireBytes,
});
wire_struct!(Diagnostic {
    line: u32,
    col: u32,
    end_line: u32,
    end_col: u32,
    severity: u32,
    message: String,
});
wire_struct!(BufferDiagnostics {
    buffer_id: BufferId,
    items: Vec<Diagnostic>,
});
wire_struct!(DiagnosticsRead { buffer_id: BufferId });
wire_struct!(LspHover {
    buffer_id: BufferId,
    line: u32,
    col: u32,
});
wire_struct!(LspDefinition {
    buffer_id: BufferId,
    line: u32,
    col: u32,
});
wire_struct!(LspComplete {
    buffer_id: BufferId,
    line: u32,
    col: u32,
});
wire_struct!(LspHoverResult { markdown: String });
wire_struct!(Location {
    path: String,
    line: u32,
    col: u32,
});
wire_struct!(LspLocations { locations: Vec<Location> });
wire_struct!(Completion {
    label: String,
    detail: String,
    insert_text: String,
});
wire_struct!(LspCompletions { items: Vec<Completion> });
wire_struct!(DaemonReload {});
wire_struct!(McpRequest { json: String });
wire_struct!(McpResponse { json: String });
wire_struct!(McpNotification { json: String });
wire_struct!(EditorContext {
    window_id: u32,
    focus: String,
    buffer_id: BufferId,
    session_id: SessionId,
    selection_start: u64,
    selection_end: u64,
});
wire_struct!(NavigateEditor {
    buffer_id: BufferId,
    cursor: u64,
    end: u64,
});
wire_struct!(Annotation {
    line: u32,
    text: String,
});
wire_struct!(AnnotationsUpdated {
    buffer_id: BufferId,
    items: Vec<Annotation>,
});
wire_struct!(AnnotationsRead { buffer_id: BufferId });
wire_struct!(PromptOpened {
    daemon_id: DaemonId,
    session_id: SessionId,
    prompt_id: u64,
    prompt_epoch: u64,
    question: String,
    options: Vec<String>,
});
wire_struct!(PromptsRead {});
wire_struct!(PromptListing {
    prompts: Vec<PromptOpened>,
});
wire_struct!(PromptAnswer {
    prompt_id: u64,
    prompt_epoch: u64,
    request_id: String,
    option_index: i32,
});
wire_struct!(PromptResult {
    prompt_id: u64,
    prompt_epoch: u64,
    status: String,
    option_index: i32,
});
wire_struct!(Label {
    key: String,
    value: String,
});
wire_struct!(KeepSpec {
    enabled: bool,
    template_name: String,
    cwd: String,
    argv: Vec<String>,
    harness: String,
    external_session_id: String,
});
wire_u8_enum!(PaneKind {
    Terminal = 0,
    Editor = 1,
    Custom = 2,
});
wire_struct!(SplitNode {
    is_split: bool,
    vertical: bool,
    ratio_milli: u32,
    first: u32,
    second: u32,
    kind: PaneKind,
    session_id: SessionId,
    buffer_id: BufferId,
    pane_name: String,
    keep: KeepSpec,
});
wire_struct!(TabState {
    tab_id: TabId,
    space_id: SpaceId,
    title: String,
    pinned: bool,
    active_leaf: u32,
    nodes: Vec<SplitNode>,
    labels: Vec<Label>,
    meta_json: String,
});
wire_struct!(SpaceState {
    space_id: SpaceId,
    name: String,
    cwd: String,
    active_tab_id: TabId,
    tab_order: Vec<TabId>,
    labels: Vec<Label>,
    meta_json: String,
});
wire_struct!(WorkspaceState {
    workspace_rev: u64,
    active_space_id: SpaceId,
    spaces: Vec<SpaceState>,
    tabs: Vec<TabState>,
});
wire_struct!(WorkspaceGet {});
wire_struct!(WorkspaceStateUpdated {
    state: WorkspaceState,
});
wire_struct!(SpaceCreate {
    name: String,
    cwd: String,
    labels: Vec<Label>,
    meta_json: String,
});
wire_struct!(SpaceUpdate {
    space_id: SpaceId,
    name: String,
    cwd: String,
    active_tab_id: TabId,
    labels: Vec<Label>,
    meta_json: String,
});
wire_struct!(SpaceDelete { space_id: SpaceId });
wire_struct!(SpaceSelect { space_id: SpaceId });
wire_struct!(TabCreate {
    space_id: SpaceId,
    title: String,
    pinned: bool,
    nodes: Vec<SplitNode>,
    labels: Vec<Label>,
    meta_json: String,
});
wire_struct!(TabUpdate {
    tab_id: TabId,
    title: String,
    pinned: bool,
    active_leaf: u32,
    nodes: Vec<SplitNode>,
    labels: Vec<Label>,
    meta_json: String,
});
wire_struct!(TabUpdateIfRevision {
    workspace_rev: u64,
    update: TabUpdate,
});
wire_struct!(TabReorder {
    space_id: SpaceId,
    tab_order: Vec<TabId>,
});
wire_struct!(TabClose { tab_id: TabId });
wire_struct!(TabAddShellIfRevision {
    workspace_rev: u64,
    tab_id: TabId,
    cols: u16,
    rows: u16,
    pane_name: String,
    keep: KeepSpec,
});
wire_struct!(SpaceUpdateIfRevision {
    workspace_rev: u64,
    update: SpaceUpdate,
});
wire_struct!(TabCloseIfRevision {
    workspace_rev: u64,
    tab_id: TabId,
});
wire_struct!(TabSelect {
    space_id: SpaceId,
    tab_id: TabId,
});
wire_struct!(TerminalSessionRegister {
    session_id: SessionId,
    harness: String,
    external_session_id: String,
    cwd: String,
});
wire_struct!(TerminalStatusUpdate {
    session_id: SessionId,
    attention: bool,
    unread: bool,
    alive: bool,
    exit_status: i32,
});
wire_struct!(TerminalClearFlags {
    session_id: SessionId,
});
wire_struct!(BufferSetCursor {
    buffer_id: BufferId,
    cursor_byte_offset: u64,
});
wire_struct!(TerminalPaste {
    session_id: SessionId,
    utf8: WireBytes,
});
wire_u8_enum!(AgentState {
    Unknown = 0,
    Idle = 1,
    Working = 2,
    Blocked = 3,
    Exited = 4,
});
wire_struct!(AgentReport {
    session_id: SessionId,
    state: AgentState,
    source: String,
    detail: String,
    harness: String,
    external_session_id: String,
    seq: u64,
});
wire_struct!(AgentStatusUpdate {
    session_id: SessionId,
    state: AgentState,
    source: String,
    detail: String,
    harness: String,
    external_session_id: String,
    seq: u64,
});
wire_struct!(AgentStatusList {});
wire_struct!(AgentStatusListing {
    items: Vec<AgentStatusUpdate>,
});
wire_struct!(BufferAstRange {
    buffer_id: BufferId,
    cursor_byte: u64,
    inner: bool,
});
wire_struct!(BufferRange {
    buffer_rev: BufferRev,
    start_byte: u64,
    end_byte: u64,
    found: bool,
});
wire_struct!(TranscriptFind {
    session_id: SessionId,
    harness: String,
    cwd: String,
    external_session_id: String,
});
wire_struct!(TranscriptPath {
    path: String,
    harness: String,
    external_session_id: String,
});
wire_struct!(TranscriptTail {
    path: String,
    offset: u64,
    max_bytes: u32,
});
wire_struct!(TranscriptChunk {
    data: WireBytes,
    next_offset: u64,
    file_size: u64,
    truncated: bool,
});
wire_struct!(ConfigFileMeta {
    relpath: String,
    mtime_ms: u64,
    sha256: String,
    size: u64,
});
wire_struct!(ConfigManifestGet {});
wire_struct!(ConfigManifest {
    files: Vec<ConfigFileMeta>,
});
wire_struct!(ConfigFileGet { relpath: String });
wire_struct!(ConfigFileData {
    relpath: String,
    mtime_ms: u64,
    sha256: String,
    content: WireBytes,
});
wire_struct!(ConfigFilePut {
    relpath: String,
    mtime_ms: u64,
    content: WireBytes,
});
wire_struct!(ConfigChanged {
    relpath: String,
    mtime_ms: u64,
});
wire_struct!(ClientNegotiate {
    capabilities: u64,
    min_frame_interval_ms: u16,
    max_queued_bytes: u32,
    resume_event_seq: u64,
});
wire_struct!(ServerCapabilities {
    capabilities: u64,
    current_event_seq: u64,
    oldest_event_seq: u64,
    replay_gap: bool,
});
wire_struct!(EventSeqMarker { seq: u64 });

#[derive(Debug, Clone, Copy, PartialEq, Eq, Default)]
pub struct CellStyle {
    pub fg: Color,
    pub bg: Color,
    pub attrs: u8,
    pub underline: u8,
    pub wide: u8,
}
impl WireEncode for CellStyle {
    fn wire_encode(&self, w: &mut Writer) -> WireResult<()> {
        self.fg.wire_encode(w)?;
        self.bg.wire_encode(w)?;
        w.put_u8(self.attrs)?;
        w.put_u8(self.underline)?;
        w.put_u8(self.wide)
    }
}
impl WireDecode for CellStyle {
    fn wire_decode(r: &mut Reader<'_>) -> WireResult<Self> {
        Ok(Self {
            fg: Color::wire_decode(r)?,
            bg: Color::wire_decode(r)?,
            attrs: r.get_u8()?,
            underline: r.get_u8()?,
            wide: r.get_u8()?,
        })
    }
}

wire_struct!(CompactRun {
    style_idx: u16,
    mode: u8,
    count: u16,
    utf8: WireBytes,
});
wire_struct!(CompactRow {
    y: u32,
    runs: Vec<CompactRun>,
});
wire_struct!(CompactTerminalFrame {
    session_id: SessionId,
    generation: Generation,
    is_full_snapshot: bool,
    cols: u16,
    rows: u16,
    active_screen: u8,
    cursor: Cursor,
    styles: Vec<CellStyle>,
    changed: Vec<CompactRow>,
});
wire_struct!(Ping {
    nonce: u64,
    sent_ms: u64,
});
wire_struct!(Pong {
    nonce: u64,
    sent_ms: u64,
    server_ms: u64,
    event_seq: u64,
});
wire_struct!(TranscriptWatch {
    path: String,
    offset: u64,
    max_bytes: u32,
});
wire_struct!(TranscriptUnwatch { path: String });
// Only sent to negotiated receivers. Offsets refer to the uncompressed
// bytes in this update, not to the file. A shorter block uses zlib.
wire_struct!(TranscriptBlock {
    offset: u32,
    size: u32,
    data: WireBytes,
});
wire_struct!(TranscriptUpdate {
    path: String,
    data: WireBytes,
    next_offset: u64,
    file_size: u64,
    truncated: bool,
});
wire_struct!(FleetPeerSpec {
    id: String,
    label: String,
    ssh: String,
    ssh_fallbacks: Vec<String>,
    cmd: Vec<String>,
    auto_connect: bool,
});
wire_u8_enum!(FleetPeerState {
    Disconnected = 0,
    Connecting = 1,
    Connected = 2,
    Reconnecting = 3,
});
wire_struct!(FleetPeerInfo {
    id: String,
    label: String,
    ssh: String,
    ssh_fallbacks: Vec<String>,
    state: FleetPeerState,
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
    statuses: Vec<TerminalStatusUpdate>,
    agent_statuses: Vec<AgentStatusUpdate>,
    prompts: Vec<PromptOpened>,
});
wire_struct!(FleetPeersList {});
wire_struct!(FleetPeersListing {
    peers: Vec<FleetPeerInfo>,
});
wire_struct!(FleetPeerUpsert { spec: FleetPeerSpec });
wire_struct!(FleetPeerRemove { id: String });
wire_struct!(FleetPeerReconnect { id: String });
wire_struct!(FleetPeerUpdated { peer: FleetPeerInfo });
wire_struct!(FleetBind { peer_id: String });
wire_struct!(ImageFetch {
    path: String,
    cwd: String,
    max_bytes: u32,
});
wire_struct!(ImageData {
    path: String,
    mime_type: String,
    bytes: WireBytes,
    mtime_ms: u64,
});
wire_struct!(TerminalRename {
    session_id: SessionId,
    name: String,
});
wire_u8_enum!(TerminalLifecycleKind {
    Created = 0,
    Exited = 1,
    Detached = 2,
    Removed = 3,
});
wire_struct!(TerminalLifecycleEvent {
    session_id: SessionId,
    kind: TerminalLifecycleKind,
    exit_status: i32,
    workspace_rev: u64,
    cause: String,
});
wire_struct!(AuthenticateToken { token: String });
wire_struct!(ImageUpload {
    session_id: SessionId,
    png: WireBytes,
});
wire_struct!(ImageUploaded {
    session_id: SessionId,
    path: String,
    size_bytes: u32,
});
wire_struct!(AgentRpc {
    subject: String,
    host: String,
    scopes: u64,
    expires_at_ms: u64,
    spaces: Vec<u64>,
    sessions: Vec<u64>,
    request: String,
});
wire_struct!(AgentRpcResult {
    error: String,
    payload: String,
});
wire_struct!(AgentTurnReport {
    report: AgentReport,
    round_id: String,
    outcome: String,
});
wire_struct!(AgentSubmit {
    session_id: SessionId,
    generation: Generation,
    harness: String,
    external_session_id: String,
    text: String,
});
wire_struct!(PromptOptionSpec {
    label: String,
    description: String,
    recommended: bool,
});
wire_struct!(PromptQuestionSpec {
    id: String,
    header: String,
    question: String,
    options: Vec<PromptOptionSpec>,
    multi_select: bool,
    allow_custom: bool,
    custom_placeholder: String,
});
wire_struct!(PromptV2Opened {
    daemon_id: DaemonId,
    session_id: SessionId,
    prompt_id: u64,
    prompt_epoch: u64,
    title: String,
    questions: Vec<PromptQuestionSpec>,
});
wire_struct!(PromptsV2Read {});
wire_struct!(PromptV2Listing {
    prompts: Vec<PromptV2Opened>,
});
wire_struct!(PromptQuestionAnswer {
    id: String,
    question_index: u32,
    option_index: i32,
    selected_indices: Vec<i32>,
    custom_text: String,
});
wire_struct!(PromptV2Answer {
    prompt_id: u64,
    prompt_epoch: u64,
    request_id: String,
    cancel: bool,
    answers: Vec<PromptQuestionAnswer>,
});
wire_struct!(PromptQuestionResult {
    id: String,
    question_index: u32,
    option_index: i32,
    selected_indices: Vec<i32>,
    selected_labels: Vec<String>,
    custom_text: String,
    answer: String,
});
wire_struct!(PromptV2Result {
    prompt_id: u64,
    prompt_epoch: u64,
    status: String,
    option_index: i32,
    answers: Vec<PromptQuestionResult>,
});

macro_rules! wire_messages {
    ($($op:expr => $variant:ident),* $(,)?) => {
        #[derive(Debug, Clone, PartialEq, Eq)]
        pub enum Message {
            $($variant($variant)),*
        }

        impl Message {
            pub const VARIANT_COUNT: usize = 0 $(+ { let _ = $op; 1 })*;

            pub fn opcode(&self) -> u16 {
                match self {
                    $(Self::$variant(_) => $op),*
                }
            }

            pub fn encode_body(&self, w: &mut Writer) -> WireResult<()> {
                match self {
                    $(Self::$variant(v) => v.wire_encode(w)),*
                }
            }

            pub fn decode_body(op: u16, r: &mut Reader<'_>) -> WireResult<Self> {
                match op {
                    $($op => Ok(Self::$variant(<$variant as WireDecode>::wire_decode(r)?)),)*
                    _ => Err(Problem::invalid("malformed IPC payload")),
                }
            }
        }
    };
}

// Frozen 0..=148 wire opcodes matching C++ `std::variant<...>` order in shared/protocol.hpp.
// NEVER reorder, renumber, or delete existing opcodes.
wire_messages! {
    0 => Hello,
    1 => Welcome,
    2 => TerminalCreate,
    3 => TerminalCreated,
    4 => TerminalList,
    5 => TerminalListing,
    6 => TerminalAttach,
    7 => TerminalDetach,
    8 => TerminalInputBytes,
    9 => TerminalKeyEvent,
    10 => TerminalResize,
    11 => TerminalScrollbackRead,
    12 => ScrollbackRows,
    13 => TerminalClose,
    14 => TerminalFrame,
    15 => TerminalSignal,
    16 => TerminalExited,
    17 => BufferOpen,
    18 => BufferList,
    19 => BufferListing,
    20 => BufferGet,
    21 => BufferSnapshot,
    22 => BufferEdit,
    23 => BufferEditResult,
    24 => BufferSave,
    25 => BufferClose,
    26 => BufferUpdated,
    27 => LayoutGet,
    28 => LayoutSnapshot,
    29 => LayoutSet,
    30 => LayoutUpdated,
    31 => Ack,
    32 => ErrorResponse,
    33 => TerminalBlocksRead,
    34 => TerminalBlocks,
    35 => BufferUndo,
    36 => BufferRedo,
    37 => BufferPosition,
    38 => BufferOffset,
    39 => HistoryCheckpoint,
    40 => HistoryDelta,
    41 => BufferHighlightsRead,
    42 => BufferHighlights,
    43 => BufferAstMove,
    44 => WorkspaceSearch,
    45 => WorkspaceSearchResult,
    46 => BufferProposeDiff,
    47 => ProposalCreated,
    48 => BufferListProposals,
    49 => ProposalListing,
    50 => BufferResolveHunk,
    51 => ProposalsUpdated,
    52 => DiskReload,
    53 => BufferDiagnostics,
    54 => DiagnosticsRead,
    55 => LspHover,
    56 => LspHoverResult,
    57 => LspDefinition,
    58 => LspLocations,
    59 => LspComplete,
    60 => LspCompletions,
    61 => DaemonReload,
    62 => McpRequest,
    63 => McpResponse,
    64 => McpNotification,
    65 => EditorContext,
    66 => NavigateEditor,
    67 => AnnotationsUpdated,
    68 => AnnotationsRead,
    69 => PromptOpened,
    70 => PromptsRead,
    71 => PromptListing,
    72 => PromptAnswer,
    73 => PromptResult,
    74 => WorkspaceState,
    75 => WorkspaceGet,
    76 => WorkspaceStateUpdated,
    77 => SpaceCreate,
    78 => SpaceUpdate,
    79 => SpaceDelete,
    80 => SpaceSelect,
    81 => TabCreate,
    82 => TabUpdate,
    83 => TabReorder,
    84 => TabClose,
    85 => TabSelect,
    86 => TerminalSessionRegister,
    87 => TerminalStatusUpdate,
    88 => TerminalClearFlags,
    89 => SpaceState,
    90 => TabState,
    91 => BufferSetCursor,
    92 => TerminalPaste,
    93 => AgentReport,
    94 => AgentStatusUpdate,
    95 => AgentStatusList,
    96 => AgentStatusListing,
    97 => BufferAstRange,
    98 => BufferRange,
    99 => BufferFoldsRead,
    100 => BufferFolds,
    101 => TranscriptFind,
    102 => TranscriptPath,
    103 => TranscriptTail,
    104 => TranscriptChunk,
    105 => ConfigFileMeta,
    106 => ConfigManifestGet,
    107 => ConfigManifest,
    108 => ConfigFileGet,
    109 => ConfigFileData,
    110 => ConfigFilePut,
    111 => ConfigChanged,
    112 => ClientNegotiate,
    113 => ServerCapabilities,
    114 => EventSeqMarker,
    115 => CompactTerminalFrame,
    116 => Ping,
    117 => Pong,
    118 => TranscriptWatch,
    119 => TranscriptUnwatch,
    120 => TranscriptUpdate,
    121 => FleetPeersList,
    122 => FleetPeersListing,
    123 => FleetPeerUpsert,
    124 => FleetPeerRemove,
    125 => FleetPeerReconnect,
    126 => FleetPeerUpdated,
    127 => FleetBind,
    128 => ImageFetch,
    129 => ImageData,
    130 => TerminalRename,
    131 => TerminalLifecycleEvent,
    132 => AuthenticateToken,
    133 => TabUpdateIfRevision,
    134 => TerminalSendSignal,
    135 => TabAddShellIfRevision,
    136 => TabCloseIfRevision,
    137 => SpaceUpdateIfRevision,
    138 => ImageUpload,
    139 => ImageUploaded,
    140 => AgentRpc,
    141 => AgentRpcResult,
    142 => AgentTurnReport,
    143 => AgentSubmit,
    144 => PromptV2Opened,
    145 => PromptsV2Read,
    146 => PromptV2Listing,
    147 => PromptV2Answer,
    148 => PromptV2Result,
    // Negotiated extensions follow the frozen C++ ordinals.
    149 => TranscriptBlock,
}

#[derive(Debug, Clone, PartialEq, Eq)]
pub struct Packet {
    pub request_id: RequestId,
    pub message: Message,
}
