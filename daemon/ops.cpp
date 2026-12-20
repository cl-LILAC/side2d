#include "daemon/ops.hpp"
#include "daemon/log.hpp"
#include <algorithm>
#include <array>
#include <cctype>
#include <cstdlib>
#include <type_traits>
#include <variant>

namespace side2 {
namespace {

template <class T, size_t I = 0> constexpr size_t msg_index() {
  static_assert(I < std::variant_size_v<Message>, "type not in Message");
  if constexpr (std::is_same_v<T, std::variant_alternative_t<I, Message>>)
    return I;
  else
    return msg_index<T, I + 1>();
}

constexpr auto build_message_table() {
  std::array<OpSpec, std::variant_size_v<Message>> t{};
  for (auto &e : t)
    e = OpSpec{"unknown", OpKind::Admin, Scope::All, false};

  auto set = [&]<class T>(std::string_view name, OpKind kind, uint64_t scopes,
                         bool client_ok) {
    t[msg_index<T>()] = OpSpec{name, kind, scopes, client_ok};
  };

  // Handshake & connection control
  set.template operator()<Hello>("Hello", OpKind::Read, Scope::None, true);
  set.template operator()<Welcome>("Welcome", OpKind::Read, Scope::All, false);
  set.template operator()<ClientNegotiate>("ClientNegotiate", OpKind::Read,
                                           Scope::None, true);
  set.template operator()<ServerCapabilities>("ServerCapabilities",
                                              OpKind::Read, Scope::All, false);
  set.template operator()<EventSeqMarker>("EventSeqMarker", OpKind::Read,
                                          Scope::All, false);
  set.template operator()<Ping>("Ping", OpKind::Read, Scope::None, true);
  set.template operator()<Pong>("Pong", OpKind::Read, Scope::All, false);
  set.template operator()<Ack>("Ack", OpKind::Read, Scope::All, false);
  set.template operator()<ErrorResponse>("ErrorResponse", OpKind::Read,
                                         Scope::All, false);

  // Terminal operations
  set.template operator()<TerminalCreate>("TerminalCreate", OpKind::Lifecycle,
                                          Scope::TermLifecycle, true);
  set.template operator()<TerminalCreated>("TerminalCreated", OpKind::Lifecycle,
                                           Scope::All, false);
  set.template operator()<TerminalList>("TerminalList", OpKind::Read,
                                        Scope::TermMeta, true);
  set.template operator()<TerminalListing>("TerminalListing", OpKind::Read,
                                           Scope::All, false);
  set.template operator()<TerminalAttach>("TerminalAttach", OpKind::Read,
                                          Scope::TermRead, true);
  set.template operator()<TerminalDetach>(
      "TerminalDetach", OpKind::IdempotentWrite, Scope::TermRead, true);
  set.template operator()<TerminalInputBytes>(
      "TerminalInputBytes", OpKind::NonIdempotentWrite, Scope::TermWrite, true);
  set.template operator()<TerminalKeyEvent>(
      "TerminalKeyEvent", OpKind::NonIdempotentWrite, Scope::TermWrite, true);
  set.template operator()<TerminalPaste>(
      "TerminalPaste", OpKind::NonIdempotentWrite, Scope::TermWrite, true);
  set.template operator()<TerminalResize>(
      "TerminalResize", OpKind::IdempotentWrite, Scope::TermWrite, true);
  set.template operator()<TerminalScrollbackRead>(
      "TerminalScrollbackRead", OpKind::Read, Scope::TermRead, true);
  set.template operator()<ScrollbackRows>("ScrollbackRows", OpKind::Read,
                                          Scope::All, false);
  set.template operator()<TerminalBlocksRead>("TerminalBlocksRead",
                                              OpKind::Read, Scope::TermRead,
                                              true);
  set.template operator()<TerminalBlocks>("TerminalBlocks", OpKind::Read,
                                          Scope::All, false);
  set.template operator()<TerminalSendSignal>(
      "TerminalSendSignal", OpKind::NonIdempotentWrite, Scope::TermSignal, true);
  set.template operator()<TerminalClose>("TerminalClose", OpKind::Lifecycle,
                                         Scope::TermLifecycle, true);
  set.template operator()<TerminalFrame>("TerminalFrame", OpKind::Read,
                                         Scope::All, false);
  set.template operator()<CompactTerminalFrame>(
      "CompactTerminalFrame", OpKind::Read, Scope::All, false);
  set.template operator()<TerminalSignal>("TerminalSignal", OpKind::Read,
                                          Scope::All, false);
  set.template operator()<TerminalExited>("TerminalExited", OpKind::Lifecycle,
                                          Scope::All, false);
  set.template operator()<TerminalLifecycleEvent>(
      "TerminalLifecycleEvent", OpKind::Lifecycle, Scope::All, false);
  set.template operator()<TerminalSessionRegister>(
      "TerminalSessionRegister", OpKind::IdempotentWrite, Scope::WorkspaceWrite,
      true);
  set.template operator()<TerminalStatusUpdate>(
      "TerminalStatusUpdate", OpKind::Read, Scope::All, false);
  set.template operator()<TerminalClearFlags>(
      "TerminalClearFlags", OpKind::IdempotentWrite, Scope::TermWrite, true);
  set.template operator()<TerminalRename>(
      "TerminalRename", OpKind::IdempotentWrite, Scope::WorkspaceWrite, true);

  // A fleet tunnel and the internal RPC may only originate from a fully
  // trusted local peer, never from a client holding fleet:route alone.
  set.template operator()<AgentRpc>("AgentRpc", OpKind::NonIdempotentWrite,
                                    Scope::All, true);
  set.template operator()<AgentRpcResult>("AgentRpcResult", OpKind::Read,
                                          Scope::All, false);
  set.template operator()<AgentSubmit>("AgentSubmit", OpKind::NonIdempotentWrite,
                                       Scope::All, false);
  set.template operator()<AgentTurnReport>("AgentTurnReport",
      OpKind::IdempotentWrite, Scope::TermWrite, true);
  // Agent status
  set.template operator()<AgentReport>("AgentReport", OpKind::IdempotentWrite,
                                       Scope::TermWrite, true);
  set.template operator()<AgentStatusUpdate>("AgentStatusUpdate", OpKind::Read,
                                             Scope::All, false);
  set.template operator()<AgentStatusList>("AgentStatusList", OpKind::Read,
                                           Scope::TermMeta, true);
  set.template operator()<AgentStatusListing>("AgentStatusListing",
                                              OpKind::Read, Scope::All, false);

  // Buffer & LSP operations
  set.template operator()<BufferOpen>("BufferOpen", OpKind::IdempotentWrite,
                                      Scope::BufferWrite, true);
  set.template operator()<BufferList>("BufferList", OpKind::Read,
                                      Scope::BufferRead, true);
  set.template operator()<BufferListing>("BufferListing", OpKind::Read,
                                         Scope::All, false);
  set.template operator()<BufferGet>("BufferGet", OpKind::Read,
                                     Scope::BufferRead, true);
  set.template operator()<BufferSnapshot>("BufferSnapshot", OpKind::Read,
                                          Scope::All, false);
  set.template operator()<BufferEdit>("BufferEdit", OpKind::NonIdempotentWrite,
                                      Scope::BufferWrite, true);
  set.template operator()<BufferEditResult>("BufferEditResult", OpKind::Read,
                                            Scope::All, false);
  set.template operator()<BufferSave>("BufferSave", OpKind::IdempotentWrite,
                                      Scope::BufferWrite, true);
  set.template operator()<BufferClose>("BufferClose", OpKind::Lifecycle,
                                       Scope::BufferWrite, true);
  set.template operator()<BufferUpdated>("BufferUpdated", OpKind::Read,
                                         Scope::All, false);
  set.template operator()<BufferUndo>("BufferUndo", OpKind::NonIdempotentWrite,
                                      Scope::BufferWrite, true);
  set.template operator()<BufferRedo>("BufferRedo", OpKind::NonIdempotentWrite,
                                      Scope::BufferWrite, true);
  set.template operator()<BufferPosition>("BufferPosition", OpKind::Read,
                                          Scope::BufferRead, true);
  set.template operator()<BufferOffset>("BufferOffset", OpKind::Read,
                                        Scope::All, false);
  set.template operator()<HistoryCheckpoint>("HistoryCheckpoint", OpKind::Admin,
                                             Scope::All, false);
  set.template operator()<HistoryDelta>("HistoryDelta", OpKind::Admin,
                                        Scope::All, false);
  set.template operator()<BufferHighlightsRead>(
      "BufferHighlightsRead", OpKind::Read, Scope::BufferRead, true);
  set.template operator()<BufferHighlights>("BufferHighlights", OpKind::Read,
                                            Scope::All, false);
  set.template operator()<BufferFoldsRead>("BufferFoldsRead", OpKind::Read,
                                           Scope::BufferRead, true);
  set.template operator()<BufferFolds>("BufferFolds", OpKind::Read, Scope::All,
                                       false);
  set.template operator()<BufferAstMove>("BufferAstMove", OpKind::Read,
                                         Scope::BufferRead, true);
  set.template operator()<BufferAstRange>("BufferAstRange", OpKind::Read,
                                          Scope::BufferRead, true);
  set.template operator()<BufferRange>("BufferRange", OpKind::Read, Scope::All,
                                       false);
  set.template operator()<BufferSetCursor>(
      "BufferSetCursor", OpKind::IdempotentWrite, Scope::BufferWrite, true);
  set.template operator()<BufferProposeDiff>(
      "BufferProposeDiff", OpKind::NonIdempotentWrite, Scope::BufferPropose,
      true);
  set.template operator()<ProposalCreated>("ProposalCreated", OpKind::Read,
                                           Scope::All, false);
  set.template operator()<BufferListProposals>(
      "BufferListProposals", OpKind::Read, Scope::BufferRead, true);
  set.template operator()<ProposalListing>("ProposalListing", OpKind::Read,
                                           Scope::All, false);
  set.template operator()<BufferResolveHunk>(
      "BufferResolveHunk", OpKind::NonIdempotentWrite, Scope::BufferWrite,
      true);
  set.template operator()<ProposalsUpdated>("ProposalsUpdated", OpKind::Read,
                                            Scope::All, false);
  set.template operator()<DiskReload>("DiskReload", OpKind::Admin, Scope::All,
                                      false);
  set.template operator()<BufferDiagnostics>("BufferDiagnostics", OpKind::Read,
                                             Scope::All, false);
  set.template operator()<DiagnosticsRead>("DiagnosticsRead", OpKind::Read,
                                           Scope::BufferRead, true);
  set.template operator()<LspHover>("LspHover", OpKind::Read, Scope::BufferRead,
                                    true);
  set.template operator()<LspHoverResult>("LspHoverResult", OpKind::Read,
                                          Scope::All, false);
  set.template operator()<LspDefinition>("LspDefinition", OpKind::Read,
                                         Scope::BufferRead, true);
  set.template operator()<LspLocations>("LspLocations", OpKind::Read,
                                        Scope::All, false);
  set.template operator()<LspComplete>("LspComplete", OpKind::Read,
                                       Scope::BufferRead, true);
  set.template operator()<LspCompletions>("LspCompletions", OpKind::Read,
                                          Scope::All, false);
  set.template operator()<EditorContext>(
      "EditorContext", OpKind::IdempotentWrite, Scope::BufferWrite, true);
  set.template operator()<NavigateEditor>("NavigateEditor", OpKind::Read,
                                          Scope::All, false);
  set.template operator()<AnnotationsUpdated>("AnnotationsUpdated",
                                              OpKind::Read, Scope::All, false);
  set.template operator()<AnnotationsRead>("AnnotationsRead", OpKind::Read,
                                           Scope::BufferRead, true);

  // Workspace & layout
  set.template operator()<LayoutGet>("LayoutGet", OpKind::Read,
                                     Scope::WorkspaceRead, true);
  set.template operator()<LayoutSnapshot>("LayoutSnapshot", OpKind::Read,
                                          Scope::All, false);
  set.template operator()<LayoutSet>("LayoutSet", OpKind::IdempotentWrite,
                                     Scope::WorkspaceWrite, true);
  set.template operator()<LayoutUpdated>("LayoutUpdated", OpKind::Read,
                                         Scope::All, false);
  set.template operator()<WorkspaceSearch>("WorkspaceSearch", OpKind::Read,
                                           Scope::WorkspaceRead, true);
  set.template operator()<WorkspaceSearchResult>(
      "WorkspaceSearchResult", OpKind::Read, Scope::All, false);
  set.template operator()<WorkspaceState>("WorkspaceState", OpKind::Read,
                                          Scope::All, false);
  set.template operator()<WorkspaceGet>("WorkspaceGet", OpKind::Read,
                                        Scope::WorkspaceRead, true);
  set.template operator()<WorkspaceStateUpdated>(
      "WorkspaceStateUpdated", OpKind::Read, Scope::All, false);
  set.template operator()<SpaceCreate>("SpaceCreate", OpKind::Lifecycle,
                                       Scope::WorkspaceWrite, true);
  set.template operator()<SpaceUpdateIfRevision>(
      "SpaceUpdateIfRevision", OpKind::IdempotentWrite, Scope::WorkspaceWrite, true);
  set.template operator()<SpaceUpdate>("SpaceUpdate", OpKind::IdempotentWrite,
                                       Scope::WorkspaceWrite, true);
  set.template operator()<SpaceDelete>("SpaceDelete", OpKind::Lifecycle,
                                       Scope::WorkspaceWrite, true);
  set.template operator()<SpaceSelect>("SpaceSelect", OpKind::IdempotentWrite,
                                       Scope::WorkspaceWrite, true);
  set.template operator()<SpaceState>("SpaceState", OpKind::Read, Scope::All,
                                      false);
  set.template operator()<TabCreate>("TabCreate", OpKind::Lifecycle,
                                     Scope::WorkspaceWrite, true);
  set.template operator()<TabUpdate>("TabUpdate", OpKind::IdempotentWrite,
                                     Scope::WorkspaceWrite, true);
  set.template operator()<TabAddShellIfRevision>(
      "TabAddShellIfRevision", OpKind::Lifecycle, Scope::WorkspaceWrite | Scope::TermLifecycle, true);
  set.template operator()<TabCloseIfRevision>(
      "TabCloseIfRevision", OpKind::Lifecycle, Scope::WorkspaceWrite, true);
  set.template operator()<TabUpdateIfRevision>(
      "TabUpdateIfRevision", OpKind::IdempotentWrite, Scope::WorkspaceWrite, true);
  set.template operator()<TabReorder>("TabReorder", OpKind::IdempotentWrite,
                                      Scope::WorkspaceWrite, true);
  set.template operator()<TabClose>("TabClose", OpKind::Lifecycle,
                                    Scope::WorkspaceWrite, true);
  set.template operator()<TabSelect>("TabSelect", OpKind::IdempotentWrite,
                                     Scope::WorkspaceWrite, true);
  set.template operator()<TabState>("TabState", OpKind::Read, Scope::All,
                                    false);

  // Prompts
  set.template operator()<PromptOpened>("PromptOpened", OpKind::Read,
                                        Scope::All, false);
  set.template operator()<PromptsRead>("PromptsRead", OpKind::Read,
                                       Scope::PromptRead, true);
  set.template operator()<PromptListing>("PromptListing", OpKind::Read,
                                         Scope::All, false);
  set.template operator()<PromptAnswer>(
      "PromptAnswer", OpKind::NonIdempotentWrite, Scope::PromptAnswer, true);
  set.template operator()<PromptResult>("PromptResult", OpKind::Read,
                                        Scope::All, false);
  set.template operator()<PromptV2Opened>("PromptV2Opened", OpKind::Read,
                                          Scope::PromptRead, false);
  set.template operator()<PromptsV2Read>("PromptsV2Read", OpKind::Read,
                                         Scope::PromptRead, true);
  set.template operator()<PromptV2Listing>("PromptV2Listing", OpKind::Read,
                                           Scope::PromptRead, false);
  set.template operator()<PromptV2Answer>(
      "PromptV2Answer", OpKind::NonIdempotentWrite, Scope::PromptAnswer, true);
  set.template operator()<PromptV2Result>("PromptV2Result", OpKind::Read,
                                          Scope::PromptRead, false);

  // Transcripts & images
  set.template operator()<TranscriptFind>("TranscriptFind", OpKind::Read,
                                          Scope::TranscriptRead, true);
  set.template operator()<TranscriptPath>("TranscriptPath", OpKind::Read,
                                          Scope::All, false);
  set.template operator()<TranscriptTail>("TranscriptTail", OpKind::Read,
                                          Scope::TranscriptRead, true);
  set.template operator()<TranscriptChunk>("TranscriptChunk", OpKind::Read,
                                           Scope::All, false);
  set.template operator()<TranscriptWatch>("TranscriptWatch", OpKind::Read,
                                           Scope::TranscriptRead, true);
  set.template operator()<TranscriptUnwatch>(
      "TranscriptUnwatch", OpKind::IdempotentWrite, Scope::TranscriptRead,
      true);
  set.template operator()<TranscriptUpdate>("TranscriptUpdate", OpKind::Read,
                                            Scope::All, false);
  set.template operator()<ImageFetch>("ImageFetch", OpKind::Read,
                                      Scope::TranscriptRead, true);
  set.template operator()<ImageData>("ImageData", OpKind::Read, Scope::All,
                                     false);

  set.template operator()<ImageUpload>("ImageUpload", OpKind::NonIdempotentWrite,
                                       Scope::TermWrite, true);
  set.template operator()<ImageUploaded>("ImageUploaded", OpKind::Read,
                                         Scope::All, false);

  // Config
  set.template operator()<ConfigFileMeta>("ConfigFileMeta", OpKind::Read,
                                          Scope::All, false);
  set.template operator()<ConfigManifestGet>("ConfigManifestGet", OpKind::Read,
                                             Scope::ConfigRead, true);
  set.template operator()<ConfigManifest>("ConfigManifest", OpKind::Read,
                                          Scope::All, false);
  set.template operator()<ConfigFileGet>("ConfigFileGet", OpKind::Read,
                                         Scope::ConfigRead, true);
  set.template operator()<ConfigFileData>("ConfigFileData", OpKind::Read,
                                          Scope::All, false);
  set.template operator()<ConfigFilePut>(
      "ConfigFilePut", OpKind::IdempotentWrite, Scope::ConfigWrite, true);
  set.template operator()<ConfigChanged>("ConfigChanged", OpKind::Read,
                                         Scope::All, false);

  // Fleet
  set.template operator()<FleetPeersList>("FleetPeersList", OpKind::Read,
                                          Scope::FleetRead, true);
  set.template operator()<FleetPeersListing>("FleetPeersListing", OpKind::Read,
                                             Scope::All, false);
  set.template operator()<FleetPeerUpsert>("FleetPeerUpsert", OpKind::Admin,
                                           Scope::Admin, true);
  set.template operator()<FleetPeerRemove>("FleetPeerRemove", OpKind::Admin,
                                           Scope::Admin, true);
  set.template operator()<FleetPeerReconnect>(
      "FleetPeerReconnect", OpKind::Admin, Scope::Admin, true);
  set.template operator()<FleetPeerUpdated>("FleetPeerUpdated", OpKind::Read,
                                            Scope::All, false);
  set.template operator()<FleetBind>("FleetBind", OpKind::Read,
                                     Scope::All, true);

  // MCP & Admin
  set.template operator()<DaemonReload>("DaemonReload", OpKind::Admin,
                                        Scope::Admin, true);
  set.template operator()<AuthenticateToken>("AuthenticateToken", OpKind::Admin,
                                             Scope::None, true);
  set.template operator()<McpRequest>("McpRequest", OpKind::NonIdempotentWrite,
                                      Scope::None, true);
  set.template operator()<McpResponse>("McpResponse", OpKind::Read, Scope::All,
                                       false);
  set.template operator()<McpNotification>("McpNotification", OpKind::Read,
                                           Scope::All, false);

  return t;
}

constexpr auto kMessageTable = build_message_table();

static_assert(std::variant_size_v<Message> == 149,
              "update daemon/ops.cpp message classification table when adding "
              "new Message alternatives");

constexpr std::array<OpSpec, 68> kWsV2Methods{{
    {"ping", OpKind::Read, Scope::None, true},
    {"resume", OpKind::Read, Scope::None, true},
    {"workspace.get", OpKind::Read, Scope::WorkspaceRead, true},
    {"workspace.recover_sessions", OpKind::Lifecycle, Scope::TermLifecycle,
     true},
    {"space.select", OpKind::IdempotentWrite, Scope::WorkspaceWrite, true},
    {"tab.select", OpKind::IdempotentWrite, Scope::WorkspaceWrite, true},
    {"tab.update", OpKind::IdempotentWrite, Scope::WorkspaceWrite, true},
    {"agent.snapshot", OpKind::Read, Scope::AgentObserve, true},
    {"agent.watch", OpKind::Read, Scope::AgentObserve, true},
    {"agent.launch", OpKind::Lifecycle, Scope::AgentLaunch, true},
    // Minimum alternative grants are resolved by authorize_ws_v2_method.
    {"agent.message", OpKind::NonIdempotentWrite, Scope::AgentOwned, true},
    {"agent.request.get", OpKind::Read, Scope::AgentActions, true},
    {"agent.list", OpKind::Read, Scope::TermMeta, true},
    {"fleet.peer.upsert", OpKind::Admin, Scope::Admin, true},
    {"fleet.peer.remove", OpKind::Admin, Scope::Admin, true},
    {"fleet.peer.reconnect", OpKind::Admin, Scope::Admin, true},
    {"buffer.list", OpKind::Read, Scope::BufferRead, true},
    {"buffer.get", OpKind::Read, Scope::BufferRead, true},
    {"buffer.highlights", OpKind::Read, Scope::BufferRead, true},
    {"buffer.proposals", OpKind::Read, Scope::BufferRead, true},
    {"buffer.annotations", OpKind::Read, Scope::BufferRead, true},
    {"buffer.diagnostics", OpKind::Read, Scope::BufferRead, true},
    {"buffer.open", OpKind::IdempotentWrite, Scope::BufferWrite, true},
    {"buffer.resolve", OpKind::NonIdempotentWrite, Scope::BufferWrite, true},
    {"space.create", OpKind::Lifecycle, Scope::WorkspaceWrite, true},
    {"space.rename", OpKind::IdempotentWrite, Scope::WorkspaceWrite, true},
    {"space.delete", OpKind::Lifecycle, Scope::WorkspaceWrite, true},
    {"tab.create", OpKind::Lifecycle, Scope::WorkspaceWrite, true},
    {"tab.rename", OpKind::IdempotentWrite, Scope::WorkspaceWrite, true},
    {"tab.close", OpKind::Lifecycle, Scope::WorkspaceWrite, true},
    {"tab.add_shell", OpKind::Lifecycle,
     Scope::WorkspaceWrite | Scope::TermLifecycle, true},
    {"tab.select_shell", OpKind::IdempotentWrite, Scope::WorkspaceWrite, true},
    {"terminal.list", OpKind::Read, Scope::TermMeta, true},
    {"terminal.create", OpKind::Lifecycle, Scope::TermLifecycle, true},
    {"terminal.attach", OpKind::Read, Scope::TermRead, true},
    {"terminal.detach", OpKind::IdempotentWrite, Scope::TermRead, true},
    {"terminal.input", OpKind::NonIdempotentWrite, Scope::TermWrite, true},
    {"terminal.key", OpKind::NonIdempotentWrite, Scope::TermWrite, true},
    {"terminal.paste", OpKind::NonIdempotentWrite, Scope::TermWrite, true},
    {"terminal.resize", OpKind::IdempotentWrite, Scope::TermWrite, true},
    {"terminal.signal", OpKind::NonIdempotentWrite, Scope::TermSignal, true},
    {"terminal.rename", OpKind::IdempotentWrite, Scope::WorkspaceWrite, true},
    {"terminal.close", OpKind::Lifecycle, Scope::TermLifecycle, true},
    {"terminal.clear_flags", OpKind::IdempotentWrite, Scope::TermWrite, true},
    {"terminal.scrollback", OpKind::Read, Scope::TermRead, true},
    {"prompt.list", OpKind::Read, Scope::PromptRead, true},
    {"prompt.answer", OpKind::NonIdempotentWrite, Scope::PromptAnswer, true},
    {"image.fetch", OpKind::Read, Scope::TranscriptRead, true},
    {"image.upload", OpKind::NonIdempotentWrite, Scope::TermWrite, true},
    {"fleet.status", OpKind::Read, Scope::FleetRead, true},
    {"transcript.subscribe", OpKind::Read, Scope::TranscriptRead, true},
    {"transcript.unsubscribe", OpKind::IdempotentWrite, Scope::TranscriptRead,
     true},
    {"token.issue", OpKind::Admin, Scope::AdminTokens, true},
    {"token.list", OpKind::Read, Scope::AdminTokens, true},
    {"token.revoke", OpKind::Admin, Scope::AdminTokens, true},
    {"mesh.identity", OpKind::Read, Scope::AdminMesh, true},
    {"mesh.invite", OpKind::Admin, Scope::AdminMesh, true},
    {"mesh.join", OpKind::Admin, Scope::AdminMesh, true},
    {"mesh.list", OpKind::Read, Scope::AdminMesh, true},
    {"mesh.revoke", OpKind::Admin, Scope::AdminMesh, true},
    {"mesh.ping", OpKind::Read, Scope::AdminMesh, true},
    {"mesh.publish_release", OpKind::Admin, Scope::AdminUpdate, true},
    {"mesh.sync_release", OpKind::Admin, Scope::AdminUpdate, true},
    {"mesh.update_status", OpKind::Read, Scope::AdminUpdate, true},
    {"mesh.config_publish", OpKind::IdempotentWrite, Scope::ConfigWrite, true},
    {"mesh.config_sync", OpKind::IdempotentWrite, Scope::ConfigWrite, true},
    {"mesh.config_status", OpKind::Read, Scope::ConfigRead, true},
    {"mesh.config_rollback", OpKind::IdempotentWrite, Scope::ConfigWrite, true},
}};

struct NamedScope {
  std::string_view name;
  uint64_t bit;
};

constexpr std::array<NamedScope, 25> kScopeNames{{
    {"agent:observe", Scope::AgentObserve},
    {"agent:launch", Scope::AgentLaunch},
    {"agent:message:owned", Scope::AgentOwned},
    {"agent:message:granted", Scope::AgentGranted},
    {"workspace:read", Scope::WorkspaceRead},
    {"workspace:write", Scope::WorkspaceWrite},
    {"term:meta", Scope::TermMeta},
    {"term:read", Scope::TermRead},
    {"term:write", Scope::TermWrite},
    {"term:signal", Scope::TermSignal},
    {"term:lifecycle", Scope::TermLifecycle},
    {"buffer:read", Scope::BufferRead},
    {"buffer:propose", Scope::BufferPropose},
    {"buffer:write", Scope::BufferWrite},
    {"transcript:read", Scope::TranscriptRead},
    {"prompt:read", Scope::PromptRead},
    {"prompt:answer", Scope::PromptAnswer},
    {"fleet:read", Scope::FleetRead},
    {"fleet:route", Scope::FleetRoute},
    {"config:read", Scope::ConfigRead},
    {"config:write", Scope::ConfigWrite},
    {"admin", Scope::Admin},
    {"admin:tokens", Scope::AdminTokens},
    {"admin:mesh", Scope::AdminMesh},
    {"admin:update", Scope::AdminUpdate},
}};

constexpr std::array<NamedScope, 8> kScopeWildcards{{
    {"workspace:*", Scope::WorkspaceRead | Scope::WorkspaceWrite},
    {"term:*", Scope::TermMeta | Scope::TermRead | Scope::TermWrite |
                   Scope::TermSignal | Scope::TermLifecycle},
    {"buffer:*",
     Scope::BufferRead | Scope::BufferPropose | Scope::BufferWrite},
    {"transcript:*", Scope::TranscriptRead},
    {"prompt:*", Scope::PromptRead | Scope::PromptAnswer},
    {"fleet:*", Scope::FleetRead | Scope::FleetRoute},
    {"config:*", Scope::ConfigRead | Scope::ConfigWrite},
    {"admin:*", Scope::Admin | Scope::AdminTokens | Scope::AdminMesh |
                    Scope::AdminUpdate},
}};

std::string lower_trim(std::string_view sv) {
  size_t a = 0;
  while (a < sv.size() && std::isspace(static_cast<unsigned char>(sv[a])))
    ++a;
  size_t b = sv.size();
  while (b > a && std::isspace(static_cast<unsigned char>(sv[b - 1])))
    --b;
  std::string out(sv.substr(a, b - a));
  for (char &c : out)
    c = char(std::tolower(static_cast<unsigned char>(c)));
  return out;
}

} // namespace

uint64_t effective_scopes(uint64_t scopes) {
  if (scopes == Scope::All)
    return Scope::All;
  if ((scopes & Scope::TermRead) != 0)
    scopes |= Scope::TermMeta;
  if ((scopes & Scope::WorkspaceWrite) != 0)
    scopes |= Scope::WorkspaceRead;
  if ((scopes & Scope::BufferWrite) != 0)
    scopes |= Scope::BufferPropose | Scope::BufferRead;
  if ((scopes & Scope::ConfigWrite) != 0)
    scopes |= Scope::ConfigRead;
  if ((scopes & Scope::Admin) != 0)
    scopes |= Scope::AdminTokens | Scope::AdminMesh | Scope::AdminUpdate;
  return scopes;
}

uint64_t parse_scopes(std::string_view spec) {
  uint64_t mask = Scope::None;
  size_t pos = 0;
  while (pos < spec.size()) {
    size_t next = spec.find_first_of(",; \t\r\n", pos);
    std::string_view raw =
        next == spec.npos ? spec.substr(pos) : spec.substr(pos, next - pos);
    pos = next == spec.npos ? spec.size() : next + 1;
    std::string tok = lower_trim(raw);
    if (tok.empty() || tok == "none")
      continue;
    if (tok == "*" || tok == "all")
      return Scope::All;
    bool matched = false;
    for (const auto &wc : kScopeWildcards) {
      if (tok == wc.name) {
        mask |= wc.bit;
        matched = true;
        break;
      }
    }
    if (!matched) {
      for (const auto &ns : kScopeNames) {
        if (tok == ns.name) {
          mask |= ns.bit;
          matched = true;
          break;
        }
      }
    }
    if (!matched) {
      SIDE2_LOG_WARN("ops", "ignoring unknown scope token: " << tok);
    }
  }
  return mask;
}

uint64_t default_scopes_from_env(const char *env_var) {
  if (!env_var)
    return Scope::All;
  const char *val = std::getenv(env_var);
  if (!val || !*val)
    return Scope::All;
  return parse_scopes(val);
}

std::string format_scopes(uint64_t scopes) {
  if (scopes == Scope::All)
    return "*";
  if (scopes == Scope::None)
    return "none";
  std::string out;
  for (const auto &ns : kScopeNames) {
    if ((scopes & ns.bit) != 0) {
      if (!out.empty())
        out.push_back(',');
      out.append(ns.name);
    }
  }
  return out.empty() ? "none" : out;
}

bool has_scopes(const CallerContext &ctx, uint64_t required_scopes) {
  if (required_scopes == Scope::None)
    return true;
  uint64_t eff = effective_scopes(ctx.scopes);
  return (eff & required_scopes) == required_scopes;
}

bool allows_host(const CallerContext &ctx, std::string_view host) {
  if (ctx.allowed_hosts.empty())
    return true;
  if (host.empty())
    return false;
  return std::find(ctx.allowed_hosts.begin(), ctx.allowed_hosts.end(), host) !=
         ctx.allowed_hosts.end();
}

bool allows_space(const CallerContext &ctx, uint64_t space_id) {
  if (ctx.allowed_space_ids.empty())
    return true;
  return std::find(ctx.allowed_space_ids.begin(), ctx.allowed_space_ids.end(),
                   space_id) != ctx.allowed_space_ids.end();
}

bool allows_session(const CallerContext &ctx, uint64_t session_id,
                    std::optional<uint64_t> owning_space_id) {
  if (!ctx.allowed_session_ids.empty()) {
    if (std::find(ctx.allowed_session_ids.begin(),
                  ctx.allowed_session_ids.end(),
                  session_id) == ctx.allowed_session_ids.end()) {
      return false;
    }
  }
  if (!ctx.allowed_space_ids.empty()) {
    if (!owning_space_id.has_value())
      return false;
    if (!allows_space(ctx, *owning_space_id))
      return false;
  }
  return true;
}

void enforce_resource(const CallerContext &ctx, std::string_view host,
                      std::optional<uint64_t> space_id,
                      std::optional<uint64_t> session_id) {
  if (!allows_host(ctx, host)) {
    throw PermissionDenied("permission_denied: host '" + std::string(host) +
                           "' is not permitted for this token");
  }
  if (space_id.has_value() && !allows_space(ctx, *space_id)) {
    throw PermissionDenied("permission_denied: space " +
                           std::to_string(*space_id) +
                           " is not permitted for this token");
  }
  if (session_id.has_value() && !allows_session(ctx, *session_id, space_id)) {
    if (!ctx.allowed_space_ids.empty() && !space_id.has_value()) {
      throw PermissionDenied("permission_denied: session " +
                             std::to_string(*session_id) +
                             " has unknown owning space");
    }
    throw PermissionDenied("permission_denied: session " +
                           std::to_string(*session_id) +
                           " is not permitted for this token");
  }
}

const OpSpec &classify_message(const Message &msg) {
  size_t idx = msg.index();
  if (idx < kMessageTable.size())
    return kMessageTable[idx];
  static constexpr OpSpec kDenied{"unknown", OpKind::Admin, Scope::All, false};
  return kDenied;
}

std::optional<OpSpec> classify_ws_v2_method(std::string_view method) {
  for (const auto &spec : kWsV2Methods) {
    if (spec.name == method)
      return spec;
  }
  return std::nullopt;
}

const OpSpec &authorize_message(const CallerContext &ctx, const Message &msg) {
  const auto &spec = classify_message(msg);
  if (!spec.allowed_from_client)
    throw Problem(ErrorCode::Invalid,
                  "expected request opcode: " + std::string(spec.name));
  if (!has_scopes(ctx, spec.required_scopes)) {
    throw PermissionDenied("permission_denied: missing scope [" +
                           format_scopes(spec.required_scopes) + "] for " +
                           std::string(spec.name));
  }
  return spec;
}

bool is_agent_method(std::string_view method) {
  return method == "agent.snapshot" || method == "agent.watch" ||
         method == "agent.launch" || method == "agent.message" ||
         method == "agent.request.get";
}

OpSpec authorize_ws_v2_method(const CallerContext &ctx, std::string_view method,
                              bool remote_host) {
  if (ctx.v1_only) {
    throw PermissionDenied("legacy v1 token is not permitted on side2.v2");
  }
  // A numeric ID alone is ambiguous across peers. Only direct terminal
  // operations can enforce a single explicitly named peer and session here.
  if (remote_host && ctx.resource_scoped()) {
    bool direct = method == "terminal.attach" || method == "terminal.detach" ||
                  method == "terminal.input" || method == "terminal.key" ||
                  method == "terminal.resize" || method == "terminal.scrollback" ||
                  method == "terminal.list" || method == "image.upload";
    // Agent RPCs carry both allowlists to the authoritative target. Numeric
    // restrictions must still be pinned to exactly one peer by the issuer.
    if (ctx.allowed_hosts.size() != 1 ||
        (!is_agent_method(method) && (!direct || !ctx.allowed_space_ids.empty())))
      throw PermissionDenied("permission_denied: cannot establish peer resource ownership");
  }
  auto spec = classify_ws_v2_method(method);
  if (!spec || !spec->allowed_from_client) {
    throw PermissionDenied("permission_denied: unknown or disallowed method: " +
                           std::string(method));
  }
  if (method == "agent.message" || method == "agent.request.get") {
    uint64_t alternatives = Scope::AgentOwned | Scope::AgentGranted;
    if (method == "agent.request.get")
      alternatives |= Scope::AgentLaunch;
    spec->required_scopes = ctx.scopes & alternatives;
    if (!spec->required_scopes)
      throw PermissionDenied("permission_denied: missing agent action grant");
  }
  uint64_t need = spec->required_scopes;
  if (remote_host)
    need |= Scope::FleetRoute;
  if (!has_scopes(ctx, need)) {
    throw PermissionDenied("permission_denied: missing scope [" +
                           format_scopes(need) + "] for " +
                           std::string(spec->name));
  }
  return *spec;
}

} // namespace side2
