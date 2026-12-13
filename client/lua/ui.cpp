#include "client/lua/ui.hpp"
#include "client/theme.hpp"
#include "shared/embedded_assets.hpp"
#include <algorithm>
#include <chrono>
#include <climits>
#include <cmath>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <lua.hpp>
#include <sstream>
#include <sys/stat.h>
namespace side2::ui {
namespace {
void set_modifiers(lua_State *L, SDL_Keymod mods) {
  lua_pushboolean(L, mods & SDL_KMOD_CTRL);
  lua_setfield(L, -2, "ctrl");
  lua_pushboolean(L, mods & SDL_KMOD_SHIFT);
  lua_setfield(L, -2, "shift");
  lua_pushboolean(L, mods & SDL_KMOD_ALT);
  lua_setfield(L, -2, "alt");
  lua_pushboolean(L, mods & SDL_KMOD_GUI);
  lua_setfield(L, -2, "super");
}

void ui_budget_hook(lua_State *l, lua_Debug *) {
  luaL_error(l, "Lua UI instruction budget exceeded");
}
// Turning off compilation alone leaves previously compiled loops runnable.
// Flush only the Lua functions entered by a timer, preserving unrelated draw
// traces. A callback may call an already-hot helper outside its own prototype.
void timer_budget_hook(lua_State *l, lua_Debug *ar) {
  if (ar->event == LUA_HOOKCOUNT) {
    ui_budget_hook(l, ar);
  } else if (lua_getinfo(l, "f", ar)) {
    if (!lua_iscfunction(l, -1))
      luaJIT_setmode(l, -1, LUAJIT_MODE_FUNC | LUAJIT_MODE_FLUSH);
    lua_pop(l, 1);
  }
}

int call_ui(lua_State *l, int args, int results) {
  // A timer can trigger a reload. Keep its existing hook and remaining budget
  // in force across nested UI calls.
  if (lua_gethook(l) == timer_budget_hook)
    return lua_pcall(l, args, results, 0);
  lua_sethook(l, ui_budget_hook, LUA_MASKCOUNT, 3000000);
  int rc = lua_pcall(l, args, results, 0);
  lua_sethook(l, nullptr, 0, 0);
  return rc;
}

int call_timer(lua_State *l) {
  // The registry holds the original jit.status even if a UI module shadows jit.
  lua_getfield(l, LUA_REGISTRYINDEX, "side2.jit_status");
  bool enabled = lua_pcall(l, 0, 1, 0) == 0 && lua_toboolean(l, -1);
  lua_pop(l, 1);
  auto hook = lua_gethook(l);
  int mask = lua_gethookmask(l), count = lua_gethookcount(l);
  luaJIT_setmode(l, 0, LUAJIT_MODE_ENGINE | LUAJIT_MODE_OFF);
  lua_sethook(l, timer_budget_hook, LUA_MASKCALL | LUA_MASKCOUNT, 3000000);
  int rc = lua_pcall(l, 0, 0, 0);
  lua_sethook(l, hook, mask, count);
  luaJIT_setmode(l, 0, LUAJIT_MODE_ENGINE |
                           (enabled ? LUAJIT_MODE_ON : LUAJIT_MODE_OFF));
  return rc;
}

Ui &ui(lua_State *l) {
  return *static_cast<Ui *>(lua_touserdata(l, lua_upvalueindex(1)));
}
float num(lua_State *l, int i) {
  float f = luaL_checknumber(l, i);
  if (!std::isfinite(f) || std::abs(f) > 1e8)
    luaL_error(l, "coordinate out of range");
  return f;
}
Rect rect(lua_State *l, int i) {
  return {num(l, i), num(l, i + 1), num(l, i + 2), num(l, i + 3)};
}
std::string str(lua_State *l, int i) {
  size_t n;
  auto p = luaL_checklstring(l, i, &n);
  return {p, n};
}
void push(lua_State *l, std::string_view s) {
  lua_pushlstring(l, s.data(), s.size());
}
void push_agent_identity(lua_State *l, const AgentStatusUpdate &agent) {
  push(l, agent.harness);
  lua_setfield(l, -2, "agent_harness");
  push(l, agent.external_session_id);
  lua_setfield(l, -2, "external_session_id");
}
Scene &canvas(lua_State *l) {
  if (!ui(l).scene)
    luaL_error(l, "drawing is only available during draw");
  return *ui(l).scene;
}
enum Op {
  RectOp,
  Text,
  Measure,
  MonoText,
  MeasureMono,
  PushClip,
  PopClip,
  Terminal,
  Editor,
  Sessions,
  Buffers,
  Attach,
  Open,
  GetLayout,
  SetLayout,
  Focus,
  Info,
  WinCurrent,
  WinOpen,
  WinClose,
  WinList,
  WinDescribe,
  WinTitle,
  Border,
  Gradient,
  Shadow,
  Disc,
  Line,
  Clip,
  ClipReset,
  ShaderPush,
  ShaderPop,
  Animate,
  ShaderDepth,
  Summary,
  WinConfigure,
  VisibleLines,
  Scrollback,
  Blocks,
  TermScroll,
  TermScrollTo,
  Jump,
  RegularFile,
  SearchOp,
  Propose,
  Proposals,
  Resolve,
  Hover,
  DefinitionOp,
  Complete,
  GetPrompt,
  AnswerPrompt,
  AstMove,
  BufferText,
  Replace,
  Select,
  Undo,
  Redo,
  SaveFile,
  OpenFile,
  TermKill,
  TermCreate,
  ClipGet,
  ClipSet,
  CopySel,
  PasteClip,
  CutSel,
  SelectAll,
  LineNumbers,
  FoldToggle,
  FoldAll,
  UnfoldAll,
  Folds,
  EditorScreenLines,
  FoldMotion,
  FoldVertical,
  SetCursor,
  ZoomFont,
  FontSize,
  AfterTimer,
  ReloadUi,
  ReloadDaemon,
  FsList,
  CwdPath,
  SpacesState,
  SpaceNew,
  SpaceEdit,
  SpaceDel,
  SpaceSel,
  TabNew,
  TabEdit,
  TabReord,
  TabDel,
  TabSel,
  RegSession,
  ClearFlags,
  TermStatus,
  FindTranscript,
  TailTranscript,
  WatchTranscript,
  UnwatchTranscript,
  DrainTranscript,
  HostConfigManifest,
  HostConfigGet,
  HostConfigPut,
  HostConfigChanges,
  NowMs,
  Modifiers,
  HostList,
  HostAdd,
  HostRemove,
  HostSelect,
  HostReconnect,
  HostActiveLabel,
  HostLocalLabel,
  Hostname,
  GetSpaceChord,
  SetSpaceChord,
  ListFonts,
  GetFont,
  SetFont,
  SetTheme,
  SetMinContrast,
  ConfigDir,
  ConfigRead,
  ConfigWrite,
  SetCursorPos,
  HostAllSpaces,
  HostAttention,
  AstRange,
  TermSend,
  DiagnosticsList,
  ImageLoadFile,
  ImageLoadBase64,
  ImageLoadBytes,
  ImageInfoOp,
  DrawImage,
  ChatText,
  MeasureChat,
  SetChatFont,
  GetChatFont,
  FetchImage
};
const char *agent_state_str(AgentState s) {
  switch (s) {
  case AgentState::Unknown:
    return "unknown";
  case AgentState::Idle:
    return "idle";
  case AgentState::Working:
    return "working";
  case AgentState::Blocked:
    return "blocked";
  case AgentState::Exited:
    return "exited";
  }
  return "unknown";
}
std::vector<Label> read_labels(lua_State *l, int idx) {
  std::vector<Label> out;
  if (!lua_istable(l, idx))
    return out;
  lua_pushnil(l);
  while (lua_next(l, idx)) {
    if (lua_type(l, -2) == LUA_TSTRING && lua_isstring(l, -1))
      out.push_back({str(l, -2), str(l, -1)});
    lua_pop(l, 1);
  }
  return out;
}
void push_labels(lua_State *l, const std::vector<Label> &labels) {
  lua_newtable(l);
  for (const auto &lb : labels) {
    push(l, lb.value);
    lua_setfield(l, -2, lb.key.c_str());
  }
}
std::vector<SplitNode> read_nodes(lua_State *l, int idx) {
  std::vector<SplitNode> out;
  if (!lua_istable(l, idx))
    return out;
  int n = int(lua_objlen(l, idx));
  for (int i = 1; i <= n; ++i) {
    lua_rawgeti(l, idx, i);
    SplitNode node;
    lua_getfield(l, -1, "is_split");
    node.is_split = lua_toboolean(l, -1);
    lua_pop(l, 1);
    lua_getfield(l, -1, "vertical");
    node.vertical = lua_toboolean(l, -1);
    lua_pop(l, 1);
    lua_getfield(l, -1, "ratio");
    if (lua_isnumber(l, -1))
      node.ratio_milli = uint32_t(
          std::clamp<int>(int(std::lround(lua_tonumber(l, -1) * 1000.0)), 50,
                          950));
    lua_pop(l, 1);
    lua_getfield(l, -1, "first");
    node.first =
        uint32_t(std::max<lua_Integer>(0, luaL_optinteger(l, -1, 1) - 1));
    lua_pop(l, 1);
    lua_getfield(l, -1, "second");
    node.second =
        uint32_t(std::max<lua_Integer>(0, luaL_optinteger(l, -1, 1) - 1));
    lua_pop(l, 1);
    lua_getfield(l, -1, "kind");
    if (lua_isstring(l, -1)) {
      auto k = str(l, -1);
      node.kind = k == "editor"   ? PaneKind::Editor
                  : k == "custom" ? PaneKind::Custom
                                  : PaneKind::Terminal;
    }
    lua_pop(l, 1);
    lua_getfield(l, -1, "session_id");
    node.session_id.value =
        uint64_t(std::max<lua_Integer>(0, luaL_optinteger(l, -1, 0)));
    lua_pop(l, 1);
    lua_getfield(l, -1, "buffer_id");
    node.buffer_id.value =
        uint64_t(std::max<lua_Integer>(0, luaL_optinteger(l, -1, 0)));
    lua_pop(l, 1);
    lua_getfield(l, -1, "pane_name");
    if (lua_isstring(l, -1))
      node.pane_name = str(l, -1);
    lua_pop(l, 1);
    lua_getfield(l, -1, "keep");
    if (lua_istable(l, -1)) {
      lua_getfield(l, -1, "enabled");
      node.keep.enabled = lua_toboolean(l, -1);
      lua_pop(l, 1);
      lua_getfield(l, -1, "template");
      if (lua_isstring(l, -1))
        node.keep.template_name = str(l, -1);
      lua_pop(l, 1);
      lua_getfield(l, -1, "cwd");
      if (lua_isstring(l, -1))
        node.keep.cwd = str(l, -1);
      lua_pop(l, 1);
      lua_getfield(l, -1, "harness");
      if (lua_isstring(l, -1))
        node.keep.harness = str(l, -1);
      lua_pop(l, 1);
      lua_getfield(l, -1, "external_session_id");
      if (lua_isstring(l, -1))
        node.keep.external_session_id = str(l, -1);
      lua_pop(l, 1);
      lua_getfield(l, -1, "argv");
      if (lua_istable(l, -1)) {
        for (int j = 1; j <= int(lua_objlen(l, -1)); ++j) {
          lua_rawgeti(l, -1, j);
          if (lua_isstring(l, -1))
            node.keep.argv.push_back(str(l, -1));
          lua_pop(l, 1);
        }
      }
      lua_pop(l, 1);
    }
    lua_pop(l, 1);
    out.push_back(std::move(node));
    lua_pop(l, 1);
  }
  return out;
}
void push_nodes(lua_State *l, const std::vector<SplitNode> &nodes) {
  lua_newtable(l);
  for (size_t i = 0; i < nodes.size(); ++i) {
    const auto &n = nodes[i];
    lua_newtable(l);
    lua_pushboolean(l, n.is_split);
    lua_setfield(l, -2, "is_split");
    lua_pushboolean(l, n.vertical);
    lua_setfield(l, -2, "vertical");
    lua_pushnumber(l, double(n.ratio_milli) / 1000.0);
    lua_setfield(l, -2, "ratio");
    lua_pushinteger(l, n.first + 1);
    lua_setfield(l, -2, "first");
    lua_pushinteger(l, n.second + 1);
    lua_setfield(l, -2, "second");
    push(l, n.kind == PaneKind::Editor   ? "editor"
            : n.kind == PaneKind::Custom ? "custom"
                                         : "terminal");
    lua_setfield(l, -2, "kind");
    lua_pushnumber(l, n.session_id.value);
    lua_setfield(l, -2, "session_id");
    lua_pushnumber(l, n.buffer_id.value);
    lua_setfield(l, -2, "buffer_id");
    push(l, n.pane_name);
    lua_setfield(l, -2, "pane_name");
    lua_newtable(l);
    lua_pushboolean(l, n.keep.enabled);
    lua_setfield(l, -2, "enabled");
    push(l, n.keep.template_name);
    lua_setfield(l, -2, "template");
    push(l, n.keep.cwd);
    lua_setfield(l, -2, "cwd");
    push(l, n.keep.harness);
    lua_setfield(l, -2, "harness");
    push(l, n.keep.external_session_id);
    lua_setfield(l, -2, "external_session_id");
    lua_newtable(l);
    for (size_t j = 0; j < n.keep.argv.size(); ++j) {
      push(l, n.keep.argv[j]);
      lua_rawseti(l, -2, int(j + 1));
    }
    lua_setfield(l, -2, "argv");
    lua_setfield(l, -2, "keep");
    lua_rawseti(l, -2, int(i + 1));
  }
}
void push_workspace(lua_State *l, const WorkspaceState &st) {
  lua_newtable(l);
  lua_pushnumber(l, st.workspace_rev);
  lua_setfield(l, -2, "rev");
  lua_pushnumber(l, st.active_space_id.value);
  lua_setfield(l, -2, "active_space_id");
  lua_newtable(l);
  for (size_t i = 0; i < st.spaces.size(); ++i) {
    const auto &s = st.spaces[i];
    lua_newtable(l);
    lua_pushnumber(l, s.space_id.value);
    lua_setfield(l, -2, "id");
    push(l, s.name);
    lua_setfield(l, -2, "name");
    push(l, s.cwd);
    lua_setfield(l, -2, "cwd");
    lua_pushnumber(l, s.active_tab_id.value);
    lua_setfield(l, -2, "active_tab_id");
    lua_newtable(l);
    for (size_t j = 0; j < s.tab_order.size(); ++j) {
      lua_pushnumber(l, s.tab_order[j].value);
      lua_rawseti(l, -2, int(j + 1));
    }
    lua_setfield(l, -2, "tab_order");
    push_labels(l, s.labels);
    lua_setfield(l, -2, "labels");
    push(l, s.meta_json);
    lua_setfield(l, -2, "meta");
    lua_rawseti(l, -2, int(i + 1));
  }
  lua_setfield(l, -2, "spaces");
  lua_newtable(l);
  for (size_t i = 0; i < st.tabs.size(); ++i) {
    const auto &t = st.tabs[i];
    lua_newtable(l);
    lua_pushnumber(l, t.tab_id.value);
    lua_setfield(l, -2, "id");
    lua_pushnumber(l, t.space_id.value);
    lua_setfield(l, -2, "space_id");
    push(l, t.title);
    lua_setfield(l, -2, "title");
    lua_pushboolean(l, t.pinned);
    lua_setfield(l, -2, "pinned");
    lua_pushinteger(l, t.active_leaf + 1);
    lua_setfield(l, -2, "active_leaf");
    push_nodes(l, t.nodes);
    lua_setfield(l, -2, "nodes");
    push_labels(l, t.labels);
    lua_setfield(l, -2, "labels");
    push(l, t.meta_json);
    lua_setfield(l, -2, "meta");
    lua_rawseti(l, -2, int(i + 1));
  }
  lua_setfield(l, -2, "tabs");
}
void push_transcript_update(lua_State *l, const TranscriptUpdate &upd) {
  lua_createtable(l, 0, 5);
  push(l, upd.path);
  lua_setfield(l, -2, "path");
  push(l, upd.data);
  lua_setfield(l, -2, "data");
  lua_pushnumber(l, upd.next_offset);
  lua_setfield(l, -2, "next_offset");
  lua_pushnumber(l, upd.file_size);
  lua_setfield(l, -2, "file_size");
  lua_pushboolean(l, upd.truncated);
  lua_setfield(l, -2, "truncated");
}
void push_image_info(lua_State *l, const ImageInfo &info) {
  lua_createtable(l, 0, 5);
  lua_pushnumber(l, info.id);
  lua_setfield(l, -2, "id");
  lua_pushinteger(l, info.width);
  lua_setfield(l, -2, "w");
  lua_pushinteger(l, info.height);
  lua_setfield(l, -2, "h");
  lua_pushboolean(l, info.ok);
  lua_setfield(l, -2, "ok");
  push(l, info.error);
  lua_setfield(l, -2, "err");
}
void push_row(lua_State *l, const Row &row, uint32_t y) {
  lua_newtable(l);
  lua_pushnumber(l, y);
  lua_setfield(l, -2, "y");
  std::string text;
  lua_newtable(l);
  unsigned end_col = 0;
  for (unsigned col = 0; col < row.cells.size(); ++col) {
    auto &c = row.cells[col];
    if (c.wide >= 2)
      continue;
    auto bytes = c.grapheme.empty() ? " " : cell_text(c);
    for (size_t i = 0; i < bytes.size(); ++i) {
      lua_pushinteger(l, col);
      lua_rawseti(l, -2, text.size() + i + 1);
    }
    text += bytes;
    end_col = col + (c.wide == 1 ? 2 : 1);
  }
  lua_pushinteger(l, end_col);
  lua_rawseti(l, -2, text.size() + 1);
  lua_setfield(l, -2, "columns");
  push(l, text);
  lua_setfield(l, -2, "text");
}
int binding(lua_State *l) {
  auto op = Op(lua_tointeger(l, lua_upvalueindex(2)));
  // Unwind native exceptions before lua_error transfers control back to pcall.
  try {
    auto &u = ui(l);
    auto &ws = u.panes->ws();
    switch (op) {
    case VisibleLines: {
      SessionId id{uint64_t(luaL_checkinteger(l, 1))};
      lua_newtable(l);
      const TerminalFrame *sc =
          id == ws.screen.session_id ? &ws.screen : ws.screen_for(id);
      if (!sc)
        return 1;
      uint32_t y = 0;
      for (auto &row : ws.history_for(id)) {
        if (y >= sc->rows)
          break;
        push_row(l, row, y);
        lua_rawseti(l, -2, ++y);
      }
      for (auto &row : sc->changed) {
        if (y >= sc->rows)
          break;
        push_row(l, row, y);
        lua_rawseti(l, -2, ++y);
      }
      return 1;
    }
    case Scrollback: {
      auto id = SessionId{uint64_t(luaL_checkinteger(l, 1))};
      auto result = std::get<ScrollbackRows>(ws.request(TerminalScrollbackRead{
          id,
          uint32_t(
              std::clamp<lua_Integer>(luaL_checkinteger(l, 2), 0, UINT32_MAX)),
          uint32_t(std::clamp<lua_Integer>(luaL_checkinteger(l, 3), 0, 512))}));
      lua_newtable(l);
      int i = 0;
      for (auto &row : result.rows) {
        push_row(l, row, row.y);
        lua_rawseti(l, -2, ++i);
      }
      lua_pushnumber(l, result.total);
      return 2;
    }
    case Blocks: {
      auto result = std::get<TerminalBlocks>(ws.request(
          TerminalBlocksRead{{uint64_t(luaL_checkinteger(l, 1))},
                             uint32_t(std::clamp<lua_Integer>(
                                 luaL_optinteger(l, 2, 64), 0, 256))}));
      lua_newtable(l);
      int i = 0;
      for (auto &b : result.blocks) {
        lua_newtable(l);
        lua_pushnumber(l, b.start_gen.value);
        lua_setfield(l, -2, "start_gen");
        lua_pushnumber(l, b.end_gen.value);
        lua_setfield(l, -2, "end_gen");
        lua_pushboolean(l, b.complete);
        lua_setfield(l, -2, "complete");
        lua_pushboolean(l, b.has_exit_code);
        lua_setfield(l, -2, "has_exit_code");
        if (b.has_exit_code) {
          lua_pushinteger(l, b.exit_code);
          lua_setfield(l, -2, "exit_code");
        }
        lua_pushinteger(l, b.command_row_hint);
        lua_setfield(l, -2, "command_row_hint");
        lua_rawseti(l, -2, ++i);
      }
      push(l, result.cwd);
      return 2;
    }
    case TermScroll: {
      auto id = SessionId{uint64_t(luaL_checkinteger(l, 1))};
      double delta = luaL_checknumber(l, 2);
      if (id.value)
        ws.scroll_terminal(id, delta);
      lua_pushnumber(l, ws.scroll_for(id));
      return 1;
    }
    case TermScrollTo: {
      auto id = SessionId{uint64_t(luaL_checkinteger(l, 1))};
      double target = std::max(0.0, luaL_checknumber(l, 2));
      if (id.value) {
        double cur = double(ws.scroll_for(id));
        ws.scroll_terminal(id, target - cur);
      }
      lua_pushnumber(l, ws.scroll_for(id));
      return 1;
    }
    case RegularFile: {
      auto path = str(l, 1);
      std::error_code ec;
      lua_pushboolean(l, path.find('\0') == path.npos &&
                             std::filesystem::is_regular_file(path, ec));
      return 1;
    }
    case SearchOp: {
      static const char *modes[] = {"files",   "grep",     "symbols",
                                    "buffers", "sessions", nullptr};
      WorkspaceSearch req{luaL_optstring(l, 3, "."),
                          SearchMode(luaL_checkoption(l, 1, nullptr, modes)),
                          str(l, 2), 50, bool(lua_toboolean(l, 4))};
      auto result = std::get<WorkspaceSearchResult>(ws.request(req));
      lua_newtable(l);
      int i = 0;
      for (auto &r : result.items) {
        lua_newtable(l);
        auto strfield = [&](const char *key, const std::string &v) {
          push(l, v);
          lua_setfield(l, -2, key);
        };
        auto number = [&](const char *key, double v) {
          lua_pushnumber(l, v);
          lua_setfield(l, -2, key);
        };
        strfield("label", r.label);
        strfield("detail", r.detail);
        strfield("path", r.path);
        number("line", r.line);
        number("col", r.col);
        number("buffer", r.buffer_id.value);
        number("session", r.session_id.value);
        lua_rawseti(l, -2, ++i);
      }
      return 1;
    }
    case Proposals: {
      lua_newtable(l);
      int i = 0;
      for (auto &p : ws.proposals.proposals)
        for (auto &h : p.hunks) {
          lua_newtable(l);
          auto field = [&](const char *s, uint64_t value) {
            lua_pushnumber(l, value);
            lua_setfield(l, -2, s);
          };
          field("id", p.proposal_id);
          field("index", h.index);
          field("start", h.start_byte);
          field("finish", h.end_byte);
          push(l, p.label);
          lua_setfield(l, -2, "label");
          push(l, h.replacement_utf8);
          lua_setfield(l, -2, "replacement");
          lua_rawseti(l, -2, ++i);
        }
      return 1;
    }
    case Resolve:
      ws.request(BufferResolveHunk{
          ws.buffer.buffer_id, uint64_t(luaL_checkinteger(l, 1)),
          uint32_t(luaL_checkinteger(l, 2)), bool(lua_toboolean(l, 3))});
      return 0;
    case Propose: {
      BufferProposeDiff req{
          ws.buffer.buffer_id, ws.buffer.buffer_rev, str(l, 1), {}};
      luaL_checktype(l, 2, LUA_TTABLE);
      for (int i = 1; i <= int(lua_objlen(l, 2)); ++i) {
        lua_rawgeti(l, 2, i);
        lua_rawgeti(l, -1, 1);
        lua_rawgeti(l, -2, 2);
        lua_rawgeti(l, -3, 3);
        req.hunks.push_back({uint64_t(luaL_checkinteger(l, -3)),
                             uint64_t(luaL_checkinteger(l, -2)), str(l, -1)});
        lua_pop(l, 4);
      }
      auto p = std::get<ProposalCreated>(ws.request(req));
      lua_pushnumber(l, p.proposal_id);
      return 1;
    }
    case Hover:
    case DefinitionOp:
    case Complete: {
      const auto &b = ws.buffer;
      uint32_t line = 1, col = 1;
      for (auto byte :
           std::string_view(b.text).substr(0, b.cursor_byte_offset)) {
        if (byte == '\n') {
          ++line;
          col = 1;
        } else if ((uint8_t(byte) & 192) != 128)
          ++col;
      }
      if (op == Hover) {
        push(l, std::get<LspHoverResult>(
                    ws.request(LspHover{b.buffer_id, line, col}))
                    .markdown);
        return 1;
      }
      if (op == DefinitionOp) {
        auto locs = std::get<LspLocations>(
            ws.request(LspDefinition{b.buffer_id, line, col}));
        if (locs.locations.empty())
          return 0;
        auto &v = locs.locations.front();
        push(l, v.path);
        lua_pushinteger(l, v.line);
        lua_pushinteger(l, v.col);
        return 3;
      }
      auto result = std::get<LspCompletions>(
          ws.request(LspComplete{b.buffer_id, line, col}));
      lua_newtable(l);
      int index = 0;
      for (auto &v : result.items) {
        lua_newtable(l);
        push(l, v.label);
        lua_setfield(l, -2, "label");
        push(l, v.insert_text);
        lua_setfield(l, -2, "text");
        push(l, v.detail);
        lua_setfield(l, -2, "detail");
        lua_rawseti(l, -2, ++index);
      }
      return 1;
    }
    case GetPrompt: {
      if (ws.prompts.empty())
        return 0;
      auto &p = ws.prompts.front();
      lua_newtable(l);
      lua_pushnumber(l, p.prompt_id);
      lua_setfield(l, -2, "id");
      lua_pushnumber(l, p.prompt_epoch);
      lua_setfield(l, -2, "epoch");
      push(l, p.question);
      lua_setfield(l, -2, "question");
      lua_newtable(l);
      int i = 0;
      for (auto &o : p.options) {
        push(l, o);
        lua_rawseti(l, -2, ++i);
      }
      lua_setfield(l, -2, "options");
      return 1;
    }
    case AnswerPrompt: {
      auto id = uint64_t(luaL_checkinteger(l, 1)),
           epoch = uint64_t(luaL_checkinteger(l, 2));
      int choice = luaL_checkinteger(l, 3);
      static uint64_t serial = 0;
      auto req = std::to_string(getpid()) + "-" +
                 std::to_string(SDL_GetPerformanceCounter()) + "-" +
                 std::to_string(++serial);
      auto r = std::get<PromptResult>(
          ws.request(PromptAnswer{id, epoch, req, choice}));
      push(l, r.status);
      return 1;
    }
    case AstMove: {
      static const char *ops[] = {"next_def",     "prev_def",     "parent",
                                  "next_sibling", "prev_sibling", nullptr};
      auto op = AstOp(luaL_checkoption(l, 1, nullptr, ops));
      auto &b = ws.buffer;
      auto p = std::get<BufferOffset>(
          ws.request(BufferAstMove{b.buffer_id, b.cursor_byte_offset, op}));
      if (p.buffer_rev == b.buffer_rev && p.offset != b.cursor_byte_offset)
        ws.set_cursor(p.offset);
      u.panes->follow = true;
      return 0;
    }
    case AstRange: {
      bool inner = lua_toboolean(l, 1) != 0;
      auto &b = ws.buffer;
      auto r = std::get<BufferRange>(
          ws.request(BufferAstRange{b.buffer_id, b.cursor_byte_offset, inner}));
      if (!r.found) {
        lua_pushnil(l);
        return 1;
      }
      lua_pushnumber(l, r.start_byte);
      lua_pushnumber(l, r.end_byte);
      return 2;
    }
    case TermSend: {
      SessionId sid{uint64_t(luaL_checkinteger(l, 1))};
      auto text = str(l, 2);
      if (sid.value && !text.empty())
        ws.request(TerminalInputBytes{sid, std::move(text)});
      return 0;
    }
    case DiagnosticsList: {
      lua_newtable(l);
      for (size_t i = 0; i < ws.diagnostics.items.size(); ++i) {
        const auto &d = ws.diagnostics.items[i];
        lua_newtable(l);
        lua_pushinteger(l, d.line);
        lua_setfield(l, -2, "line");
        lua_pushinteger(l, d.col);
        lua_setfield(l, -2, "col");
        lua_pushinteger(l, d.severity);
        lua_setfield(l, -2, "severity");
        push(l, d.message);
        lua_setfield(l, -2, "message");
        push(l, ws.buffer.path);
        lua_setfield(l, -2, "path");
        lua_rawseti(l, -2, int(i + 1));
      }
      return 1;
    }
    case BufferText:
      push(l, ws.buffer.text);
      lua_pushnumber(l, ws.buffer.cursor_byte_offset);
      return 2;
    case Replace: {
      size_t start = luaL_checkinteger(l, 1), end = luaL_checkinteger(l, 2);
      auto value = str(l, 3);
      size_t cursor = luaL_checkinteger(l, 4);
      ws.edit(start, end, std::move(value), cursor);
      u.panes->follow = true;
      return 0;
    }
    case Select:
      u.panes->selection_buffer = ws.buffer.buffer_id;
      u.panes->selection_start = luaL_optinteger(l, 1, 0);
      u.panes->selection_end = luaL_optinteger(l, 2, 0);
      return 0;
    case Undo:
    case Redo: {
      auto &b = ws.buffer;
      try {
        b = std::get<BufferSnapshot>(ws.request(
            op == Redo ? Message(BufferRedo{b.buffer_id, b.buffer_rev})
                       : Message(BufferUndo{b.buffer_id, b.buffer_rev})));
        ws.refresh_buffer = false;
        u.panes->follow = true;
        ws.notice.clear();
      } catch (const Problem &e) {
        if (e.code == ErrorCode::RevisionConflict)
          ws.open(b.buffer_id);
        ws.notice = e.what();
      }
      return 0;
    }
    case SaveFile: {
      auto path = lua_isnoneornil(l, 1) ? std::string() : str(l, 1);
      if (path.empty() && ws.buffer.path.empty()) {
        u.panes->save_prompt = true;
        u.panes->filename.clear();
      } else
        ws.save(path);
      return 0;
    }
    case OpenFile:
      ws.open({}, str(l, 1));
      u.panes->follow = true;
      return 0;
    case Jump: {
      auto path = str(l, 1);
      auto line = std::max<lua_Integer>(1, luaL_checkinteger(l, 2)),
           col = std::max<lua_Integer>(1, luaL_optinteger(l, 3, 1));
      ws.open({}, path);
      auto pos = std::get<BufferOffset>(ws.request(
          BufferPosition{ws.buffer.buffer_id, uint64_t(line), uint64_t(col)}));
      if (pos.buffer_rev != ws.buffer.buffer_rev)
        throw Problem(ErrorCode::RevisionConflict,
                      "buffer changed during jump");
      ws.set_cursor(pos.offset);
      u.panes->reveal_cursor();
      u.panes->follow = true;
      ws.focus = "editor";
      lua_pushnumber(l, ws.buffer.buffer_id.value);
      return 1;
    }
    case SetCursorPos: {
      size_t offset = size_t(std::max<lua_Integer>(0, luaL_checkinteger(l, 1)));
      ws.set_cursor(offset);
      u.panes->reveal_cursor();
      u.panes->follow = true;
      return 0;
    }
    case HostAllSpaces: {
      lua_newtable(l);
      auto push_host_entry = [&](int idx, const std::string &id,
                                 const std::string &label,
                                 const char *status_str, bool active,
                                 Workspace *wptr, const std::string &error,
                                 uint32_t rtt_ms) {
        lua_newtable(l);
        push(l, error);
        lua_setfield(l, -2, "error");
        push(l, id);
        lua_setfield(l, -2, "id");
        push(l, label);
        lua_setfield(l, -2, "label");
        push(l, status_str);
        lua_setfield(l, -2, "status");
        lua_pushboolean(l, active);
        lua_setfield(l, -2, "active");
        lua_pushinteger(l, lua_Integer(rtt_ms));
        lua_setfield(l, -2, "rtt_ms");
        if (wptr) {
          push_workspace(l, wptr->space_state);
          lua_setfield(l, -2, "workspace");
          lua_newtable(l);
          for (const auto &[sid, st] : wptr->statuses) {
            lua_newtable(l);
            lua_pushboolean(l, std::any_of(wptr->prompts.begin(),
                                           wptr->prompts.end(),
                                           [&](const auto &p) {
                                             return p.session_id == sid;
                                           }));
            lua_setfield(l, -2, "pending_prompt");
            lua_pushboolean(l, st.alive);
            lua_setfield(l, -2, "alive");
            lua_pushboolean(l, st.attention || wptr->attention.contains(sid));
            lua_setfield(l, -2, "attention");
            lua_pushboolean(l, st.unread || wptr->unread.contains(sid));
            lua_setfield(l, -2, "unread");
            lua_pushinteger(l, st.exit_status);
            lua_setfield(l, -2, "exit_status");
            if (auto ag = wptr->agent_statuses.find(sid);
                ag != wptr->agent_statuses.end()) {
              push(l, agent_state_str(ag->second.state));
              lua_setfield(l, -2, "agent_state");
              push(l, ag->second.detail);
              lua_setfield(l, -2, "agent_detail");
              push_agent_identity(l, ag->second);
              push(l, ag->second.source);
              lua_setfield(l, -2, "agent_source");
            }
            lua_rawseti(l, -2, int(sid.value));
          }
          lua_setfield(l, -2, "statuses");
        }
        lua_rawseti(l, -2, idx);
      };
      if (!u.hosts) {
        push_host_entry(1, "local", u.standalone_host_label, "connected", true, &ws, "", 0);
        return 1;
      }
      int idx = 0;
      for (const auto &h : u.hosts->list()) {
        const char *st = h.status == HostStatus::Connected      ? "connected"
                         : h.status == HostStatus::Connecting   ? "connecting"
                         : h.status == HostStatus::Reconnecting ? "reconnecting"
                                                                : "disconnected";
        push_host_entry(++idx, h.id, h.label, st, h.active,
                        u.hosts->workspace_for(h.id), h.error, h.rtt_ms);
      }
      return 1;
    }
    case HostAttention: {
      lua_newtable(l);
      int idx = 0;
      auto scan_host = [&](const std::string &hid, const std::string &hlabel,
                           Workspace *wptr) {
        if (!wptr)
          return;
        // 1. Pending MCP ask_user prompts (highest priority)
        for (const auto &pr : wptr->prompts) {
          lua_newtable(l);
          push(l, "prompt");
          lua_setfield(l, -2, "kind");
          push(l, hid);
          lua_setfield(l, -2, "host_id");
          push(l, hlabel);
          lua_setfield(l, -2, "host_label");
          lua_pushnumber(l, pr.prompt_id);
          lua_setfield(l, -2, "prompt_id");
          lua_pushnumber(l, pr.prompt_epoch);
          lua_setfield(l, -2, "prompt_epoch");
          push(l, pr.question);
          lua_setfield(l, -2, "title");
          lua_newtable(l);
          for (size_t oi = 0; oi < pr.options.size(); ++oi) {
            push(l, pr.options[oi]);
            lua_rawseti(l, -2, int(oi + 1));
          }
          lua_setfield(l, -2, "options");
          lua_rawseti(l, -2, ++idx);
        }
        // 2. Blocked / attention terminals across all spaces on this host
        for (const auto &tab : wptr->space_state.tabs) {
          for (const auto &node : tab.nodes) {
            if (node.is_split || node.kind != PaneKind::Terminal ||
                !node.session_id.value)
              continue;
            auto sid = node.session_id;
            auto ag_it = wptr->agent_statuses.find(sid);
            auto st_it = wptr->statuses.find(sid);
            bool blocked = ag_it != wptr->agent_statuses.end() &&
                           ag_it->second.state == AgentState::Blocked;
            bool attn = (st_it != wptr->statuses.end() && st_it->second.attention) ||
                        wptr->attention.contains(sid);
            bool failed_exit = st_it != wptr->statuses.end() &&
                               !st_it->second.alive &&
                               st_it->second.exit_status > 0;
            if (blocked || attn || failed_exit) {
              lua_newtable(l);
              push(l, blocked ? "blocked" : failed_exit ? "failed" : "attention");
              lua_setfield(l, -2, "kind");
              push(l, hid);
              lua_setfield(l, -2, "host_id");
              push(l, hlabel);
              lua_setfield(l, -2, "host_label");
              lua_pushnumber(l, tab.space_id.value);
              lua_setfield(l, -2, "space_id");
              lua_pushnumber(l, tab.tab_id.value);
              lua_setfield(l, -2, "tab_id");
              lua_pushnumber(l, sid.value);
              lua_setfield(l, -2, "session_id");
              push(l, tab.title);
              lua_setfield(l, -2, "title");
              if (ag_it != wptr->agent_statuses.end()) {
                push(l, agent_state_str(ag_it->second.state));
                lua_setfield(l, -2, "agent_state");
                push(l, ag_it->second.detail);
                lua_setfield(l, -2, "detail");
                push(l, ag_it->second.harness);
                lua_setfield(l, -2, "harness");
              } else if (failed_exit) {
                push(l, "Exit status " + std::to_string(st_it->second.exit_status));
                lua_setfield(l, -2, "detail");
              }
              lua_rawseti(l, -2, ++idx);
            }
          }
        }
        // 3. Pending diff proposals on active buffer of this host
        if (!wptr->proposals.proposals.empty()) {
          size_t hunks = 0;
          for (const auto &p : wptr->proposals.proposals)
            hunks += p.hunks.size();
          if (hunks > 0) {
            lua_newtable(l);
            push(l, "proposal");
            lua_setfield(l, -2, "kind");
            push(l, hid);
            lua_setfield(l, -2, "host_id");
            push(l, hlabel);
            lua_setfield(l, -2, "host_label");
            lua_pushnumber(l, wptr->proposals.buffer_id.value);
            lua_setfield(l, -2, "buffer_id");
            push(l, wptr->buffer.path.empty() ? "Buffer" : wptr->buffer.path);
            lua_setfield(l, -2, "title");
            push(l, std::to_string(hunks) + " pending diff hunk(s)");
            lua_setfield(l, -2, "detail");
            lua_rawseti(l, -2, ++idx);
          }
        }
      };
      if (!u.hosts) {
        scan_host("local", u.standalone_host_label, &ws);
        return 1;
      }
      for (const auto &h : u.hosts->list())
        scan_host(h.id, h.label, u.hosts->workspace_for(h.id));
      return 1;
    }
    case WinCurrent:
      lua_pushinteger(l, u.current);
      return 1;
    case WinOpen: {
      WindowOptions o;
      if (lua_istable(l, 1)) {
        lua_getfield(l, 1, "title");
        if (lua_isstring(l, -1))
          o.title = str(l, -1);
        lua_pop(l, 1);
        lua_getfield(l, 1, "role");
        if (lua_isstring(l, -1))
          o.role = str(l, -1);
        lua_pop(l, 1);
        lua_getfield(l, 1, "width");
        o.width = luaL_optinteger(l, -1, o.width);
        lua_pop(l, 1);
        lua_getfield(l, 1, "height");
        o.height = luaL_optinteger(l, -1, o.height);
        lua_pop(l, 1);
      }
      lua_pushinteger(l, u.windows.open(o));
      return 1;
    }
    case WinList: {
      lua_newtable(l);
      int i = 1;
      for (auto &[id, w] : u.windows.all)
        if (!w.closing) {
          lua_pushinteger(l, id);
          lua_rawseti(l, -2, i++);
        }
      return 1;
    }
    case WinClose:
    case WinTitle:
    case WinDescribe:
    case WinConfigure: {
      auto &win = u.windows.all.at(luaL_checkinteger(l, 1));
      auto *h = win.handle.get();
      if (op == WinClose) {
        win.closing = true;
        return 0;
      }
      if (op == WinTitle) {
        auto title = str(l, 2);
        SDL_SetWindowTitle(h, title.c_str());
        return 0;
      }
      if (op == WinConfigure) {
        SDL_SetWindowSize(h, luaL_checkinteger(l, 2), luaL_checkinteger(l, 3));
        win.options.role = str(l, 4);
        return 0;
      }
      int w, hgt;
      SDL_GetWindowSize(h, &w, &hgt);
      lua_newtable(l);
      lua_pushinteger(l, w);
      lua_setfield(l, -2, "width");
      lua_pushinteger(l, hgt);
      lua_setfield(l, -2, "height");
      push(l, SDL_GetWindowTitle(h));
      lua_setfield(l, -2, "title");
      push(l, win.options.role);
      lua_setfield(l, -2, "role");
      return 1;
    }
    case Animate:
      canvas(l).animate = true;
      break;
    case ShaderDepth:
      lua_pushinteger(l, canvas(l).scope);
      return 1;
    case ShaderPop:
      canvas(l).pop_shader();
      break;
    case ShaderPush: {
      auto &c = canvas(l);
      if (c.effects.size() >= 32)
        throw std::runtime_error("maximum 32 shader scopes per window");
      ShaderScope fx;
      fx.path = str(l, 1);
      auto path = std::filesystem::path(fx.path);
      if (path.is_relative() && !std::filesystem::exists(path)) {
        lua_getglobal(l, "SIDE2_UI_DIR");
        path = std::filesystem::path(str(l, -1)).parent_path().parent_path() /
               path;
        lua_pop(l, 1);
      }
      fx.path = std::filesystem::absolute(path).lexically_normal().string();
      auto &term = u.panes->terminal_box;
      auto area = c.clips.back();
      fx.cursor = {term.x + ws.screen.cursor.x * u.font->cell - area.x,
                   term.y + ws.screen.cursor.y * u.font->line - area.y,
                   float(u.font->cell), float(u.font->line)};
      if (lua_istable(l, 2)) {
        for (int i = 0; i < 8; i++) {
          lua_rawgeti(l, 2, i + 1);
          if (lua_isnil(l, -1)) {
            lua_pop(l, 1);
            lua_getfield(l, 2, ("u" + std::to_string(i)).c_str());
          }
          fx.uniforms[i] = luaL_optnumber(l, -1, 0);
          lua_pop(l, 1);
        }
        lua_getfield(l, 2, "cursor");
        if (lua_istable(l, -1)) {
          float *fields[] = {&fx.cursor.x, &fx.cursor.y, &fx.cursor.w,
                             &fx.cursor.h};
          int i = 0;
          for (auto name : {"x", "y", "w", "h"}) {
            lua_getfield(l, -1, name);
            *fields[i++] = luaL_optnumber(l, -1, 0);
            lua_pop(l, 1);
          }
        }
        lua_pop(l, 1);
      }
      c.push_shader(std::move(fx));
      break;
    }
    case Border:
    case Gradient:
    case Shadow:
    case Disc:
    case Line: {
      auto &c = canvas(l);
      Quad q{};
      auto tint = [&](int i) { return Tint(luaL_checknumber(l, i)); };
      if (op == Disc) {
        float x = num(l, 1), y = num(l, 2), r = num(l, 3);
        c.rect({x - r, y - r, 2 * r, 2 * r}, tint(4), r);
        break;
      }
      if (op == Line) {
        float x = num(l, 1), y = num(l, 2), ex = num(l, 3), ey = num(l, 4),
              width = num(l, 5);
        if (width <= 0)
          break;
        float pad = width / 2 + 1;
        q.box = {std::min(x, ex) - pad, std::min(y, ey) - pad,
                 std::abs(x - ex) + 2 * pad, std::abs(y - ey) + 2 * pad};
        q.uv[0] = (x - q.box.x) / q.box.w;
        q.uv[1] = (y - q.box.y) / q.box.h;
        q.uv[2] = (ex - q.box.x) / q.box.w;
        q.uv[3] = (ey - q.box.y) / q.box.h;
        q.width = width;
        q.kind = 5;
        q.color = tint(6);
      } else {
        q.box = rect(l, 1);
        if (op == Border) {
          q.color = tint(5);
          q.radius = num(l, 6);
          q.width = num(l, 7);
          q.secondary = tint(8);
          q.kind = 1;
        }
        if (op == Gradient) {
          q.color = tint(5);
          q.secondary = tint(6);
          q.kind = lua_toboolean(l, 7) ? 3 : 2;
          q.radius = luaL_optnumber(l, 8, 0);
        }
        if (op == Shadow) {
          q.width = std::max(0.5f, num(l, 6));
          q.box.x -= q.width;
          q.box.y -= q.width;
          q.box.w += 2 * q.width;
          q.box.h += 2 * q.width;
          q.radius = num(l, 5) + q.width;
          q.color = tint(7);
          q.kind = 4;
        }
      }
      c.add(q);
      break;
    }
    case Clip: {
      auto &c = canvas(l);
      auto r = c.clips.back();
      for (float v : {r.x, r.y, r.w, r.h})
        lua_pushnumber(l, v);
      lua_pushinteger(l, c.clips.size());
      return 5;
    }
    case ClipReset: {
      auto &c = canvas(l);
      size_t depth = luaL_checkinteger(l, 1);
      if (depth >= 1 && depth <= c.clips.size())
        c.clips.resize(depth);
      break;
    }
    case Summary: {
      auto list = ws.sessions();
      lua_newtable(l);
      int i = 1;
      for (auto &t : list) {
        lua_newtable(l);
        lua_pushnumber(l, t.session_id.value);
        lua_setfield(l, -2, "id");
        lua_pushboolean(l, t.alive);
        lua_setfield(l, -2, "alive");
        lua_pushinteger(l, t.exit_status);
        lua_setfield(l, -2, "exit_status");
        lua_pushnumber(l, t.generation.value);
        lua_setfield(l, -2, "generation");
        if (auto ag = ws.agent_statuses.find(t.session_id);
            ag != ws.agent_statuses.end())
          push_agent_identity(l, ag->second);
        lua_pushboolean(l, ws.unread.contains(t.session_id));
        lua_setfield(l, -2, "unread");
        lua_pushboolean(l, ws.attention.contains(t.session_id));
        lua_setfield(l, -2, "attention");
        lua_rawseti(l, -2, i++);
      }
      return 1;
    }
    case RectOp:
      canvas(l).rect(rect(l, 1), Tint(luaL_checknumber(l, 5)),
                     luaL_optnumber(l, 6, 0));
      break;
    case Text: {
      auto &c = canvas(l);
      auto x = num(l, 1), y = num(l, 2);
      u.font->ui_text(&c, x, y, str(l, 3), Tint(luaL_checknumber(l, 4)),
                      bool(lua_toboolean(l, 5)));
      break;
    }
    case Measure: {
      canvas(l);
      lua_pushnumber(l, u.font->ui_text(nullptr, 0, 0, str(l, 1), 0));
      lua_pushnumber(l, u.font->ui_line);
      return 2;
    }
    case MonoText: {
      auto &c = canvas(l);
      auto x = num(l, 1), y = num(l, 2);
      u.font->text(&c, x, y, str(l, 3), Tint(luaL_checknumber(l, 4)),
                   bool(lua_toboolean(l, 5)));
      break;
    }
    case MeasureMono: {
      canvas(l);
      lua_pushnumber(l, u.font->text(nullptr, 0, 0, str(l, 1), 0));
      lua_pushnumber(l, u.font->line);
      return 2;
    }
    case ChatText: {
      auto &c = canvas(l);
      auto x = num(l, 1), y = num(l, 2);
      float w = u.font->chat_text(&c, x, y, str(l, 3),
                                  Tint(luaL_checknumber(l, 4)),
                                  bool(lua_toboolean(l, 5)),
                                  bool(lua_toboolean(l, 6)));
      lua_pushnumber(l, w);
      return 1;
    }
    case MeasureChat: {
      canvas(l);
      lua_pushnumber(l, u.font->chat_text(nullptr, 0, 0, str(l, 1), 0,
                                          bool(lua_toboolean(l, 2)),
                                          bool(lua_toboolean(l, 3))));
      lua_pushnumber(l, u.font->chat_line);
      return 2;
    }
    case ImageLoadFile: {
      auto path = str(l, 1);
      if (!u.images) {
        push_image_info(l, ImageInfo{0, 0, 0, false, "image cache unavailable"});
        return 1;
      }
      push_image_info(l, u.images->load_file(path));
      return 1;
    }
    case ImageLoadBase64: {
      auto key = str(l, 1);
      size_t n = 0;
      const char *p = luaL_checklstring(l, 2, &n);
      if (!u.images) {
        push_image_info(l, ImageInfo{0, 0, 0, false, "image cache unavailable"});
        return 1;
      }
      push_image_info(l, u.images->load_base64(key, std::string_view(p, n)));
      return 1;
    }
    case ImageLoadBytes: {
      auto key = str(l, 1);
      size_t n = 0;
      const char *p = luaL_checklstring(l, 2, &n);
      if (!u.images) {
        push_image_info(l, ImageInfo{0, 0, 0, false, "image cache unavailable"});
        return 1;
      }
      push_image_info(l, u.images->load_bytes(key, std::string_view(p, n)));
      return 1;
    }
    case ImageInfoOp: {
      auto key = str(l, 1);
      if (!u.images) {
        lua_pushnil(l);
        return 1;
      }
      auto info = u.images->info(key);
      if (!info.ok && info.id == 0 && info.error.empty()) {
        lua_pushnil(l);
        return 1;
      }
      push_image_info(l, info);
      return 1;
    }
    case DrawImage: {
      auto &c = canvas(l);
      double id_num = luaL_checknumber(l, 1);
      uint32_t id = (std::isfinite(id_num) && id_num > 0.0 &&
                     id_num <= double(UINT32_MAX))
                        ? uint32_t(id_num)
                        : 0u;
      auto r = rect(l, 2);
      float radius = std::max(0.f, float(luaL_optnumber(l, 6, 0.0)));
      Tint tint = lua_isnoneornil(l, 7) ? 0xffffffffu
                                        : Tint(luaL_checknumber(l, 7));
      c.image(r, id, radius, tint);
      break;
    }
    case PushClip:
      canvas(l).push(rect(l, 1));
      break;
    case PopClip:
      canvas(l).pop();
      break;
    case Terminal:
    case Editor: {
      auto &c = canvas(l);
      auto id = uint64_t(luaL_checknumber(l, 1));
      auto r = rect(l, 2);
      if (op == Terminal) {
        std::optional<bool> allow_resize;
        if (!lua_isnoneornil(l, 6))
          allow_resize = lua_toboolean(l, 6) != 0;
        u.panes->terminal(c, *u.font, r, {id}, allow_resize);
      }
      if (op == Editor)
        u.panes->editor(c, *u.font, r, {id});
      break;
    }
    case TermKill: {
      auto id = luaL_checkinteger(l, 1);
      auto sig = luaL_optinteger(l, 2, 0);
      lua_pushboolean(l, id > 0 && sig >= 0 && sig <= INT_MAX &&
                             ws.kill_terminal({uint64_t(id)}, int(sig)));
      return 1;
    }
    case TermCreate: {
      std::string cwd = lua_isstring(l, 1) ? str(l, 1) : std::string();
      std::vector<std::string> argv;
      if (lua_istable(l, 2)) {
        for (int i = 1; i <= int(lua_objlen(l, 2)); ++i) {
          lua_rawgeti(l, 2, i);
          if (lua_isstring(l, -1))
            argv.push_back(str(l, -1));
          lua_pop(l, 1);
        }
      }
      auto sid = ws.terminal_create(
          cwd, argv, 80, 24, lua_isnoneornil(l, 3) || lua_toboolean(l, 3));
      lua_pushnumber(l, sid.value);
      return 1;
    }
    case ClipGet: {
      char *clip = SDL_GetClipboardText();
      push(l, clip ? clip : "");
      if (clip)
        SDL_free(clip);
      return 1;
    }
    case ClipSet: {
      auto text = str(l, 1);
      SDL_SetClipboardText(text.c_str());
      return 0;
    }
    case CopySel:
      lua_pushboolean(l, u.panes->copy_selection());
      return 1;
    case PasteClip:
      lua_pushboolean(l, u.panes->paste_clipboard());
      return 1;
    case CutSel:
      lua_pushboolean(l, u.panes->cut_selection());
      return 1;
    case SelectAll:
      lua_pushboolean(l, u.panes->select_all());
      return 1;
    case FoldToggle: {
      std::optional<uint32_t> line;
      if (!lua_isnoneornil(l, 1)) {
        auto n = luaL_checkinteger(l, 1);
        luaL_argcheck(l, n >= 0 && uint64_t(n) <= UINT32_MAX, 1,
                      "expected zero-based line");
        line = uint32_t(n);
      }
      std::optional<bool> close;
      if (!lua_isnoneornil(l, 2))
        close = lua_toboolean(l, 2);
      lua_pushboolean(l, u.panes->fold_toggle(line, close));
      u.windows.invalidate();
      return 1;
    }
    case FoldAll:
    case UnfoldAll:
      u.panes->fold_all(op == FoldAll);
      u.windows.invalidate();
      return 0;
    case Folds: {
      u.panes->reveal_cursor();
      auto &folds = u.panes->folds_for(ws.buffer);
      constexpr const char *kinds[] = {"function",   "type",   "block",
                                       "collection", "import", "heading",
                                       "indent"};
      lua_createtable(l, int(folds.ranges.size()), 0);
      int i = 0;
      for (auto &[line, r] : folds.ranges) {
        lua_createtable(l, 0, 4);
        lua_pushinteger(l, line);
        lua_setfield(l, -2, "start_line");
        lua_pushinteger(l, r.end_line);
        lua_setfield(l, -2, "end_line");
        auto k = size_t(r.kind);
        lua_pushstring(l, k < std::size(kinds) ? kinds[k] : "block");
        lua_setfield(l, -2, "kind");
        lua_pushboolean(l, folds.closed.contains(line));
        lua_setfield(l, -2, "closed");
        lua_rawseti(l, -2, ++i);
      }
      return 1;
    }
    case EditorScreenLines: {
      // The last matching mount is the one just drawn when called by an
      // overlay. Rows include inline proposal previews at their source line.
      auto id =
          BufferId{uint64_t(luaL_optinteger(l, 1, ws.buffer.buffer_id.value))};
      lua_newtable(l);
      for (auto it = u.panes->mounted.rbegin(); it != u.panes->mounted.rend();
           ++it) {
        if (it->kind != PaneKind::Editor || it->buffer_id != id)
          continue;
        int row = 0;
        for (auto line : it->rows) {
          lua_pushinteger(l, line);
          lua_rawseti(l, -2, ++row);
        }
        break;
      }
      return 1;
    }
    case FoldMotion:
    case FoldVertical: {
      auto offset = [&](int arg) {
        return size_t(std::clamp<lua_Integer>(luaL_checkinteger(l, arg), 0,
                                              ws.buffer.text.size()));
      };
      auto pos = offset(1);
      auto dest = op == FoldMotion
                      ? u.panes->fold_motion(pos, offset(2))
                      : u.panes->vertical_motion(pos, lua_toboolean(l, 2));
      lua_pushinteger(l, dest);
      return 1;
    }
    case LineNumbers:
      // side2.editor.line_numbers() -> bool; line_numbers(bool) sets & returns it.
      if (lua_gettop(l) >= 1 && !lua_isnil(l, 1)) {
        Panes::line_numbers = lua_toboolean(l, 1);
        u.windows.invalidate();
      }
      lua_pushboolean(l, Panes::line_numbers);
      return 1;
    case SetCursor:
      u.cursor_shape = str(l, 1);
      return 0;
    case ZoomFont: {
      int delta = luaL_optinteger(l, 1, 0);
      u.base_font_px =
          delta == 0 ? 14 : std::clamp(u.base_font_px + delta, 9, 32);
      u.windows.invalidate();
      lua_pushinteger(l, u.base_font_px);
      return 1;
    }
    case FontSize:
      lua_pushinteger(l, u.base_font_px);
      return 1;
    case AfterTimer: {
      int ms = std::max<int>(1, luaL_checkinteger(l, 1));
      luaL_checktype(l, 2, LUA_TFUNCTION);
      lua_pushvalue(l, 2);
      int ref = luaL_ref(l, LUA_REGISTRYINDEX);
      u.timers.push_back({SDL_GetTicksNS() + uint64_t(ms) * 1000000ull, ref});
      return 0;
    }
    case ReloadUi:
      u.reload();
      u.windows.invalidate();
      return 0;
    case ReloadDaemon:
      ws.request(DaemonReload{});
      for (auto &[_, w] : u.windows.all)
        w.panes.highlight_cache.clear();
      u.windows.invalidate();
      return 0;
    case FsList: {
      namespace fs = std::filesystem;
      auto dir = str(l, 1);
      lua_newtable(l);
      std::error_code ec;
      if (dir.empty() || !fs::is_directory(dir, ec))
        return 1;
      struct Entry {
        std::string name, path;
        bool is_dir;
      };
      std::vector<Entry> items;
      for (auto &e : fs::directory_iterator(dir, ec)) {
        if (items.size() >= 500)
          break;
        auto name = e.path().filename().string();
        if (name == ".git" || name == ".tools" || name == "build" ||
            name == "build-appimage" || name == "node_modules")
          continue;
        items.push_back({name, e.path().string(), e.is_directory(ec)});
      }
      std::sort(items.begin(), items.end(), [](const Entry &a, const Entry &b) {
        if (a.is_dir != b.is_dir)
          return a.is_dir > b.is_dir;
        return a.name < b.name;
      });
      int idx = 0;
      for (const auto &it : items) {
        lua_newtable(l);
        push(l, it.name);
        lua_setfield(l, -2, "name");
        push(l, it.path);
        lua_setfield(l, -2, "path");
        lua_pushboolean(l, it.is_dir);
        lua_setfield(l, -2, "is_dir");
        lua_rawseti(l, -2, ++idx);
      }
      return 1;
    }
    case CwdPath: {
      std::error_code ec;
      auto cwd = std::filesystem::current_path(ec).string();
      push(l, cwd);
      return 1;
    }
    case SpacesState:
      push_workspace(l, ws.space_state);
      return 1;
    case SpaceNew: {
      SpaceCreate req{str(l, 1), luaL_optstring(l, 2, ""), read_labels(l, 3),
                      luaL_optstring(l, 4, "")};
      auto s = std::get<SpaceState>(ws.request(req));
      ws.refresh_workspace();
      lua_pushnumber(l, s.space_id.value);
      return 1;
    }
    case SpaceEdit: {
      SpaceId sid{uint64_t(luaL_checkinteger(l, 1))};
      luaL_checktype(l, 2, LUA_TTABLE);
      SpaceUpdate req{sid};
      lua_getfield(l, 2, "name");
      req.name = str(l, -1);
      lua_pop(l, 1);
      lua_getfield(l, 2, "cwd");
      req.cwd = luaL_optstring(l, -1, "");
      lua_pop(l, 1);
      lua_getfield(l, 2, "active_tab_id");
      req.active_tab_id.value =
          uint64_t(std::max<lua_Integer>(0, luaL_optinteger(l, -1, 0)));
      lua_pop(l, 1);
      lua_getfield(l, 2, "labels");
      req.labels = read_labels(l, lua_gettop(l));
      lua_pop(l, 1);
      lua_getfield(l, 2, "meta");
      req.meta_json = luaL_optstring(l, -1, "");
      lua_pop(l, 1);
      ws.request(req);
      ws.refresh_workspace();
      return 0;
    }
    case SpaceDel:
      ws.request(SpaceDelete{{uint64_t(luaL_checkinteger(l, 1))}});
      ws.refresh_workspace();
      return 0;
    case SpaceSel:
      ws.space_state = std::get<WorkspaceState>(
          ws.request(SpaceSelect{{uint64_t(luaL_checkinteger(l, 1))}}));
      return 0;
    case TabNew: {
      SpaceId sid{uint64_t(luaL_checkinteger(l, 1))};
      luaL_checktype(l, 2, LUA_TTABLE);
      TabCreate req{sid};
      lua_getfield(l, 2, "title");
      req.title = luaL_optstring(l, -1, "Tab");
      lua_pop(l, 1);
      lua_getfield(l, 2, "pinned");
      req.pinned = lua_toboolean(l, -1);
      lua_pop(l, 1);
      lua_getfield(l, 2, "nodes");
      req.nodes = read_nodes(l, lua_gettop(l));
      lua_pop(l, 1);
      lua_getfield(l, 2, "labels");
      req.labels = read_labels(l, lua_gettop(l));
      lua_pop(l, 1);
      lua_getfield(l, 2, "meta");
      req.meta_json = luaL_optstring(l, -1, "");
      lua_pop(l, 1);
      auto t = std::get<TabState>(ws.request(req));
      ws.refresh_workspace();
      lua_pushnumber(l, t.tab_id.value);
      return 1;
    }
    case TabEdit: {
      TabId tid{uint64_t(luaL_checkinteger(l, 1))};
      luaL_checktype(l, 2, LUA_TTABLE);
      TabUpdate req{tid};
      lua_getfield(l, 2, "title");
      req.title = luaL_optstring(l, -1, "Tab");
      lua_pop(l, 1);
      lua_getfield(l, 2, "pinned");
      req.pinned = lua_toboolean(l, -1);
      lua_pop(l, 1);
      lua_getfield(l, 2, "active_leaf");
      req.active_leaf =
          uint32_t(std::max<lua_Integer>(0, luaL_optinteger(l, -1, 1) - 1));
      lua_pop(l, 1);
      lua_getfield(l, 2, "nodes");
      req.nodes = read_nodes(l, lua_gettop(l));
      lua_pop(l, 1);
      lua_getfield(l, 2, "labels");
      req.labels = read_labels(l, lua_gettop(l));
      lua_pop(l, 1);
      lua_getfield(l, 2, "meta");
      req.meta_json = luaL_optstring(l, -1, "");
      lua_pop(l, 1);
      ws.request(req);
      ws.refresh_workspace();
      return 0;
    }
    case TabReord: {
      SpaceId sid{uint64_t(luaL_checkinteger(l, 1))};
      luaL_checktype(l, 2, LUA_TTABLE);
      TabReorder req{sid};
      for (int i = 1; i <= int(lua_objlen(l, 2)); ++i) {
        lua_rawgeti(l, 2, i);
        req.tab_order.push_back({uint64_t(luaL_checkinteger(l, -1))});
        lua_pop(l, 1);
      }
      ws.request(req);
      ws.refresh_workspace();
      return 0;
    }
    case TabDel:
      ws.request(TabClose{{uint64_t(luaL_checkinteger(l, 1))}});
      ws.refresh_workspace();
      return 0;
    case TabSel:
      ws.request(TabSelect{{uint64_t(luaL_checkinteger(l, 1))},
                           {uint64_t(luaL_checkinteger(l, 2))}});
      ws.refresh_workspace();
      return 0;
    case RegSession:
      ws.request(TerminalSessionRegister{
          {uint64_t(luaL_checkinteger(l, 1))},
          str(l, 2),
          str(l, 3),
          luaL_optstring(l, 4, "")});
      ws.refresh_workspace();
      return 0;
    case ClearFlags:
      ws.clear_flags({uint64_t(luaL_checkinteger(l, 1))});
      return 0;
    case FindTranscript:
    case TailTranscript: {
      if (ws.welcome.version < transcript_server_revision)
        throw Problem(ErrorCode::Version,
                      "daemon does not support transcript reads");
      if (op == FindTranscript) {
        auto optional = [&](int arg) {
          return lua_isnoneornil(l, arg) ? std::string{} : str(l, arg);
        };
        auto result = std::get<TranscriptPath>(
            ws.request(TranscriptFind{{uint64_t(luaL_checkinteger(l, 1))},
                                      optional(2),
                                      optional(3),
                                      optional(4)}));
        if (result.path.empty()) {
          lua_pushnil(l);
          return 1;
        }
        lua_newtable(l);
        push(l, result.path);
        lua_setfield(l, -2, "path");
        push(l, result.harness);
        lua_setfield(l, -2, "harness");
        push(l, result.external_session_id);
        lua_setfield(l, -2, "external_session_id");
        return 1;
      }
      auto offset = luaL_optnumber(l, 2, 0);
      auto size = luaL_optnumber(l, 3, 262144);
      if (!std::isfinite(offset) || offset < 0 || offset >= 0x1p64 ||
          offset != std::floor(offset))
        throw Problem(ErrorCode::Invalid, "invalid transcript offset");
      if (!std::isfinite(size))
        throw Problem(ErrorCode::Invalid, "invalid transcript read size");
      auto result = std::get<TranscriptChunk>(ws.request(
          TranscriptTail{str(l, 1), uint64_t(offset),
                         uint32_t(std::clamp<double>(size, 1, 1048576))}));
      lua_newtable(l);
      push(l, result.data);
      lua_setfield(l, -2, "data");
      lua_pushnumber(l, result.next_offset);
      lua_setfield(l, -2, "next_offset");
      lua_pushnumber(l, result.file_size);
      lua_setfield(l, -2, "file_size");
      lua_pushboolean(l, result.truncated);
      lua_setfield(l, -2, "truncated");
      return 1;
    }
    case WatchTranscript: {
      if (ws.welcome.version < wire_v5_server_revision ||
          !(ws.server_capabilities & WireCapTranscriptPush))
        throw Problem(ErrorCode::Version,
                      "daemon does not support transcript push");
      auto offset = luaL_optnumber(l, 2, 0);
      auto size = luaL_optnumber(l, 3, 262144);
      if (!std::isfinite(offset) || offset < 0 || offset >= 0x1p64 ||
          offset != std::floor(offset))
        throw Problem(ErrorCode::Invalid, "invalid transcript offset");
      if (!std::isfinite(size))
        throw Problem(ErrorCode::Invalid, "invalid transcript read size");
      auto result = std::get<TranscriptUpdate>(ws.request(TranscriptWatch{
          str(l, 1), uint64_t(offset),
          uint32_t(std::clamp<double>(size, 4, 2 * 1024 * 1024))}));
      push_transcript_update(l, result);
      return 1;
    }
    case UnwatchTranscript: {
      if (ws.welcome.version >= wire_v5_server_revision &&
          (ws.server_capabilities & WireCapTranscriptPush))
        ws.request(TranscriptUnwatch{str(l, 1)});
      lua_pushboolean(l, true);
      return 1;
    }
    case DrainTranscript: {
      auto updates = ws.drain_transcript_updates();
      lua_createtable(l, int(updates.size()), 0);
      for (size_t i = 0; i < updates.size(); ++i) {
        push_transcript_update(l, updates[i]);
        lua_rawseti(l, -2, int(i + 1));
      }
      return 1;
    }
    case FetchImage: {
      if (ws.welcome.version < image_fetch_server_revision ||
          !(ws.server_capabilities & WireCapImageFetch)) {
        lua_pushnil(l);
        push(l, "daemon does not support image_fetch");
        return 2;
      }
      auto path = str(l, 1);
      std::string cwd = lua_isnoneornil(l, 2) ? std::string{} : str(l, 2);
      uint32_t max_bytes = 2 * 1024 * 1024;
      if (!lua_isnoneornil(l, 3)) {
        double mb = luaL_checknumber(l, 3);
        if (!std::isfinite(mb) || mb < 1.0)
          throw Problem(ErrorCode::Invalid, "invalid max_bytes");
        max_bytes = uint32_t(std::clamp<double>(mb, 1.0, double(max_frame)));
      }
      auto res = std::get<ImageData>(
          ws.request(ImageFetch{std::move(path), std::move(cwd), max_bytes}));
      lua_createtable(l, 0, 4);
      push(l, res.path);
      lua_setfield(l, -2, "path");
      push(l, res.mime_type);
      lua_setfield(l, -2, "mime_type");
      push(l, res.bytes);
      lua_setfield(l, -2, "bytes");
      lua_pushnumber(l, double(res.mtime_ms));
      lua_setfield(l, -2, "mtime_ms");
      return 1;
    }
    case TermStatus: {
      SessionId sid{uint64_t(luaL_checkinteger(l, 1))};
      auto it = ws.statuses.find(sid);
      lua_newtable(l);
      lua_pushboolean(
          l, std::any_of(ws.prompts.begin(), ws.prompts.end(),
                         [&](const auto &p) { return p.session_id == sid; }));
      lua_setfield(l, -2, "pending_prompt");
      lua_pushboolean(l, ws.observed_alive.contains(sid));
      lua_setfield(l, -2, "was_alive");
      lua_pushboolean(l, it != ws.statuses.end() ? it->second.attention
                                                 : ws.attention.contains(sid));
      lua_setfield(l, -2, "attention");
      lua_pushboolean(l, it != ws.statuses.end() ? it->second.unread
                                                 : ws.unread.contains(sid));
      lua_setfield(l, -2, "unread");
      lua_pushboolean(l, it != ws.statuses.end() ? it->second.alive : false);
      lua_setfield(l, -2, "alive");
      lua_pushinteger(l, it != ws.statuses.end() ? it->second.exit_status : -1);
      lua_setfield(l, -2, "exit_status");
      if (auto ag = ws.agent_statuses.find(sid);
          ag != ws.agent_statuses.end()) {
        push(l, agent_state_str(ag->second.state));
        lua_setfield(l, -2, "agent_state");
        push(l, ag->second.detail);
        lua_setfield(l, -2, "agent_detail");
        push_agent_identity(l, ag->second);
        push(l, ag->second.source);
        lua_setfield(l, -2, "agent_source");
      } else {
        push(l, "unknown");
        lua_setfield(l, -2, "agent_state");
      }
      return 1;
    }
    case Modifiers:
      lua_newtable(l);
      set_modifiers(l, SDL_GetModState());
      return 1;
    case NowMs:
      lua_pushnumber(l, std::chrono::duration_cast<std::chrono::milliseconds>(
                            std::chrono::system_clock::now().time_since_epoch())
                            .count());
      return 1;
    case HostConfigManifest:
    case HostConfigGet:
    case HostConfigPut: {
      try {
        auto id = str(l, 1);
        auto *host = u.hosts ? u.hosts->workspace_for(id)
                             : (id == "local" ? &ws : nullptr);
        if (!host)
          throw Problem(ErrorCode::Missing, "host is not connected");
        auto push_file = [&](const auto &file) {
          lua_createtable(l, 0, 4);
          push(l, file.relpath);
          lua_setfield(l, -2, "relpath");
          lua_pushnumber(l, file.mtime_ms);
          lua_setfield(l, -2, "mtime_ms");
          push(l, file.sha256);
          lua_setfield(l, -2, "sha256");
        };
        if (op == HostConfigManifest) {
          auto manifest = host->config_manifest();
          lua_createtable(l, int(manifest.files.size()), 0);
          int i = 0;
          for (const auto &file : manifest.files) {
            push_file(file);
            lua_pushnumber(l, file.size);
            lua_setfield(l, -2, "size");
            lua_rawseti(l, -2, ++i);
          }
        } else if (op == HostConfigGet) {
          auto file = host->config_get(str(l, 2));
          push_file(file);
          push(l, file.content);
          lua_setfield(l, -2, "content");
        } else {
          double ms = luaL_checknumber(l, 3);
          if (!(ms >= 0 && ms <= 0x1p53 && ms == std::floor(ms)))
            throw Problem(ErrorCode::Invalid,
                          "mtime_ms must be an exact nonnegative integer");
          host->config_put(str(l, 2), uint64_t(ms), str(l, 4));
          lua_pushboolean(l, true);
        }
        return 1;
      } catch (const std::exception &e) {
        if (op == HostConfigPut)
          lua_pushboolean(l, false);
        else
          lua_pushnil(l);
        push(l, e.what());
        return 2;
      }
    }
    case HostConfigChanges: {
      lua_newtable(l);
      int i = 0;
      auto drain = [&](const std::string &host, Workspace &source) {
        for (const auto &change : source.pending_config_changes) {
          lua_createtable(l, 0, 3);
          push(l, host);
          lua_setfield(l, -2, "host");
          push(l, change.relpath);
          lua_setfield(l, -2, "relpath");
          lua_pushnumber(l, change.mtime_ms);
          lua_setfield(l, -2, "mtime_ms");
          lua_rawseti(l, -2, ++i);
        }
        source.pending_config_changes.clear();
      };
      if (u.hosts) {
        for (const auto &h : u.hosts->list())
          if (auto *host = u.hosts->workspace_for(h.id))
            drain(h.id, *host);
      } else {
        drain("local", ws);
      }
      return 1;
    }
    case HostList: {
      lua_newtable(l);
      if (!u.hosts) {
        lua_newtable(l);
        push(l, "local");
        lua_setfield(l, -2, "id");
        push(l, u.standalone_host_label);
        lua_setfield(l, -2, "label");
        push(l, "connected");
        lua_setfield(l, -2, "status");
        lua_pushboolean(l, true);
        lua_setfield(l, -2, "active");
        lua_pushinteger(l, 0);
        lua_setfield(l, -2, "rtt_ms");
        lua_rawseti(l, -2, 1);
        return 1;
      }
      int idx = 0;
      for (const auto &h : u.hosts->list()) {
        lua_newtable(l);
        push(l, h.id);
        lua_setfield(l, -2, "id");
        push(l, h.label);
        lua_setfield(l, -2, "label");
        push(l, h.ssh);
        lua_setfield(l, -2, "ssh");
        push(l, h.error);
        lua_setfield(l, -2, "error");
        const char *st = h.status == HostStatus::Connected      ? "connected"
                         : h.status == HostStatus::Connecting   ? "connecting"
                         : h.status == HostStatus::Reconnecting ? "reconnecting"
                                                                : "disconnected";
        push(l, st);
        lua_setfield(l, -2, "status");
        lua_pushboolean(l, h.active);
        lua_setfield(l, -2, "active");
        lua_pushinteger(l, int(h.spaces));
        lua_setfield(l, -2, "spaces");
        lua_newtable(l);
        for (size_t j = 0; j < h.ssh_fallbacks.size(); ++j) {
          push(l, h.ssh_fallbacks[j]);
          lua_rawseti(l, -2, int(j + 1));
        }
        lua_setfield(l, -2, "ssh_fallbacks");
        push(l, h.active_target);
        lua_setfield(l, -2, "active_target");
        push(l, h.transport);
        lua_setfield(l, -2, "transport");
        lua_pushinteger(l, lua_Integer(h.rtt_ms));
        lua_setfield(l, -2, "rtt_ms");
        lua_rawseti(l, -2, ++idx);
      }
      return 1;
    }
    case HostAdd: {
      if (!u.hosts)
        return 0;
      luaL_checktype(l, 1, LUA_TTABLE);
      HostSpec spec;
      lua_getfield(l, 1, "id");
      spec.id = str(l, -1);
      lua_pop(l, 1);
      lua_getfield(l, 1, "label");
      if (lua_isstring(l, -1))
        spec.label = str(l, -1);
      lua_pop(l, 1);
      lua_getfield(l, 1, "ssh");
      if (lua_isstring(l, -1))
        spec.ssh = str(l, -1);
      lua_pop(l, 1);
      auto add_fallback = [&](std::string t) {
        if (!t.empty() && t != spec.ssh &&
            std::find(spec.ssh_fallbacks.begin(), spec.ssh_fallbacks.end(), t) ==
                spec.ssh_fallbacks.end())
          spec.ssh_fallbacks.push_back(std::move(t));
      };
      lua_getfield(l, 1, "ssh_fallbacks");
      if (lua_istable(l, -1)) {
        for (int j = 1; j <= int(lua_objlen(l, -1)); ++j) {
          lua_rawgeti(l, -1, j);
          if (lua_type(l, -1) == LUA_TSTRING)
            add_fallback(str(l, -1));
          lua_pop(l, 1);
        }
      }
      lua_pop(l, 1);
      lua_getfield(l, 1, "ssh_fallback");
      if (lua_type(l, -1) == LUA_TSTRING)
        add_fallback(str(l, -1));
      lua_pop(l, 1);
      lua_getfield(l, 1, "auto_connect");
      if (!lua_isnil(l, -1))
        spec.auto_connect = lua_toboolean(l, -1);
      lua_pop(l, 1);
      lua_getfield(l, 1, "cmd");
      if (lua_istable(l, -1)) {
        for (int j = 1; j <= int(lua_objlen(l, -1)); ++j) {
          lua_rawgeti(l, -1, j);
          if (lua_isstring(l, -1))
            spec.cmd.push_back(str(l, -1));
          lua_pop(l, 1);
        }
      }
      lua_pop(l, 1);
      u.hosts->add(std::move(spec));
      return 0;
    }
    case HostRemove: {
      if (u.hosts)
        u.hosts->remove(str(l, 1));
      return 0;
    }
    case HostSelect: {
      bool ok = u.hosts ? u.hosts->select(str(l, 1)) : (str(l, 1) == "local");
      lua_pushboolean(l, ok);
      return 1;
    }
    case HostReconnect: {
      if (u.hosts)
        u.hosts->reconnect(str(l, 1));
      return 0;
    }
    case Hostname:
      push(l, system_hostname());
      return 1;
    case HostLocalLabel: {
      auto label = str(l, 1);
      if (u.hosts)
        u.hosts->set_local_label(std::move(label));
      else
        u.standalone_host_label = label.empty() ? system_hostname() : std::move(label);
      u.windows.invalidate();
      return 0;
    }
    case SetSpaceChord: {
      luaL_checktype(l, 1, LUA_TTABLE);
      lua_getfield(l, 1, "threshold_ms");
      auto ms = luaL_optinteger(l, -1, u.space_chord_threshold_ms);
      lua_pop(l, 1);
      lua_getfield(l, 1, "instant_prefix");
      if (!lua_isnil(l, -1)) {
        luaL_checktype(l, -1, LUA_TBOOLEAN);
        u.instant_space_prefix = lua_toboolean(l, -1);
      }
      lua_pop(l, 1);
      u.space_chord_threshold_ms = int(std::clamp<lua_Integer>(ms, 30, 300));
      return 0;
    }
    case GetSpaceChord:
      lua_createtable(l, 0, 2);
      lua_pushinteger(l, u.space_chord_threshold_ms);
      lua_setfield(l, -2, "threshold_ms");
      lua_pushboolean(l, u.instant_space_prefix);
      lua_setfield(l, -2, "instant_prefix");
      return 1;
    case HostActiveLabel: {
      push(l, u.hosts ? u.hosts->active_label() : u.standalone_host_label);
      return 1;
    }
    case ListFonts: {
      bool reload = lua_toboolean(l, 1) != 0;
      auto fams = list_font_families(reload);
      lua_newtable(l);
      int idx = 0;
      for (const auto &f : fams) {
        lua_newtable(l);
        push(l, f.family);
        lua_setfield(l, -2, "family");
        lua_pushboolean(l, f.monospace);
        lua_setfield(l, -2, "monospace");
        lua_rawseti(l, -2, ++idx);
      }
      return 1;
    }
    case GetFont: {
      lua_newtable(l);
      push(l, u.code_font_family);
      lua_setfield(l, -2, "family");
      lua_pushinteger(l, u.base_font_px);
      lua_setfield(l, -2, "size");
      push(l, u.ui_font_family);
      lua_setfield(l, -2, "ui_family");
      lua_pushinteger(l, u.ui_font_px);
      lua_setfield(l, -2, "ui_size");
      lua_pushnumber(l, u.ui_scale);
      lua_setfield(l, -2, "ui_scale");
      return 1;
    }
    case SetFont: {
      luaL_checktype(l, 1, LUA_TTABLE);
      lua_getfield(l, 1, "family");
      if (lua_isstring(l, -1))
        u.code_font_family = str(l, -1);
      lua_pop(l, 1);
      lua_getfield(l, 1, "size");
      if (lua_isnumber(l, -1))
        u.base_font_px = std::clamp<int>(lua_tointeger(l, -1), 9, 32);
      lua_pop(l, 1);
      lua_getfield(l, 1, "ui_family");
      if (lua_isstring(l, -1))
        u.ui_font_family = str(l, -1);
      lua_pop(l, 1);
      lua_getfield(l, 1, "ui_size");
      if (lua_isnumber(l, -1))
        u.ui_font_px = std::clamp<int>(lua_tointeger(l, -1), 10, 22);
      lua_pop(l, 1);
      lua_getfield(l, 1, "ui_scale");
      if (lua_isnumber(l, -1))
        u.ui_scale = std::clamp<float>(float(lua_tonumber(l, -1)), 0.75f, 2.0f);
      lua_pop(l, 1);
      u.windows.invalidate();
      return 0;
    }
    case GetChatFont: {
      lua_createtable(l, 0, 2);
      push(l, u.chat_font_family);
      lua_setfield(l, -2, "family");
      lua_pushinteger(l, u.chat_font_size);
      lua_setfield(l, -2, "size");
      return 1;
    }
    case SetChatFont: {
      if (lua_isnoneornil(l, 1)) {
        u.chat_font_family.clear();
      } else if (lua_isstring(l, 1)) {
        u.chat_font_family = str(l, 1);
      } else {
        throw std::runtime_error("expected string or nil for chat font family");
      }
      if (lua_isnoneornil(l, 2)) {
        u.chat_font_size = 0;
      } else {
        int sz = int(luaL_checkinteger(l, 2));
        u.chat_font_size = sz <= 0 ? 0 : std::clamp(sz, 10, 32);
      }
      u.windows.invalidate();
      return 0;
    }
    case SetTheme: {
      luaL_checktype(l, 1, LUA_TTABLE);
      ThemePalette copy = theme();
      lua_pushnil(l);
      while (lua_next(l, 1) != 0) {
        if (lua_type(l, -2) == LUA_TSTRING) {
          size_t kn = 0;
          const char *kp = lua_tolstring(l, -2, &kn);
          std::string_view key(kp, kn);
          if (key == "name" && lua_type(l, -1) == LUA_TSTRING) {
            copy.name = str(l, -1);
          } else if (key == "dark" && lua_type(l, -1) == LUA_TBOOLEAN) {
            copy.dark = lua_toboolean(l, -1) != 0;
          } else if (lua_type(l, -1) == LUA_TNUMBER) {
            double v = lua_tonumber(l, -1);
            if (std::isfinite(v) && v >= 0.0)
              theme_assign(copy, key, Tint(static_cast<uint64_t>(v)));
          }
        }
        lua_pop(l, 1);
      }
      theme() = std::move(copy);
      u.windows.invalidate();
      return 0;
    }
    case SetMinContrast: {
      double v = luaL_checknumber(l, 1);
      if (std::isfinite(v))
        theme().min_contrast = float(std::clamp(v, 0.0, 21.0));
      u.windows.invalidate();
      return 0;
    }
    case ConfigDir: {
      const char *xdg = getenv("XDG_CONFIG_HOME");
      const char *home = getenv("HOME");
      std::filesystem::path dir =
          (xdg && *xdg) ? std::filesystem::path(xdg) / "side2"
                        : std::filesystem::path(home ? home : "/tmp") /
                              ".config" / "side2";
      std::error_code ec;
      std::filesystem::create_directories(dir, ec);
      chmod(dir.c_str(), 0700);
      push(l, dir.string());
      return 1;
    }
    case ConfigRead:
    case ConfigWrite: {
      auto name = str(l, 1);
      if (name.empty() || name.find('/') != name.npos ||
          name.find("..") != name.npos)
        throw std::runtime_error("invalid config filename");
      const char *xdg = getenv("XDG_CONFIG_HOME");
      const char *home = getenv("HOME");
      std::filesystem::path dir =
          (xdg && *xdg) ? std::filesystem::path(xdg) / "side2"
                        : std::filesystem::path(home ? home : "/tmp") /
                              ".config" / "side2";
      std::filesystem::path full = dir / name;
      if (op == ConfigRead) {
        std::ifstream in(full, std::ios::binary);
        if (!in) {
          lua_pushnil(l);
          return 1;
        }
        std::ostringstream ss;
        ss << in.rdbuf();
        push(l, ss.str());
        return 1;
      }
      std::error_code ec;
      std::filesystem::create_directories(dir, ec);
      chmod(dir.c_str(), 0700);
      auto content = str(l, 2);
      std::filesystem::path tmp = full.string() + ".tmp";
      {
        std::ofstream out(tmp, std::ios::binary | std::ios::trunc);
        if (!out)
          throw std::runtime_error("cannot write " + full.string());
        out.write(content.data(), content.size());
      }
      std::filesystem::rename(tmp, full, ec);
      if (ec)
        throw std::runtime_error("rename failed: " + ec.message());
      return 0;
    }
    case Sessions:
    case Buffers: {
      lua_newtable(l);
      int i = 1;
      if (op == Sessions) {
        auto list = std::get<TerminalListing>(ws.request(TerminalList{}));
        for (auto &t : list.terminals) {
          lua_pushnumber(l, t.session_id.value);
          lua_rawseti(l, -2, i++);
        }
      } else {
        auto list = std::get<BufferListing>(ws.request(BufferList{}));
        for (auto &b : list.buffers) {
          lua_pushnumber(l, b.buffer_id.value);
          lua_rawseti(l, -2, i++);
        }
      }
      return 1;
    }
    case Attach:
      ws.terminal({uint64_t(luaL_optnumber(l, 1, 0))},
                  lua_isnoneornil(l, 2) || lua_toboolean(l, 2));
      lua_pushnumber(l, ws.screen.session_id.value);
      return 1;
    case Open:
      if (lua_type(l, 1) == LUA_TSTRING)
        ws.open({}, str(l, 1));
      else
        ws.open({uint64_t(luaL_optnumber(l, 1, 0))});
      lua_pushnumber(l, ws.buffer.buffer_id.value);
      return 1;
    case GetLayout:
      ws.layout = std::get<LayoutSnapshot>(ws.request(LayoutGet{}));
      push(l, ws.layout.blob);
      return 1;
    case SetLayout:
      ws.layout = std::get<LayoutSnapshot>(ws.request(LayoutSet{str(l, 1)}));
      break;
    case Focus:
      if (lua_gettop(l)) {
        auto focus = str(l, 1);
        if (focus != "editor" && focus != "terminal")
          throw std::runtime_error("unknown focus");
        ws.focus = focus;
      }
      push(l, ws.focus);
      return 1;
    case Info: {
      lua_newtable(l);
      auto field = [&](const char *name, double value) {
        lua_pushnumber(l, value);
        lua_setfield(l, -2, name);
      };
      push(l, u.hosts ? u.hosts->active_id() : "local");
      lua_setfield(l, -2, "host");
      field("annotations", ws.annotations.items.size());
      field("diagnostics", ws.diagnostics.items.size());
      field("revision", ws.buffer.buffer_rev.value);
      field("cursor", ws.buffer.cursor_byte_offset);
      field("reloads", u.reloads);
      field("generation", ws.screen.generation.value);
      field("active_screen", ws.screen.active_screen);
      field("scroll", ws.scroll);
      field("editor_top", u.panes ? u.panes->editor_top : 0);
      field("session", ws.screen.session_id.value);
      field("buffer", ws.buffer.buffer_id.value);
      field("cell", u.font ? u.font->cell : 8);
      field("line", u.font ? u.font->line : 18);
      field("ui_line", u.font ? u.font->ui_line : 16);
      field("chat_line", u.font ? u.font->chat_line : 16);
      lua_pushboolean(l, u.panes->save_prompt);
      lua_setfield(l, -2, "save_prompt");
      push(l, ws.buffer.path);
      lua_setfield(l, -2, "path");
      push(l, ws.focus);
      lua_setfield(l, -2, "focus");
      lua_pushboolean(l, ws.buffer.dirty);
      lua_setfield(l, -2, "dirty");
      push(l,
           u.panes->save_prompt ? "Save as  " + u.panes->filename : ws.notice);
      lua_setfield(l, -2, "notice");
      return 1;
    }
    }
    return 0;
  } catch (const std::exception &e) {
    auto &u = ui(l);
    if (u.hosts && u.hosts->active_id() != "local" &&
        !u.panes->ws().healthy()) {
      u.hosts->notify_disconnect(u.hosts->active_id(), e.what());
      if (op != FindTranscript && op != TailTranscript &&
          op != WatchTranscript && op != UnwatchTranscript &&
          op != FetchImage)
        return 0;
    }
    if (op == FindTranscript || op == TailTranscript ||
        op == WatchTranscript || op == UnwatchTranscript ||
        op == FetchImage) {
      lua_pushnil(l);
      lua_pushstring(l, e.what());
      return 2;
    }
    lua_pushstring(l, e.what());
  }
  return lua_error(l);
}
void table(lua_State *l, Ui *u, const char *name,
           std::initializer_list<std::pair<const char *, Op>> ops) {
  lua_newtable(l);
  for (auto [key, op] : ops) {
    lua_pushlightuserdata(l, u);
    lua_pushinteger(l, op);
    lua_pushcclosure(l, binding, 2);
    lua_setfield(l, -2, key);
  }
  lua_setfield(l, -2, name);
}
} // namespace
Ui::Ui(Panes &p, Windows &win, std::string script, HostManager *h,
       ImageCache *img)
    : path(std::move(script)), panes(&p), windows(win), hosts(h),
      current(win.active), images(img) {
  if (!hosts)
    standalone_host_label = system_hostname();
  L = luaL_newstate();
  if (!L)
    throw std::runtime_error("Lua allocation failed");
  luaL_openlibs(L);
  lua_getglobal(L, "jit");
  lua_getfield(L, -1, "status");
  lua_setfield(L, LUA_REGISTRYINDEX, "side2.jit_status");
  lua_pop(L, 1);
  lua_newtable(L);
  table(L, this, "terminal",
        {{"visible_lines", VisibleLines},
         {"scrollback", Scrollback},
         {"blocks", Blocks},
         {"scroll", TermScroll},
         {"scroll_to", TermScrollTo},
         {"copy", CopySel},
         {"paste", PasteClip},
         {"send", TermSend}});
  table(L, this, "clipboard", {{"get", ClipGet}, {"set", ClipSet}});
  table(L, this, "fs", {{"list", FsList}});
  table(L, this, "system",
        {{"now_ms", NowMs},
         {"modifiers", Modifiers},
         {"hostname", Hostname},
         {"get_space_chord", GetSpaceChord},
         {"set_space_chord", SetSpaceChord},
         {"set_cursor", SetCursor},
         {"zoom", ZoomFont},
         {"font_size", FontSize},
         {"after", AfterTimer},
         {"reload", ReloadUi},
         {"daemon_reload", ReloadDaemon},
         {"cwd", CwdPath},
         {"list_fonts", ListFonts},
         {"get_font", GetFont},
         {"set_font", SetFont},
         {"get_chat_font", GetChatFont},
         {"set_chat_font", SetChatFont},
         {"set_theme", SetTheme},
         {"set_min_contrast", SetMinContrast},
         {"config_dir", ConfigDir},
         {"config_read", ConfigRead},
         {"config_write", ConfigWrite}});
  table(L, this, "spaces",
        {{"state", SpacesState},
         {"create", SpaceNew},
         {"update", SpaceEdit},
         {"delete", SpaceDel},
         {"select", SpaceSel},
         {"tab_create", TabNew},
         {"tab_update", TabEdit},
         {"tab_reorder", TabReord},
         {"tab_close", TabDel},
         {"tab_select", TabSel},
         {"register_session", RegSession},
         {"clear_flags", ClearFlags},
         {"status", TermStatus}});
  table(L, this, "hosts",
        {{"config_manifest", HostConfigManifest},
         {"config_get", HostConfigGet},
         {"config_put", HostConfigPut},
         {"config_changes", HostConfigChanges},
         {"set_local_label", HostLocalLabel},
         {"list", HostList},
         {"add", HostAdd},
         {"remove", HostRemove},
         {"select", HostSelect},
         {"reconnect", HostReconnect},
         {"active_label", HostActiveLabel},
         {"all_spaces", HostAllSpaces},
         {"attention_items", HostAttention}});
  table(L, this, "editor",
        {{"jump", Jump},
         {"is_file", RegularFile},
         {"proposals", Proposals},
         {"resolve_hunk", Resolve},
         {"propose", Propose},
         {"hover", Hover},
         {"definition", DefinitionOp},
         {"complete", Complete},
         {"ast_move", AstMove},
         {"ast_range", AstRange},
         {"snapshot", BufferText},
         {"replace", Replace},
         {"set_cursor", SetCursorPos},
         {"select", Select},
         {"undo", Undo},
         {"redo", Redo},
         {"open", OpenFile},
         {"save", SaveFile},
         {"copy", CopySel},
         {"cut", CutSel},
         {"select_all", SelectAll},
         {"line_numbers", LineNumbers},
         {"fold_toggle", FoldToggle},
         {"fold_all", FoldAll},
         {"unfold_all", UnfoldAll},
         {"folds", Folds},
         {"screen_lines", EditorScreenLines},
         {"fold_motion", FoldMotion},
         {"fold_vertical", FoldVertical},
         {"paste", PasteClip}});
  table(L, this, "window",
        {{"current", WinCurrent},
         {"open", WinOpen},
         {"close", WinClose},
         {"list", WinList},
         {"describe", WinDescribe},
         {"set_title", WinTitle},
         {"configure", WinConfigure}});
  table(L, this, "draw",
        {{"rect", RectOp},
         {"push_shader", ShaderPush},
         {"pop_shader", ShaderPop},
         {"shader_scope", ShaderDepth},
         {"request_animation_frame", Animate},
         {"border", Border},
         {"gradient", Gradient},
         {"shadow", Shadow},
         {"circle", Disc},
         {"line", Line},
         {"clip", Clip},
         {"restore_clip", ClipReset},
         {"text", Text},
         {"measure_text", Measure},
         {"mono_text", MonoText},
         {"measure_mono", MeasureMono},
         {"chat_text", ChatText},
         {"measure_chat", MeasureChat},
         {"image_load_file", ImageLoadFile},
         {"image_load_base64", ImageLoadBase64},
         {"image_load_bytes", ImageLoadBytes},
         {"image_info", ImageInfoOp},
         {"image", DrawImage},
         {"push_clip", PushClip},
         {"pop_clip", PopClip},
         {"terminal", Terminal},
         {"editor", Editor}});
  table(L, this, "state",
        {{"sessions", Sessions},
         {"summaries", Summary},
         {"transcript_find", FindTranscript},
         {"transcript_tail", TailTranscript},
         {"transcript_watch", WatchTranscript},
         {"transcript_unwatch", UnwatchTranscript},
         {"transcript_drain", DrainTranscript},
         {"image_fetch", FetchImage},
         {"buffers", Buffers},
         {"terminal", Attach},
         {"terminal_create", TermCreate},
         {"terminal_kill", TermKill},
         {"buffer", Open},
         {"layout_get", GetLayout},
         {"layout_set", SetLayout},
         {"focus", Focus},
         {"prompt", GetPrompt},
         {"answer", AnswerPrompt},
         {"search", SearchOp},
         {"diagnostics", DiagnosticsList},
         {"info", Info}});
  lua_setglobal(L, "side2");
  namespace fs = std::filesystem;
  auto assets = fs::path(path).parent_path();
  if (!fs::exists(assets / "runtime.lua"))
    assets = "lua/ui";
  if (!fs::exists(assets / "runtime.lua"))
    assets = fs::read_symlink("/proc/self/exe").parent_path() / "lua/ui";
  if (!fs::exists(assets / "runtime.lua")) {
    auto emb = materialize_embedded_assets();
    if (!emb.empty())
      assets = fs::path(emb) / "lua/ui";
  }
  push(L, fs::absolute(assets).string());
  lua_setglobal(L, "SIDE2_UI_DIR");
  push(L, fs::absolute(path).string());
  lua_setglobal(L, "SIDE2_UI_PATH");
  if (luaL_dofile(L, (assets / "runtime.lua").c_str())) {
    std::string msg = lua_tostring(L, -1);
    lua_close(L);
    throw std::runtime_error(msg);
  }
  lua_newtable(L);
  state = luaL_ref(L, LUA_REGISTRYINDEX);
  reload();
}
Ui::~Ui() {
  if (L) {
    for (auto &t : timers)
      luaL_unref(L, LUA_REGISTRYINDEX, t.ref);
    timers.clear();
    lua_close(L);
  }
}
int Ui::tick_timers() {
  if (timers.empty())
    return -1;
  uint64_t now = SDL_GetTicksNS();
  std::vector<int> ready;
  uint64_t next_due = UINT64_MAX;
  for (auto it = timers.begin(); it != timers.end();) {
    if (it->due_ns <= now) {
      ready.push_back(it->ref);
      it = timers.erase(it);
    } else {
      next_due = std::min(next_due, it->due_ns);
      ++it;
    }
  }
  for (int ref : ready) {
    lua_rawgeti(L, LUA_REGISTRYINDEX, ref);
    luaL_unref(L, LUA_REGISTRYINDEX, ref);
    if (call_timer(L)) {
      error = lua_tostring(L, -1) ? lua_tostring(L, -1) : "Lua timer failed";
      lua_pop(L, 1);
      std::fprintf(stderr, "Lua timer: %s\n", error.c_str());
    }
  }
  if (!ready.empty())
    windows.invalidate();
  if (timers.empty())
    return -1;
  now = SDL_GetTicksNS();
  for (auto &t : timers)
    next_due = std::min(next_due, t.due_ns);
  if (next_due <= now)
    return 0;
  return int((next_due - now + 999999) / 1000000);
}
bool Ui::call(int ref, const char *name, int args, bool *handled) {
  int base = lua_gettop(L) - args;
  lua_rawgeti(L, LUA_REGISTRYINDEX, ref);
  lua_getfield(L, -1, name);
  lua_remove(L, -2);
  if (lua_isnil(L, -1)) {
    lua_settop(L, base);
    return true;
  }
  lua_insert(L, base + 1);
  lua_rawgeti(L, LUA_REGISTRYINDEX, state);
  lua_insert(L, base + 2);
  int rc = call_ui(L, args + 1, handled ? 1 : 0);
  if (!rc) {
    if (handled) {
      *handled = lua_toboolean(L, -1);
      lua_pop(L, 1);
    }
    return true;
  }
  error = lua_tostring(L, -1) ? lua_tostring(L, -1) : "Lua callback failed";
  lua_settop(L, base);
  std::fprintf(stderr, "Lua: %s\n", error.c_str());
  return false;
}
void Ui::reload() {
  if (luaL_loadfile(L, path.c_str())) {
    error = lua_tostring(L, -1) ? lua_tostring(L, -1) : "Lua load failed";
    lua_pop(L, 1);
    std::fprintf(stderr, "Lua: %s\n", error.c_str());
    return;
  }
  int rc = call_ui(L, 0, 1);
  if (rc) {
    error = lua_tostring(L, -1) ? lua_tostring(L, -1) : "Lua load failed";
    lua_pop(L, 1);
    std::fprintf(stderr, "Lua: %s\n", error.c_str());
    return;
  }
  if (!lua_istable(L, -1)) {
    lua_pop(L, 1);
    error = "UI script must return a module";
    return;
  }
  lua_getfield(L, -1, "draw");
  bool valid = lua_isfunction(L, -1);
  lua_pop(L, 1);
  if (!valid) {
    lua_pop(L, 1);
    error = "UI module needs draw(state, width, height)";
    return;
  }
  lua_getglobal(L, "side2_wrap");
  lua_insert(L, -2);
  if (lua_pcall(L, 1, 1, 0)) {
    error = lua_tostring(L, -1);
    lua_pop(L, 1);
    return;
  }
  int candidate = luaL_ref(L, LUA_REGISTRYINDEX);
  if (!call(candidate, module == -1 ? "init" : "on_reload", 0)) {
    luaL_unref(L, LUA_REGISTRYINDEX, candidate);
    return;
  }
  if (module != -1) {
    ++reloads;
    luaL_unref(L, LUA_REGISTRYINDEX, module);
  }
  module = candidate;
  error.clear();
}
bool Ui::event(const char *kind, float x, float y, float delta, const char *key,
               SDL_Keymod mods, int button, int clicks) {
  if (module == -1)
    return false;
  lua_newtable(L);
  push(L, kind);
  lua_setfield(L, -2, "kind");
  push(L, key);
  lua_setfield(L, -2, "key");
  lua_pushnumber(L, x);
  lua_setfield(L, -2, "x");
  lua_pushnumber(L, y);
  lua_setfield(L, -2, "y");
  lua_pushnumber(L, delta);
  lua_setfield(L, -2, "delta");
  lua_pushinteger(L, current);
  lua_setfield(L, -2, "window");
  lua_pushinteger(L, button);
  lua_setfield(L, -2, "button");
  lua_pushinteger(L, clicks);
  lua_setfield(L, -2, "clicks");
  set_modifiers(L, mods);
  bool handled = false;
  call(module, "on_event", 1, &handled);
  return handled;
}
void Ui::notify(const char *name) {
  if (module != -1)
    call(module, name, 0);
}
void Ui::window_focus(bool gained) {
  if (module != -1) {
    lua_pushinteger(L, current);
    lua_pushboolean(L, gained);
    call(module, "on_window_focus", 2);
  }
}
void Ui::window_closed(const std::string &role) {
  if (module != -1) {
    lua_pushinteger(L, current);
    push(L, role);
    call(module, "on_window_closed", 2);
  }
}
void Ui::focus(std::string name) {
  if (module == -1)
    return;
  push(L, name);
  call(module, "on_focus", 1);
}
void Ui::draw(Scene &s, Font &f, int w, int h) {
  scene = &s;
  font = &f;
  cursor_shape = "default";
  panes->mounted.clear();
  panes->editor_box = panes->terminal_box = {};
  if (module != -1) {
    lua_pushnumber(L, w);
    lua_pushnumber(L, h);
    lua_pushinteger(L, current);
    call(module, "draw", 3);
  }
  while (s.scope >= 0)
    s.pop_shader();
  s.epoch = reloads;
  scene = nullptr;
  font = nullptr;
  s.clips.resize(1);
  if (!error.empty()) {
    s.rect({0, 0, float(w), float(f.line + 10)}, 0x8d2638ff);
    f.text(&s, 8, 5, error, 0xffffffff);
  }
}
} // namespace side2::ui
