#include "daemon/log.hpp"
#include "daemon/store.hpp"
#include <algorithm>
#include <filesystem>
#include <fstream>
#include <map>
#include <nlohmann/json.hpp>
#include <optional>
#include <utility>

namespace side2 {
namespace fs = std::filesystem;
namespace {

void check_labels(const std::vector<Label> &labels) {
  if (labels.size() > 64)
    throw Problem(ErrorCode::Limit, "too many labels");
  for (const auto &l : labels) {
    if (l.key.empty() || l.key.size() > 128 || l.value.size() > 1024 ||
        !valid_utf8(l.key) || !valid_utf8(l.value))
      throw Problem(ErrorCode::Invalid, "invalid label");
  }
}

void check_nodes(const std::vector<SplitNode> &nodes) {
  if (nodes.empty() || nodes.size() > 64)
    throw Problem(ErrorCode::Invalid, "tab must contain 1..64 layout nodes");
  for (size_t i = 0; i < nodes.size(); ++i) {
    const auto &n = nodes[i];
    if (n.is_split) {
      if (n.first >= nodes.size() || n.second >= nodes.size() ||
          n.first == i || n.second == i || n.first == n.second ||
          n.ratio_milli < 50 || n.ratio_milli > 950)
        throw Problem(ErrorCode::Invalid, "invalid split node");
    } else {
      if (!valid_utf8(n.pane_name) || !valid_utf8(n.keep.template_name) ||
          !valid_utf8(n.keep.cwd) || !valid_utf8(n.keep.harness) ||
          !valid_utf8(n.keep.external_session_id))
        throw Problem(ErrorCode::Invalid, "invalid leaf metadata");
    }
  }
}

void check_meta(const std::string &meta) {
  if (meta.size() > 65536 || !valid_utf8(meta))
    throw Problem(ErrorCode::Invalid, "invalid UTF-8 metadata");
}

const char *pane_kind_str(PaneKind k) {
  switch (k) {
  case PaneKind::Terminal:
    return "terminal";
  case PaneKind::Editor:
    return "editor";
  case PaneKind::Custom:
    return "custom";
  }
  return "terminal";
}

PaneKind parse_pane_kind(const std::string &s) {
  if (s == "editor")
    return PaneKind::Editor;
  if (s == "custom")
    return PaneKind::Custom;
  return PaneKind::Terminal;
}

nlohmann::json workspace_to_json(const WorkspaceState &ws) {
  using Json = nlohmann::json;
  auto enc_labels = [](const std::vector<Label> &labels) {
    Json arr = Json::array();
    for (const auto &l : labels)
      arr.push_back({{"key", l.key}, {"value", l.value}});
    return arr;
  };
  Json spaces = Json::array();
  for (const auto &s : ws.spaces) {
    Json order = Json::array();
    for (const auto &tid : s.tab_order)
      order.push_back(tid.value);
    spaces.push_back({{"space_id", s.space_id.value},
                      {"name", s.name},
                      {"cwd", s.cwd},
                      {"active_tab_id", s.active_tab_id.value},
                      {"tab_order", std::move(order)},
                      {"labels", enc_labels(s.labels)},
                      {"meta_json", s.meta_json}});
  }
  Json tabs = Json::array();
  for (const auto &t : ws.tabs) {
    Json nodes = Json::array();
    for (const auto &n : t.nodes) {
      if (n.is_split) {
        nodes.push_back({{"is_split", true},
                         {"vertical", n.vertical},
                         {"ratio_milli", n.ratio_milli},
                         {"first", n.first},
                         {"second", n.second}});
      } else {
        Json jn = {{"is_split", false},
                   {"kind", pane_kind_str(n.kind)},
                   {"session_id", n.session_id.value},
                   {"buffer_id", n.buffer_id.value},
                   {"pane_name", n.pane_name}};
        if (n.kind == PaneKind::Terminal || n.keep.enabled ||
            !n.keep.cwd.empty() || !n.keep.harness.empty() ||
            !n.keep.external_session_id.empty()) {
          jn["keep"] = {{"enabled", n.keep.enabled},
                        {"template_name", n.keep.template_name},
                        {"cwd", n.keep.cwd},
                        {"argv", n.keep.argv},
                        {"harness", n.keep.harness},
                        {"external_session_id", n.keep.external_session_id}};
        }
        nodes.push_back(std::move(jn));
      }
    }
    tabs.push_back({{"tab_id", t.tab_id.value},
                    {"space_id", t.space_id.value},
                    {"title", t.title},
                    {"pinned", t.pinned},
                    {"active_leaf", t.active_leaf},
                    {"nodes", std::move(nodes)},
                    {"labels", enc_labels(t.labels)},
                    {"meta_json", t.meta_json}});
  }
  return {{"version", 1},
          {"workspace_rev", ws.workspace_rev},
          {"active_space_id", ws.active_space_id.value},
          {"spaces", std::move(spaces)},
          {"tabs", std::move(tabs)}};
}

WorkspaceState workspace_from_json(const nlohmann::json &j) {
  if (!j.is_object())
    throw Problem(ErrorCode::Invalid, "workspace JSON must be an object");
  auto dec_labels = [](const nlohmann::json &obj) {
    std::vector<Label> out;
    if (!obj.contains("labels") || !obj["labels"].is_array())
      return out;
    for (const auto &el : obj["labels"]) {
      if (!el.is_object())
        continue;
      Label l{el.value("key", std::string{}), el.value("value", std::string{})};
      if (!l.key.empty())
        out.push_back(std::move(l));
    }
    check_labels(out);
    return out;
  };
  WorkspaceState ws;
  ws.workspace_rev = j.value("workspace_rev", uint64_t{0});
  ws.active_space_id = {j.value("active_space_id", uint64_t{0})};
  std::map<SpaceId, std::string> space_cwds;
  if (j.contains("spaces")) {
    if (!j["spaces"].is_array() || j["spaces"].size() > 64)
      throw Problem(ErrorCode::Invalid,
                    "invalid spaces array in workspace JSON");
    for (const auto &js : j["spaces"]) {
      if (!js.is_object())
        throw Problem(ErrorCode::Invalid,
                      "invalid space entry in workspace JSON");
      SpaceState s;
      s.space_id = {js.at("space_id").get<uint64_t>()};
      s.name = js.at("name").get<std::string>();
      s.cwd = js.value("cwd", std::string{});
      s.active_tab_id = {js.value("active_tab_id", uint64_t{0})};
      if (!s.space_id.value || s.name.empty() || s.name.size() > 256 ||
          !valid_utf8(s.name) || s.cwd.size() > 4096 || !valid_utf8(s.cwd))
        throw Problem(ErrorCode::Invalid,
                      "invalid space metadata in workspace JSON");
      if (js.contains("tab_order") && js["tab_order"].is_array()) {
        for (const auto &tid : js["tab_order"])
          s.tab_order.push_back({tid.get<uint64_t>()});
      }
      s.labels = dec_labels(js);
      s.meta_json = js.value("meta_json", std::string{});
      check_meta(s.meta_json);
      space_cwds[s.space_id] = s.cwd;
      ws.spaces.push_back(std::move(s));
    }
  }
  if (j.contains("tabs")) {
    if (!j["tabs"].is_array() || j["tabs"].size() > 512)
      throw Problem(ErrorCode::Invalid, "invalid tabs array in workspace JSON");
    for (const auto &jt : j["tabs"]) {
      if (!jt.is_object())
        throw Problem(ErrorCode::Invalid,
                      "invalid tab entry in workspace JSON");
      TabState t;
      t.tab_id = {jt.at("tab_id").get<uint64_t>()};
      t.space_id = {jt.at("space_id").get<uint64_t>()};
      t.title = jt.at("title").get<std::string>();
      t.pinned = jt.value("pinned", false);
      t.active_leaf = jt.value("active_leaf", uint32_t{0});
      if (!t.tab_id.value || !t.space_id.value || t.title.empty() ||
          t.title.size() > 256 || !valid_utf8(t.title))
        throw Problem(ErrorCode::Invalid,
                      "invalid tab metadata in workspace JSON");
      if (jt.contains("nodes") && jt["nodes"].is_array() &&
          !jt["nodes"].empty()) {
        for (const auto &jn : jt["nodes"]) {
          SplitNode n;
          n.is_split = jn.value("is_split", false);
          if (n.is_split) {
            n.vertical = jn.value("vertical", true);
            n.ratio_milli = jn.value("ratio_milli", uint32_t{500});
            n.first = jn.value("first", uint32_t{0});
            n.second = jn.value("second", uint32_t{0});
          } else {
            n.kind = parse_pane_kind(jn.value("kind", std::string("terminal")));
            n.session_id = {jn.value("session_id", uint64_t{0})};
            n.buffer_id = {jn.value("buffer_id", uint64_t{0})};
            n.pane_name = jn.value("pane_name", std::string{});
            if (jn.contains("keep") && jn["keep"].is_object()) {
              const auto &jk = jn["keep"];
              n.keep.enabled = jk.value("enabled", false);
              n.keep.template_name = jk.value("template_name", std::string{});
              n.keep.cwd = jk.value("cwd", std::string{});
              if (jk.contains("argv") && jk["argv"].is_array()) {
                for (const auto &arg : jk["argv"])
                  n.keep.argv.push_back(arg.get<std::string>());
              }
              n.keep.harness = jk.value("harness", std::string{});
              n.keep.external_session_id =
                  jk.value("external_session_id", std::string{});
            }
          }
          t.nodes.push_back(std::move(n));
        }
      } else {
        SplitNode leaf;
        leaf.is_split = false;
        leaf.kind = PaneKind::Terminal;
        leaf.keep.enabled = true;
        leaf.keep.template_name = "shell";
        leaf.keep.cwd = space_cwds[t.space_id];
        t.nodes.push_back(std::move(leaf));
      }
      check_nodes(t.nodes);
      if (t.active_leaf >= t.nodes.size())
        t.active_leaf = 0;
      t.labels = dec_labels(jt);
      t.meta_json = jt.value("meta_json", std::string{});
      check_meta(t.meta_json);
      ws.tabs.push_back(std::move(t));
    }
  }
  return ws;
}

std::optional<WorkspaceState> load_workspace_json(const fs::path &source) {
  std::ifstream in(source);
  if (!in)
    return std::nullopt;
  std::string raw((std::istreambuf_iterator<char>(in)), {});
  if (raw.empty() || raw.size() > 8 * 1024 * 1024)
    return std::nullopt;
  return workspace_from_json(nlohmann::json::parse(raw));
}

} // namespace

uint64_t Store::allocate_session_id() {
  uint64_t next = next_session_ + 1;
  std::string body = std::to_string(next) + "\n";
  atomic_file(dir + "/session_seq", [&](int fd) {
    write_all(fd, {(const uint8_t *)body.data(), body.size()});
  });
  uint64_t allocated = next_session_;
  next_session_ = next;
  return allocated;
}

void Store::reserve_session_id(uint64_t used_id) {
  if (used_id >= next_session_) {
    next_session_ = used_id + 1;
    save_session_seq();
  }
}

void Store::save_session_seq() {
  std::string body = std::to_string(next_session_) + "\n";
  atomic_file(dir + "/session_seq", [&](int fd) {
    write_all(fd, {(const uint8_t *)body.data(), body.size()});
  });
}

void Store::load_session_seq() {
  std::ifstream in(dir + "/session_seq", std::ios::binary);
  if (!in)
    return;
  std::string raw((std::istreambuf_iterator<char>(in)), {});
  while (!raw.empty() &&
         (raw.back() == '\n' || raw.back() == '\r' || raw.back() == ' '))
    raw.pop_back();
  if (raw.empty())
    return;
  size_t pos = 0;
  uint64_t val = std::stoull(raw, &pos);
  if (pos != raw.size() || val == 0)
    throw Problem(ErrorCode::Io, "invalid stored session_seq");
  next_session_ = std::max(next_session_, val);
}

void Store::load_workspace(
    const std::function<void(const std::string &, const char *,
                             const std::string &)> &quarantine) {
  auto write_json_mirror = [](const fs::path &target,
                              const WorkspaceState &ws) {
    std::string text = workspace_to_json(ws).dump(2) + "\n";
    atomic_file(target, [&](int fd) {
      write_all(fd,
                {reinterpret_cast<const uint8_t *>(text.data()), text.size()});
    });
  };
  bool ws_loaded = false;
  bool ws_loaded_from_json = false;
  try {
    std::ifstream ws_file(dir + "/workspace", std::ios::binary);
    if (ws_file) {
      uint8_t prefix[4];
      if (!ws_file.read((char *)prefix, 4))
        throw Problem(ErrorCode::Io, "invalid stored workspace");
      Bytes data(payload_size(prefix));
      if (!ws_file.read((char *)data.data(), data.size()) ||
          ws_file.peek() != EOF)
        throw Problem(ErrorCode::Io, "truncated stored workspace");
      workspace_ = std::get<WorkspaceState>(decode(data).message);
      ws_loaded = true;
    }
  } catch (const std::exception &e) {
    workspace_ = {};
    quarantine(dir + "/workspace", "workspace", e.what());
  }
  if (!ws_loaded) {
    for (const char *cand : {"workspace.json", "workspace.json.bak"}) {
      fs::path p = fs::path(dir) / cand;
      if (!fs::exists(p))
        continue;
      try {
        if (auto recovered = load_workspace_json(p)) {
          if (recovered->spaces.empty() &&
              std::string_view(cand) == "workspace.json" &&
              fs::exists(fs::path(dir) / "workspace.json.bak"))
            continue;
          workspace_ = std::move(*recovered);
          ws_loaded = true;
          ws_loaded_from_json = true;
          SIDE2_LOG_INFO("workspace", "side2d: recovered workspace from "
                                          << cand << " ("
                                          << workspace_.spaces.size()
                                          << " spaces, "
                                          << workspace_.tabs.size() << " tabs)");
          break;
        }
      } catch (const std::exception &e) {
        SIDE2_LOG_WARN("workspace", "side2d: failed to read "
                                        << cand << ": " << e.what());
      }
    }
  }
  for (const auto &s : workspace_.spaces)
    next_space = std::max(next_space, s.space_id.value + 1);
  for (const auto &t : workspace_.tabs) {
    next_tab = std::max(next_tab, t.tab_id.value + 1);
    for (const auto &n : t.nodes)
      if (!n.is_split && n.kind == PaneKind::Terminal && n.session_id.value)
        next_session_ = std::max(next_session_, n.session_id.value + 1);
  }
  if (ws_loaded_from_json) {
    try {
      auto bytes = encode({{}, workspace_});
      atomic_file(dir + "/workspace", [&](int fd) { write_all(fd, bytes); });
    } catch (const std::exception &e) {
      SIDE2_LOG_WARN("workspace", "side2d: failed to re-sync binary workspace: "
                                      << e.what());
    }
  } else if (ws_loaded && !workspace_.spaces.empty() &&
             !fs::exists(fs::path(dir) / "workspace.json")) {
    try {
      write_json_mirror(fs::path(dir) / "workspace.json", workspace_);
    } catch (const std::exception &e) {
      SIDE2_LOG_WARN("workspace", "side2d: failed to initialize workspace.json: "
                                      << e.what());
    }
  }
}

void Store::layout_set(const std::string &blob) {
  if (blob.size() > 1024 * 1024 || !valid_utf8(blob))
    throw Problem(ErrorCode::Invalid, "expected UTF-8 layout up to 1 MiB");
  LayoutSnapshot next{layout_.layout_rev + 1, blob};
  auto bytes = encode({{}, next});
  atomic_file(dir + "/layout", [&](int fd) { write_all(fd, bytes); });
  layout_ = std::move(next);
}

void Store::commit_workspace(WorkspaceState next) {
  auto write_json_mirror = [](const fs::path &target,
                              const WorkspaceState &ws) {
    std::string text = workspace_to_json(ws).dump(2) + "\n";
    atomic_file(target, [&](int fd) {
      write_all(fd,
                {reinterpret_cast<const uint8_t *>(text.data()), text.size()});
    });
  };
  ++next.workspace_rev;
  auto bytes = encode({{}, next});
  atomic_file(dir + "/workspace", [&](int fd) { write_all(fd, bytes); });
  try {
    if (!workspace_.spaces.empty())
      write_json_mirror(fs::path(dir) / "workspace.json.bak", workspace_);
    write_json_mirror(fs::path(dir) / "workspace.json", next);
  } catch (const std::exception &e) {
    SIDE2_LOG_WARN("workspace", "side2d: failed to write workspace.json mirror: "
                                    << e.what());
  }
  workspace_ = std::move(next);
}

SpaceState Store::space_create(const SpaceCreate &req, bool focus) {
  if (req.name.empty() || req.name.size() > 256 || !valid_utf8(req.name) ||
      req.cwd.size() > 4096 || !valid_utf8(req.cwd))
    throw Problem(ErrorCode::Invalid, "invalid space name or cwd");
  if (workspace_.spaces.size() >= 64)
    throw Problem(ErrorCode::Limit, "too many spaces");
  check_labels(req.labels);
  check_meta(req.meta_json);
  auto next = workspace_;
  SpaceState s{{next_space}, req.name, req.cwd, {}, {}, req.labels,
               req.meta_json};
  next.spaces.push_back(s);
  if (focus || !next.active_space_id.value)
    next.active_space_id = s.space_id;
  commit_workspace(std::move(next));
  ++next_space;
  return s;
}

SpaceState Store::space_update(const SpaceUpdate &req) {
  if (req.name.empty() || req.name.size() > 256 || !valid_utf8(req.name) ||
      req.cwd.size() > 4096 || !valid_utf8(req.cwd))
    throw Problem(ErrorCode::Invalid, "invalid space update");
  check_labels(req.labels);
  check_meta(req.meta_json);
  auto next = workspace_;
  for (auto &s : next.spaces) {
    if (s.space_id == req.space_id) {
      s.name = req.name;
      s.cwd = req.cwd;
      if (req.active_tab_id.value)
        s.active_tab_id = req.active_tab_id;
      s.labels = req.labels;
      s.meta_json = req.meta_json;
      auto copy = s;
      commit_workspace(std::move(next));
      return copy;
    }
  }
  throw Problem(ErrorCode::Missing, "unknown space");
}

void Store::space_delete(SpaceId id) {
  auto next = workspace_;
  auto it = std::find_if(next.spaces.begin(), next.spaces.end(),
                         [&](const auto &s) { return s.space_id == id; });
  if (it == next.spaces.end())
    throw Problem(ErrorCode::Missing, "unknown space");
  next.spaces.erase(it);
  std::erase_if(next.tabs, [&](const auto &t) { return t.space_id == id; });
  if (next.active_space_id == id)
    next.active_space_id =
        next.spaces.empty() ? SpaceId{} : next.spaces.front().space_id;
  commit_workspace(std::move(next));
}

const WorkspaceState &Store::space_select(SpaceId id) {
  auto next = workspace_;
  auto it = std::find_if(next.spaces.begin(), next.spaces.end(),
                         [&](const auto &s) { return s.space_id == id; });
  if (it == next.spaces.end())
    throw Problem(ErrorCode::Missing, "unknown space");
  next.active_space_id = id;
  commit_workspace(std::move(next));
  return workspace_;
}

TabState Store::tab_create(const TabCreate &req, bool focus) {
  if (req.title.empty() || req.title.size() > 256 || !valid_utf8(req.title))
    throw Problem(ErrorCode::Invalid, "invalid tab title");
  if (workspace_.tabs.size() >= 512)
    throw Problem(ErrorCode::Limit, "too many tabs");
  check_nodes(req.nodes);
  check_labels(req.labels);
  check_meta(req.meta_json);
  auto next = workspace_;
  SpaceState *space = nullptr;
  for (auto &s : next.spaces)
    if (s.space_id == req.space_id)
      space = &s;
  if (!space)
    throw Problem(ErrorCode::Missing, "unknown space");
  uint32_t leaf = 0;
  for (uint32_t i = 0; i < req.nodes.size(); ++i)
    if (!req.nodes[i].is_split) {
      leaf = i;
      break;
    }
  TabState t{{next_tab}, req.space_id, req.title, req.pinned, leaf,
             req.nodes,  req.labels,   req.meta_json};
  next.tabs.push_back(t);
  space->tab_order.push_back(t.tab_id);
  if (focus || !space->active_tab_id.value)
    space->active_tab_id = t.tab_id;
  if (focus || !next.active_space_id.value)
    next.active_space_id = space->space_id;
  commit_workspace(std::move(next));
  ++next_tab;
  for (const auto &n : t.nodes)
    if (!n.is_split && n.kind == PaneKind::Terminal && n.session_id.value)
      reserve_session_id(n.session_id.value);
  return t;
}

TabState Store::tab_update(const TabUpdate &req) {
  if (req.title.empty() || req.title.size() > 256 || !valid_utf8(req.title))
    throw Problem(ErrorCode::Invalid, "invalid tab title");
  check_nodes(req.nodes);
  check_labels(req.labels);
  check_meta(req.meta_json);
  auto next = workspace_;
  for (auto &t : next.tabs) {
    if (t.tab_id == req.tab_id) {
      std::map<SessionId, KeepSpec> existing_keep;
      for (const auto &old : t.nodes) {
        if (!old.is_split && old.kind == PaneKind::Terminal &&
            old.session_id.value)
          existing_keep[old.session_id] = old.keep;
      }
      auto merged_nodes = req.nodes;
      for (size_t i = 0; i < merged_nodes.size(); ++i) {
        auto &n = merged_nodes[i];
        if (n.is_split || n.kind != PaneKind::Terminal)
          continue;
        const KeepSpec *prev = nullptr;
        if (auto it = existing_keep.find(n.session_id);
            it != existing_keep.end())
          prev = &it->second;
        else if (!n.session_id.value && i < t.nodes.size()) {
          const auto &old = t.nodes[i];
          if (!old.is_split && old.kind == PaneKind::Terminal &&
              !old.session_id.value)
            prev = &old.keep;
        }
        if (!prev)
          continue;
        if (n.keep.harness.empty())
          n.keep.harness = prev->harness;
        if (n.keep.harness != prev->harness)
          continue;
        if (n.keep.external_session_id.empty())
          n.keep.external_session_id = prev->external_session_id;
        if (n.keep.cwd.empty())
          n.keep.cwd = prev->cwd;
        n.keep.enabled |=
            prev->enabled ||
            (!n.keep.harness.empty() && !n.keep.external_session_id.empty());
        if (prev->enabled && n.keep.argv.empty())
          n.keep.argv = prev->argv;
      }
      t.title = req.title;
      t.pinned = req.pinned;
      t.active_leaf =
          req.active_leaf < merged_nodes.size() ? req.active_leaf : 0;
      t.nodes = std::move(merged_nodes);
      t.labels = req.labels;
      t.meta_json = req.meta_json;
      auto copy = t;
      commit_workspace(std::move(next));
      for (const auto &n : copy.nodes)
        if (!n.is_split && n.kind == PaneKind::Terminal && n.session_id.value)
          reserve_session_id(n.session_id.value);
      return copy;
    }
  }
  throw Problem(ErrorCode::Missing, "unknown tab");
}

SpaceState Store::tab_reorder(const TabReorder &req) {
  auto next = workspace_;
  for (auto &s : next.spaces) {
    if (s.space_id == req.space_id) {
      if (req.tab_order.size() != s.tab_order.size())
        throw Problem(ErrorCode::Invalid, "tab order size mismatch");
      auto a = s.tab_order, b = req.tab_order;
      std::sort(a.begin(), a.end());
      std::sort(b.begin(), b.end());
      if (a != b)
        throw Problem(ErrorCode::Invalid, "tab order must be a permutation");
      s.tab_order = req.tab_order;
      auto copy = s;
      commit_workspace(std::move(next));
      return copy;
    }
  }
  throw Problem(ErrorCode::Missing, "unknown space");
}

void Store::tab_close(TabId id) {
  auto next = workspace_;
  auto it = std::find_if(next.tabs.begin(), next.tabs.end(),
                         [&](const auto &t) { return t.tab_id == id; });
  if (it == next.tabs.end())
    throw Problem(ErrorCode::Missing, "unknown tab");
  auto sid = it->space_id;
  next.tabs.erase(it);
  for (auto &s : next.spaces) {
    if (s.space_id == sid) {
      auto pos = std::find(s.tab_order.begin(), s.tab_order.end(), id);
      size_t idx =
          pos == s.tab_order.end() ? 0 : size_t(pos - s.tab_order.begin());
      if (pos != s.tab_order.end())
        s.tab_order.erase(pos);
      if (s.active_tab_id == id) {
        if (s.tab_order.empty())
          s.active_tab_id = {};
        else
          s.active_tab_id = s.tab_order[std::min(idx, s.tab_order.size() - 1)];
      }
      break;
    }
  }
  commit_workspace(std::move(next));
}

SpaceState Store::tab_select(const TabSelect &req) {
  auto next = workspace_;
  SpaceState *space = nullptr;
  for (auto &s : next.spaces)
    if (s.space_id == req.space_id)
      space = &s;
  if (!space)
    throw Problem(ErrorCode::Missing, "unknown space");
  if (std::find(space->tab_order.begin(), space->tab_order.end(), req.tab_id) ==
      space->tab_order.end())
    throw Problem(ErrorCode::Missing, "tab not in space");
  space->active_tab_id = req.tab_id;
  next.active_space_id = space->space_id;
  auto copy = *space;
  commit_workspace(std::move(next));
  return copy;
}

bool Store::register_terminal_session(const TerminalSessionRegister &req) {
  if (!req.session_id.value || !valid_utf8(req.harness) ||
      !valid_utf8(req.external_session_id) || !valid_utf8(req.cwd) ||
      req.harness.size() > 64 || req.external_session_id.size() > 256 ||
      req.cwd.size() > 4096)
    throw Problem(ErrorCode::Invalid, "invalid session registration");
  // Check in place first. Identity probes run even when nothing has changed.
  std::optional<WorkspaceState> next;
  for (size_t i = 0; i < workspace_.tabs.size(); ++i) {
    const auto &tab = workspace_.tabs[i];
    for (size_t j = 0; j < tab.nodes.size(); ++j) {
      const auto &node = tab.nodes[j];
      if (node.is_split || node.kind != PaneKind::Terminal ||
          node.session_id != req.session_id)
        continue;
      const auto &keep = node.keep;
      auto cwd = req.cwd.empty() ? keep.cwd : req.cwd;
      if (cwd.empty())
        for (const auto &space : workspace_.spaces)
          if (space.space_id == tab.space_id)
            cwd = space.cwd;
      bool enabled = keep.enabled ||
                     (!req.harness.empty() && !req.external_session_id.empty());
      if (keep.harness == req.harness &&
          keep.external_session_id == req.external_session_id &&
          keep.enabled == enabled && keep.cwd == cwd)
        continue;
      if (!next)
        next = workspace_;
      auto &dest = next->tabs[i].nodes[j].keep;
      dest.harness = req.harness;
      dest.external_session_id = req.external_session_id;
      dest.enabled = enabled;
      dest.cwd = std::move(cwd);
    }
  }
  if (next)
    commit_workspace(std::move(*next));
  return next.has_value();
}

bool Store::terminal_rename(const TerminalRename &req) {
  if (!req.session_id.value || req.name.size() > 256 || !valid_utf8(req.name))
    throw Problem(ErrorCode::Invalid, "invalid terminal name");
  std::optional<WorkspaceState> next;
  for (size_t i = 0; i < workspace_.tabs.size(); ++i) {
    const auto &tab = workspace_.tabs[i];
    for (size_t j = 0; j < tab.nodes.size(); ++j) {
      const auto &node = tab.nodes[j];
      if (node.is_split || node.kind != PaneKind::Terminal ||
          node.session_id != req.session_id)
        continue;
      if (node.pane_name == req.name)
        continue;
      if (!next)
        next = workspace_;
      next->tabs[i].nodes[j].pane_name = req.name;
    }
  }
  if (next)
    commit_workspace(std::move(*next));
  return next.has_value();
}

bool Store::detach_reaped_terminal(SessionId sid) {
  if (!sid.value)
    return false;
  std::optional<WorkspaceState> next;
  for (size_t i = 0; i < workspace_.tabs.size(); ++i) {
    const auto &tab = workspace_.tabs[i];
    for (size_t j = 0; j < tab.nodes.size(); ++j) {
      const auto &node = tab.nodes[j];
      if (node.is_split || node.kind != PaneKind::Terminal ||
          node.session_id != sid)
        continue;
      if (!node.keep.enabled && node.keep.external_session_id.empty())
        continue;
      if (!next)
        next = workspace_;
      next->tabs[i].nodes[j].session_id = SessionId{};
    }
  }
  if (next)
    commit_workspace(std::move(*next));
  return next.has_value();
}

bool Store::close_terminal_pane(SessionId sid) {
  if (!sid.value)
    return false;
  std::optional<WorkspaceState> next;
  auto ws_ptr = [&]() -> WorkspaceState & {
    if (!next)
      next = workspace_;
    return *next;
  };
  auto remove_tab_from_space = [](WorkspaceState &ws, SpaceId spid, TabId tid) {
    for (auto &s : ws.spaces) {
      if (s.space_id != spid)
        continue;
      auto pos = std::find(s.tab_order.begin(), s.tab_order.end(), tid);
      size_t idx =
          pos == s.tab_order.end() ? 0 : size_t(pos - s.tab_order.begin());
      if (pos != s.tab_order.end())
        s.tab_order.erase(pos);
      if (s.active_tab_id == tid) {
        if (s.tab_order.empty())
          s.active_tab_id = {};
        else
          s.active_tab_id = s.tab_order[std::min(idx, s.tab_order.size() - 1)];
      }
      break;
    }
  };

  for (;;) {
    const WorkspaceState &cur = next ? *next : workspace_;
    size_t found_tab = cur.tabs.size();
    uint32_t found_leaf = UINT32_MAX;
    for (size_t ti = 0; ti < cur.tabs.size() && found_tab == cur.tabs.size();
         ++ti) {
      const auto &tab = cur.tabs[ti];
      for (uint32_t ni = 0; ni < tab.nodes.size(); ++ni) {
        const auto &n = tab.nodes[ni];
        if (!n.is_split && n.kind == PaneKind::Terminal &&
            n.session_id == sid) {
          found_tab = ti;
          found_leaf = ni;
          break;
        }
      }
    }
    if (found_tab == cur.tabs.size())
      break;

    auto &ws = ws_ptr();
    auto &tab = ws.tabs[found_tab];
    if (tab.nodes.size() <= 1) {
      SpaceId spid = tab.space_id;
      TabId tid = tab.tab_id;
      ws.tabs.erase(ws.tabs.begin() + ptrdiff_t(found_tab));
      remove_tab_from_space(ws, spid, tid);
      continue;
    }

    auto nodes = tab.nodes;
    uint32_t parent_idx = UINT32_MAX, sibling_idx = UINT32_MAX;
    for (uint32_t i = 0; i < nodes.size(); ++i) {
      if (nodes[i].is_split) {
        if (nodes[i].first == found_leaf) {
          parent_idx = i;
          sibling_idx = nodes[i].second;
          break;
        }
        if (nodes[i].second == found_leaf) {
          parent_idx = i;
          sibling_idx = nodes[i].first;
          break;
        }
      }
    }
    if (parent_idx == UINT32_MAX) {
      // Malformed split tree fallback: close tab cleanly rather than spinning.
      SpaceId spid = tab.space_id;
      TabId tid = tab.tab_id;
      ws.tabs.erase(ws.tabs.begin() + ptrdiff_t(found_tab));
      remove_tab_from_space(ws, spid, tid);
      continue;
    }

    nodes[parent_idx] = nodes[sibling_idx];
    std::vector<SplitNode> compacted;
    std::map<uint32_t, uint32_t> remap;
    auto clone_sub = [&](auto &self, uint32_t old_i) -> uint32_t {
      const SplitNode cur_node = nodes[old_i];
      uint32_t new_i = uint32_t(compacted.size());
      remap[old_i] = new_i;
      compacted.push_back(SplitNode{});
      if (cur_node.is_split) {
        uint32_t f = self(self, cur_node.first);
        uint32_t s = self(self, cur_node.second);
        SplitNode sp = cur_node;
        sp.first = f;
        sp.second = s;
        compacted[new_i] = sp;
      } else {
        compacted[new_i] = cur_node;
      }
      return new_i;
    };
    clone_sub(clone_sub, 0);
    uint32_t mapped_sibling = remap[parent_idx];
    remap[sibling_idx] = mapped_sibling;
    remap.erase(parent_idx);
    uint32_t next_leaf = mapped_sibling;
    if (auto it = remap.find(tab.active_leaf);
        it != remap.end() && it->second < compacted.size() &&
        !compacted[it->second].is_split) {
      next_leaf = it->second;
    } else {
      while (next_leaf < compacted.size() && compacted[next_leaf].is_split)
        next_leaf = compacted[next_leaf].first;
    }
    tab.active_leaf = next_leaf < compacted.size() ? next_leaf : 0;
    tab.nodes = std::move(compacted);
  }

  if (next)
    commit_workspace(std::move(*next));
  return next.has_value();
}

} // namespace side2
