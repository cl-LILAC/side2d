// Golden binary wire compatibility tests for shared/protocol.hpp.
// Freezes all existing Message variant ordinals (0..143) and exact big-endian
// serialized byte layouts for core wire messages. New message types must append
// only (never reorder or renumber existing alternatives).
#include "shared/protocol.hpp"
#include <cstdint>
#include <cstdlib>
#include <iostream>
#include <span>
#include <string>
#include <string_view>
#include <type_traits>
#include <variant>
#include <vector>

namespace {
using namespace side2;

template <class T, class Variant, size_t I = 0>
constexpr size_t variant_index() {
  static_assert(I < std::variant_size_v<Variant>, "type not in variant");
  if constexpr (std::is_same_v<T, std::variant_alternative_t<I, Variant>>) {
    return I;
  } else {
    return variant_index<T, Variant, I + 1>();
  }
}

// --- Freeze protocol revisions & capability bitmask ---
static_assert(protocol_version == 1);
static_assert(fold_server_revision == 2);
static_assert(transcript_server_revision == 3);
static_assert(config_server_revision == 4);
static_assert(wire_v5_server_revision == 5);
static_assert(image_fetch_server_revision == 6);
static_assert(terminal_rename_server_revision == 7);

static_assert(WireCapNone == 0ULL);
static_assert(WireCapCompactFrames == (1ULL << 0));
static_assert(WireCapEventReplay == (1ULL << 1));
static_assert(WireCapTranscriptPush == (1ULL << 2));
static_assert(WireCapFleetMesh == (1ULL << 3));
static_assert(WireCapHeartbeat == (1ULL << 4));
static_assert(WireCapImageFetch == (1ULL << 5));
static_assert(WireCapTerminalRename == (1ULL << 6));
static_assert(WireCapLifecycleEvents == (1ULL << 7));
static_assert(WireCapTabUpdateIfRevision == (1ULL << 8));
static_assert(WireCapTerminalSendSignal == (1ULL << 9));
static_assert(WireCapWorkspaceEdits == (1ULL << 10));
static_assert(WireCapImageUpload == (1ULL << 11));
static_assert(WireCapAgentV1 == (1ULL << 12));
static_assert(WireCapAgentSubmit == (1ULL << 13));
static_assert(WireCapAgentPromptV2 == (1ULL << 14));
static_assert(WireCapPromptV2 == (1ULL << 15));

// --- Freeze every existing Message variant ordinal (0..143) ---
static_assert(std::variant_size_v<Message> >= 144,
              "existing Message alternatives must never be removed");
static_assert(variant_index<Hello, Message>() == 0);
static_assert(variant_index<Welcome, Message>() == 1);
static_assert(variant_index<TerminalCreate, Message>() == 2);
static_assert(variant_index<TerminalCreated, Message>() == 3);
static_assert(variant_index<TerminalList, Message>() == 4);
static_assert(variant_index<TerminalListing, Message>() == 5);
static_assert(variant_index<TerminalAttach, Message>() == 6);
static_assert(variant_index<TerminalDetach, Message>() == 7);
static_assert(variant_index<TerminalInputBytes, Message>() == 8);
static_assert(variant_index<TerminalKeyEvent, Message>() == 9);
static_assert(variant_index<TerminalResize, Message>() == 10);
static_assert(variant_index<TerminalScrollbackRead, Message>() == 11);
static_assert(variant_index<ScrollbackRows, Message>() == 12);
static_assert(variant_index<TerminalClose, Message>() == 13);
static_assert(variant_index<TerminalFrame, Message>() == 14);
static_assert(variant_index<TerminalSignal, Message>() == 15);
static_assert(variant_index<TerminalExited, Message>() == 16);
static_assert(variant_index<BufferOpen, Message>() == 17);
static_assert(variant_index<BufferList, Message>() == 18);
static_assert(variant_index<BufferListing, Message>() == 19);
static_assert(variant_index<BufferGet, Message>() == 20);
static_assert(variant_index<BufferSnapshot, Message>() == 21);
static_assert(variant_index<BufferEdit, Message>() == 22);
static_assert(variant_index<BufferEditResult, Message>() == 23);
static_assert(variant_index<BufferSave, Message>() == 24);
static_assert(variant_index<BufferClose, Message>() == 25);
static_assert(variant_index<BufferUpdated, Message>() == 26);
static_assert(variant_index<LayoutGet, Message>() == 27);
static_assert(variant_index<LayoutSnapshot, Message>() == 28);
static_assert(variant_index<LayoutSet, Message>() == 29);
static_assert(variant_index<LayoutUpdated, Message>() == 30);
static_assert(variant_index<Ack, Message>() == 31);
static_assert(variant_index<ErrorResponse, Message>() == 32);
static_assert(variant_index<TerminalBlocksRead, Message>() == 33);
static_assert(variant_index<TerminalBlocks, Message>() == 34);
static_assert(variant_index<BufferUndo, Message>() == 35);
static_assert(variant_index<BufferRedo, Message>() == 36);
static_assert(variant_index<BufferPosition, Message>() == 37);
static_assert(variant_index<BufferOffset, Message>() == 38);
static_assert(variant_index<HistoryCheckpoint, Message>() == 39);
static_assert(variant_index<HistoryDelta, Message>() == 40);
static_assert(variant_index<BufferHighlightsRead, Message>() == 41);
static_assert(variant_index<BufferHighlights, Message>() == 42);
static_assert(variant_index<BufferAstMove, Message>() == 43);
static_assert(variant_index<WorkspaceSearch, Message>() == 44);
static_assert(variant_index<WorkspaceSearchResult, Message>() == 45);
static_assert(variant_index<BufferProposeDiff, Message>() == 46);
static_assert(variant_index<ProposalCreated, Message>() == 47);
static_assert(variant_index<BufferListProposals, Message>() == 48);
static_assert(variant_index<ProposalListing, Message>() == 49);
static_assert(variant_index<BufferResolveHunk, Message>() == 50);
static_assert(variant_index<ProposalsUpdated, Message>() == 51);
static_assert(variant_index<DiskReload, Message>() == 52);
static_assert(variant_index<BufferDiagnostics, Message>() == 53);
static_assert(variant_index<DiagnosticsRead, Message>() == 54);
static_assert(variant_index<LspHover, Message>() == 55);
static_assert(variant_index<LspHoverResult, Message>() == 56);
static_assert(variant_index<LspDefinition, Message>() == 57);
static_assert(variant_index<LspLocations, Message>() == 58);
static_assert(variant_index<LspComplete, Message>() == 59);
static_assert(variant_index<LspCompletions, Message>() == 60);
static_assert(variant_index<DaemonReload, Message>() == 61);
static_assert(variant_index<McpRequest, Message>() == 62);
static_assert(variant_index<McpResponse, Message>() == 63);
static_assert(variant_index<McpNotification, Message>() == 64);
static_assert(variant_index<EditorContext, Message>() == 65);
static_assert(variant_index<NavigateEditor, Message>() == 66);
static_assert(variant_index<AnnotationsUpdated, Message>() == 67);
static_assert(variant_index<AnnotationsRead, Message>() == 68);
static_assert(variant_index<PromptOpened, Message>() == 69);
static_assert(variant_index<PromptsRead, Message>() == 70);
static_assert(variant_index<PromptListing, Message>() == 71);
static_assert(variant_index<PromptAnswer, Message>() == 72);
static_assert(variant_index<PromptResult, Message>() == 73);
static_assert(variant_index<WorkspaceState, Message>() == 74);
static_assert(variant_index<WorkspaceGet, Message>() == 75);
static_assert(variant_index<WorkspaceStateUpdated, Message>() == 76);
static_assert(variant_index<SpaceCreate, Message>() == 77);
static_assert(variant_index<SpaceUpdate, Message>() == 78);
static_assert(variant_index<SpaceDelete, Message>() == 79);
static_assert(variant_index<SpaceSelect, Message>() == 80);
static_assert(variant_index<TabCreate, Message>() == 81);
static_assert(variant_index<TabUpdate, Message>() == 82);
static_assert(variant_index<TabReorder, Message>() == 83);
static_assert(variant_index<TabClose, Message>() == 84);
static_assert(variant_index<TabSelect, Message>() == 85);
static_assert(variant_index<TerminalSessionRegister, Message>() == 86);
static_assert(variant_index<TerminalStatusUpdate, Message>() == 87);
static_assert(variant_index<TerminalClearFlags, Message>() == 88);
static_assert(variant_index<SpaceState, Message>() == 89);
static_assert(variant_index<TabState, Message>() == 90);
static_assert(variant_index<BufferSetCursor, Message>() == 91);
static_assert(variant_index<TerminalPaste, Message>() == 92);
static_assert(variant_index<AgentReport, Message>() == 93);
static_assert(variant_index<AgentStatusUpdate, Message>() == 94);
static_assert(variant_index<AgentStatusList, Message>() == 95);
static_assert(variant_index<AgentStatusListing, Message>() == 96);
static_assert(variant_index<BufferAstRange, Message>() == 97);
static_assert(variant_index<BufferRange, Message>() == 98);
static_assert(variant_index<BufferFoldsRead, Message>() == 99);
static_assert(variant_index<BufferFolds, Message>() == 100);
static_assert(variant_index<TranscriptFind, Message>() == 101);
static_assert(variant_index<TranscriptPath, Message>() == 102);
static_assert(variant_index<TranscriptTail, Message>() == 103);
static_assert(variant_index<TranscriptChunk, Message>() == 104);
static_assert(variant_index<ConfigFileMeta, Message>() == 105);
static_assert(variant_index<ConfigManifestGet, Message>() == 106);
static_assert(variant_index<ConfigManifest, Message>() == 107);
static_assert(variant_index<ConfigFileGet, Message>() == 108);
static_assert(variant_index<ConfigFileData, Message>() == 109);
static_assert(variant_index<ConfigFilePut, Message>() == 110);
static_assert(variant_index<ConfigChanged, Message>() == 111);
static_assert(variant_index<ClientNegotiate, Message>() == 112);
static_assert(variant_index<ServerCapabilities, Message>() == 113);
static_assert(variant_index<EventSeqMarker, Message>() == 114);
static_assert(variant_index<CompactTerminalFrame, Message>() == 115);
static_assert(variant_index<Ping, Message>() == 116);
static_assert(variant_index<Pong, Message>() == 117);
static_assert(variant_index<TranscriptWatch, Message>() == 118);
static_assert(variant_index<TranscriptUnwatch, Message>() == 119);
static_assert(variant_index<TranscriptUpdate, Message>() == 120);
static_assert(variant_index<FleetPeersList, Message>() == 121);
static_assert(variant_index<FleetPeersListing, Message>() == 122);
static_assert(variant_index<FleetPeerUpsert, Message>() == 123);
static_assert(variant_index<FleetPeerRemove, Message>() == 124);
static_assert(variant_index<FleetPeerReconnect, Message>() == 125);
static_assert(variant_index<FleetPeerUpdated, Message>() == 126);
static_assert(variant_index<FleetBind, Message>() == 127);
static_assert(variant_index<ImageFetch, Message>() == 128);
static_assert(variant_index<ImageData, Message>() == 129);
static_assert(variant_index<TerminalRename, Message>() == 130);
static_assert(variant_index<TerminalLifecycleEvent, Message>() == 131);
static_assert(variant_index<AuthenticateToken, Message>() == 132);
static_assert(variant_index<TabUpdateIfRevision, Message>() == 133);
static_assert(variant_index<TerminalSendSignal, Message>() == 134);
static_assert(variant_index<TabAddShellIfRevision, Message>() == 135);
static_assert(variant_index<TabCloseIfRevision, Message>() == 136);
static_assert(variant_index<SpaceUpdateIfRevision, Message>() == 137);
static_assert(variant_index<ImageUpload, Message>() == 138);
static_assert(variant_index<ImageUploaded, Message>() == 139);
static_assert(variant_index<AgentRpc, Message>() == 140);
static_assert(variant_index<AgentRpcResult, Message>() == 141);
static_assert(variant_index<AgentTurnReport, Message>() == 142);
static_assert(variant_index<AgentSubmit, Message>() == 143);
static_assert(variant_index<PromptV2Opened, Message>() == 144);
static_assert(variant_index<PromptsV2Read, Message>() == 145);
static_assert(variant_index<PromptV2Listing, Message>() == 146);
static_assert(variant_index<PromptV2Answer, Message>() == 147);
static_assert(variant_index<PromptV2Result, Message>() == 148);

int g_failures = 0;

void fail(std::string_view test, std::string_view detail) {
  std::cerr << "[FAIL] " << test << ": " << detail << "\n";
  ++g_failures;
}

void check(bool cond, std::string_view test, std::string_view detail) {
  if (!cond)
    fail(test, detail);
}

std::string to_hex(std::span<const uint8_t> bytes) {
  static constexpr char kHex[] = "0123456789abcdef";
  std::string out;
  out.reserve(bytes.size() * 2);
  for (uint8_t b : bytes) {
    out.push_back(kHex[b >> 4]);
    out.push_back(kHex[b & 0x0f]);
  }
  return out;
}

Bytes from_hex(std::string_view hex) {
  Bytes out;
  int hi = -1;
  for (char c : hex) {
    if (c == ' ' || c == '\n' || c == '\r' || c == '\t')
      continue;
    int v = -1;
    if (c >= '0' && c <= '9')
      v = c - '0';
    else if (c >= 'a' && c <= 'f')
      v = 10 + (c - 'a');
    else if (c >= 'A' && c <= 'F')
      v = 10 + (c - 'A');
    else {
      std::cerr << "invalid hex character in golden fixture\n";
      std::exit(2);
    }
    if (hi < 0) {
      hi = v;
    } else {
      out.push_back(uint8_t((hi << 4) | v));
      hi = -1;
    }
  }
  if (hi >= 0) {
    std::cerr << "odd hex digit count in golden fixture\n";
    std::exit(2);
  }
  return out;
}

bool eq_label(const Label &a, const Label &b) {
  return a.key == b.key && a.value == b.value;
}
bool eq_labels(const std::vector<Label> &a, const std::vector<Label> &b) {
  if (a.size() != b.size())
    return false;
  for (size_t i = 0; i < a.size(); ++i)
    if (!eq_label(a[i], b[i]))
      return false;
  return true;
}
bool eq_keep(const KeepSpec &a, const KeepSpec &b) {
  return a.enabled == b.enabled && a.template_name == b.template_name &&
         a.cwd == b.cwd && a.argv == b.argv && a.harness == b.harness &&
         a.external_session_id == b.external_session_id;
}
bool eq_split_node(const SplitNode &a, const SplitNode &b) {
  return a.is_split == b.is_split && a.vertical == b.vertical &&
         a.ratio_milli == b.ratio_milli && a.first == b.first &&
         a.second == b.second && a.kind == b.kind &&
         a.session_id == b.session_id && a.buffer_id == b.buffer_id &&
         a.pane_name == b.pane_name && eq_keep(a.keep, b.keep);
}
bool eq_split_nodes(const std::vector<SplitNode> &a,
                    const std::vector<SplitNode> &b) {
  if (a.size() != b.size())
    return false;
  for (size_t i = 0; i < a.size(); ++i)
    if (!eq_split_node(a[i], b[i]))
      return false;
  return true;
}
bool eq_space(const SpaceState &a, const SpaceState &b) {
  return a.space_id == b.space_id && a.name == b.name && a.cwd == b.cwd &&
         a.active_tab_id == b.active_tab_id && a.tab_order == b.tab_order &&
         eq_labels(a.labels, b.labels) && a.meta_json == b.meta_json;
}
bool eq_tab(const TabState &a, const TabState &b) {
  return a.tab_id == b.tab_id && a.space_id == b.space_id &&
         a.title == b.title && a.pinned == b.pinned &&
         a.active_leaf == b.active_leaf && eq_split_nodes(a.nodes, b.nodes) &&
         eq_labels(a.labels, b.labels) && a.meta_json == b.meta_json;
}
bool eq_compact_run(const CompactRun &a, const CompactRun &b) {
  return a.style_idx == b.style_idx && a.mode == b.mode && a.count == b.count &&
         a.utf8 == b.utf8;
}
bool eq_compact_row(const CompactRow &a, const CompactRow &b) {
  if (a.y != b.y || a.runs.size() != b.runs.size())
    return false;
  for (size_t i = 0; i < a.runs.size(); ++i)
    if (!eq_compact_run(a.runs[i], b.runs[i]))
      return false;
  return true;
}
bool eq_terminal_frame(const TerminalFrame &a, const TerminalFrame &b) {
  return a.session_id == b.session_id && a.generation == b.generation &&
         a.is_full_snapshot == b.is_full_snapshot && a.cols == b.cols &&
         a.rows == b.rows && a.active_screen == b.active_screen &&
         a.cursor == b.cursor && a.changed == b.changed;
}

template <class T, class EqFn>
void verify_golden(std::string_view name, size_t expected_opcode,
                   uint64_t req_id, const T &msg, std::string_view expected_hex,
                   EqFn &&eq_fn) {
  Packet pkt{RequestId{req_id}, msg};
  check(pkt.message.index() == expected_opcode, name,
        "runtime variant index mismatch");

  Bytes encoded = encode(pkt);
  check(encoded.size() >= 14, name, "encoded frame shorter than header");
  uint32_t plen = payload_size(std::span<const uint8_t>(encoded).subspan(0, 4));
  check(plen == encoded.size() - 4, name, "length prefix mismatch");

  Bytes golden = from_hex(expected_hex);
  if (encoded != golden) {
    fail(name, "wire byte mismatch!\n  expected: " + to_hex(golden) +
                   "\n  actual:   " + to_hex(encoded));
    return;
  }

  // Decode directly from frozen golden bytes (excluding 4-byte length prefix).
  Packet decoded = decode(std::span<const uint8_t>(golden).subspan(4));
  check(decoded.request_id.value == req_id, name, "decoded request_id mismatch");
  check(decoded.message.index() == expected_opcode, name,
        "decoded opcode index mismatch");
  if (!std::holds_alternative<T>(decoded.message)) {
    fail(name, "decoded alternative type mismatch");
    return;
  }
  const T &got = std::get<T>(decoded.message);
  check(eq_fn(msg, got), name, "decoded fields do not equal original");

  // Re-encode decoded packet and ensure byte-identical round-trip.
  Bytes reencoded = encode(decoded);
  check(reencoded == golden, name, "re-encoded bytes differ from golden");
}

} // namespace

