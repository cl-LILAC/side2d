#pragma once
#include <compare>
#include <cstdint>
#include <optional>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <tuple>
#include <variant>
#include <vector>

namespace side2 {
constexpr uint16_t protocol_version = 1;
// Hello requests a minimum revision of this wire format. Welcome advertises
// the highest supported additive revision. Clients can still request v1 and
// inspect Welcome before sending extension opcodes to older daemons.
constexpr uint16_t fold_server_revision = 2;
constexpr uint16_t transcript_server_revision = 3;
constexpr uint16_t config_server_revision = 4;
constexpr uint16_t wire_v5_server_revision = 5;
constexpr uint16_t image_fetch_server_revision = 6;
constexpr uint16_t terminal_rename_server_revision = 7;
constexpr uint16_t lifecycle_server_revision = 8;

enum WireCap : uint64_t {
  WireCapNone = 0,
  WireCapCompactFrames = 1ULL << 0,
  WireCapEventReplay = 1ULL << 1,
  WireCapTranscriptPush = 1ULL << 2,
  WireCapFleetMesh = 1ULL << 3,
  WireCapHeartbeat = 1ULL << 4,
  WireCapImageFetch = 1ULL << 5,
  WireCapTerminalRename = 1ULL << 6,
  WireCapLifecycleEvents = 1ULL << 7,
  WireCapTabUpdateIfRevision = 1ULL << 8,
  WireCapTerminalSendSignal = 1ULL << 9,
  WireCapWorkspaceEdits = 1ULL << 10,
  WireCapImageUpload = 1ULL << 11,
  WireCapAgentV1 = 1ULL << 12,
  WireCapAgentSubmit = 1ULL << 13, // holder only
  WireCapAgentPromptV2 = 1ULL << 14, // holder recognizes additional idle layouts
  WireCapPromptV2 = 1ULL << 15,
};
constexpr size_t max_frame = 16 * 1024 * 1024;
using Bytes = std::vector<uint8_t>;
#define FIELDS(...)                                                            \
  auto fields() { return std::tie(__VA_ARGS__); }                              \
  auto fields() const { return std::tie(__VA_ARGS__); }
template <class Tag> struct Id {
  uint64_t value{};
  auto operator<=>(const Id &) const = default;
  FIELDS(value)
};
using DaemonId = Id<struct DaemonTag>;
using SessionId = Id<struct SessionTag>;
using BufferId = Id<struct BufferTag>;
using Generation = Id<struct GenerationTag>;
using BufferRev = Id<struct BufferRevTag>;
using RequestId = Id<struct RequestTag>;
using SpaceId = Id<struct SpaceTag>;
using TabId = Id<struct TabTag>;

enum class ErrorCode : uint8_t {
  Invalid,
  Version,
  Missing,
  RevisionConflict,
  Limit,
  Io
};
struct Problem : std::runtime_error {
  ErrorCode code;
  Problem(ErrorCode code, const std::string &text)
      : std::runtime_error(text), code(code) {}
};
enum class ColorTag : uint8_t { Default, Palette, RGB };
struct Color {
  ColorTag tag{};
  uint8_t index{}, r{}, g{}, b{};
  bool operator==(const Color &) const = default;
  FIELDS(tag, index, r, g, b)
};
enum Attr : uint8_t {
  Bold = 1,
  Italic = 2,
  Inverse = 4,
  Strike = 8,
  Faint = 16
};
struct Cell {
  std::vector<uint32_t> grapheme;
  Color fg, bg;
  uint8_t attrs{}, underline{},
      wide{}; // underline/wide use the pinned Ghostty enum values.
  bool operator==(const Cell &) const = default;
  FIELDS(grapheme, fg, bg, attrs, underline, wide)
};
struct Row {
  uint32_t y{};
  std::vector<Cell> cells;
  bool operator==(const Row &) const = default;
  FIELDS(y, cells)
};
struct Cursor {
  uint16_t x{}, y{};
  bool visible{};
  uint8_t style{};
  bool operator==(const Cursor &) const = default;
  FIELDS(x, y, visible, style)
};
struct TerminalSummary {
  SessionId session_id;
  uint16_t cols{}, rows{};
  bool alive{};
  int32_t exit_status{-1};
  Generation generation;
  FIELDS(session_id, cols, rows, alive, exit_status, generation)
};
struct BufferSummary {
  BufferId buffer_id;
  std::string path;
  BufferRev buffer_rev;
  bool dirty{};
  FIELDS(buffer_id, path, buffer_rev, dirty)
};
struct LayoutSnapshot {
  uint64_t layout_rev{};
  std::string blob;
  FIELDS(layout_rev, blob)
};
struct Hello {
  uint16_t version{protocol_version};
  std::string client_name;
  FIELDS(version, client_name)
};
struct Welcome {
  DaemonId daemon_id;
  uint16_t version{protocol_version};
  std::vector<TerminalSummary> terminals;
  std::vector<BufferSummary> buffers;
  LayoutSnapshot layout;
  FIELDS(daemon_id, version, terminals, buffers, layout)
};
struct TerminalCreate {
  uint16_t cols{80}, rows{24};
  std::string cwd;
  std::vector<std::string> argv;
  FIELDS(cols, rows, cwd, argv)
};
struct TerminalFrame {
  SessionId session_id;
  Generation generation;
  bool is_full_snapshot{};
  uint16_t cols{}, rows{};
  uint8_t active_screen{};
  Cursor cursor;
  std::vector<Row> changed;
  FIELDS(session_id, generation, is_full_snapshot, cols, rows, active_screen,
         cursor, changed)
};
struct TerminalCreated {
  SessionId session_id;
  TerminalFrame frame;
  FIELDS(session_id, frame)
};
struct TerminalList {
  FIELDS()
};
struct TerminalListing {
  std::vector<TerminalSummary> terminals;
  FIELDS(terminals)
};
struct TerminalAttach {
  SessionId session_id;
  Generation last_seen_generation;
  FIELDS(session_id, last_seen_generation)
};
struct TerminalDetach {
  SessionId session_id;
  FIELDS(session_id)
};
struct TerminalInputBytes {
  SessionId session_id;
  std::string bytes;
  FIELDS(session_id, bytes)
};
struct TerminalKeyEvent {
  SessionId session_id;
  uint32_t key{};
  uint8_t action{1};
  uint16_t mods{};
  std::string utf8;
  FIELDS(session_id, key, action, mods, utf8)
};
struct TerminalResize {
  SessionId session_id;
  uint16_t cols{}, rows{}, cell_w_px{}, cell_h_px{};
  FIELDS(session_id, cols, rows, cell_w_px, cell_h_px)
};
struct TerminalScrollbackRead {
  SessionId session_id;
  uint32_t start_row{}, max_rows{};
  FIELDS(session_id, start_row, max_rows)
};
struct ScrollbackRows {
  SessionId session_id;
  uint64_t total{};
  std::vector<Row> rows;
  FIELDS(session_id, total, rows)
};
struct TerminalClose {
  SessionId session_id;
  int32_t signal{};
  FIELDS(session_id, signal)
};
// A process signal never removes a terminal. TerminalSignal below is an
// existing shell integration event, not this request.
struct TerminalSendSignal {
  SessionId session_id;
  int32_t signal{};
  FIELDS(session_id, signal)
};
enum class SignalKind : uint8_t {
  PromptStart,
  InputStart,
  OutputStart,
  CommandEnd,
  Notification,
  Bell
};
struct TerminalSignal {
  SessionId session_id;
  Generation generation;
  SignalKind kind{};
  std::optional<int32_t> exit_code;
  std::string title, body;
  FIELDS(session_id, generation, kind, exit_code, title, body)
};
struct TerminalExited {
  SessionId session_id;
  int32_t exit_code{}, term_signal{};
  FIELDS(session_id, exit_code, term_signal)
};
struct BufferOpen {
  std::string path;
  FIELDS(path)
};
struct BufferList {
  FIELDS()
};
struct BufferListing {
  std::vector<BufferSummary> buffers;
  FIELDS(buffers)
};
struct BufferGet {
  BufferId buffer_id;
  FIELDS(buffer_id)
};
struct BufferSnapshot {
  BufferId buffer_id;
  std::string path, text;
  BufferRev buffer_rev;
  bool dirty{};
  uint64_t cursor_byte_offset{};
  FIELDS(buffer_id, path, text, buffer_rev, dirty, cursor_byte_offset)
};
struct BufferEdit {
  BufferId buffer_id;
  BufferRev base_rev;
  uint64_t start_byte{}, end_byte{};
  std::string replacement_utf8;
  uint64_t new_cursor_byte_offset{};
  FIELDS(buffer_id, base_rev, start_byte, end_byte, replacement_utf8,
         new_cursor_byte_offset)
};
struct BufferEditResult {
  bool ok{};
  BufferRev buffer_rev;
  std::optional<ErrorCode> error;
  FIELDS(ok, buffer_rev, error)
}; // false = revision conflict
struct BufferSave {
  BufferId buffer_id;
  std::string path;
  FIELDS(buffer_id, path)
};
struct BufferClose {
  BufferId buffer_id;
  FIELDS(buffer_id)
};
struct BufferUpdated {
  BufferId buffer_id;
  BufferRev buffer_rev;
  bool dirty{};
  uint64_t cursor_byte_offset{}, start_byte{}, end_byte{};
  std::string replacement_utf8;
  FIELDS(buffer_id, buffer_rev, dirty, cursor_byte_offset, start_byte, end_byte,
         replacement_utf8)
};
struct LayoutGet {
  FIELDS()
};
struct LayoutSet {
  std::string blob;
  FIELDS(blob)
};
struct LayoutUpdated {
  LayoutSnapshot layout;
  FIELDS(layout)
};
struct Ack {
  FIELDS()
};
struct ErrorResponse {
  ErrorCode code{};
  std::string message;
  FIELDS(code, message)
};
struct TerminalBlocksRead {
  SessionId session_id;
  uint32_t max_blocks{64};
  FIELDS(session_id, max_blocks)
};
struct CommandBlockInfo {
  Generation start_gen, end_gen;
  bool has_exit_code{};
  int32_t exit_code{};
  bool complete{};
  int32_t command_row_hint{-1}; // Active screen row, -1 when outside the grid.
  FIELDS(start_gen, end_gen, has_exit_code, exit_code, complete,
         command_row_hint)
};
struct TerminalBlocks {
  SessionId session_id;
  std::vector<CommandBlockInfo> blocks;
  std::string cwd;
  FIELDS(session_id, blocks, cwd)
};
struct BufferUndo {
  BufferId buffer_id;
  BufferRev base_rev;
  FIELDS(buffer_id, base_rev)
};
struct BufferRedo {
  BufferId buffer_id;
  BufferRev base_rev;
  FIELDS(buffer_id, base_rev)
};
struct BufferPosition {
  BufferId buffer_id;
  uint64_t line{}, column{};
  FIELDS(buffer_id, line, column)
};
struct BufferOffset {
  BufferRev buffer_rev;
  uint64_t offset{};
  FIELDS(buffer_rev, offset)
};
// Compacted journal entries. The daemon rejects these as client requests.
struct HistoryCheckpoint {
  BufferId buffer_id;
  BufferRev content, saved;
  FIELDS(buffer_id, content, saved)
};
struct HistoryDelta {
  BufferId buffer_id;
  bool redo{};
  BufferRev content;
  uint64_t start{}, end{}, cursor{};
  std::string replacement;
  FIELDS(buffer_id, redo, content, start, end, cursor, replacement)
};
enum class HighlightKind : uint8_t {
  Keyword,
  Type,
  Function,
  String,
  Comment,
  Number,
  Operator,
  Property,
  Constant
};
struct HighlightSpan {
  uint32_t start_byte{}, end_byte{};
  HighlightKind kind{};
  FIELDS(start_byte, end_byte, kind)
};
struct BufferHighlightsRead {
  BufferId buffer_id;
  uint32_t start_line{}, line_count{};
  FIELDS(buffer_id, start_line, line_count)
};
struct BufferHighlights {
  BufferId buffer_id;
  BufferRev buffer_rev;
  std::vector<HighlightSpan> spans;
  FIELDS(buffer_id, buffer_rev, spans)
};
enum class FoldKind : uint8_t {
  Function,
  Type,
  Block,
  Collection,
  Import,
  Heading,
  Indent
};
struct FoldRange {
  uint32_t start_line{}, end_line{}; // Zero-based, both inclusive.
  FoldKind kind{};
  FIELDS(start_line, end_line, kind)
};
struct BufferFoldsRead {
  BufferId buffer_id;
  FIELDS(buffer_id)
};
struct BufferFolds {
  BufferId buffer_id;
  BufferRev buffer_rev;
  std::vector<FoldRange> ranges;
  FIELDS(buffer_id, buffer_rev, ranges)
};
enum class AstOp : uint8_t {
  NextDef,
  PrevDef,
  ParentNode,
  NextSibling,
  PrevSibling
};
struct BufferAstMove {
  BufferId buffer_id;
  uint64_t cursor_byte{};
  AstOp op{};
  FIELDS(buffer_id, cursor_byte, op)
};
enum class SearchMode : uint8_t { Files, Grep, Symbols, Buffers, Sessions };
struct WorkspaceSearch {
  std::string root_dir;
  SearchMode mode{};
  std::string query;
  uint32_t max_results{50};
  bool scan_workspace{};
  FIELDS(root_dir, mode, query, max_results, scan_workspace)
};
struct SearchItem {
  std::string label, detail, path;
  uint32_t line{1}, col{1};
  SessionId session_id;
  BufferId buffer_id;
  int32_t score{};
  FIELDS(label, detail, path, line, col, session_id, buffer_id, score)
};
struct WorkspaceSearchResult {
  std::vector<SearchItem> items;
  FIELDS(items)
};
struct DiffHunk {
  uint64_t start_byte{}, end_byte{};
  std::string replacement_utf8;
  uint32_t index{};
  FIELDS(start_byte, end_byte, replacement_utf8, index)
};
struct BufferProposeDiff {
  BufferId buffer_id;
  BufferRev base_rev;
  std::string label;
  std::vector<DiffHunk> hunks;
  FIELDS(buffer_id, base_rev, label, hunks)
};
struct ProposalCreated {
  uint64_t proposal_id{};
  std::string label;
  std::vector<DiffHunk> hunks;
  FIELDS(proposal_id, label, hunks)
};
struct BufferListProposals {
  BufferId buffer_id;
  FIELDS(buffer_id)
};
struct ProposalListing {
  BufferId buffer_id;
  std::vector<ProposalCreated> proposals;
  FIELDS(buffer_id, proposals)
};
struct BufferResolveHunk {
  BufferId buffer_id;
  uint64_t proposal_id{};
  uint32_t hunk_index{};
  bool accept{};
  FIELDS(buffer_id, proposal_id, hunk_index, accept)
};
struct ProposalsUpdated {
  ProposalListing listing;
  FIELDS(listing)
};
struct DiskReload {
  BufferId buffer_id;
  std::string text;
  FIELDS(buffer_id, text)
};
struct Diagnostic {
  uint32_t line{}, col{}, end_line{}, end_col{}, severity{};
  std::string message;
  FIELDS(line, col, end_line, end_col, severity, message)
};
struct BufferDiagnostics {
  BufferId buffer_id;
  std::vector<Diagnostic> items;
  FIELDS(buffer_id, items)
};
struct DiagnosticsRead {
  BufferId buffer_id;
  FIELDS(buffer_id)
};
template <int Op> struct LspPosition {
  BufferId buffer_id;
  uint32_t line{}, col{};
  FIELDS(buffer_id, line, col)
};
using LspHover = LspPosition<0>;
using LspDefinition = LspPosition<1>;
using LspComplete = LspPosition<2>;
struct LspHoverResult {
  std::string markdown;
  FIELDS(markdown)
};
struct Location {
  std::string path;
  uint32_t line{}, col{};
  FIELDS(path, line, col)
};
struct LspLocations {
  std::vector<Location> locations;
  FIELDS(locations)
};
struct Completion {
  std::string label, detail, insert_text;
  FIELDS(label, detail, insert_text)
};
struct LspCompletions {
  std::vector<Completion> items;
  FIELDS(items)
};
struct DaemonReload {
  FIELDS()
};
struct McpRequest {
  std::string json;
  FIELDS(json)
};
struct McpResponse {
  std::string json;
  FIELDS(json)
};
struct McpNotification {
  std::string json;
  FIELDS(json)
};
struct EditorContext {
  uint32_t window_id{};
  std::string focus;
  BufferId buffer_id;
  SessionId session_id;
  uint64_t selection_start{}, selection_end{};
  bool operator==(const EditorContext &) const = default;
  FIELDS(window_id, focus, buffer_id, session_id, selection_start,
         selection_end)
};
struct NavigateEditor {
  BufferId buffer_id;
  uint64_t cursor{}, end{};
  FIELDS(buffer_id, cursor, end)
};
struct Annotation {
  uint32_t line{};
  std::string text;
  FIELDS(line, text)
};
struct AnnotationsUpdated {
  BufferId buffer_id;
  std::vector<Annotation> items;
  FIELDS(buffer_id, items)
};
struct AnnotationsRead {
  BufferId buffer_id;
  FIELDS(buffer_id)
};
struct PromptOpened {
  DaemonId daemon_id;
  SessionId session_id;
  uint64_t prompt_id{}, prompt_epoch{};
  std::string question;
  std::vector<std::string> options;
  FIELDS(daemon_id, session_id, prompt_id, prompt_epoch, question, options)
};
struct PromptsRead {
  FIELDS()
};
struct PromptListing {
  std::vector<PromptOpened> prompts;
  FIELDS(prompts)
};
struct PromptAnswer {
  uint64_t prompt_id{}, prompt_epoch{};
  std::string request_id;
  int32_t option_index{};
  FIELDS(prompt_id, prompt_epoch, request_id, option_index)
};
struct PromptResult {
  uint64_t prompt_id{}, prompt_epoch{};
  std::string status;
  int32_t option_index{};
  FIELDS(prompt_id, prompt_epoch, status, option_index)
};
struct Label {
  std::string key, value;
  FIELDS(key, value)
};
struct KeepSpec {
  bool enabled{};
  std::string template_name;
  std::string cwd;
  std::vector<std::string> argv;
  std::string harness;
  std::string external_session_id;
  FIELDS(enabled, template_name, cwd, argv, harness, external_session_id)
};
enum class PaneKind : uint8_t { Terminal, Editor, Custom };
struct SplitNode {
  bool is_split{};
  bool vertical{};
  uint32_t ratio_milli{500};
  uint32_t first{}, second{};
  PaneKind kind{PaneKind::Terminal};
  SessionId session_id;
  BufferId buffer_id;
  std::string pane_name;
  KeepSpec keep;
  FIELDS(is_split, vertical, ratio_milli, first, second, kind, session_id,
         buffer_id, pane_name, keep)
};
struct TabState {
  TabId tab_id;
  SpaceId space_id;
  std::string title;
  bool pinned{};
  uint32_t active_leaf{};
  std::vector<SplitNode> nodes;
  std::vector<Label> labels;
  std::string meta_json;
  FIELDS(tab_id, space_id, title, pinned, active_leaf, nodes, labels, meta_json)
};
struct SpaceState {
  SpaceId space_id;
  std::string name;
  std::string cwd;
  TabId active_tab_id;
  std::vector<TabId> tab_order;
  std::vector<Label> labels;
  std::string meta_json;
  FIELDS(space_id, name, cwd, active_tab_id, tab_order, labels, meta_json)
};
struct WorkspaceState {
  uint64_t workspace_rev{};
  SpaceId active_space_id;
  std::vector<SpaceState> spaces;
  std::vector<TabState> tabs;
  FIELDS(workspace_rev, active_space_id, spaces, tabs)
};
struct WorkspaceGet {
  FIELDS()
};
struct WorkspaceStateUpdated {
  WorkspaceState state;
  FIELDS(state)
};
struct SpaceCreate {
  std::string name;
  std::string cwd;
  std::vector<Label> labels;
  std::string meta_json;
  FIELDS(name, cwd, labels, meta_json)
};
struct SpaceUpdate {
  SpaceId space_id;
  std::string name;
  std::string cwd;
  TabId active_tab_id;
  std::vector<Label> labels;
  std::string meta_json;
  FIELDS(space_id, name, cwd, active_tab_id, labels, meta_json)
};
struct SpaceDelete {
  SpaceId space_id;
  FIELDS(space_id)
};
struct SpaceSelect {
  SpaceId space_id;
  FIELDS(space_id)
};
struct TabCreate {
  SpaceId space_id;
  std::string title;
  bool pinned{};
  std::vector<SplitNode> nodes;
  std::vector<Label> labels;
  std::string meta_json;
  FIELDS(space_id, title, pinned, nodes, labels, meta_json)
};
struct TabUpdate {
  TabId tab_id;
  std::string title;
  bool pinned{};
  uint32_t active_leaf{};
  std::vector<SplitNode> nodes;
  std::vector<Label> labels;
  std::string meta_json;
  FIELDS(tab_id, title, pinned, active_leaf, nodes, labels, meta_json)
};
// Append a separate opcode so legacy TabUpdate packets stay byte-compatible.
struct TabUpdateIfRevision {
  uint64_t workspace_rev{};
  TabUpdate update;
  FIELDS(workspace_rev, update)
};
struct TabReorder {
  SpaceId space_id;
  std::vector<TabId> tab_order;
  FIELDS(space_id, tab_order)
};
struct TabClose {
  TabId tab_id;
  FIELDS(tab_id)
};
// Execute both steps at the owner. A stale revision must never start a
// process, even briefly. The last-shell close also replaces an entire tab.
struct TabAddShellIfRevision {
  uint64_t workspace_rev{};
  TabId tab_id;
  uint16_t cols{80}, rows{24};
  std::string pane_name;
  KeepSpec keep;
  FIELDS(workspace_rev, tab_id, cols, rows, pane_name, keep)
};
struct SpaceUpdateIfRevision {
  uint64_t workspace_rev{};
  SpaceUpdate update;
  FIELDS(workspace_rev, update)
};
struct TabCloseIfRevision {
  uint64_t workspace_rev{};
  TabId tab_id;
  FIELDS(workspace_rev, tab_id)
};
struct TabSelect {
  SpaceId space_id;
  TabId tab_id;
  FIELDS(space_id, tab_id)
};
struct TerminalSessionRegister {
  SessionId session_id;
  std::string harness;
  std::string external_session_id;
  std::string cwd;
  FIELDS(session_id, harness, external_session_id, cwd)
};
struct TerminalStatusUpdate {
  SessionId session_id;
  bool attention{};
  bool unread{};
  bool alive{true};
  int32_t exit_status{-1};
  FIELDS(session_id, attention, unread, alive, exit_status)
};
struct TerminalClearFlags {
  SessionId session_id;
  FIELDS(session_id)
};
struct BufferSetCursor {
  BufferId buffer_id;
  uint64_t cursor_byte_offset{};
  FIELDS(buffer_id, cursor_byte_offset)
};
struct TerminalPaste {
  SessionId session_id;
  std::string utf8;
  FIELDS(session_id, utf8)
};
enum class AgentState : uint8_t {
  Unknown = 0,
  Idle = 1,
  Working = 2,
  Blocked = 3,
  Exited = 4
};
struct AgentReport {
  SessionId session_id;
  AgentState state{AgentState::Unknown};
  std::string source;
  std::string detail;
  std::string harness;
  std::string external_session_id;
  uint64_t seq{};
  FIELDS(session_id, state, source, detail, harness, external_session_id, seq)
};
struct AgentStatusUpdate {
  SessionId session_id;
  AgentState state{AgentState::Unknown};
  std::string source;
  std::string detail;
  std::string harness;
  std::string external_session_id;
  uint64_t seq{};
  FIELDS(session_id, state, source, detail, harness, external_session_id, seq)
};
struct AgentStatusList {
  FIELDS()
};
struct AgentStatusListing {
  std::vector<AgentStatusUpdate> items;
  FIELDS(items)
};
struct BufferAstRange {
  BufferId buffer_id;
  uint64_t cursor_byte{};
  bool inner{};
  FIELDS(buffer_id, cursor_byte, inner)
};
struct BufferRange {
  BufferRev buffer_rev;
  uint64_t start_byte{}, end_byte{};
  bool found{};
  FIELDS(buffer_rev, start_byte, end_byte, found)
};
struct TranscriptFind {
  SessionId session_id;
  std::string harness, cwd, external_session_id;
  FIELDS(session_id, harness, cwd, external_session_id)
};
struct TranscriptPath {
  std::string path, harness, external_session_id;
  FIELDS(path, harness, external_session_id)
};
struct TranscriptTail {
  std::string path;
  uint64_t offset{};
  uint32_t max_bytes{262144};
  FIELDS(path, offset, max_bytes)
};
struct TranscriptChunk {
  std::string data;
  uint64_t next_offset{}, file_size{};
  bool truncated{};
  FIELDS(data, next_offset, file_size, truncated)
};
struct ConfigFileMeta {
  std::string relpath;
  uint64_t mtime_ms{};
  std::string sha256;
  uint64_t size{};
  FIELDS(relpath, mtime_ms, sha256, size)
};
struct ConfigManifestGet {
  FIELDS()
};
struct ConfigManifest {
  std::vector<ConfigFileMeta> files;
  FIELDS(files)
};
struct ConfigFileGet {
  std::string relpath;
  FIELDS(relpath)
};
struct ConfigFileData {
  std::string relpath;
  uint64_t mtime_ms{};
  std::string sha256, content;
  FIELDS(relpath, mtime_ms, sha256, content)
};
struct ConfigFilePut {
  std::string relpath;
  uint64_t mtime_ms{};
  std::string content;
  FIELDS(relpath, mtime_ms, content)
};
struct ConfigChanged {
  std::string relpath;
  uint64_t mtime_ms{};
  FIELDS(relpath, mtime_ms)
};

// --- Protocol Revision 5 additive extensions ---
struct ClientNegotiate {
  uint64_t capabilities{};
  uint16_t min_frame_interval_ms{};
  uint32_t max_queued_bytes{};
  uint64_t resume_event_seq{};
  FIELDS(capabilities, min_frame_interval_ms, max_queued_bytes,
         resume_event_seq)
};
struct ServerCapabilities {
  uint64_t capabilities{};
  uint64_t current_event_seq{};
  uint64_t oldest_event_seq{};
  bool replay_gap{};
  FIELDS(capabilities, current_event_seq, oldest_event_seq, replay_gap)
};
struct EventSeqMarker {
  uint64_t seq{};
  FIELDS(seq)
};
struct CellStyle {
  Color fg, bg;
  uint8_t attrs{}, underline{}, wide{};
  bool operator==(const CellStyle &) const = default;
  FIELDS(fg, bg, attrs, underline, wide)
};
// CompactRun.mode:
//   0 = `count` empty-grapheme cells (`grapheme = {}`)
//   1 = `count` ASCII space cells (`grapheme = {0x20}`)
//   2 = UTF-8 run of `count` single-codepoint cells sharing `style_idx`
//   3 = single multi-codepoint grapheme cluster in `utf8`, repeated `count` times
struct CompactRun {
  uint16_t style_idx{};
  uint8_t mode{};
  uint16_t count{1};
  std::string utf8;
  FIELDS(style_idx, mode, count, utf8)
};
struct CompactRow {
  uint32_t y{};
  std::vector<CompactRun> runs;
  FIELDS(y, runs)
};
struct CompactTerminalFrame {
  SessionId session_id;
  Generation generation;
  bool is_full_snapshot{};
  uint16_t cols{}, rows{};
  uint8_t active_screen{};
  Cursor cursor;
  std::vector<CellStyle> styles;
  std::vector<CompactRow> changed;
  FIELDS(session_id, generation, is_full_snapshot, cols, rows, active_screen,
         cursor, styles, changed)
};
struct Ping {
  uint64_t nonce{};
  uint64_t sent_ms{};
  FIELDS(nonce, sent_ms)
};
struct Pong {
  uint64_t nonce{};
  uint64_t sent_ms{};
  uint64_t server_ms{};
  uint64_t event_seq{};
  FIELDS(nonce, sent_ms, server_ms, event_seq)
};
struct TranscriptWatch {
  std::string path;
  uint64_t offset{};
  uint32_t max_bytes{262144};
  FIELDS(path, offset, max_bytes)
};
struct TranscriptUnwatch {
  std::string path;
  FIELDS(path)
};
struct TranscriptUpdate {
  std::string path;
  std::string data;
  uint64_t next_offset{}, file_size{};
  bool truncated{};
  FIELDS(path, data, next_offset, file_size, truncated)
};
struct FleetPeerSpec {
  std::string id, label, ssh;
  std::vector<std::string> ssh_fallbacks;
  std::vector<std::string> cmd;
  bool auto_connect{true};
  FIELDS(id, label, ssh, ssh_fallbacks, cmd, auto_connect)
};
enum class FleetPeerState : uint8_t {
  Disconnected = 0,
  Connecting = 1,
  Connected = 2,
  Reconnecting = 3
};
struct FleetPeerInfo {
  std::string id, label, ssh;
  std::vector<std::string> ssh_fallbacks;
  FleetPeerState state{FleetPeerState::Disconnected};
  std::string error, active_target, transport;
  uint32_t rtt_ms{};
  uint64_t last_seen_ms{};
  DaemonId daemon_id;
  uint16_t protocol_version{};
  uint64_t capabilities{};
  WorkspaceState workspace;
  std::vector<TerminalSummary> terminals;
  std::vector<TerminalStatusUpdate> statuses;
  std::vector<AgentStatusUpdate> agent_statuses;
  std::vector<PromptOpened> prompts;
  FIELDS(id, label, ssh, ssh_fallbacks, state, error, active_target, transport,
         rtt_ms, last_seen_ms, daemon_id, protocol_version, capabilities,
         workspace, terminals, statuses, agent_statuses, prompts)
};
struct FleetPeersList {
  FIELDS()
};
struct FleetPeersListing {
  std::vector<FleetPeerInfo> peers;
  FIELDS(peers)
};
struct FleetPeerUpsert {
  FleetPeerSpec spec;
  FIELDS(spec)
};
struct FleetPeerRemove {
  std::string id;
  FIELDS(id)
};
struct FleetPeerReconnect {
  std::string id;
  FIELDS(id)
};
struct FleetPeerUpdated {
  FleetPeerInfo peer;
  FIELDS(peer)
};
struct FleetBind {
  std::string peer_id;
  FIELDS(peer_id)
};

// --- Protocol Revision 6 additive extensions ---
struct ImageFetch {
  std::string path;
  std::string cwd;
  uint32_t max_bytes{2 * 1024 * 1024};
  FIELDS(path, cwd, max_bytes)
};
struct ImageData {
  std::string path;
  std::string mime_type;
  std::string bytes;
  uint64_t mtime_ms{};
  FIELDS(path, mime_type, bytes, mtime_ms)
};
// --- Protocol Revision 7 additive extensions ---
struct TerminalRename {
  SessionId session_id;
  std::string name;
  FIELDS(session_id, name)
};
// --- Protocol Revision 8 additive extensions ---
enum class TerminalLifecycleKind : uint8_t {
  Created = 0,
  Exited = 1,
  Detached = 2,
  Removed = 3
};
struct TerminalLifecycleEvent {
  SessionId session_id{};
  TerminalLifecycleKind kind{};
  int32_t exit_status{-1};
  uint64_t workspace_rev{};
  std::string cause;
  FIELDS(session_id, kind, exit_status, workspace_rev, cause)
};
// --- Protocol Revision 9 additive extensions ---
struct AuthenticateToken {
  std::string token;
  FIELDS(token)
};
// The wire accepts only PNG. The session owner chooses the file name.
struct ImageUpload {
  SessionId session_id;
  std::string png;
  FIELDS(session_id, png)
};
struct ImageUploaded {
  SessionId session_id;
  std::string path;
  uint32_t size_bytes{};
  FIELDS(session_id, path, size_bytes)
};
// Negotiated additions. A trusted hub forwards a single validated operation
// and its narrowed grants. There is no bearer secret or nested routing.
struct AgentRpc {
  std::string subject, host;
  uint64_t scopes{}, expires_at_ms{};
  std::vector<uint64_t> spaces, sessions;
  std::string request;
  FIELDS(subject, host, scopes, expires_at_ms, spaces, sessions, request)
};
struct AgentRpcResult {
  std::string error, payload;
  FIELDS(error, payload)
};
struct AgentTurnReport {
  AgentReport report;
  std::string round_id, outcome;
  FIELDS(report, round_id, outcome)
};
// Internal daemon-to-holder operation. Never a client API.
struct AgentSubmit {
  SessionId session_id;
  Generation generation;
  std::string harness, external_session_id, text;
  FIELDS(session_id, generation, harness, external_session_id, text)
};
// --- Prompt V2 additive extensions (negotiated via WireCapPromptV2) ---
struct PromptOptionSpec {
  std::string label, description;
  bool recommended{};
  FIELDS(label, description, recommended)
};
struct PromptQuestionSpec {
  std::string id, header, question;
  std::vector<PromptOptionSpec> options;
  bool multi_select{};
  bool allow_custom{true};
  std::string custom_placeholder;
  FIELDS(id, header, question, options, multi_select, allow_custom,
         custom_placeholder)
};
struct PromptV2Opened {
  DaemonId daemon_id;
  SessionId session_id;
  uint64_t prompt_id{}, prompt_epoch{};
  std::string title;
  std::vector<PromptQuestionSpec> questions;
  FIELDS(daemon_id, session_id, prompt_id, prompt_epoch, title, questions)
};
struct PromptsV2Read {
  FIELDS()
};
struct PromptV2Listing {
  std::vector<PromptV2Opened> prompts;
  FIELDS(prompts)
};
struct PromptQuestionAnswer {
  std::string id;
  uint32_t question_index{};
  int32_t option_index{-1};
  std::vector<int32_t> selected_indices;
  std::string custom_text;
  FIELDS(id, question_index, option_index, selected_indices, custom_text)
};
struct PromptV2Answer {
  uint64_t prompt_id{}, prompt_epoch{};
  std::string request_id;
  bool cancel{};
  std::vector<PromptQuestionAnswer> answers;
  FIELDS(prompt_id, prompt_epoch, request_id, cancel, answers)
};
struct PromptQuestionResult {
  std::string id;
  uint32_t question_index{};
  int32_t option_index{-1};
  std::vector<int32_t> selected_indices;
  std::vector<std::string> selected_labels;
  std::string custom_text;
  std::string answer;
  FIELDS(id, question_index, option_index, selected_indices, selected_labels,
         custom_text, answer)
};
struct PromptV2Result {
  uint64_t prompt_id{}, prompt_epoch{};
  std::string status;
  int32_t option_index{-1};
  std::vector<PromptQuestionResult> answers;
  FIELDS(prompt_id, prompt_epoch, status, option_index, answers)
};
// The zero-based position is the v1 wire opcode. Append new types or bump the
// version.
using Message = std::variant<
    Hello, Welcome, TerminalCreate, TerminalCreated, TerminalList,
    TerminalListing, TerminalAttach, TerminalDetach, TerminalInputBytes,
    TerminalKeyEvent, TerminalResize, TerminalScrollbackRead, ScrollbackRows,
    TerminalClose, TerminalFrame, TerminalSignal, TerminalExited, BufferOpen,
    BufferList, BufferListing, BufferGet, BufferSnapshot, BufferEdit,
    BufferEditResult, BufferSave, BufferClose, BufferUpdated, LayoutGet,
    LayoutSnapshot, LayoutSet, LayoutUpdated, Ack, ErrorResponse,
    TerminalBlocksRead, TerminalBlocks, BufferUndo, BufferRedo, BufferPosition,
    BufferOffset, HistoryCheckpoint, HistoryDelta, BufferHighlightsRead,
    BufferHighlights, BufferAstMove, WorkspaceSearch, WorkspaceSearchResult,
    BufferProposeDiff, ProposalCreated, BufferListProposals, ProposalListing,
    BufferResolveHunk, ProposalsUpdated, DiskReload, BufferDiagnostics,
    DiagnosticsRead, LspHover, LspHoverResult, LspDefinition, LspLocations,
    LspComplete, LspCompletions, DaemonReload, McpRequest, McpResponse,
    McpNotification, EditorContext, NavigateEditor, AnnotationsUpdated,
    AnnotationsRead, PromptOpened, PromptsRead, PromptListing, PromptAnswer,
    PromptResult, WorkspaceState, WorkspaceGet, WorkspaceStateUpdated,
    SpaceCreate, SpaceUpdate, SpaceDelete, SpaceSelect, TabCreate, TabUpdate,
    TabReorder, TabClose, TabSelect, TerminalSessionRegister,
    TerminalStatusUpdate, TerminalClearFlags, SpaceState, TabState,
    BufferSetCursor, TerminalPaste, AgentReport, AgentStatusUpdate,
    AgentStatusList, AgentStatusListing, BufferAstRange, BufferRange,
    BufferFoldsRead, BufferFolds, TranscriptFind, TranscriptPath,
    TranscriptTail, TranscriptChunk, ConfigFileMeta, ConfigManifestGet,
    ConfigManifest, ConfigFileGet, ConfigFileData, ConfigFilePut,
    ConfigChanged, ClientNegotiate, ServerCapabilities, EventSeqMarker,
    CompactTerminalFrame, Ping, Pong, TranscriptWatch, TranscriptUnwatch,
    TranscriptUpdate, FleetPeersList, FleetPeersListing, FleetPeerUpsert,
    FleetPeerRemove, FleetPeerReconnect, FleetPeerUpdated, FleetBind,
    ImageFetch, ImageData, TerminalRename, TerminalLifecycleEvent,
    AuthenticateToken, TabUpdateIfRevision, TerminalSendSignal,
    TabAddShellIfRevision, TabCloseIfRevision, SpaceUpdateIfRevision,
    ImageUpload, ImageUploaded,
    AgentRpc, AgentRpcResult, AgentTurnReport, AgentSubmit,
    PromptV2Opened, PromptsV2Read, PromptV2Listing, PromptV2Answer,
    PromptV2Result>;
struct Packet {
  RequestId request_id;
  Message message;
};
#undef FIELDS
Bytes encode(
    const Packet &); // Includes length prefix. Pushes use request ID zero.
Packet decode(std::span<const uint8_t> payload); // Excludes prefix.
uint32_t payload_size(std::span<const uint8_t> prefix);
bool valid_utf8(std::string_view);
CompactTerminalFrame pack_frame(const TerminalFrame &frame);
TerminalFrame unpack_frame(const CompactTerminalFrame &frame);
PromptOpened downgrade_prompt_v1(const PromptV2Opened &p);
PromptV2Opened upgrade_prompt_v1(const PromptOpened &p);
PromptResult downgrade_result_v1(const PromptV2Result &r);
PromptV2Result upgrade_result_v1(const PromptResult &r,
                                 const PromptV2Opened *prompt = nullptr);
PromptV2Answer upgrade_answer_v1(const PromptAnswer &a);
} // namespace side2
