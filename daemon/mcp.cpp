#include "daemon/mcp.hpp"
#include "daemon/agent_status.hpp"
#include "daemon/log.hpp"
#include "daemon/search.hpp"
#include "shared/workspace_util.hpp"
#include <algorithm>
#include <cctype>
#include <chrono>
#include <cmath>
#include <csignal>
#include <cstdlib>
#include <filesystem>
#include <memory>
#include <set>
#include <sys/random.h>
#include <unistd.h>
namespace side2 {
namespace {
Json object() { return Json::object(); }
Json array() { return Json::array(); }
std::string trim_str(std::string_view s) {
  size_t a = 0, b = s.size();
  while (a < b && std::isspace(static_cast<unsigned char>(s[a])))
    ++a;
  while (b > a && std::isspace(static_cast<unsigned char>(s[b - 1])))
    --b;
  return std::string(s.substr(a, b - a));
}
std::string lower_str(std::string_view s) {
  std::string out(s);
  for (char &c : out)
    c = char(std::tolower(static_cast<unsigned char>(c)));
  return out;
}
std::string expand_tilde(std::string path) {
  if (path == "~" || (path.size() >= 2 && path[0] == '~' && path[1] == '/')) {
    if (const char *home = std::getenv("HOME"); home && *home)
      path = std::string(home) + path.substr(1);
  }
  return path;
}
std::string default_home_cwd() {
  if (const char *home = std::getenv("HOME"); home && *home) {
    std::error_code ec;
    if (std::filesystem::is_directory(home, ec))
      return home;
  }
  std::error_code ec;
  auto cur = std::filesystem::current_path(ec);
  return ec ? "/" : cur.string();
}
std::string validate_dir_cwd(const std::string &explicit_cwd,
                             const std::string &fallback_cwd) {
  if (!explicit_cwd.empty()) {
    if (explicit_cwd.size() > 4096 ||
        explicit_cwd.find('\0') != std::string::npos ||
        !valid_utf8(explicit_cwd))
      throw Problem(ErrorCode::Invalid, "invalid cwd");
    std::string expanded = expand_tilde(explicit_cwd);
    std::error_code ec;
    if (!std::filesystem::is_directory(expanded, ec))
      throw Problem(ErrorCode::Invalid,
                    "cwd is not an existing directory: " + explicit_cwd);
    return expanded;
  }
  if (!fallback_cwd.empty()) {
    std::string expanded = expand_tilde(fallback_cwd);
    std::error_code ec;
    if (std::filesystem::is_directory(expanded, ec))
      return expanded;
  }
  return default_home_cwd();
}
std::string pane_kind_name(PaneKind k) {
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
std::string fleet_state_name(FleetPeerState s) {
  switch (s) {
  case FleetPeerState::Disconnected:
    return "disconnected";
  case FleetPeerState::Connecting:
    return "connecting";
  case FleetPeerState::Connected:
    return "connected";
  case FleetPeerState::Reconnecting:
    return "reconnecting";
  }
  return "disconnected";
}
bool is_fleet_routable(std::string_view name) {
  return name == "side2_list_spaces" || name == "side2_create_space" ||
         name == "side2_create_tab" || name == "side2_add_shell" ||
         name == "side2_split_pane" || name == "side2_close_tab" ||
         name == "side2_close_pane" || name == "side2_list_terminals" ||
         name == "side2_terminal_read" || name == "side2_terminal_send" ||
         name == "side2_register_session" || name == "side2_rename_terminal" ||
         name == "side2_fleet_status";
}

void require_scope(const CallerContext &caller, uint64_t required,
                   std::string_view action) {
  if (!has_scopes(caller, required)) {
    throw PermissionDenied("permission_denied: " + std::string(action) +
                           " requires scope " + format_scopes(required));
  }
}

template <typename Container>
bool id_container_contains(const Container &c, uint64_t needle) {
  for (const auto &v : c) {
    if constexpr (requires { v.value; }) {
      if (v.value == needle)
        return true;
    } else {
      if (uint64_t(v) == needle)
        return true;
    }
  }
  return false;
}

template <typename Container>
bool host_container_contains(const Container &c, std::string_view id,
                             std::string_view label) {
  auto low_id = lower_str(trim_str(id));
  auto low_lbl = lower_str(trim_str(label));
  for (const auto &v : c) {
    auto entry = lower_str(trim_str(v));
    if (entry.empty())
      continue;
    if ((!low_id.empty() && entry == low_id) ||
        (!low_lbl.empty() && entry == low_lbl))
      return true;
  }
  return false;
}

template <typename Ctx>
bool has_space_constraint(const Ctx &caller, const McpConstraints &extra) {
  if (!extra.allowed_space_ids.empty())
    return true;
  if constexpr (requires { caller.allowed_space_ids; }) {
    if (!caller.allowed_space_ids.empty())
      return true;
  }
  if constexpr (requires { caller.constraints.allowed_space_ids; }) {
    if (!caller.constraints.allowed_space_ids.empty())
      return true;
  }
  return false;
}

template <typename Ctx>
bool is_space_allowed(const Ctx &caller, const McpConstraints &extra,
                      uint64_t space_id) {
  if (!extra.allowed_space_ids.empty() &&
      !id_container_contains(extra.allowed_space_ids, space_id))
    return false;
  if constexpr (requires { caller.allowed_space_ids; }) {
    if (!caller.allowed_space_ids.empty() &&
        !id_container_contains(caller.allowed_space_ids, space_id))
      return false;
  }
  if constexpr (requires { caller.constraints.allowed_space_ids; }) {
    if (!caller.constraints.allowed_space_ids.empty() &&
        !id_container_contains(caller.constraints.allowed_space_ids, space_id))
      return false;
  }
  return true;
}

template <typename Ctx>
bool has_session_constraint(const Ctx &caller, const McpConstraints &extra) {
  if (!extra.allowed_session_ids.empty())
    return true;
  if constexpr (requires { caller.allowed_session_ids; }) {
    if (!caller.allowed_session_ids.empty())
      return true;
  }
  if constexpr (requires { caller.constraints.allowed_session_ids; }) {
    if (!caller.constraints.allowed_session_ids.empty())
      return true;
  }
  return false;
}

template <typename Ctx>
bool is_session_allowed(const Ctx &caller, const McpConstraints &extra,
                        uint64_t session_id) {
  if (!extra.allowed_session_ids.empty() &&
      !id_container_contains(extra.allowed_session_ids, session_id))
    return false;
  if constexpr (requires { caller.allowed_session_ids; }) {
    if (!caller.allowed_session_ids.empty() &&
        !id_container_contains(caller.allowed_session_ids, session_id))
      return false;
  }
  if constexpr (requires { caller.constraints.allowed_session_ids; }) {
    if (!caller.constraints.allowed_session_ids.empty() &&
        !id_container_contains(caller.constraints.allowed_session_ids,
                               session_id))
      return false;
  }
  return true;
}

template <typename Ctx>
bool has_host_constraint(const Ctx &caller, const McpConstraints &extra) {
  if (!extra.allowed_hosts.empty())
    return true;
  if constexpr (requires { caller.allowed_hosts; }) {
    if (!caller.allowed_hosts.empty())
      return true;
  }
  if constexpr (requires { caller.constraints.allowed_hosts; }) {
    if (!caller.constraints.allowed_hosts.empty())
      return true;
  }
  return false;
}

template <typename Ctx>
bool is_host_allowed(const Ctx &caller, const McpConstraints &extra,
                     std::string_view host_id,
                     std::string_view host_label = {}) {
  if (!extra.allowed_hosts.empty() &&
      !host_container_contains(extra.allowed_hosts, host_id, host_label))
    return false;
  if constexpr (requires { caller.allowed_hosts; }) {
    if (!caller.allowed_hosts.empty() &&
        !host_container_contains(caller.allowed_hosts, host_id, host_label))
      return false;
  }
  if constexpr (requires { caller.constraints.allowed_hosts; }) {
    if (!caller.constraints.allowed_hosts.empty() &&
        !host_container_contains(caller.constraints.allowed_hosts, host_id,
                                 host_label))
      return false;
  }
  return true;
}

uint64_t required_scope_for_routed_tool(std::string_view name) {
  if (name == "side2_list_terminals")
    return Scope::TermMeta;
  if (name == "side2_terminal_read")
    return Scope::TermRead;
  if (name == "side2_terminal_send")
    return Scope::TermWrite;
  if (name == "side2_list_spaces")
    return Scope::WorkspaceRead;
  if (name == "side2_fleet_status")
    return Scope::FleetRead;
  if (name == "side2_create_tab" || name == "side2_add_shell" ||
      name == "side2_split_pane")
    return Scope::WorkspaceWrite | Scope::TermLifecycle;
  if (name == "side2_create_space" ||
      name == "side2_close_tab" || name == "side2_close_pane" ||
      name == "side2_rename_terminal" || name == "side2_register_session")
    return Scope::WorkspaceWrite;
  return Scope::All;
}
std::string command_title_hint(const std::string &cmd) {
  auto t = trim_str(cmd);
  if (t.empty())
    return "Command";
  size_t sp = 0;
  while (sp < t.size() && !std::isspace(static_cast<unsigned char>(t[sp])))
    ++sp;
  auto first = t.substr(0, sp);
  auto base = std::filesystem::path(first).filename().string();
  return base.empty() ? "Command" : base;
}
struct PreparedPane {
  SplitNode node;
  std::string default_title;
  std::string resolved_cwd;
  std::string kind_name;
  std::string path;
  std::string template_name;
};
PreparedPane prepare_pane(const Json &a, const std::string &fallback_cwd,
                          const std::function<Message(Message)> &call) {
  bool has_path = a.contains("path") && !a["path"].is_null() &&
                  !a["path"].get<std::string>().empty();
  std::string kind = a.value("kind", std::string(has_path ? "editor" : "terminal"));
  if (kind == "editor") {
    if (!has_path)
      throw Problem(ErrorCode::Invalid, "editor pane requires path");
    std::string raw_path = a.at("path").get<std::string>();
    if (raw_path.size() > 4096 || raw_path.find('\0') != std::string::npos ||
        !valid_utf8(raw_path))
      throw Problem(ErrorCode::Invalid, "invalid editor path");
    std::string expanded = expand_tilde(raw_path);
    auto b = std::get<BufferSnapshot>(call(BufferOpen{expanded}));
    SplitNode leaf;
    leaf.is_split = false;
    leaf.kind = PaneKind::Editor;
    leaf.buffer_id = b.buffer_id;
    auto base = std::filesystem::path(expanded).filename().string();
    auto parent = std::filesystem::path(expanded).parent_path().string();
    return {std::move(leaf), base.empty() ? "Editor" : base,
            parent.empty() ? fallback_cwd : parent, "editor", b.path, ""};
  }
  if (kind != "terminal")
    throw Problem(ErrorCode::Invalid, "kind must be \"terminal\" or \"editor\"");

  bool has_argv = a.contains("argv") && !a["argv"].is_null();
  bool has_cmd = a.contains("command") && !a["command"].is_null() &&
                 !a["command"].get<std::string>().empty();
  bool has_tpl = a.contains("template") && !a["template"].is_null() &&
                 !a["template"].get<std::string>().empty();
  if (has_argv && has_cmd)
    throw Problem(ErrorCode::Invalid,
                  "argv and command are mutually exclusive");
  if (has_tpl && (has_argv || has_cmd))
    throw Problem(ErrorCode::Invalid,
                  "template cannot be combined with argv or command");

  std::string cwd = validate_dir_cwd(a.value("cwd", std::string()), fallback_cwd);
  KeepSpec keep;
  keep.cwd = cwd;
  std::string default_title = "Shell";

  if (has_argv) {
    if (!a["argv"].is_array() || a["argv"].empty() || a["argv"].size() > 64)
      throw Problem(ErrorCode::Invalid, "argv must be an array of 1..64 strings");
    for (const auto &el : a["argv"]) {
      if (!el.is_string())
        throw Problem(ErrorCode::Invalid, "argv entries must be strings");
      auto s = el.get<std::string>();
      if (s.size() > 4096 || s.find('\0') != std::string::npos || !valid_utf8(s))
        throw Problem(ErrorCode::Invalid, "invalid argv entry");
      keep.argv.push_back(std::move(s));
    }
    if (keep.argv.front().empty())
      throw Problem(ErrorCode::Invalid, "argv[0] must be non-empty");
    keep.enabled = a.value("keep", false);
    auto base = std::filesystem::path(keep.argv.front()).filename().string();
    default_title = base.empty() ? "Command" : base;
  } else if (has_cmd) {
    auto cmd = a.at("command").get<std::string>();
    if (cmd.size() > 8192 || cmd.find('\0') != std::string::npos ||
        !valid_utf8(cmd))
      throw Problem(ErrorCode::Invalid, "invalid command");
    const char *sh = ::access("/bin/bash", X_OK) == 0 ? "/bin/bash" : "/bin/sh";
    keep.argv = {sh, "-lc", cmd};
    keep.enabled = a.value("keep", false);
    default_title = command_title_hint(cmd);
  } else {
    std::string tpl = a.value("template", std::string("shell"));
    static const std::map<std::string, std::string> kTemplates{
        {"shell", "Shell"},
        {"claude", "Claude"},
        {"codex", "Codex"},
        {"agy", "Antigravity"}};
    auto it = kTemplates.find(tpl);
    if (it == kTemplates.end())
      throw Problem(ErrorCode::Invalid, "unknown terminal template: " + tpl);
    keep.template_name = tpl;
    keep.enabled = a.value("keep", true);
    default_title = it->second;
    if (tpl != "shell") {
      keep.harness = tpl;
      keep.argv = {tpl};
    }
  }

  auto created =
      std::get<TerminalCreated>(call(TerminalCreate{80, 24, cwd, keep.argv}));
  SplitNode leaf;
  leaf.is_split = false;
  leaf.kind = PaneKind::Terminal;
  leaf.session_id = created.session_id;
  leaf.keep = std::move(keep);
  return {std::move(leaf), std::move(default_title), std::move(cwd), "terminal",
          "", leaf.keep.template_name};
}
void close_terminal_quiet(const std::function<Message(Message)> &call,
                          SessionId sid) {
  if (!sid.value)
    return;
  try {
    call(TerminalClose{sid, SIGHUP});
  } catch (const std::exception &) {
  }
}
const SpaceState *find_space(const WorkspaceState &ws, SpaceId sid) {
  for (const auto &s : ws.spaces)
    if (s.space_id == sid)
      return &s;
  return nullptr;
}
const SpaceState *find_space_by_name(const WorkspaceState &ws,
                                     const std::string &name) {
  for (const auto &s : ws.spaces)
    if (s.name == name)
      return &s;
  auto needle = lower_str(name);
  for (const auto &s : ws.spaces)
    if (lower_str(s.name) == needle)
      return &s;
  return nullptr;
}
const TabState *find_tab(const WorkspaceState &ws, TabId tid) {
  for (const auto &t : ws.tabs)
    if (t.tab_id == tid)
      return &t;
  return nullptr;
}
struct SessionLoc {
  const TabState *tab{};
  uint32_t leaf_index{};
};
std::optional<SessionLoc> find_session_loc(const WorkspaceState &ws,
                                           SessionId sid) {
  if (!sid.value)
    return std::nullopt;
  for (const auto &t : ws.tabs) {
    for (uint32_t i = 0; i < t.nodes.size(); ++i) {
      const auto &n = t.nodes[i];
      if (!n.is_split && n.kind == PaneKind::Terminal && n.session_id == sid)
        return SessionLoc{&t, i};
    }
  }
  return std::nullopt;
}
uint32_t first_leaf_in(const std::vector<SplitNode> &nodes) {
  for (uint32_t i = 0; i < nodes.size(); ++i)
    if (!nodes[i].is_split)
      return i;
  return 0;
}
Json result(const Json &data, bool failed = false) {
  auto structured = data.is_object() ? data : Json{{"value", data}};
  return {{"content",
           Json::array({{{"type", "text"}, {"text", structured.dump()}}})},
          {"structuredContent", structured},
          {"isError", failed}};
}
McpResponse response(const Json &id, const Json &data, bool error = false) {
  return {
      Json{{"jsonrpc", "2.0"}, {"id", id}, {error ? "error" : "result", data}}
          .dump()};
}
McpResponse tool_error(const Json &id, const std::exception &e) {
  auto p = dynamic_cast<const Problem *>(&e);
  auto pd = dynamic_cast<const PermissionDenied *>(&e);
  std::string_view msg = e.what();
  bool denied = pd != nullptr || msg == "permission_denied" ||
                msg.starts_with("permission_denied:");
  auto code = denied ? "permission_denied"
              : (p && p->code == ErrorCode::RevisionConflict)
                  ? "revision_conflict"
                  : "tool_error";
  return response(id, result({{"error", code}, {"message", e.what()}}, true));
}
uint64_t read_now_ms() {
  return std::chrono::duration_cast<std::chrono::milliseconds>(
             std::chrono::steady_clock::now().time_since_epoch())
      .count();
}
bool valid_prompt_str(std::string_view s, size_t min_len, size_t max_len) {
  return s.size() >= min_len && s.size() <= max_len &&
         s.find('\0') == std::string_view::npos && valid_utf8(s);
}
std::string opt_prompt_str(const Json &obj, const char *key, size_t max_len) {
  auto it = obj.find(key);
  if (it == obj.end() || it->is_null())
    return {};
  if (!it->is_string())
    throw Problem(ErrorCode::Invalid, std::string("invalid ") + key);
  auto val = it->get<std::string>();
  if (!valid_prompt_str(val, 0, max_len))
    throw Problem(ErrorCode::Invalid, std::string("invalid ") + key);
  return val;
}
bool opt_prompt_bool(const Json &obj, const char *key, bool def) {
  auto it = obj.find(key);
  if (it == obj.end() || it->is_null())
    return def;
  if (!it->is_boolean())
    throw Problem(ErrorCode::Invalid, std::string("invalid ") + key);
  return it->get<bool>();
}
std::vector<PromptOptionSpec> parse_prompt_options(const Json &opts_json) {
  if (!opts_json.is_array() || opts_json.size() > 9)
    throw Problem(ErrorCode::Invalid, "invalid option count");
  std::vector<PromptOptionSpec> out;
  out.reserve(opts_json.size());
  for (const auto &item : opts_json) {
    PromptOptionSpec opt;
    if (item.is_string()) {
      opt.label = item.get<std::string>();
      if (!valid_prompt_str(opt.label, 1, 512))
        throw Problem(ErrorCode::Invalid, "invalid option");
    } else if (item.is_object()) {
      auto lit = item.find("label");
      if (lit == item.end() || !lit->is_string())
        throw Problem(ErrorCode::Invalid, "invalid option label");
      opt.label = lit->get<std::string>();
      if (!valid_prompt_str(opt.label, 1, 512))
        throw Problem(ErrorCode::Invalid, "invalid option label");
      opt.description = opt_prompt_str(item, "description", 1024);
      opt.recommended = opt_prompt_bool(item, "recommended", false);
    } else {
      throw Problem(ErrorCode::Invalid, "invalid option");
    }
    out.push_back(std::move(opt));
  }
  return out;
}
PromptQuestionSpec parse_prompt_question(const Json &qobj, size_t idx) {
  if (!qobj.is_object())
    throw Problem(ErrorCode::Invalid, "invalid question object");
  PromptQuestionSpec q;
  q.id = opt_prompt_str(qobj, "id", 64);
  if (q.id.empty())
    q.id = "q" + std::to_string(idx + 1);
  q.header = opt_prompt_str(qobj, "header", 64);
  auto qit = qobj.find("question");
  if (qit == qobj.end() || !qit->is_string())
    throw Problem(ErrorCode::Invalid, "missing or invalid question");
  q.question = qit->get<std::string>();
  if (!valid_prompt_str(q.question, 1, 4096))
    throw Problem(ErrorCode::Invalid, "invalid question");
  if (auto oit = qobj.find("options"); oit != qobj.end() && !oit->is_null())
    q.options = parse_prompt_options(*oit);
  q.multi_select = opt_prompt_bool(qobj, "multi_select", false);
  q.allow_custom = opt_prompt_bool(qobj, "allow_custom", true);
  q.custom_placeholder = opt_prompt_str(qobj, "custom_placeholder", 256);
  if (q.options.empty() && !q.allow_custom)
    throw Problem(ErrorCode::Invalid,
                  "options cannot be empty when allow_custom is false");
  return q;
}
Json prompt_question_result_json(const PromptQuestionResult &qr) {
  return {{"id", qr.id},
          {"question_index", qr.question_index},
          {"option_index", qr.option_index},
          {"selected_indices", qr.selected_indices},
          {"selected_labels", qr.selected_labels},
          {"custom_text", qr.custom_text},
          {"answer", qr.answer}};
}
Json prompt_json(const PromptV2Opened &p) {
  const PromptQuestionSpec *q0 = p.questions.empty() ? nullptr : &p.questions[0];
  Json v1_opts = array();
  if (q0) {
    for (const auto &o : q0->options)
      v1_opts.push_back(o.label);
  }
  Json qs = array();
  for (const auto &q : p.questions) {
    Json opts = array();
    for (const auto &o : q.options)
      opts.push_back({{"label", o.label},
                      {"description", o.description},
                      {"recommended", o.recommended}});
    qs.push_back({{"id", q.id},
                  {"header", q.header},
                  {"question", q.question},
                  {"options", std::move(opts)},
                  {"multi_select", q.multi_select},
                  {"allow_custom", q.allow_custom},
                  {"custom_placeholder", q.custom_placeholder}});
  }
  return {{"daemon_id", std::to_string(p.daemon_id.value)},
          {"session_id", p.session_id.value},
          {"prompt_id", p.prompt_id},
          {"prompt_epoch", p.prompt_epoch},
          {"question", q0 ? q0->question : p.title},
          {"options", std::move(v1_opts)},
          {"schema_version", 2},
          {"title", p.title},
          {"questions", std::move(qs)}};
}
bool boundary(const std::string &s, uint64_t p) {
  return p <= s.size() && (p == s.size() || (uint8_t(s[p]) & 192) != 128);
}
std::string row_text(const Row &row) {
  std::string s;
  for (auto &cell : row.cells) {
    if (cell.wide >= 2)
      continue;
    if (cell.grapheme.empty())
      s += ' ';
    else
      for (auto cp : cell.grapheme) {
        if (cp <= 127)
          s += char(cp);
        else {
          unsigned n = cp <= 2047 ? 1 : cp <= 65535 ? 2 : 3;
          s += char((n == 1 ? 192 : n == 2 ? 224 : 240) | (cp >> (6 * n)));
          while (n--)
            s += char(128 | ((cp >> (6 * n)) & 63));
        }
      }
  }
  while (!s.empty() && s.back() == ' ')
    s.pop_back();
  return s;
}
Json schema(std::string name, std::string description, Json props,
            Json required = array()) {
  Json def = {{"type", "object"},
              {"properties", std::move(props)},
              {"additionalProperties", false}};
  if (!required.empty())
    def["required"] = required;
  return {{"name", name}, {"description", description}, {"inputSchema", def}};
}
Json builtin_specs() {
  Json num = {{"type", "integer"}, {"minimum", 0}}, str = {{"type", "string"}},
       flag = {{"type", "boolean"}},
       ratio_num = {{"type", "number"}, {"minimum", 0.1}, {"maximum", 0.9}},
       str_arr = {{"type", "array"}, {"minItems", 1}, {"maxItems", 64}, {"items", str}};
  Json edits = {
      {"type", "array"},
      {"minItems", 1},
      {"items",
       {{"type", "object"},
        {"properties",
         {{"start_byte", num}, {"end_byte", num}, {"replacement_utf8", str}}},
        {"required", {"start_byte", "end_byte", "replacement_utf8"}}}}};
  Json opt_obj = {
      {"type", "object"},
      {"properties",
       {{"label", str}, {"description", str}, {"recommended", flag}}},
      {"required", {"label"}},
      {"additionalProperties", false}};
  Json opt_item = {{"oneOf", Json::array({str, opt_obj})}};
  Json opt_arr = {
      {"type", "array"}, {"minItems", 0}, {"maxItems", 9}, {"items", opt_item}};
  Json question_obj = {
      {"type", "object"},
      {"properties",
       {{"id", str},
        {"header", str},
        {"question", str},
        {"options", opt_arr},
        {"multi_select", flag},
        {"allow_custom", flag},
        {"custom_placeholder", str}}},
      {"required", {"question"}},
      {"additionalProperties", false}};
  Json questions_arr = {{"type", "array"},
                        {"minItems", 1},
                        {"maxItems", 8},
                        {"items", question_obj}};
  return Json::array(
      {schema("side2_read_buffer",
              "Read a UTF-8 byte range or the active selection and its current "
              "revision.",
              {{"buffer_id", num}, {"start_byte", num}, {"end_byte", num}}),
       schema("side2_propose_edit",
              "Submit ordered byte-range replacements for inline review.",
              {{"buffer_id", num},
               {"base_rev", num},
               {"label", str},
               {"hunks", edits}},
              {"buffer_id", "base_rev", "label", "hunks"}),
       schema("side2_workspace_context",
              "Inspect desktop focus, buffers, diagnostics and bounded git "
              "status.",
              object()),
       schema("side2_navigate",
              "Open a path at a one-based line and Unicode column; optionally "
              "highlight through end_byte.",
              {{"path", str}, {"line", num}, {"col", num}, {"end_byte", num}},
              {"path"}),
       schema("side2_ask_user",
              "Ask one structured question (using 'question') or a batched "
              "round of up to 8 questions (using 'questions'). Supports "
              "option descriptions/recommended flags, multi-select, and custom "
              "multiline text replies. The call completes when answered or "
              "cancelled.",
              {{"title", str},
               {"question", str},
               {"options", opt_arr},
               {"multi_select", flag},
               {"allow_custom", flag},
               {"custom_placeholder", str},
               {"questions", questions_arr},
               {"session_id", num}}),
       schema(
           "side2_annotate", "Set a line note. Pass clear=true to remove it.",
           {{"buffer_id", num}, {"line", num}, {"text", str}, {"clear", flag}},
           {"buffer_id", "line"}),
       schema(
           "side2_terminal_read",
           "Read recent terminal output when enabled by the daemon operator. "
           "Optional host routes via the daemon Fleet peer mesh.",
           {{"session_id", num}, {"max_rows", num}, {"host", str}},
           {"session_id"}),
       schema("side2_list_terminals",
              "List SIDE2 terminal sessions, their space/tab metadata, and "
              "live agent status. Optional host routes via the Fleet peer mesh.",
              {{"host", str}}),
       schema("side2_terminal_send",
              "Send UTF-8 text or input bytes to a SIDE2 terminal session. Set "
              "submit=true to append Enter (CR). Set safe=true to refuse "
              "sending when the target agent is blocked, unknown, or exited "
              "(unless force=true). Optional host routes via the Fleet peer mesh.",
              {{"session_id", num},
               {"text", str},
               {"submit", flag},
               {"safe", flag},
               {"force", flag},
               {"host", str}},
              {"session_id", "text"}),
       schema("side2_register_session",
              "Register an agent harness session/conversation ID on a SIDE2 "
              "terminal tab for crash/reboot resume. Optional host routes via "
              "the Fleet peer mesh.",
              {{"session_id", num},
               {"harness", str},
               {"external_session_id", str},
               {"cwd", str},
               {"host", str}},
              {"harness", "external_session_id"}),
       schema("side2_list_spaces",
              "List SIDE2 spaces, their tabs and leaf panes, active space/tab "
              "IDs, and connected Fleet peer hosts. Optional host routes via "
              "the Fleet peer mesh.",
              {{"host", str}}),
       schema("side2_create_space",
              "Create a new SIDE2 space and optionally its initial terminal "
              "tab (defaults to template=\"shell\"; pass template=\"none\" for "
              "an empty space). Non-disruptive by default (focus=false). "
              "Optional host routes via the Fleet peer mesh.",
              {{"name", str},
               {"cwd", str},
               {"template", str},
               {"argv", str_arr},
               {"command", str},
               {"title", str},
               {"keep", flag},
               {"focus", flag},
               {"host", str}},
              {"name"}),
       schema("side2_create_tab",
              "Create a new terminal or editor tab in a SIDE2 space. Defaults "
              "to the calling agent's space and cwd, template=\"shell\", and "
              "focus=false (background spawn). Use template "
              "(shell|claude|codex|agy), argv, command (POSIX shell), or "
              "kind=\"editor\" with path. Optional host routes via the Fleet "
              "peer mesh.",
              {{"space_id", num},
               {"space_name", str},
               {"title", str},
               {"cwd", str},
               {"kind", str},
               {"template", str},
               {"argv", str_arr},
               {"command", str},
               {"path", str},
               {"keep", flag},
               {"focus", flag},
               {"host", str}}),
       schema("side2_add_shell",
              "Append a new flat terminal shell to an existing SIDE2 tab. "
              "Defaults to the calling agent's tab. Optional host routes via "
              "the Fleet peer mesh.",
              {{"tab_id", num},
               {"session_id", num},
               {"name", str},
               {"title", str},
               {"cwd", str},
               {"command", str},
               {"argv", str_arr},
               {"template", str},
               {"keep", flag},
               {"focus", flag},
               {"host", str}}),
       schema("side2_split_pane",
              "Backwards-compatible alias for side2_add_shell: appends a flat "
              "terminal or editor entry to a SIDE2 tab (direction/ratio are "
              "ignored). Defaults to the calling agent's tab and focus=false. "
              "Optional host routes via the Fleet peer mesh.",
              {{"tab_id", num},
               {"session_id", num},
               {"leaf_index", num},
               {"name", str},
               {"title", str},
               {"direction", str},
               {"ratio", ratio_num},
               {"kind", str},
               {"template", str},
               {"argv", str_arr},
               {"command", str},
               {"path", str},
               {"cwd", str},
               {"keep", flag},
               {"focus", flag},
               {"host", str}}),
       schema("side2_close_tab",
              "Close a SIDE2 tab by tab_id and terminate its terminal sessions "
              "(unless terminate_terminals=false). Optional host routes via "
              "the Fleet peer mesh.",
              {{"tab_id", num},
               {"terminate_terminals", flag},
               {"host", str}},
              {"tab_id"}),
       schema("side2_close_pane",
              "Close one shell/pane (identified by session_id or "
              "tab_id+leaf_index), removing it from the tab (or closing the "
              "tab if it is the last entry) and terminating its terminal "
              "(unless terminate_terminal=false). Optional host routes via the "
              "Fleet peer mesh.",
              {{"tab_id", num},
               {"leaf_index", num},
               {"session_id", num},
               {"terminate_terminal", flag},
               {"host", str}}),
       schema("side2_rename_terminal",
              "Assign a persistent custom name to a terminal shell (or pass an "
              "empty name to clear it). Optional host routes via the Fleet "
              "peer mesh.",
              {{"session_id", num},
               {"name", str},
               {"host", str}},
              {"session_id"}),
       schema("side2_fleet_status",
              "Return the live SIDE2 mesh MCP directory: local host, daemon "
              "ID, capabilities, and Fleet peer summaries. "
              "Optional host routes via the Fleet peer mesh.",
              {{"host", str}}),
       schema("list_buffers",
              "List the open SIDE2 buffers and their revisions.",
              object())});
}
} // namespace
Mcp::Mcp(DaemonId id, Call call, Emit emit, bool allow, Send send_input,
         McpHostOps host_ops)
    : daemon(id), call(std::move(call)), emit(std::move(emit)),
      send_input(std::move(send_input)), host_ops(std::move(host_ops)),
      allow_terminal(allow) {
  uint32_t nonce;
  sys_check(getrandom(&nonce, sizeof nonce, 0) == sizeof nonce, "prompt epoch");
  epoch = nonce;
}
void Mcp::reload() {
  emit(McpNotification{
      R"({"jsonrpc":"2.0","method":"notifications/tools/list_changed"})"});
}
Json Mcp::tools() const { return builtin_specs(); }
Json Mcp::resources() const {
  return Json::array({
      {{"uri", "side2://workspace/buffers"},
       {"name", "Open buffers"},
       {"mimeType", "application/json"}},
      {{"uri", "side2://fleet/mcp-directory"},
       {"name", "Fleet MCP Directory"},
       {"description",
        "Live SIDE2 mesh MCP directory: local host, capabilities, and Fleet "
        "peers."},
       {"mimeType", "application/json"}},
  });
}
Json Mcp::fleet_directory_json(const CallerContext &caller,
                               const McpConstraints &constraints) const {
  require_scope(caller, Scope::FleetRead, "side2_fleet_status");
  std::string local_label =
      host_ops.local_host_label ? host_ops.local_host_label() : "local";
  Json peers = array();
  if (host_ops.list_fleet_peers) {
    for (const auto &fp : host_ops.list_fleet_peers().peers) {
      if (!is_host_allowed(caller, constraints, fp.id, fp.label))
        continue;
      peers.push_back({{"id", fp.id},
                       {"label", fp.label},
                       {"state", fleet_state_name(fp.state)},
                       {"transport", fp.transport},
                       {"active_target", fp.active_target},
                       {"rtt_ms", fp.rtt_ms},
                       {"error", fp.error},
                       {"terminal_count", fp.terminals.size()},
                       {"capabilities", fp.capabilities}});
    }
  }
  return {{"local_host", std::move(local_label)},
          {"daemon_id", std::to_string(daemon.value)},
          {"allow_terminal_read", allow_terminal},
          {"peers", std::move(peers)}};
}
PromptListing Mcp::prompts() const {
  PromptListing out;
  for (auto &[id, p] : pending)
    out.prompts.push_back(downgrade_prompt_v1(p.prompt));
  return out;
}
PromptV2Listing Mcp::prompts_v2() const {
  PromptV2Listing out;
  for (auto &[id, p] : pending)
    out.prompts.push_back(p.prompt);
  return out;
}
AnnotationsUpdated Mcp::annotations(BufferId id) const {
  auto i = notes.find(id);
  return {id, i == notes.end() ? std::vector<Annotation>{} : i->second};
}
Json Mcp::access(std::string_view op, const Json &arg) {
  Json values = array();
  if (op == "buffers") {
    auto list = std::get<BufferListing>(call(BufferList{}));
    for (auto &b : list.buffers)
      values.push_back({{"buffer_id", b.buffer_id.value},
                        {"path", b.path},
                        {"dirty", b.dirty},
                        {"buffer_rev", b.buffer_rev.value}});
  } else if (op == "terminals") {
    auto list = std::get<TerminalListing>(call(TerminalList{}));
    for (auto &t : list.terminals)
      values.push_back(
          {{"session_id", t.session_id.value}, {"alive", t.alive}});
  } else if (op == "prompts") {
    for (auto &[_, p] : pending)
      values.push_back(prompt_json(p.prompt));
  } else {
    BufferId id{arg.is_number() ? arg.get<uint64_t>()
                                : context.buffer_id.value};
    if (op == "proposals") {
      auto list = std::get<ProposalListing>(call(BufferListProposals{id}));
      for (auto &p : list.proposals) {
        Json hunks = array();
        for (auto &h : p.hunks)
          hunks.push_back({{"start_byte", h.start_byte},
                           {"end_byte", h.end_byte},
                           {"replacement_utf8", h.replacement_utf8},
                           {"index", h.index}});
        values.push_back({{"proposal_id", p.proposal_id},
                          {"label", p.label},
                          {"hunks", hunks}});
      }
    } else if (op == "diagnostics" && id.value) {
      auto list = std::get<BufferDiagnostics>(call(DiagnosticsRead{id}));
      for (auto &d : list.items)
        values.push_back({{"line", d.line},
                          {"col", d.col},
                          {"end_line", d.end_line},
                          {"end_col", d.end_col},
                          {"severity", d.severity},
                          {"message", d.message}});
    }
  }
  return values;
}
void Mcp::check_session_access(SessionId sid, std::string_view action,
                               const CallerContext &caller,
                               const McpConstraints &constraints) {
  if (!is_session_allowed(caller, constraints, sid.value))
    throw PermissionDenied("permission_denied: " + std::string(action) +
                           " denied for session " + std::to_string(sid.value));
  if (has_space_constraint(caller, constraints)) {
    auto ws = std::get<WorkspaceState>(call(WorkspaceGet{}));
    auto loc = find_session_loc(ws, sid);
    if (!loc ||
        !is_space_allowed(caller, constraints, loc->tab->space_id.value))
      throw PermissionDenied("permission_denied: " + std::string(action) +
                             " denied outside allowed spaces");
  }
}

// A held terminal needs a row count, the tail of scrollback, and the recent
// command blocks. Only keep one holder RPC outstanding per tool call. The
// screen itself is a snapshot from the daemon's local frame cache.
void Mcp::read_step(uint64_t key, Message previous) {
  auto it = reads.find(key);
  if (it == reads.end())
    return; // Cancelled or disconnected.
  auto &r = it->second;
  McpResponse out;
  try {
    for (;;) {
      if (host_ops.active_caller && !host_ops.active_caller(r.owner, r.caller))
        throw PermissionDenied("permission_denied: inactive terminal reader");
      if (read_now_ms() >= r.deadline)
        throw Problem(ErrorCode::Io, "holder rpc timeout");
      if (auto *err = std::get_if<ErrorResponse>(&previous))
        throw Problem(err->code, err->message);
      if (auto *blocks = std::get_if<TerminalBlocks>(&previous)) {
        if (r.step != TerminalRead::Blocks || blocks->session_id != r.sid)
          throw Problem(ErrorCode::Io, "mismatched terminal block response");
        check_session_access(r.sid, "side2_terminal_read", r.caller,
                             r.constraints);
        auto screen = std::get<TerminalFrame>(call(TerminalAttach{r.sid, {}}));
        Json visible = array(), scroll = array(), commands = array();
        for (const auto &row : screen.changed)
          visible.push_back(row_text(row));
        for (const auto &row : r.scrollback)
          scroll.push_back(row_text(row));
        for (const auto &cmd : blocks->blocks)
          commands.push_back(
              {{"complete", cmd.complete},
               {"exit_code",
                cmd.has_exit_code ? Json(cmd.exit_code) : Json(nullptr)},
               {"row", cmd.command_row_hint}});
        out = response(r.rpc_id, result({{"session_id", r.sid.value},
                                         {"visible_lines", visible},
                                         {"scrollback", scroll},
                                         {"blocks", commands}}));
        break;
      }
      Message next = TerminalScrollbackRead{r.sid, 0, 1};
      if (auto *rows = std::get_if<ScrollbackRows>(&previous)) {
        if (rows->session_id != r.sid ||
            (r.step != TerminalRead::Count && r.step != TerminalRead::History))
          throw Problem(ErrorCode::Io, "mismatched scrollback response");
        if (r.step == TerminalRead::Count) {
          auto start = rows->total > r.rows ? rows->total - r.rows : 0;
          next = TerminalScrollbackRead{r.sid, uint32_t(start), r.rows};
          r.step = TerminalRead::History;
        } else {
          r.scrollback = std::move(rows->rows);
          next = TerminalBlocksRead{r.sid, 64};
          r.step = TerminalRead::Blocks;
        }
      } else if (std::holds_alternative<Ack>(previous) &&
                 r.step == TerminalRead::Start) {
        r.step = TerminalRead::Count;
      } else {
        throw Problem(ErrorCode::Io, "unexpected terminal response");
      }
      if (host_ops.async_terminal_read &&
          host_ops.async_terminal_read(
              next, r.deadline,
              [this, key](Message reply) { read_step(key, std::move(reply)); }))
        return;
      // Only local, in-process terminals take this path.
      previous = call(std::move(next));
    }
  } catch (const std::exception &e) {
    out = tool_error(r.rpc_id, e);
  }
  auto reply = std::move(r.reply);
  reads.erase(it);
  reply(std::move(out));
}

Json Mcp::tool(const std::string &name, const Json &a, SessionId caller_sid,
               const CallerContext &caller, const McpConstraints &constraints) {
  BufferId id{a.value("buffer_id", context.buffer_id.value)};
  if (name == "side2_fleet_status") {
    return fleet_directory_json(caller, constraints);
  }
  if (name == "list_buffers") {
    require_scope(caller, Scope::BufferRead, name);
    return {{"buffers", access("buffers", nullptr)}};
  }
  if (name == "side2_read_buffer") {
    require_scope(caller, Scope::BufferRead, name);
    auto b = std::get<BufferSnapshot>(call(BufferGet{id}));
    uint64_t start = 0, end = 0;
    if (context.buffer_id == id && boundary(b.text, context.selection_start) &&
        boundary(b.text, context.selection_end) &&
        context.selection_start <= context.selection_end) {
      start = context.selection_start;
      end = context.selection_end;
    }
    Json selection = {{"start_byte", start}, {"end_byte", end}};
    if (start == end) {
      start = 0;
      end = b.text.size();
    }
    start = a.value("start_byte", start);
    end = a.value("end_byte", end);
    if (!boundary(b.text, start) || !boundary(b.text, end) || end < start)
      throw Problem(ErrorCode::Invalid, "invalid UTF-8 slice");
    end = std::min<uint64_t>(end, start + 256 * 1024);
    while (!boundary(b.text, end))
      --end;
    return {{"buffer_id", id.value},
            {"path", b.path},
            {"text", b.text.substr(start, end - start)},
            {"slice",
             {{"start_byte", start},
              {"end_byte", end},
              {"total_bytes", b.text.size()}}},
            {"buffer_rev", b.buffer_rev.value},
            {"dirty", b.dirty},
            {"cursor_byte_offset", b.cursor_byte_offset},
            {"selection", selection}};
  }
  if (name == "side2_propose_edit") {
    require_scope(caller, Scope::BufferPropose, name);
    BufferProposeDiff req{
        id, {a.at("base_rev").get<uint64_t>()}, a.at("label"), {}};
    for (auto &h : a.at("hunks"))
      req.hunks.push_back(
          {h.at("start_byte"), h.at("end_byte"), h.at("replacement_utf8")});
    auto p = std::get<ProposalCreated>(call(std::move(req)));
    return {{"proposal_id", p.proposal_id}, {"hunks", p.hunks.size()}};
  }
  if (name == "side2_workspace_context") {
    require_scope(caller, Scope::WorkspaceRead, name);
    std::string path;
    uint64_t cursor = 0;
    if (context.buffer_id.value) {
      auto b = std::get<BufferSnapshot>(call(BufferGet{context.buffer_id}));
      path = b.path;
      cursor = b.cursor_byte_offset;
    }
    return {{"window_id", context.window_id},
            {"focus", context.focus},
            {"buffer_id", context.buffer_id.value},
            {"session_id", context.session_id.value},
            {"path", path},
            {"cursor_byte_offset", cursor},
            {"buffers", access("buffers", nullptr)},
            {"diagnostics", access("diagnostics", nullptr)}};
  }
  if (name == "side2_navigate") {
    require_scope(caller, Scope::BufferWrite, name);
    auto b = std::get<BufferSnapshot>(call(BufferOpen{a.at("path")}));
    auto p = std::get<BufferOffset>(call(
        BufferPosition{b.buffer_id, a.value("line", 1u), a.value("col", 1u)}));
    uint64_t end = a.value("end_byte", p.offset);
    if (!boundary(b.text, end) || end < p.offset)
      throw Problem(ErrorCode::Invalid, "invalid highlight end");
    auto ok = std::get<BufferEditResult>(
        call(BufferEdit{b.buffer_id, p.buffer_rev, 0, 0, "", p.offset}));
    if (!ok.ok)
      throw Problem(ErrorCode::RevisionConflict, "navigation revision changed");
    emit(NavigateEditor{b.buffer_id, p.offset, end});
    return {{"buffer_id", b.buffer_id.value}, {"cursor_byte_offset", p.offset}};
  }
  if (name == "side2_annotate") {
    require_scope(caller, Scope::BufferWrite, name);
    auto b = std::get<BufferSnapshot>(call(BufferGet{id}));
    uint32_t line = a.at("line");
    auto text = a.value("text", std::string());
    if (!line || line > 1 + std::count(b.text.begin(), b.text.end(), '\n') ||
        text.size() > 512)
      throw Problem(ErrorCode::Invalid, "invalid annotation line or note");
    auto &items = notes[id];
    std::erase_if(items, [&](auto &v) { return v.line == line; });
    if (!a.value("clear", false)) {
      if (items.size() >= 256)
        throw Problem(ErrorCode::Limit, "annotation limit");
      items.push_back({line, text});
    }
    emit(annotations(id));
    return {{"count", items.size()}};
  }
  if (name == "side2_list_terminals") {
    require_scope(caller, Scope::TermMeta, name);
    auto list = std::get<TerminalListing>(call(TerminalList{}));
    auto agents = std::get<AgentStatusListing>(call(AgentStatusList{}));
    auto ws = std::get<WorkspaceState>(call(WorkspaceGet{}));
    std::map<SessionId, AgentStatusUpdate> status_map;
    for (const auto &ag : agents.items)
      status_map[ag.session_id] = ag;
    std::map<SpaceId, const SpaceState *> space_map;
    for (const auto &sp : ws.spaces)
      space_map[sp.space_id] = &sp;
    struct TermLoc {
      SpaceId space_id;
      std::string space_name;
      TabId tab_id;
      std::string tab_title;
      std::string pane_name;
      std::string cwd;
      std::string template_name;
    };
    std::map<SessionId, TermLoc> loc_map;
    for (const auto &tab : ws.tabs) {
      auto sp_it = space_map.find(tab.space_id);
      std::string sp_name = sp_it != space_map.end() ? sp_it->second->name : "";
      std::string sp_cwd = sp_it != space_map.end() ? sp_it->second->cwd : "";
      for (const auto &node : tab.nodes) {
        if (!node.is_split && node.kind == PaneKind::Terminal &&
            node.session_id.value) {
          loc_map[node.session_id] = {
              tab.space_id,
              sp_name,
              tab.tab_id,
              tab.title,
              node.pane_name,
              node.keep.cwd.empty() ? sp_cwd : node.keep.cwd,
              node.keep.template_name};
        }
      }
    }
    Json out = array();
    const bool space_constrained = has_space_constraint(caller, constraints);
    uint64_t visible_focused = 0;
    for (const auto &t : list.terminals) {
      if (!is_session_allowed(caller, constraints, t.session_id.value))
        continue;
      auto loc_it = loc_map.find(t.session_id);
      if (space_constrained) {
        if (loc_it == loc_map.end() ||
            !is_space_allowed(caller, constraints,
                              loc_it->second.space_id.value))
          continue;
      }
      if (t.session_id == context.session_id)
        visible_focused = context.session_id.value;
      Json item = {{"session_id", t.session_id.value},
                   {"cols", t.cols},
                   {"rows", t.rows},
                   {"alive", t.alive},
                   {"exit_status", t.exit_status}};
      if (loc_it != loc_map.end()) {
        item["space_id"] = loc_it->second.space_id.value;
        item["space_name"] = loc_it->second.space_name;
        item["tab_id"] = loc_it->second.tab_id.value;
        item["tab_title"] = loc_it->second.tab_title;
        if (!loc_it->second.pane_name.empty())
          item["pane_name"] = loc_it->second.pane_name;
        item["cwd"] = loc_it->second.cwd;
        if (!loc_it->second.template_name.empty())
          item["template"] = loc_it->second.template_name;
      }
      if (auto it = status_map.find(t.session_id); it != status_map.end()) {
        item["agent_status"] = {
            {"state", agent_state_name(it->second.state)},
            {"harness", it->second.harness},
            {"external_session_id", it->second.external_session_id},
            {"source", it->second.source},
            {"detail", it->second.detail}};
      } else {
        item["agent_status"] = {{"state", t.alive ? "unknown" : "exited"},
                                {"harness", ""},
                                {"external_session_id", ""},
                                {"source", ""},
                                {"detail", ""}};
      }
      out.push_back(std::move(item));
    }
    if (!space_constrained && !has_session_constraint(caller, constraints))
      visible_focused = context.session_id.value;
    return {{"focused_session_id", visible_focused},
            {"terminals", std::move(out)}};
  }
  if (name == "side2_terminal_send") {
    require_scope(caller, Scope::TermWrite, name);
    SessionId sid{a.at("session_id").get<uint64_t>()};
    if (!sid.value)
      throw Problem(ErrorCode::Invalid, "missing session_id");
    check_session_access(sid, name, caller, constraints);
    std::string text = a.at("text").get<std::string>();
    if (!valid_utf8(text) || text.size() > 65536)
      throw Problem(ErrorCode::Invalid, "invalid or oversized terminal text");
    bool submit = a.value("submit", false);
    bool safe = a.value("safe", false);
    bool force = a.value("force", false);
    if (safe && !force) {
      auto agents = std::get<AgentStatusListing>(call(AgentStatusList{}));
      AgentState st = AgentState::Unknown;
      for (const auto &ag : agents.items) {
        if (ag.session_id == sid) {
          st = ag.state;
          break;
        }
      }
      if (st == AgentState::Blocked || st == AgentState::Unknown ||
          st == AgentState::Exited) {
        throw Problem(ErrorCode::Invalid,
                      "refusing safe send to session " +
                          std::to_string(sid.value) + " in state " +
                          agent_state_name(st));
      }
    }
    bool append_cr = submit && (text.empty() || text.back() != '\r');
    if (send_input) {
      // Queue per-session so rapid submit=true sends never interleave their
      // body and delayed Enter writes.
      send_input(sid, text, append_cr, 60);
      return {{"session_id", sid.value},
              {"bytes_sent", text.size() + (append_cr ? 1 : 0)},
              {"submitted", submit}};
    }
    std::string payload = text;
    if (append_cr)
      payload.push_back('\r');
    call(TerminalInputBytes{sid, payload});
    return {{"session_id", sid.value},
            {"bytes_sent", payload.size()},
            {"submitted", submit}};
  }
  if (name == "side2_register_session") {
    require_scope(caller, Scope::WorkspaceWrite, name);
    uint64_t default_sid =
        caller_sid.value ? caller_sid.value : context.session_id.value;
    SessionId sid{a.value("session_id", default_sid)};
    if (!sid.value)
      throw Problem(ErrorCode::Invalid, "missing session_id");
    check_session_access(sid, name, caller, constraints);
    call(TerminalSessionRegister{sid, a.at("harness"),
                                 a.at("external_session_id"),
                                 a.value("cwd", std::string())});
    return {{"session_id", sid.value},
            {"harness", a.at("harness")},
            {"external_session_id", a.at("external_session_id")}};
  }
  auto local_label = [&]() -> std::string {
    return host_ops.local_host_label ? host_ops.local_host_label() : "local";
  };
  auto do_create_space = [&](const SpaceCreate &req, bool focus) -> SpaceState {
    if (host_ops.create_space)
      return host_ops.create_space(req, focus);
    auto sp = std::get<SpaceState>(call(req));
    if (focus)
      call(SpaceSelect{sp.space_id});
    return sp;
  };
  auto do_create_tab = [&](const TabCreate &req, bool focus) -> TabState {
    if (host_ops.create_tab)
      return host_ops.create_tab(req, focus);
    return std::get<TabState>(call(req));
  };
  if (name == "side2_list_spaces") {
    require_scope(caller, Scope::WorkspaceRead, name);
    auto ws = std::get<WorkspaceState>(call(WorkspaceGet{}));
    auto list = std::get<TerminalListing>(call(TerminalList{}));
    auto agents = std::get<AgentStatusListing>(call(AgentStatusList{}));
    std::map<SessionId, TerminalSummary> term_map;
    for (const auto &t : list.terminals)
      term_map[t.session_id] = t;
    std::map<SessionId, AgentStatusUpdate> agent_map;
    for (const auto &ag : agents.items)
      agent_map[ag.session_id] = ag;
    std::map<TabId, const TabState *> tab_map;
    for (const auto &t : ws.tabs)
      tab_map[t.tab_id] = &t;

    const bool sess_constrained = has_session_constraint(caller, constraints);
    Json spaces_json = array();
    uint64_t visible_active_space = 0;
    for (const auto &sp : ws.spaces) {
      if (!is_space_allowed(caller, constraints, sp.space_id.value))
        continue;
      if (sp.space_id == ws.active_space_id)
        visible_active_space = ws.active_space_id.value;
      Json tabs_json = array();
      std::set<TabId> seen_tabs;
      auto emit_tab = [&](const TabState &t) {
        Json panes_json = array();
        for (uint32_t i = 0; i < t.nodes.size(); ++i) {
          const auto &n = t.nodes[i];
          if (n.is_split)
            continue;
          if (n.kind == PaneKind::Terminal && sess_constrained &&
              !is_session_allowed(caller, constraints, n.session_id.value))
            continue;
          Json p = {{"leaf_index", i}, {"kind", pane_kind_name(n.kind)}};
          if (n.kind == PaneKind::Terminal) {
            p["session_id"] = n.session_id.value;
            if (!n.pane_name.empty())
              p["pane_name"] = n.pane_name;
            p["cwd"] = n.keep.cwd.empty() ? sp.cwd : n.keep.cwd;
            if (!n.keep.template_name.empty())
              p["template"] = n.keep.template_name;
            if (!n.keep.harness.empty())
              p["harness"] = n.keep.harness;
            if (auto ti = term_map.find(n.session_id); ti != term_map.end()) {
              p["alive"] = ti->second.alive;
              p["exit_status"] = ti->second.exit_status;
            }
            if (auto ai = agent_map.find(n.session_id); ai != agent_map.end()) {
              p["agent_state"] = agent_state_name(ai->second.state);
              if (!ai->second.harness.empty())
                p["harness"] = ai->second.harness;
            }
          } else if (n.kind == PaneKind::Editor) {
            p["buffer_id"] = n.buffer_id.value;
          } else {
            p["pane_name"] = n.pane_name;
          }
          panes_json.push_back(std::move(p));
        }
        tabs_json.push_back({{"tab_id", t.tab_id.value},
                             {"title", t.title},
                             {"pinned", t.pinned},
                             {"active_leaf", t.active_leaf},
                             {"active_shell_index", t.active_leaf},
                             {"shells", panes_json},
                             {"panes", std::move(panes_json)}});
      };
      for (const auto &tid : sp.tab_order) {
        if (auto it = tab_map.find(tid); it != tab_map.end()) {
          seen_tabs.insert(tid);
          emit_tab(*it->second);
        }
      }
      for (const auto &t : ws.tabs) {
        if (t.space_id == sp.space_id && !seen_tabs.contains(t.tab_id))
          emit_tab(t);
      }
      spaces_json.push_back({{"space_id", sp.space_id.value},
                             {"name", sp.name},
                             {"cwd", sp.cwd},
                             {"active_tab_id", sp.active_tab_id.value},
                             {"tabs", std::move(tabs_json)}});
    }

    Json fleet_json = array();
    if (host_ops.list_fleet_peers && has_scopes(caller, Scope::FleetRead)) {
      for (const auto &fp : host_ops.list_fleet_peers().peers) {
        if (!is_host_allowed(caller, constraints, fp.id, fp.label))
          continue;
        fleet_json.push_back({{"id", fp.id},
                              {"label", fp.label},
                              {"state", fleet_state_name(fp.state)},
                              {"rtt_ms", fp.rtt_ms},
                              {"transport", fp.transport},
                              {"active_target", fp.active_target}});
      }
    }
    uint64_t visible_focused =
        (!sess_constrained ||
         is_session_allowed(caller, constraints, context.session_id.value))
            ? context.session_id.value
            : 0;
    return {{"host", local_label()},
            {"active_space_id", visible_active_space},
            {"caller_session_id", caller_sid.value},
            {"focused_session_id", visible_focused},
            {"spaces", std::move(spaces_json)},
            {"fleet_hosts", std::move(fleet_json)}};
  }
  if (name == "side2_create_space") {
    require_scope(caller, Scope::WorkspaceWrite, name);
    if (has_space_constraint(caller, constraints))
      throw PermissionDenied(
          "permission_denied: side2_create_space denied for space-constrained caller");
    std::string sp_name = trim_str(a.at("name").get<std::string>());
    if (sp_name.empty() || sp_name.size() > 128 || !valid_utf8(sp_name))
      throw Problem(ErrorCode::Invalid,
                    "name must be 1..128 UTF-8 bytes after trimming");
    std::string cwd = validate_dir_cwd(a.value("cwd", std::string()), "");
    bool focus = a.value("focus", false);
    bool has_argv = a.contains("argv") && !a["argv"].is_null();
    bool has_cmd = a.contains("command") && !a["command"].is_null() &&
                   !a["command"].get<std::string>().empty();
    std::string tpl = a.value("template", std::string(has_argv || has_cmd ? "" : "shell"));
    bool make_tab = has_argv || has_cmd || (tpl != "none");
    if (make_tab)
      require_scope(caller, Scope::TermLifecycle, name);

    std::optional<PreparedPane> pane;
    if (make_tab) {
      Json pane_args = a;
      pane_args["cwd"] = cwd;
      if (!has_argv && !has_cmd)
        pane_args["template"] = tpl;
      pane = prepare_pane(pane_args, cwd, call);
    }
    try {
      auto sp = do_create_space(SpaceCreate{sp_name, cwd, {}, ""}, focus);
      Json out = {{"host", local_label()},
                  {"space_id", sp.space_id.value},
                  {"name", sp.name},
                  {"cwd", sp.cwd},
                  {"focused", focus}};
      if (pane) {
        std::string title = trim_str(a.value("title", std::string()));
        if (title.empty())
          title = pane->default_title;
        if (title.size() > 256 || !valid_utf8(title))
          throw Problem(ErrorCode::Invalid, "invalid tab title");
        std::vector<Label> labels;
        if (!pane->template_name.empty())
          labels.push_back({"template", pane->template_name});
        auto tab = do_create_tab(
            TabCreate{sp.space_id, title, false, {pane->node}, labels, ""},
            focus);
        out["tab_id"] = tab.tab_id.value;
        out["leaf_index"] = 0;
        out["title"] = tab.title;
        out["session_id"] = pane->node.session_id.value;
      }
      return out;
    } catch (...) {
      if (pane && pane->node.kind == PaneKind::Terminal)
        close_terminal_quiet(call, pane->node.session_id);
      throw;
    }
  }
  if (name == "side2_create_tab") {
    require_scope(caller, Scope::WorkspaceWrite, name);
    bool req_path = a.contains("path") && !a["path"].is_null() &&
                    !a["path"].get<std::string>().empty();
    std::string req_kind = a.value("kind", std::string(req_path ? "editor" : "terminal"));
    if (req_kind == "editor")
      require_scope(caller, Scope::BufferWrite, name);
    else
      require_scope(caller, Scope::TermLifecycle, name);
    auto ws = std::get<WorkspaceState>(call(WorkspaceGet{}));
    bool focus = a.value("focus", false);
    SpaceId target_space{};
    std::string target_space_name;
    std::string fallback_cwd;

    if (a.contains("space_id") && !a["space_id"].is_null()) {
      target_space = SpaceId{a.at("space_id").get<uint64_t>()};
      const auto *sp = find_space(ws, target_space);
      if (!sp)
        throw Problem(ErrorCode::Missing, "unknown space_id");
      if (!is_space_allowed(caller, constraints, target_space.value))
        throw PermissionDenied("permission_denied: space_id not allowed");
      target_space_name = sp->name;
      fallback_cwd = sp->cwd;
    } else if (a.contains("space_name") && !a["space_name"].is_null() &&
               !a["space_name"].get<std::string>().empty()) {
      auto sname = a.at("space_name").get<std::string>();
      const auto *sp = find_space_by_name(ws, sname);
      if (!sp)
        throw Problem(ErrorCode::Missing, "unknown space_name: " + sname);
      if (!is_space_allowed(caller, constraints, sp->space_id.value))
        throw PermissionDenied("permission_denied: space not allowed");
      target_space = sp->space_id;
      target_space_name = sp->name;
      fallback_cwd = sp->cwd;
    } else {
      if (auto loc = find_session_loc(ws, caller_sid)) {
        target_space = loc->tab->space_id;
        const auto &leaf = loc->tab->nodes[loc->leaf_index];
        if (!leaf.keep.cwd.empty())
          fallback_cwd = leaf.keep.cwd;
      }
      if (!target_space.value) {
        if (ws.active_space_id.value)
          target_space = ws.active_space_id;
        else if (!ws.spaces.empty())
          target_space = ws.spaces.front().space_id;
      }
      if (target_space.value) {
        if (!is_space_allowed(caller, constraints, target_space.value))
          throw PermissionDenied("permission_denied: target space not allowed");
        if (const auto *sp = find_space(ws, target_space)) {
          target_space_name = sp->name;
          if (fallback_cwd.empty())
            fallback_cwd = sp->cwd;
        }
      } else {
        if (has_space_constraint(caller, constraints))
          throw PermissionDenied(
              "permission_denied: cannot create default space under space constraint");
        std::string init_cwd =
            validate_dir_cwd(a.value("cwd", std::string()), "");
        auto sp = do_create_space(SpaceCreate{"default", init_cwd, {}, ""},
                                  focus);
        target_space = sp.space_id;
        target_space_name = sp.name;
        fallback_cwd = sp.cwd;
      }
    }

    auto pane = prepare_pane(a, fallback_cwd, call);
    try {
      std::string title = trim_str(a.value("title", std::string()));
      if (title.empty())
        title = pane.default_title;
      if (title.size() > 256 || !valid_utf8(title))
        throw Problem(ErrorCode::Invalid, "invalid tab title");
      std::vector<Label> labels;
      if (!pane.template_name.empty())
        labels.push_back({"template", pane.template_name});
      auto tab = do_create_tab(
          TabCreate{target_space, title, false, {pane.node}, labels, ""}, focus);
      Json out = {{"host", local_label()},
                  {"space_id", target_space.value},
                  {"space_name", target_space_name},
                  {"tab_id", tab.tab_id.value},
                  {"leaf_index", 0},
                  {"kind", pane.kind_name},
                  {"title", tab.title},
                  {"cwd", pane.resolved_cwd},
                  {"focused", focus}};
      if (pane.node.kind == PaneKind::Terminal)
        out["session_id"] = pane.node.session_id.value;
      else if (pane.node.kind == PaneKind::Editor) {
        out["buffer_id"] = pane.node.buffer_id.value;
        out["path"] = pane.path;
      }
      return out;
    } catch (...) {
      if (pane.node.kind == PaneKind::Terminal)
        close_terminal_quiet(call, pane.node.session_id);
      throw;
    }
  }
  if (name == "side2_add_shell" || name == "side2_split_pane") {
    const bool is_split_alias = (name == "side2_split_pane");
    require_scope(caller, Scope::WorkspaceWrite, name);
    bool req_path = a.contains("path") && !a["path"].is_null() &&
                    !a["path"].get<std::string>().empty();
    std::string req_kind =
        is_split_alias
            ? a.value("kind", std::string(req_path ? "editor" : "terminal"))
            : "terminal";
    if (req_kind == "editor")
      require_scope(caller, Scope::BufferWrite, name);
    else
      require_scope(caller, Scope::TermLifecycle, name);
    auto ws = std::get<WorkspaceState>(call(WorkspaceGet{}));
    bool focus = a.value("focus", false);
    const TabState *tab = nullptr;
    uint32_t target_idx = 0;

    if (a.contains("tab_id") && !a["tab_id"].is_null()) {
      TabId tid{a.at("tab_id").get<uint64_t>()};
      tab = find_tab(ws, tid);
      if (!tab)
        throw Problem(ErrorCode::Missing, "unknown tab_id");
      if (a.contains("leaf_index") && !a["leaf_index"].is_null())
        target_idx = a.at("leaf_index").get<uint32_t>();
      else
        target_idx = tab->active_leaf;
    } else if (a.contains("session_id") && !a["session_id"].is_null()) {
      SessionId sid{a.at("session_id").get<uint64_t>()};
      if (!is_session_allowed(caller, constraints, sid.value))
        throw PermissionDenied("permission_denied: session_id not allowed");
      auto loc = find_session_loc(ws, sid);
      if (!loc)
        throw Problem(ErrorCode::Missing, "unknown terminal session_id in tabs");
      tab = loc->tab;
      target_idx = loc->leaf_index;
    } else if (auto loc = find_session_loc(ws, caller_sid)) {
      tab = loc->tab;
      target_idx = loc->leaf_index;
    } else {
      const SpaceState *sp = find_space(ws, ws.active_space_id);
      if (!sp && !ws.spaces.empty())
        sp = &ws.spaces.front();
      if (sp) {
        if (sp->active_tab_id.value)
          tab = find_tab(ws, sp->active_tab_id);
        if (!tab && !sp->tab_order.empty())
          tab = find_tab(ws, sp->tab_order.front());
      }
      if (!tab && !ws.tabs.empty())
        tab = &ws.tabs.front();
      if (!tab)
        throw Problem(ErrorCode::Missing, "no tab available to add shell");
      target_idx = tab->active_leaf;
    }

    if (!is_space_allowed(caller, constraints, tab->space_id.value))
      throw PermissionDenied("permission_denied: target tab space not allowed");

    TabState flat = *tab;
    flatten_tab_nodes(flat);
    if (flat.nodes.size() >= 64)
      throw Problem(ErrorCode::Limit, "tab shell limit reached");

    std::string fallback_cwd;
    if (target_idx < flat.nodes.size())
      fallback_cwd = flat.nodes[target_idx].keep.cwd;
    else if (!flat.nodes.empty())
      fallback_cwd = flat.nodes[flat.active_leaf].keep.cwd;
    if (fallback_cwd.empty()) {
      if (const auto *sp = find_space(ws, flat.space_id))
        fallback_cwd = sp->cwd;
    }

    std::string pane_name = trim_str(a.value("name", std::string()));
    if (pane_name.empty())
      pane_name = trim_str(a.value("title", std::string()));
    if (pane_name.size() > 256 || !valid_utf8(pane_name))
      throw Problem(ErrorCode::Invalid, "invalid shell name");

    auto pane = prepare_pane(a, fallback_cwd, call);
    pane.node.pane_name = pane_name;
    try {
      flat.nodes.push_back(pane.node);
      uint32_t new_idx = uint32_t(flat.nodes.size() - 1);
      uint32_t new_active = is_split_alias
                                ? (focus ? new_idx : flat.active_leaf)
                                : new_idx;
      auto updated = std::get<TabState>(call(
          TabUpdateIfRevision{ws.workspace_rev,
              TabUpdate{flat.tab_id, flat.title, flat.pinned, new_active,
                        std::move(flat.nodes), flat.labels, flat.meta_json}}));
      if (focus)
        call(TabSelect{updated.space_id, updated.tab_id});

      Json out = {{"host", local_label()},
                  {"space_id", updated.space_id.value},
                  {"tab_id", updated.tab_id.value},
                  {"leaf_index", new_idx},
                  {"shell_index", new_idx},
                  {"active_leaf", updated.active_leaf},
                  {"pane_name", pane_name},
                  {"kind", pane.kind_name},
                  {"cwd", pane.resolved_cwd},
                  {"focused", focus}};
      if (is_split_alias) {
        std::string dir = lower_str(a.value("direction", std::string("right")));
        out["direction"] = (dir == "down" || dir == "horizontal") ? "down" : "right";
        out["ratio"] = a.value("ratio", 0.5);
      }
      if (pane.node.kind == PaneKind::Terminal)
        out["session_id"] = pane.node.session_id.value;
      else if (pane.node.kind == PaneKind::Editor) {
        out["buffer_id"] = pane.node.buffer_id.value;
        out["path"] = pane.path;
      }
      return out;
    } catch (...) {
      if (pane.node.kind == PaneKind::Terminal)
        close_terminal_quiet(call, pane.node.session_id);
      throw;
    }
  }
  if (name == "side2_close_tab") {
    require_scope(caller, Scope::WorkspaceWrite, name);
    TabId tid{a.at("tab_id").get<uint64_t>()};
    if (!tid.value)
      throw Problem(ErrorCode::Invalid, "missing tab_id");
    bool terminate = a.value("terminate_terminals", true);
    auto ws = std::get<WorkspaceState>(call(WorkspaceGet{}));
    const auto *tab = find_tab(ws, tid);
    if (!tab)
      throw Problem(ErrorCode::Missing, "unknown tab_id");
    SpaceId sid = tab->space_id;
    if (!is_space_allowed(caller, constraints, sid.value))
      throw PermissionDenied("permission_denied: tab space not allowed");
    std::vector<SessionId> term_sids;
    for (const auto &n : tab->nodes)
      if (!n.is_split && n.kind == PaneKind::Terminal && n.session_id.value)
        term_sids.push_back(n.session_id);
    if (terminate && !term_sids.empty())
      require_scope(caller, Scope::TermLifecycle, name);
    for (auto tsid : term_sids)
      if (!is_session_allowed(caller, constraints, tsid.value))
        throw PermissionDenied("permission_denied: tab contains disallowed session");
    call(TabClose{tid});
    Json closed = array();
    if (terminate) {
      for (auto tsid : term_sids) {
        close_terminal_quiet(call, tsid);
        closed.push_back(tsid.value);
      }
    }
    return {{"host", local_label()},
            {"tab_id", tid.value},
            {"space_id", sid.value},
            {"closed_sessions", std::move(closed)}};
  }
  if (name == "side2_close_pane") {
    require_scope(caller, Scope::WorkspaceWrite, name);
    bool has_sid = a.contains("session_id") && !a["session_id"].is_null();
    bool has_tid = a.contains("tab_id") && !a["tab_id"].is_null();
    if (!has_sid && !has_tid)
      throw Problem(ErrorCode::Invalid,
                    "side2_close_pane requires session_id or tab_id");
    bool terminate = a.value("terminate_terminal", true);
    auto ws = std::get<WorkspaceState>(call(WorkspaceGet{}));
    const TabState *tab = nullptr;
    uint32_t idx = 0;
    if (has_sid) {
      auto loc = find_session_loc(ws, SessionId{a.at("session_id").get<uint64_t>()});
      if (!loc)
        throw Problem(ErrorCode::Missing, "unknown terminal session_id in tabs");
      tab = loc->tab;
      idx = loc->leaf_index;
    } else {
      tab = find_tab(ws, TabId{a.at("tab_id").get<uint64_t>()});
      if (!tab)
        throw Problem(ErrorCode::Missing, "unknown tab_id");
      if (a.contains("leaf_index") && !a["leaf_index"].is_null())
        idx = a.at("leaf_index").get<uint32_t>();
      else
        idx = tab->active_leaf;
    }
    if (idx >= tab->nodes.size() || tab->nodes[idx].is_split)
      throw Problem(ErrorCode::Invalid,
                    "target pane does not refer to a leaf pane");
    SessionId closed_sid = tab->nodes[idx].kind == PaneKind::Terminal
                               ? tab->nodes[idx].session_id
                               : SessionId{};
    SpaceId space_id = tab->space_id;
    TabId tab_id = tab->tab_id;
    if (!is_space_allowed(caller, constraints, space_id.value))
      throw PermissionDenied("permission_denied: pane space not allowed");
    if (closed_sid.value) {
      if (!is_session_allowed(caller, constraints, closed_sid.value))
        throw PermissionDenied("permission_denied: pane session not allowed");
      if (terminate)
        require_scope(caller, Scope::TermLifecycle, name);
    }
    TabState flat = *tab;
    flatten_tab_nodes(flat);
    uint32_t erase_idx = idx;
    if (has_sid) {
      erase_idx = UINT32_MAX;
      for (uint32_t i = 0; i < flat.nodes.size(); ++i) {
        if (flat.nodes[i].kind == PaneKind::Terminal &&
            flat.nodes[i].session_id == closed_sid) {
          erase_idx = i;
          break;
        }
      }
      if (erase_idx == UINT32_MAX)
        throw Problem(ErrorCode::Missing, "unknown terminal session_id in tab");
    } else if (erase_idx >= flat.nodes.size()) {
      throw Problem(ErrorCode::Invalid,
                    "target pane does not refer to a valid shell");
    }
    flat.nodes.erase(flat.nodes.begin() + ptrdiff_t(erase_idx));
    if (flat.nodes.empty()) {
      call(TabCloseIfRevision{ws.workspace_rev, tab_id});
      if (terminate && closed_sid.value)
        close_terminal_quiet(call, closed_sid);
      return {{"host", local_label()},
              {"space_id", space_id.value},
              {"tab_id", tab_id.value},
              {"closed_tab", true},
              {"closed_leaf_index", erase_idx},
              {"closed_session_id", closed_sid.value},
              {"remaining_leaves", 0}};
    }
    uint32_t next_leaf = flat.active_leaf;
    if (next_leaf > erase_idx)
      --next_leaf;
    else if (next_leaf >= flat.nodes.size())
      next_leaf = uint32_t(flat.nodes.size() - 1);
    uint32_t remaining = uint32_t(flat.nodes.size());
    call(TabUpdateIfRevision{ws.workspace_rev,
        TabUpdate{tab_id, flat.title, flat.pinned, next_leaf,
                  std::move(flat.nodes), flat.labels, flat.meta_json}});
    if (terminate && closed_sid.value)
      close_terminal_quiet(call, closed_sid);
    return {{"host", local_label()},
            {"space_id", space_id.value},
            {"tab_id", tab_id.value},
            {"closed_tab", false},
            {"closed_leaf_index", erase_idx},
            {"closed_session_id", closed_sid.value},
            {"remaining_leaves", remaining}};
  }
  if (name == "side2_rename_terminal") {
    require_scope(caller, Scope::WorkspaceWrite, name);
    uint64_t sid = a.at("session_id").get<uint64_t>();
    std::string new_name = trim_str(a.value("name", std::string()));
    if (!sid)
      throw Problem(ErrorCode::Invalid, "session_id must be positive");
    check_session_access(SessionId{sid}, name, caller, constraints);
    if (new_name.size() > 256 || !valid_utf8(new_name))
      throw Problem(ErrorCode::Invalid, "invalid terminal name");
    call(TerminalRename{SessionId{sid}, new_name});
    return {{"host", local_label()},
            {"session_id", sid},
            {"name", new_name}};
  }
  throw Problem(ErrorCode::Missing, "unknown tool: " + name);
}
void Mcp::finish(uint64_t id, std::string status, int32_t option_index,
                 std::vector<PromptQuestionResult> answers,
                 const std::string &request) {
  auto p = std::move(pending.at(id));
  pending.erase(id);
  PromptV2Result r{id, p.prompt.prompt_epoch, std::move(status), option_index,
                   std::move(answers)};
  answered[id] = {r, request, p.prompt.session_id};
  if (answered.size() > 1024)
    answered.erase(answered.begin());
  emit(r);
  auto data = prompt_json(p.prompt);
  data["status"] = r.status;
  data["option_index"] = r.option_index;
  Json ans_arr = array();
  for (const auto &qr : r.answers)
    ans_arr.push_back(prompt_question_result_json(qr));
  data["answers"] = std::move(ans_arr);
  if (!r.answers.empty()) {
    data["selected_indices"] = r.answers[0].selected_indices;
    data["selected_labels"] = r.answers[0].selected_labels;
    data["custom_text"] = r.answers[0].custom_text;
    if (r.status == "answered") {
      if (r.answers.size() == 1) {
        data["answer"] = r.answers[0].answer;
      } else {
        std::string combined;
        for (size_t i = 0; i < r.answers.size(); ++i) {
          if (i > 0)
            combined += "\n";
          combined += r.answers[i].id + ": " + r.answers[i].answer;
        }
        data["answer"] = std::move(combined);
      }
    }
  } else {
    data["selected_indices"] = array();
    data["selected_labels"] = array();
    data["custom_text"] = "";
  }
  p.reply(response(p.rpc_id, result(data, r.status != "answered")));
}
SessionId Mcp::prompt_session(uint64_t id, uint64_t prompt_epoch) const {
  if (auto it = pending.find(id); it != pending.end() &&
      it->second.prompt.prompt_epoch == prompt_epoch)
    return it->second.prompt.session_id;
  if (auto it = answered.find(id); it != answered.end() &&
      it->second.result.prompt_epoch == prompt_epoch)
    return it->second.session_id;
  return {};
}

PromptResult Mcp::answer(const PromptAnswer &a) {
  return downgrade_result_v1(answer_v2(upgrade_answer_v1(a)));
}

PromptV2Result Mcp::answer_v2(const PromptV2Answer &a) {
  if (!valid_prompt_str(a.request_id, 1, 128))
    throw Problem(ErrorCode::Invalid, "invalid answer request_id");
  if (auto i = answered.find(a.prompt_id);
      i != answered.end() && i->second.result.prompt_epoch == a.prompt_epoch &&
      i->second.request == a.request_id)
    return i->second.result;
  auto it = pending.find(a.prompt_id);
  if (it == pending.end() || it->second.prompt.prompt_epoch != a.prompt_epoch)
    return {a.prompt_id, a.prompt_epoch, "already_resolved", -1, {}};
  if (a.cancel) {
    finish(a.prompt_id, "cancelled", -1, {}, a.request_id);
    return answered.at(a.prompt_id).result;
  }
  const auto &qs = it->second.prompt.questions;
  const size_t n = qs.size();
  if (a.answers.size() != n)
    throw Problem(ErrorCode::Invalid, "answer count does not match questions");
  std::vector<const PromptQuestionAnswer *> matched(n, nullptr);
  for (const auto &qa : a.answers) {
    size_t target = n;
    if (!qa.id.empty()) {
      for (size_t i = 0; i < n; ++i) {
        if (qs[i].id == qa.id) {
          target = i;
          break;
        }
      }
      if (target == n)
        throw Problem(ErrorCode::Invalid, "unknown question id");
      if (qa.question_index != 0 && qa.question_index != target)
        throw Problem(ErrorCode::Invalid,
                      "question_index does not match question id");
    } else {
      if (qa.question_index >= n)
        throw Problem(ErrorCode::Invalid, "invalid question_index");
      target = qa.question_index;
    }
    if (matched[target] != nullptr)
      throw Problem(ErrorCode::Invalid, "duplicate answer for question");
    matched[target] = &qa;
  }
  std::vector<PromptQuestionResult> results;
  results.reserve(n);
  for (size_t idx = 0; idx < n; ++idx) {
    const auto &q = qs[idx];
    const auto &qa = *matched[idx];
    if (!valid_prompt_str(qa.custom_text, 0, 4096))
      throw Problem(ErrorCode::Invalid, "invalid custom_text");
    if (!qa.custom_text.empty() && !q.allow_custom)
      throw Problem(ErrorCode::Invalid,
                    "custom text is not allowed for this question");
    std::vector<int32_t> sel = qa.selected_indices;
    if (sel.empty() && qa.option_index >= 0)
      sel.push_back(qa.option_index);
    else if (sel.empty() && qa.option_index < -1)
      throw Problem(ErrorCode::Invalid, "invalid option index");
    for (int32_t oi : sel) {
      if (oi < 0 || size_t(oi) >= q.options.size())
        throw Problem(ErrorCode::Invalid, "invalid option index");
    }
    std::sort(sel.begin(), sel.end());
    sel.erase(std::unique(sel.begin(), sel.end()), sel.end());
    if (!q.multi_select && sel.size() > 1)
      throw Problem(ErrorCode::Invalid,
                    "multiple selections not allowed for single-select question");
    if (sel.empty() && qa.custom_text.empty())
      throw Problem(ErrorCode::Invalid,
                    "answer requires a selection or custom text");
    PromptQuestionResult qr;
    qr.id = q.id;
    qr.question_index = uint32_t(idx);
    qr.option_index = sel.empty() ? -1 : sel.front();
    qr.selected_indices = sel;
    std::string joined;
    for (size_t i = 0; i < sel.size(); ++i) {
      const auto &lbl = q.options[size_t(sel[i])].label;
      qr.selected_labels.push_back(lbl);
      if (i > 0)
        joined += ", ";
      joined += lbl;
    }
    qr.custom_text = qa.custom_text;
    if (!joined.empty() && !qr.custom_text.empty())
      qr.answer = joined + ": " + qr.custom_text;
    else if (!joined.empty())
      qr.answer = std::move(joined);
    else
      qr.answer = qr.custom_text;
    results.push_back(std::move(qr));
  }
  int32_t top_opt = results.empty() ? -1 : results[0].option_index;
  finish(a.prompt_id, "answered", top_opt, std::move(results), a.request_id);
  return answered.at(a.prompt_id).result;
}
void Mcp::disconnected(uint64_t owner) {
  std::erase_if(reads,
                [owner](const auto &p) { return p.second.owner == owner; });
  std::vector<uint64_t> ids;
  for (auto &[id, p] : pending)
    if (p.owner == owner)
      ids.push_back(id);
  for (auto id : ids)
    finish(id, "disconnected", -1, {}, "");
}
void Mcp::event(const Message &) {}
void Mcp::rpc(uint64_t owner, SessionId caller_sid, const std::string &wire,
              Reply reply) {
  CallerContext default_caller;
  default_caller.scopes = default_scopes_from_env("SIDE2_MCP_DEFAULT_SCOPES");
  rpc(owner, caller_sid, default_caller, wire, std::move(reply));
}
void Mcp::rpc(uint64_t owner, SessionId caller_sid, const CallerContext &caller,
              const std::string &wire, Reply reply,
              const McpConstraints &constraints) {
  Json id = nullptr;
  bool tool_call = false;
  try {
    auto j = Json::parse(wire);
    if (!j.is_object() || j.value("jsonrpc", "") != "2.0" ||
        !j.contains("method")) {
      reply(response(id, {{"code", -32600}, {"message", "Invalid Request"}},
                     true));
      return;
    }
    auto method = j.at("method").get<std::string>();
    auto params = j.value("params", object());
    if (!j.contains("id")) {
      if (method == "notifications/cancelled" && params.contains("requestId")) {
        // Retire the bridge's in-flight request even when no holder reply
        // has arrived yet. A late reply finds no corresponding read.
        for (auto it = reads.begin(); it != reads.end(); ++it) {
          if (it->second.owner == owner &&
              it->second.rpc_id == params["requestId"]) {
            auto cancelled = std::move(it->second);
            reads.erase(it);
            cancelled.reply(
                response(cancelled.rpc_id,
                         result({{"error", "cancelled"},
                                 {"message", "terminal read cancelled"}},
                                true)));
            break;
          }
        }
        for (auto &[key, p] : pending)
          if (p.owner == owner && p.rpc_id == params["requestId"]) {
            finish(key, "cancelled", -1, {}, "");
            break;
          }
      }
      reply(Ack{});
      return;
    }
    id = j.at("id");
    Json data;
    if (method == "initialize") {
      auto version = params.value("protocolVersion", "2025-06-18");
      if (version != "2024-11-05" && version != "2025-03-26" &&
          version != "2025-06-18")
        version = "2025-06-18";
      data = {{"protocolVersion", version},
              {"serverInfo", {{"name", "side2d"}, {"version", "1"}}},
              {"capabilities",
               {{"tools", {{"listChanged", true}}}, {"resources", object()}}}};
    } else if (method == "ping")
      data = object();
    else if (method == "tools/list")
      data = {{"tools", tools()}};
    else if (method == "resources/list")
      data = {{"resources", resources()}};
    else if (method == "resources/read") {
      auto uri = params.at("uri").get<std::string>();
      if (uri == "side2://workspace/buffers") {
        const auto local = host_ops.local_host_label ? host_ops.local_host_label() : "local";
        if (!is_host_allowed(caller, constraints, local) || caller.resource_scoped())
          throw PermissionDenied("permission_denied: workspace buffers outside grant");
        require_scope(caller, Scope::BufferRead, uri);
        Json body = {{"buffers", access("buffers", nullptr)}};
        data = {{"contents",
                 Json::array({{{"uri", uri},
                               {"mimeType", "application/json"},
                               {"text", body.dump()}}})}};
      } else if (uri == "side2://fleet/mcp-directory") {
        auto dir = fleet_directory_json(caller, constraints);
        data = {{"contents",
                 Json::array({{{"uri", uri},
                               {"mimeType", "application/json"},
                               {"text", dir.dump()}}})}};
      } else {
        throw Problem(ErrorCode::Missing, "unknown resource: " + uri);
      }
    } else if (method == "tools/call") {
      tool_call = true;
      auto name = params.at("name").get<std::string>();
      auto args = params.value("arguments", object());
      if (args.is_object() && args.contains("host") && !args["host"].is_null()) {
        if (!args["host"].is_string())
          throw Problem(ErrorCode::Invalid, "host must be a string");
        std::string host = trim_str(args["host"].get<std::string>());
        if (!host.empty()) {
          if (!is_fleet_routable(name))
            throw Problem(ErrorCode::Invalid,
                          "host routing is not supported for " + name);
          bool is_local =
              host_ops.is_local_host ? host_ops.is_local_host(host)
                                     : (lower_str(host) == "local" ||
                                        lower_str(host) == "localhost");
          if (!is_local) {
            require_scope(caller, Scope::FleetRoute, name);
            if (has_session_constraint(caller, constraints) ||
                has_space_constraint(caller, constraints))
              throw PermissionDenied("permission_denied: resource-scoped credentials are local only");
            require_scope(caller, required_scope_for_routed_tool(name), name);
            if (!is_host_allowed(caller, constraints, host))
              throw PermissionDenied("permission_denied: host '" + host +
                                     "' not allowed");
            if (!host_ops.call_fleet_peer)
              throw Problem(ErrorCode::Io, "fleet routing unavailable");
            Json fwd_args = args;
            fwd_args.erase("host");
            Json fwd_req = {
                {"jsonrpc", "2.0"},
                {"id", 1},
                {"method", "tools/call"},
                {"params", {{"name", name}, {"arguments", std::move(fwd_args)}}}};
            auto peer_ref = std::make_shared<std::string>(host);
            auto on_reply = [id, reply, peer_ref](Message msg) {
              if (auto *mr = std::get_if<McpResponse>(&msg)) {
                try {
                  auto parsed = Json::parse(mr->json);
                  parsed["id"] = id;
                  if (parsed.contains("result") && parsed["result"].is_object()) {
                    auto &res = parsed["result"];
                    if (res.contains("structuredContent") &&
                        res["structuredContent"].is_object()) {
                      res["structuredContent"]["host"] = *peer_ref;
                      if (res.contains("content") && res["content"].is_array() &&
                          !res["content"].empty() &&
                          res["content"][0].is_object() &&
                          res["content"][0].value("type", "") == "text") {
                        res["content"][0]["text"] =
                            res["structuredContent"].dump();
                      }
                    }
                  }
                  reply(McpResponse{parsed.dump()});
                } catch (const std::exception &e) {
                  reply(response(
                      id,
                      result({{"error", "fleet_error"},
                              {"host", *peer_ref},
                              {"message",
                               std::string("malformed peer MCP response: ") +
                                   e.what()}},
                             true)));
                }
                return;
              }
              if (auto *err = std::get_if<ErrorResponse>(&msg)) {
                reply(response(id,
                               result({{"error", "fleet_error"},
                                       {"host", *peer_ref},
                                       {"message", err->message}},
                                      true)));
                return;
              }
              reply(response(
                  id, result({{"error", "fleet_error"},
                              {"host", *peer_ref},
                              {"message", "unexpected peer response"}},
                             true)));
            };
            std::string resolved = host_ops.call_fleet_peer(
                host, McpRequest{fwd_req.dump()}, std::move(on_reply));
            *peer_ref = std::move(resolved);
            return;
          }
        }
      }
      const auto local = host_ops.local_host_label ? host_ops.local_host_label() : "local";
      if (name != "side2_fleet_status" && !is_host_allowed(caller, constraints, local))
        throw PermissionDenied("permission_denied: local host outside grant");
      if (name == "side2_ask_user") {
        if (!has_scopes(caller, Scope::PromptRead) &&
            !has_scopes(caller, Scope::PromptAnswer) &&
            !has_scopes(caller, Scope::TermWrite))
          throw PermissionDenied(
              "permission_denied: side2_ask_user requires prompt:read, "
              "prompt:answer, or term:write");
        if (!args.is_object())
          throw Problem(ErrorCode::Invalid, "arguments must be an object");
        if (pending.size() >= 64)
          throw Problem(ErrorCode::Invalid, "too many pending prompts");
        std::string title = opt_prompt_str(args, "title", 160);
        bool has_question =
            args.contains("question") && !args["question"].is_null();
        bool has_questions =
            args.contains("questions") && !args["questions"].is_null();
        if (has_question == has_questions)
          throw Problem(ErrorCode::Invalid,
                        "provide either 'question' or 'questions'");
        std::vector<PromptQuestionSpec> questions;
        if (has_question) {
          questions.push_back(parse_prompt_question(args, 0));
        } else {
          if ((args.contains("options") && !args["options"].is_null()) ||
              (args.contains("multi_select") &&
               !args["multi_select"].is_null()) ||
              (args.contains("allow_custom") &&
               !args["allow_custom"].is_null()) ||
              (args.contains("custom_placeholder") &&
               !args["custom_placeholder"].is_null()))
            throw Problem(
                ErrorCode::Invalid,
                "cannot mix top-level single-question fields with 'questions'");
          const auto &qarr = args.at("questions");
          if (!qarr.is_array() || qarr.empty() || qarr.size() > 8)
            throw Problem(ErrorCode::Invalid,
                          "questions must be an array of 1..8 items");
          questions.reserve(qarr.size());
          std::set<std::string> seen_ids;
          for (size_t i = 0; i < qarr.size(); ++i) {
            auto q = parse_prompt_question(qarr[i], i);
            if (!seen_ids.insert(q.id).second)
              throw Problem(ErrorCode::Invalid,
                            "duplicate question id: " + q.id);
            questions.push_back(std::move(q));
          }
        }
        uint64_t default_sid =
            caller_sid.value ? caller_sid.value : context.session_id.value;
        SessionId sid{args.value("session_id", default_sid)};
        if (!sid.value && (has_session_constraint(caller, constraints) ||
                           has_space_constraint(caller, constraints)))
          throw PermissionDenied("permission_denied: prompt requires an authorized session");
        if (sid.value) {
          if (!is_session_allowed(caller, constraints, sid.value))
            throw PermissionDenied(
                "permission_denied: side2_ask_user denied for session " +
                std::to_string(sid.value));
          if (has_space_constraint(caller, constraints)) {
            auto ws = std::get<WorkspaceState>(call(WorkspaceGet{}));
            auto loc = find_session_loc(ws, sid);
            if (!loc || !is_space_allowed(caller, constraints,
                                          loc->tab->space_id.value))
              throw PermissionDenied(
                  "permission_denied: side2_ask_user denied outside allowed spaces");
          }
          auto terms = std::get<TerminalListing>(call(TerminalList{}));
          if (std::none_of(terms.terminals.begin(), terms.terminals.end(),
                           [&](auto &t) { return t.session_id == sid; }))
            throw Problem(ErrorCode::Missing, "unknown session");
        }
        PromptV2Opened p{daemon, sid, ++next_prompt, ++epoch, std::move(title),
                         std::move(questions)};
        pending.emplace(p.prompt_id, Pending{p, owner, id, reply});
        emit(p);
        return;
      }
      if (name == "side2_terminal_read") {
        require_scope(caller, Scope::TermRead, name);
        if (!allow_terminal)
          throw PermissionDenied(
              "permission_denied: terminal read disabled by daemon");
        SessionId sid{args.at("session_id")};
        check_session_access(sid, name, caller, constraints);
        auto n = std::clamp(args.value("max_rows", 32u), 1u, 128u);
        if (reads.size() >= 128)
          throw Problem(ErrorCode::Limit, "too many pending terminal reads");
        auto key = ++next_read;
        reads.emplace(key, TerminalRead{owner,
                                        read_now_ms() + 2500,
                                        id,
                                        caller,
                                        constraints,
                                        reply,
                                        sid,
                                        n,
                                        TerminalRead::Start,
                                        {}});
        read_step(key, Ack{});
        return;
      }
      auto snapshot = tool(name, args, caller_sid, caller, constraints);
      if (name == "side2_workspace_context") {
        // Snapshot editor state on the loop. Only the file worker waits on
        // git. A disconnect cancels queued and running file tasks by owner.
        auto path = snapshot.at("path").get<std::string>();
        auto dir = path.empty() ? std::filesystem::current_path()
                                : std::filesystem::path(path).parent_path();
        auto work = [dir = dir.string(), id, snapshot = std::move(snapshot)](
                        std::stop_token cancel) mutable -> Message {
          const char *argv[] = {"git",
                                "--no-optional-locks",
                                "-C",
                                dir.c_str(),
                                "status",
                                "--porcelain=v1",
                                "--untracked-files=normal",
                                nullptr};
          auto git = capture_command(argv, 50, cancel).value_or("");
          git.resize(std::min<size_t>(git.size(), 8192));
          snapshot["git_status"] = valid_utf8(git) ? git : "(non-UTF-8 paths)";
          return response(id, result(snapshot));
        };
        if (host_ops.run_file_task) {
          host_ops.run_file_task(
              owner, std::move(work),
              [this, owner, caller, id, reply](Message msg) {
                if (host_ops.active_caller &&
                    !host_ops.active_caller(owner, caller))
                  reply(tool_error(
                      id, PermissionDenied(
                              "permission_denied: inactive workspace reader")));
                else if (auto *err = std::get_if<ErrorResponse>(&msg))
                  reply(tool_error(id, Problem(err->code, err->message)));
                else
                  reply(std::move(msg));
              });
        } else {
          reply(work({}));
        }
        return;
      }
      data = result(snapshot);
    } else {
      reply(response(id, {{"code", -32601}, {"message", "Method not found"}},
                     true));
      return;
    }
    reply(response(id, data));
  } catch (const Json::parse_error &) {
    reply(response(nullptr, {{"code", -32700}, {"message", "Parse error"}},
                   true));
  } catch (const std::exception &e) {
    if (tool_call) {
      reply(tool_error(id, e));
    } else
      reply(response(id, {{"code", -32602}, {"message", e.what()}}, true));
  }
}
} // namespace side2