int main() {
  const Color def_col{ColorTag::Default, 0, 0, 0, 0};
  const Color pal_col{ColorTag::Palette, 196, 0, 0, 0};
  const Color rgb_col{ColorTag::RGB, 0, 0x12, 0x34, 0x56};

  const KeepSpec sample_keep{true, "claude", "/work/side2", {"claude"},
                             "claude", "ext-1"};
  const SplitNode sample_node{false,      false,     500,    0,
                              0,          PaneKind::Terminal,
                              SessionId{42}, BufferId{0}, "", sample_keep};

  // 1. Hello (op 0)
  verify_golden(
      "Hello", 0, 1, Hello{7, "golden-client"},
      "0000001d 0000 0000000000000001 0007 0000000d 676f6c64656e2d636c69656e74",
      [](const Hello &a, const Hello &b) {
        return a.version == b.version && a.client_name == b.client_name;
      });

  // 2. Welcome (op 1)
  verify_golden(
      "Welcome", 1, 1,
      Welcome{
          DaemonId{0x1122334455667788ULL},
          7,
          {TerminalSummary{SessionId{42}, 80, 24, true, -1, Generation{3}}},
          {BufferSummary{BufferId{7}, "/work/main.cpp", BufferRev{5}, true}},
          LayoutSnapshot{2, "{}"},
      },
      "00000066 0001 0000000000000001 "
      "1122334455667788 0007 "
      "00000001 000000000000002a 0050 0018 01 ffffffff 0000000000000003 "
      "00000001 0000000000000007 0000000e 2f776f726b2f6d61696e2e637070 "
      "0000000000000005 01 "
      "0000000000000002 00000002 7b7d",
      [](const Welcome &a, const Welcome &b) {
        if (a.daemon_id != b.daemon_id || a.version != b.version ||
            a.terminals.size() != b.terminals.size() ||
            a.buffers.size() != b.buffers.size() ||
            a.layout.layout_rev != b.layout.layout_rev ||
            a.layout.blob != b.layout.blob)
          return false;
        const auto &ta = a.terminals[0];
        const auto &tb = b.terminals[0];
        const auto &ba = a.buffers[0];
        const auto &bb = b.buffers[0];
        return ta.session_id == tb.session_id && ta.cols == tb.cols &&
               ta.rows == tb.rows && ta.alive == tb.alive &&
               ta.exit_status == tb.exit_status &&
               ta.generation == tb.generation && ba.buffer_id == bb.buffer_id &&
               ba.path == bb.path && ba.buffer_rev == bb.buffer_rev &&
               ba.dirty == bb.dirty;
      });

  // 3. TerminalCreate (op 2)
  verify_golden(
      "TerminalCreate", 2, 2,
      TerminalCreate{120, 40, "/work/repo", {"bash", "-l"}},
      "0000002e 0002 0000000000000002 0078 0028 "
      "0000000a 2f776f726b2f7265706f "
      "00000002 00000004 62617368 00000002 2d6c",
      [](const TerminalCreate &a, const TerminalCreate &b) {
        return a.cols == b.cols && a.rows == b.rows && a.cwd == b.cwd &&
               a.argv == b.argv;
      });

  // 4. TerminalInputBytes (op 8)
  verify_golden(
      "TerminalInputBytes", 8, 3,
      TerminalInputBytes{SessionId{42}, "echo hi\n"},
      "0000001e 0008 0000000000000003 000000000000002a "
      "00000008 6563686f2068690a",
      [](const TerminalInputBytes &a, const TerminalInputBytes &b) {
        return a.session_id == b.session_id && a.bytes == b.bytes;
      });

  // 5. TerminalKeyEvent (op 9)
  verify_golden(
      "TerminalKeyEvent", 9, 4,
      TerminalKeyEvent{SessionId{42}, 0x0d, 1, 4, "\r"},
      "0000001e 0009 0000000000000004 000000000000002a "
      "0000000d 01 0004 00000001 0d",
      [](const TerminalKeyEvent &a, const TerminalKeyEvent &b) {
        return a.session_id == b.session_id && a.key == b.key &&
               a.action == b.action && a.mods == b.mods && a.utf8 == b.utf8;
      });

  // 6. TerminalResize (op 10)
  verify_golden(
      "TerminalResize", 10, 5,
      TerminalResize{SessionId{42}, 132, 50, 9, 18},
      "0000001a 000a 0000000000000005 000000000000002a 0084 0032 0009 0012",
      [](const TerminalResize &a, const TerminalResize &b) {
        return a.session_id == b.session_id && a.cols == b.cols &&
               a.rows == b.rows && a.cell_w_px == b.cell_w_px &&
               a.cell_h_px == b.cell_h_px;
      });

  // 7. TerminalScrollbackRead (op 11)
  verify_golden(
      "TerminalScrollbackRead", 11, 6,
      TerminalScrollbackRead{SessionId{42}, 100, 25},
      "0000001a 000b 0000000000000006 000000000000002a 00000064 00000019",
      [](const TerminalScrollbackRead &a, const TerminalScrollbackRead &b) {
        return a.session_id == b.session_id && a.start_row == b.start_row &&
               a.max_rows == b.max_rows;
      });

  // 8. TerminalClose (op 13)
  verify_golden(
      "TerminalClose", 13, 7, TerminalClose{SessionId{42}, 15},
      "00000016 000d 0000000000000007 000000000000002a 0000000f",
      [](const TerminalClose &a, const TerminalClose &b) {
        return a.session_id == b.session_id && a.signal == b.signal;
      });

  // 9. TerminalFrame (op 14)
  const TerminalFrame sample_frame{
      SessionId{42},
      Generation{7},
      true,
      80,
      24,
      0,
      Cursor{5, 2, true, 1},
      {Row{0,
           {
               Cell{{0x41}, def_col, def_col, 0, 0, 0},
               Cell{{0x0065, 0x0301}, pal_col, rgb_col, Attr::Bold | Attr::Italic, 1, 0},
               Cell{{}, def_col, def_col, 0, 0, 0},
           }}},
  };
  verify_golden(
      "TerminalFrame", 14, 0, sample_frame,
      "00000071 000e 0000000000000000 "
      "000000000000002a 0000000000000007 01 0050 0018 00 0005 0002 01 01 "
      "00000001 00000000 00000003 "
      "00000001 00000041 0000000000 0000000000 00 00 00 "
      "00000002 00000065 00000301 01c4000000 0200123456 03 01 00 "
      "00000000 0000000000 0000000000 00 00 00",
      eq_terminal_frame);

  // 10. WorkspaceState (op 74)
  verify_golden(
      "WorkspaceState", 74, 8,
      WorkspaceState{
          9,
          SpaceId{1},
          {SpaceState{SpaceId{1},
                      "Dev",
                      "/work/side2",
                      TabId{10},
                      {TabId{10}},
                      {Label{"env", "prod"}},
                      "{}"}},
          {TabState{TabId{10},
                    SpaceId{1},
                    "Claude",
                    true,
                    0,
                    {sample_node},
                    {Label{"template", "claude"}},
                    "{}"}},
      },
      "0000010e 004a 0000000000000008 "
      "0000000000000009 0000000000000001 "
      "00000001 0000000000000001 00000003 446576 0000000b 2f776f726b2f7369646532 "
      "000000000000000a 00000001 000000000000000a "
      "00000001 00000003 656e76 00000004 70726f64 00000002 7b7d "
      "00000001 000000000000000a 0000000000000001 00000006 436c61756465 01 00000000 "
      "00000001 00 00 000001f4 00000000 00000000 00 000000000000002a "
      "0000000000000000 00000000 "
      "01 00000006 636c61756465 0000000b 2f776f726b2f7369646532 "
      "00000001 00000006 636c61756465 00000006 636c61756465 00000005 6578742d31 "
      "00000001 00000008 74656d706c617465 00000006 636c61756465 00000002 7b7d",
      [](const WorkspaceState &a, const WorkspaceState &b) {
        if (a.workspace_rev != b.workspace_rev ||
            a.active_space_id != b.active_space_id ||
            a.spaces.size() != b.spaces.size() ||
            a.tabs.size() != b.tabs.size())
          return false;
        return eq_space(a.spaces[0], b.spaces[0]) &&
               eq_tab(a.tabs[0], b.tabs[0]);
      });

  // 11. WorkspaceGet (op 75)
  verify_golden(
      "WorkspaceGet", 75, 9, WorkspaceGet{},
      "0000000a 004b 0000000000000009",
      [](const WorkspaceGet &, const WorkspaceGet &) { return true; });

  // 12. SpaceCreate (op 77)
  verify_golden(
      "SpaceCreate", 77, 10,
      SpaceCreate{"Dev", "/work/side2", {Label{"env", "prod"}}, "{}"},
      "00000039 004d 000000000000000a "
      "00000003 446576 0000000b 2f776f726b2f7369646532 "
      "00000001 00000003 656e76 00000004 70726f64 00000002 7b7d",
      [](const SpaceCreate &a, const SpaceCreate &b) {
        return a.name == b.name && a.cwd == b.cwd &&
               eq_labels(a.labels, b.labels) && a.meta_json == b.meta_json;
      });

  // 13. SpaceUpdate (op 78)
  verify_golden(
      "SpaceUpdate", 78, 11,
      SpaceUpdate{SpaceId{1}, "Dev2", "/work/side2", TabId{10},
                  {Label{"k", "v"}}, "{\"a\":1}"},
      "0000004a 004e 000000000000000b 0000000000000001 "
      "00000004 44657632 0000000b 2f776f726b2f7369646532 000000000000000a "
      "00000001 00000001 6b 00000001 76 00000007 7b2261223a317d",
      [](const SpaceUpdate &a, const SpaceUpdate &b) {
        return a.space_id == b.space_id && a.name == b.name && a.cwd == b.cwd &&
               a.active_tab_id == b.active_tab_id &&
               eq_labels(a.labels, b.labels) && a.meta_json == b.meta_json;
      });

  // 14. SpaceDelete (op 79)
  verify_golden(
      "SpaceDelete", 79, 12, SpaceDelete{SpaceId{1}},
      "00000012 004f 000000000000000c 0000000000000001",
      [](const SpaceDelete &a, const SpaceDelete &b) {
        return a.space_id == b.space_id;
      });

  // 15. TabCreate (op 81)
  verify_golden(
      "TabCreate", 81, 13,
      TabCreate{SpaceId{1}, "Claude", true, {sample_node},
                {Label{"template", "claude"}}, ""},
      "0000009d 0051 000000000000000d 0000000000000001 00000006 436c61756465 01 "
      "00000001 00 00 000001f4 00000000 00000000 00 000000000000002a "
      "0000000000000000 00000000 "
      "01 00000006 636c61756465 0000000b 2f776f726b2f7369646532 "
      "00000001 00000006 636c61756465 00000006 636c61756465 00000005 6578742d31 "
      "00000001 00000008 74656d706c617465 00000006 636c61756465 00000000",
      [](const TabCreate &a, const TabCreate &b) {
        return a.space_id == b.space_id && a.title == b.title &&
               a.pinned == b.pinned && eq_split_nodes(a.nodes, b.nodes) &&
               eq_labels(a.labels, b.labels) && a.meta_json == b.meta_json;
      });

  // 16. TabUpdate (op 82)
  verify_golden(
      "TabUpdate", 82, 14,
      TabUpdate{TabId{10}, "Claude*", false, 1, {sample_node}, {}, "{}"},
      "0000008e 0052 000000000000000e 000000000000000a 00000007 436c617564652a "
      "00 00000001 "
      "00000001 00 00 000001f4 00000000 00000000 00 000000000000002a "
      "0000000000000000 00000000 "
      "01 00000006 636c61756465 0000000b 2f776f726b2f7369646532 "
      "00000001 00000006 636c61756465 00000006 636c61756465 00000005 6578742d31 "
      "00000000 00000002 7b7d",
      [](const TabUpdate &a, const TabUpdate &b) {
        return a.tab_id == b.tab_id && a.title == b.title &&
               a.pinned == b.pinned && a.active_leaf == b.active_leaf &&
               eq_split_nodes(a.nodes, b.nodes) &&
               eq_labels(a.labels, b.labels) && a.meta_json == b.meta_json;
      });

  // 17. TabClose (op 84)
  verify_golden(
      "TabClose", 84, 15, TabClose{TabId{10}},
      "00000012 0054 000000000000000f 000000000000000a",
      [](const TabClose &a, const TabClose &b) {
        return a.tab_id == b.tab_id;
      });

  // 18. TerminalClearFlags (op 88)
  verify_golden(
      "TerminalClearFlags", 88, 16, TerminalClearFlags{SessionId{42}},
      "00000012 0058 0000000000000010 000000000000002a",
      [](const TerminalClearFlags &a, const TerminalClearFlags &b) {
        return a.session_id == b.session_id;
      });

  // 19. TerminalPaste (op 92)
  verify_golden(
      "TerminalPaste", 92, 17,
      TerminalPaste{SessionId{42}, "line1\nline2"},
      "00000021 005c 0000000000000011 000000000000002a "
      "0000000b 6c696e65310a6c696e6532",
      [](const TerminalPaste &a, const TerminalPaste &b) {
        return a.session_id == b.session_id && a.utf8 == b.utf8;
      });

  // 20. ClientNegotiate (op 112)
  verify_golden(
      "ClientNegotiate", 112, 18,
      ClientNegotiate{
          WireCapCompactFrames | WireCapEventReplay | WireCapHeartbeat |
              WireCapTerminalRename,
          16, 1048576, 99},
      "00000020 0070 0000000000000012 0000000000000053 0010 00100000 "
      "0000000000000063",
      [](const ClientNegotiate &a, const ClientNegotiate &b) {
        return a.capabilities == b.capabilities &&
               a.min_frame_interval_ms == b.min_frame_interval_ms &&
               a.max_queued_bytes == b.max_queued_bytes &&
               a.resume_event_seq == b.resume_event_seq;
      });

  // 21. ServerCapabilities (op 113)
  verify_golden(
      "ServerCapabilities", 113, 18,
      ServerCapabilities{0x7f, 500, 120, true},
      "00000023 0071 0000000000000012 000000000000007f "
      "00000000000001f4 0000000000000078 01",
      [](const ServerCapabilities &a, const ServerCapabilities &b) {
        return a.capabilities == b.capabilities &&
               a.current_event_seq == b.current_event_seq &&
               a.oldest_event_seq == b.oldest_event_seq &&
               a.replay_gap == b.replay_gap;
      });

  // 22. CompactTerminalFrame (op 115) — exercises all 4 CompactRun modes + pack/unpack parity
  const TerminalFrame compact_source{
      SessionId{42},
      Generation{8},
      false,
      80,
      24,
      1,
      Cursor{3, 1, false, 2},
      {Row{1,
           {
               Cell{{}, def_col, def_col, 0, 0, 0},
               Cell{{}, def_col, def_col, 0, 0, 0},
               Cell{{0x20}, def_col, def_col, 0, 0, 0},
               Cell{{0x20}, def_col, def_col, 0, 0, 0},
               Cell{{0x20}, def_col, def_col, 0, 0, 0},
               Cell{{'H'}, def_col, def_col, 0, 0, 0},
               Cell{{'i'}, def_col, def_col, 0, 0, 0},
               Cell{{0x0065, 0x0301}, pal_col, rgb_col, Attr::Bold, 0, 0},
               Cell{{0x0065, 0x0301}, pal_col, rgb_col, Attr::Bold, 0, 0},
           }}},
  };
  const CompactTerminalFrame compact = pack_frame(compact_source);
  verify_golden(
      "CompactTerminalFrame", 115, 0, compact,
      "00000079 0073 0000000000000000 "
      "000000000000002a 0000000000000008 00 0050 0018 01 0003 0001 00 02 "
      "00000002 "
      "0000000000 0000000000 00 00 00 "
      "01c4000000 0200123456 01 00 00 "
      "00000001 00000001 00000004 "
      "0000 00 0002 00000000 "
      "0000 01 0003 00000000 "
      "0000 02 0002 00000002 4869 "
      "0001 03 0002 00000003 65cc81",
      [](const CompactTerminalFrame &a, const CompactTerminalFrame &b) {
        if (a.session_id != b.session_id || a.generation != b.generation ||
            a.is_full_snapshot != b.is_full_snapshot || a.cols != b.cols ||
            a.rows != b.rows || a.active_screen != b.active_screen ||
            a.cursor != b.cursor || a.styles != b.styles ||
            a.changed.size() != b.changed.size())
          return false;
        for (size_t i = 0; i < a.changed.size(); ++i)
          if (!eq_compact_row(a.changed[i], b.changed[i]))
            return false;
        return true;
      });
  check(eq_terminal_frame(unpack_frame(compact), compact_source),
        "CompactTerminalFrame", "unpack_frame(pack_frame(f)) mismatch");

  // 23. Ping (op 116)
  verify_golden(
      "Ping", 116, 19, Ping{0x0102030405060708ULL, 1700000000123ULL},
      "0000001a 0074 0000000000000013 0102030405060708 0000018bcfe5687b",
      [](const Ping &a, const Ping &b) {
        return a.nonce == b.nonce && a.sent_ms == b.sent_ms;
      });

  // 24. Pong (op 117)
  verify_golden(
      "Pong", 117, 19,
      Pong{0x0102030405060708ULL, 1700000000123ULL, 1700000000128ULL, 501},
      "0000002a 0075 0000000000000013 0102030405060708 "
      "0000018bcfe5687b 0000018bcfe56880 00000000000001f5",
      [](const Pong &a, const Pong &b) {
        return a.nonce == b.nonce && a.sent_ms == b.sent_ms &&
               a.server_ms == b.server_ms && a.event_seq == b.event_seq;
      });

  // 25. TerminalRename (op 130)
  verify_golden(
      "TerminalRename", 130, 20,
      TerminalRename{SessionId{42}, "build-watch"},
      "00000021 0082 0000000000000014 000000000000002a "
      "0000000b 6275696c642d7761746368",
      [](const TerminalRename &a, const TerminalRename &b) {
        return a.session_id == b.session_id && a.name == b.name;
      });

  verify_golden(
      "TerminalLifecycleEvent", 131, 21,
      TerminalLifecycleEvent{SessionId{42}, TerminalLifecycleKind::Removed,
                             -1, 6, "gone"},
      "00000027 0083 0000000000000015 000000000000002a 03 ffffffff "
      "0000000000000006 00000004 676f6e65",
      [](const TerminalLifecycleEvent &a, const TerminalLifecycleEvent &b) {
        return a.session_id == b.session_id && a.kind == b.kind &&
               a.exit_status == b.exit_status && a.workspace_rev == b.workspace_rev &&
               a.cause == b.cause;
      });
  verify_golden(
      "AuthenticateToken", 132, 22, AuthenticateToken{"test"},
      "00000012 0084 0000000000000016 00000004 74657374",
      [](const AuthenticateToken &a, const AuthenticateToken &b) {
        return a.token == b.token;
      });

  verify_golden(
      "TabUpdateIfRevision", 133, 23,
      TabUpdateIfRevision{0x100000002ULL, TabUpdate{TabId{10}, "A", true, 0, {}, {}, ""}},
      "00000030 0085 0000000000000017 0000000100000002 000000000000000a "
      "00000001 41 01 00000000 00000000 00000000 00000000",
      [](const TabUpdateIfRevision &a, const TabUpdateIfRevision &b) {
        return a.workspace_rev == b.workspace_rev &&
               a.update.tab_id == b.update.tab_id && a.update.title == b.update.title &&
               a.update.pinned == b.update.pinned;
      });

  verify_golden(
      "TerminalSendSignal", 134, 24, TerminalSendSignal{SessionId{7}, 2},
      "00000016 0086 0000000000000018 0000000000000007 00000002",
      [](const TerminalSendSignal &a, const TerminalSendSignal &b) {
        return a.session_id == b.session_id && a.signal == b.signal;
      });

  verify_golden(
      "TabAddShellIfRevision", 135, 25,
      TabAddShellIfRevision{12, TabId{4}, 80, 24, "S", {}},
      "00000038 0087 0000000000000019 000000000000000c 0000000000000004 "
      "0050 0018 00000001 53 00 00000000 00000000 00000000 00000000 00000000",
      [](const TabAddShellIfRevision &a, const TabAddShellIfRevision &b) {
        return a.workspace_rev == b.workspace_rev && a.tab_id == b.tab_id &&
               a.pane_name == b.pane_name && a.cols == b.cols && a.rows == b.rows;
      });
  verify_golden(
      "TabCloseIfRevision", 136, 26, TabCloseIfRevision{12, TabId{4}},
      "0000001a 0088 000000000000001a 000000000000000c 0000000000000004",
      [](const TabCloseIfRevision &a, const TabCloseIfRevision &b) {
        return a.workspace_rev == b.workspace_rev && a.tab_id == b.tab_id;
      });

  verify_golden(
      "SpaceUpdateIfRevision", 137, 27, SpaceUpdateIfRevision{5, SpaceUpdate{SpaceId{6}, "A", "", {}, {}, ""}},
      "00000033 0089 000000000000001b 0000000000000005 0000000000000006 "
      "00000001 41 00000000 0000000000000000 00000000 00000000",
      [](const SpaceUpdateIfRevision &a, const SpaceUpdateIfRevision &b) {
        return a.workspace_rev == b.workspace_rev && a.update.name == b.update.name &&
               a.update.space_id == b.update.space_id;
      });

  verify_golden(
      "ImageUpload", 138, 28, ImageUpload{SessionId{7}, std::string("\0\xff", 2)},
      "00000018 008a 000000000000001c 0000000000000007 00000002 00ff",
      [](const ImageUpload &a, const ImageUpload &b) {
        return a.session_id == b.session_id && a.png == b.png;
      });
  verify_golden(
      "ImageUploaded", 139, 29, ImageUploaded{SessionId{7}, "/a", 42},
      "0000001c 008b 000000000000001d 0000000000000007 00000002 2f61 0000002a",
      [](const ImageUploaded &a, const ImageUploaded &b) {
        return a.session_id == b.session_id && a.path == b.path &&
               a.size_bytes == b.size_bytes;
      });

  // Prompt V2 binary codec roundtrip & v1/v2 conversion checks.
  {
    PromptV2Opened p2{
        DaemonId{42},
        SessionId{7},
        99,
        3,
        "Deploy plan",
        {
            PromptQuestionSpec{
                "env",
                "Environment",
                "Where should we deploy?",
                {
                    PromptOptionSpec{"Staging", "Safe sandbox", true},
                    PromptOptionSpec{"Prod", "Live traffic", false},
                },
                false,
                true,
                "Or specify region...",
            },
            PromptQuestionSpec{
                "checks",
                "Checks",
                "Which checks to run?",
                {
                    PromptOptionSpec{"Unit", "", true},
                    PromptOptionSpec{"E2E", "Full suite", false},
                },
                true,
                false,
                "",
            },
        },
    };
    auto wire = encode(Packet{RequestId{30}, p2});
    check(payload_size(wire) == wire.size() - 4, "PromptV2Opened_size",
          "payload_size mismatch");
    auto dec = decode(std::span<const uint8_t>(wire).subspan(4));
    check(dec.request_id == RequestId{30}, "PromptV2Opened_req", "req mismatch");
    auto *got = std::get_if<PromptV2Opened>(&dec.message);
    check(got != nullptr && got->daemon_id == p2.daemon_id &&
              got->session_id == p2.session_id && got->prompt_id == 99 &&
              got->prompt_epoch == 3 && got->title == "Deploy plan" &&
              got->questions.size() == 2 &&
              got->questions[0].id == "env" &&
              got->questions[0].header == "Environment" &&
              got->questions[0].options.size() == 2 &&
              got->questions[0].options[0].label == "Staging" &&
              got->questions[0].options[0].description == "Safe sandbox" &&
              got->questions[0].options[0].recommended &&
              got->questions[0].allow_custom &&
              got->questions[0].custom_placeholder == "Or specify region..." &&
              got->questions[1].multi_select &&
              !got->questions[1].allow_custom,
          "PromptV2Opened_roundtrip", "decoded fields mismatch");

    auto v1 = downgrade_prompt_v1(p2);
    check(v1.daemon_id == p2.daemon_id && v1.session_id == p2.session_id &&
              v1.prompt_id == 99 && v1.prompt_epoch == 3 &&
              v1.question == "Where should we deploy?" &&
              v1.options == std::vector<std::string>{"Staging", "Prod"},
          "downgrade_prompt_v1", "v1 projection mismatch");

    auto up = upgrade_prompt_v1(v1);
    check(up.prompt_id == 99 && up.questions.size() == 1 &&
              up.questions[0].id == "q1" &&
              up.questions[0].question == "Where should we deploy?" &&
              up.questions[0].options.size() == 2 &&
              up.questions[0].options[1].label == "Prod" &&
              !up.questions[0].multi_select && !up.questions[0].allow_custom,
          "upgrade_prompt_v1", "upgraded v2 fields mismatch");

    auto rd_wire = encode(Packet{RequestId{31}, PromptsV2Read{}});
    auto rd_dec = decode(std::span<const uint8_t>(rd_wire).subspan(4));
    check(std::holds_alternative<PromptsV2Read>(rd_dec.message),
          "PromptsV2Read_roundtrip", "expected PromptsV2Read");

    PromptV2Listing listing{{p2}};
    auto ls_wire = encode(Packet{RequestId{32}, listing});
    auto ls_dec = decode(std::span<const uint8_t>(ls_wire).subspan(4));
    auto *ls_got = std::get_if<PromptV2Listing>(&ls_dec.message);
    check(ls_got != nullptr && ls_got->prompts.size() == 1 &&
              ls_got->prompts[0].prompt_id == 99,
          "PromptV2Listing_roundtrip", "listing mismatch");

    PromptV2Answer ans{
        99,
        3,
        "req-v2-1",
        false,
        {
            PromptQuestionAnswer{"env", 0, 0, {0}, "line1\nline2"},
            PromptQuestionAnswer{"checks", 1, 0, {0, 1}, ""},
        },
    };
    auto ans_wire = encode(Packet{RequestId{33}, ans});
    auto ans_dec = decode(std::span<const uint8_t>(ans_wire).subspan(4));
    auto *ans_got = std::get_if<PromptV2Answer>(&ans_dec.message);
    check(ans_got != nullptr && ans_got->prompt_id == 99 &&
              ans_got->prompt_epoch == 3 && ans_got->request_id == "req-v2-1" &&
              !ans_got->cancel && ans_got->answers.size() == 2 &&
              ans_got->answers[0].custom_text == "line1\nline2" &&
              ans_got->answers[1].selected_indices ==
                  std::vector<int32_t>({0, 1}),
          "PromptV2Answer_roundtrip", "answer mismatch");

    PromptV2Result res{
        99,
        3,
        "answered",
        0,
        {
            PromptQuestionResult{"env", 0, 0, {0}, {"Staging"}, "line1\nline2",
                                 "Staging: line1\nline2"},
            PromptQuestionResult{"checks", 1, 0, {0, 1}, {"Unit", "E2E"}, "",
                                 "Unit, E2E"},
        },
    };
    auto res_wire = encode(Packet{RequestId{34}, res});
    auto res_dec = decode(std::span<const uint8_t>(res_wire).subspan(4));
    auto *res_got = std::get_if<PromptV2Result>(&res_dec.message);
    check(res_got != nullptr && res_got->prompt_id == 99 &&
              res_got->status == "answered" && res_got->option_index == 0 &&
              res_got->answers.size() == 2 &&
              res_got->answers[0].answer == "Staging: line1\nline2" &&
              res_got->answers[1].selected_labels ==
                  std::vector<std::string>({"Unit", "E2E"}),
          "PromptV2Result_roundtrip", "result mismatch");

    auto v1_res = downgrade_result_v1(res);
    check(v1_res.prompt_id == 99 && v1_res.prompt_epoch == 3 &&
              v1_res.status == "answered" && v1_res.option_index == 0,
          "downgrade_result_v1", "v1 result mismatch");

    auto up_ans = upgrade_answer_v1(PromptAnswer{99, 3, "legacy-1", 1});
    check(!up_ans.cancel && up_ans.answers.size() == 1 &&
              up_ans.answers[0].option_index == 1 &&
              up_ans.answers[0].selected_indices == std::vector<int32_t>({1}),
          "upgrade_answer_v1_select", "select upgrade mismatch");
    auto up_cancel = upgrade_answer_v1(PromptAnswer{99, 3, "legacy-2", -1});
    check(up_cancel.cancel && up_cancel.answers.empty(),
          "upgrade_answer_v1_cancel", "cancel upgrade mismatch");
  }

  // Negative codec checks: trailing bytes, unknown opcode, invalid frame length.
  {
    bool threw = false;
    try {
      auto bad = from_hex("004b 0000000000000009 ff"); // WorkspaceGet + trailing byte
      (void)decode(bad);
    } catch (const Problem &p) {
      threw = (p.code == ErrorCode::Invalid);
    }
    check(threw, "decode_trailing_bytes", "expected Invalid Problem");
  }
  {
    bool threw = false;
    try {
      auto bad = from_hex("ffff 0000000000000001"); // out-of-range opcode
      (void)decode(bad);
    } catch (const Problem &p) {
      threw = (p.code == ErrorCode::Invalid);
    }
    check(threw, "decode_unknown_opcode", "expected Invalid Problem");
  }
  {
    bool threw = false;
    try {
      auto bad = from_hex("00000009"); // length < 10
      (void)payload_size(bad);
    } catch (const Problem &p) {
      threw = (p.code == ErrorCode::Limit);
    }
    check(threw, "payload_size_too_small", "expected Limit Problem");
  }

  if (g_failures != 0) {
    std::cerr << "wire_golden: " << g_failures << " failure(s)\n";
    return 1;
  }
  std::cout << "wire_golden: 134 frozen ordinals + 28 golden byte vectors + "
               "negative codec checks passed\n";
  return 0;
}
