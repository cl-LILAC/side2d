#include "daemon/log.hpp"
#include "daemon/lua_daemon.hpp"
#include <cmath>
#include <lua.hpp>
extern "C" {
#include <luajit.h>
}
#include <map>
namespace side2 {
namespace {
HighlightKind color(const std::string &name) {
  using K = HighlightKind;
  static const std::map<std::string, K> colors{
      {"keyword", K::Keyword}, {"type", K::Type}, {"function", K::Function},
      {"string", K::String}, {"comment", K::Comment}, {"number", K::Number},
      {"operator", K::Operator}, {"property", K::Property}, {"constant", K::Constant}};
  return colors.at(name);
}
void lua_budget_hook(lua_State *l, lua_Debug *) {
  luaL_error(l, "Lua instruction budget exceeded");
}
void push(lua_State *l, const Json &v, int depth = 0) {
  if (depth > 24)
    throw std::runtime_error("Lua value nesting limit");
  if (v.is_null())
    lua_pushnil(l);
  else if (v.is_boolean())
    lua_pushboolean(l, v.get<bool>());
  else if (v.is_number())
    lua_pushnumber(l, v.get<double>());
  else if (v.is_string()) {
    auto &s = v.get_ref<const std::string &>();
    lua_pushlstring(l, s.data(), s.size());
  } else {
    lua_newtable(l);
    int i = 0;
    for (auto it = v.begin(); it != v.end(); ++it) {
      push(l, *it, depth + 1);
      if (v.is_array())
        lua_rawseti(l, -2, ++i);
      else
        lua_setfield(l, -2, it.key().c_str());
    }
  }
}
Json read(lua_State *l, int index, int &budget, int depth = 0) {
  if (index < 0)
    index = lua_gettop(l) + index + 1;
  if (--budget < 0 || depth > 24)
    throw std::runtime_error("Lua value size limit");
  switch (lua_type(l, index)) {
  case LUA_TNIL:
    return nullptr;
  case LUA_TBOOLEAN:
    return bool(lua_toboolean(l, index));
  case LUA_TNUMBER:
    return lua_tonumber(l, index);
  case LUA_TSTRING: {
    size_t len;
    auto text = lua_tolstring(l, index, &len);
    if (len > 8 * 1024 * 1024)
      throw std::runtime_error("Lua string limit");
    return std::string(text, len);
  }
  case LUA_TTABLE: {
    bool array = lua_objlen(l, index) > 0;
    Json out = array ? Json::array() : Json::object();
    if (array) {
      auto n = lua_objlen(l, index);
      for (size_t i = 1; i <= n; ++i) {
        lua_rawgeti(l, index, i);
        out.push_back(read(l, -1, budget, depth + 1));
        lua_pop(l, 1);
      }
    } else {
      lua_pushnil(l);
      while (lua_next(l, index)) {
        if (lua_type(l, -2) != LUA_TSTRING)
          throw std::runtime_error("expected string key");
        out[lua_tostring(l, -2)] = read(l, -1, budget, depth + 1);
        lua_pop(l, 1);
      }
    }
    return out;
  }
  default:
    throw std::runtime_error("unsupported Lua result");
  }
}
} // namespace
struct DaemonLua::Vm {
  lua_State *l = luaL_newstate();
  Access access;
  struct Handler {
    Json spec;
    int ref;
  };
  std::map<std::string, Handler> tools, resources;
  std::map<std::string, std::vector<int>> listeners;
  struct Highlighter { int handler; NodeColors nodes; };
  std::map<std::string, Highlighter> syntax;
  explicit Vm(Access a) : access(std::move(a)) {
    if (!l)
      throw std::bad_alloc();
    luaL_openlibs(l);
    // Disable LuaJIT compilation in the daemon VM so LUA_MASKCOUNT instruction
    // budgets fire reliably even on tight numeric loops, and hide `jit` so
    // daemon scripts cannot re-enable compilation.
    luaJIT_setmode(l, 0, LUAJIT_MODE_ENGINE | LUAJIT_MODE_OFF);
    lua_pushnil(l);
    lua_setglobal(l, "jit");
    lua_newtable(l);
    lua_newtable(l);
    bind("register_tool");
    bind("register_resource");
    lua_setfield(l, -2, "mcp");
    lua_newtable(l);
    bind("register_highlighter");
    lua_setfield(l, -2, "syntax");
    bind("on");
    for (auto name :
         {"buffers", "proposals", "diagnostics", "terminals", "prompts"})
      bind(name);
    lua_setglobal(l, "side2");
  }
  ~Vm() { lua_close(l); }
  void bind(const char *name) {
    lua_pushlightuserdata(l, this);
    lua_pushstring(l, name);
    lua_pushcclosure(l, dispatch, 2);
    lua_setfield(l, -2, name);
  }
  static int dispatch(lua_State *l) {
    try {
      auto &v = *static_cast<Vm *>(lua_touserdata(l, lua_upvalueindex(1)));
      std::string_view op = lua_tostring(l, lua_upvalueindex(2));
      int budget = 20000;
      if (op == "on" || op.starts_with("register_")) {
        if (!lua_isfunction(l, 2))
          throw std::runtime_error("expected a handler");
        if (op == "register_highlighter") {
          auto spec = read(l, 1, budget);
          auto extensions = spec.at("extensions").get<std::vector<std::string>>();
          NodeColors nodes;
          if (spec.contains("nodes"))
            for (const auto &[name, value] : spec.at("nodes").items())
              nodes.emplace(name, color(value.get<std::string>()));
          for (auto ext : extensions) {
            if (ext.starts_with('.')) ext.erase(0, 1);
            if (ext.empty() || ext.size() > 64 || v.syntax.size() >= 256 ||
                v.syntax.contains(ext))
              throw std::runtime_error("invalid or duplicate syntax extension");
            lua_pushvalue(l, 2);
            v.syntax.emplace(ext, Highlighter{luaL_ref(l, LUA_REGISTRYINDEX), nodes});
          }
        } else if (op == "on") {
          auto name = luaL_checkstring(l, 1);
          auto &refs = v.listeners[name];
          if (refs.size() >= 64)
            throw std::runtime_error("event handler limit");
          lua_pushvalue(l, 2);
          refs.push_back(luaL_ref(l, LUA_REGISTRYINDEX));
        } else {
          auto spec = read(l, 1, budget);
          bool res = op == "register_resource";
          auto &registry = res ? v.resources : v.tools;
          auto name = spec.at(res ? "uri" : "name").get<std::string>();
          if (name.empty() || name.size() > 512 || registry.size() >= 256 ||
              registry.contains(name) || (!res && name.starts_with("side2_")))
            throw std::runtime_error(
                "duplicate, reserved or invalid tool/resource");
          if (!res && !spec.contains("inputSchema"))
            spec["inputSchema"] = {{"type", "object"}};
          lua_pushvalue(l, 2);
          registry[name] = {spec, luaL_ref(l, LUA_REGISTRYINDEX)};
        }
        return 0;
      }
      auto arg = lua_gettop(l) ? read(l, 1, budget) : Json(nullptr);
      push(l, v.access(op, arg));
      return 1;
    } catch (const std::exception &e) {
      lua_pushstring(l, e.what());
    }
    return lua_error(l);
  }
  Json invoke(int ref, const Json &args) {
    auto top = lua_gettop(l);
    try {
      lua_rawgeti(l, LUA_REGISTRYINDEX, ref);
      push(l, args);
      lua_sethook(l, lua_budget_hook, LUA_MASKCOUNT, 2000000);
      int rc = lua_pcall(l, 1, 1, 0);
      lua_sethook(l, nullptr, 0, 0);
      if (rc)
        throw std::runtime_error(lua_tostring(l, -1) ? lua_tostring(l, -1)
                                                     : "Lua handler failed");
      int budget = 20000;
      auto result = read(l, -1, budget);
      lua_settop(l, top);
      return result;
    } catch (...) {
      lua_sethook(l, nullptr, 0, 0);
      lua_settop(l, top);
      throw;
    }
  }
};
DaemonLua::DaemonLua(std::string path, Access a)
    : path(std::move(path)), access(std::move(a)), vm(nullptr) {}
// The daemon dispatches Lua and buffer RPCs on the same event-loop thread.
thread_local DaemonLua::Vm *DaemonLua::active = nullptr;
DaemonLua::~DaemonLua() {
  if (active == vm.get()) active = nullptr;
}

const DaemonLua::NodeColors *DaemonLua::syntax_nodes(const std::string &ext) {
  if (!active) return nullptr;
  auto it = active->syntax.find(ext);
  return it == active->syntax.end() ? nullptr : &it->second.nodes;
}

void DaemonLua::color_text(const std::string &ext, std::string_view text,
                           uint32_t offset, std::vector<HighlightSpan> &out) {
  if (text.empty()) return;
  const auto spans = active->invoke(active->syntax.at(ext).handler, std::string(text));
  size_t previous = 0;
  for (const auto &span : spans) {
    // Lua string.find uses one-based, inclusive byte offsets.
    double a = span.at(0).get<double>(), b = span.at(1).get<double>();
    if (!(a > previous && a <= b && b <= text.size() &&
          a == std::floor(a) && b == std::floor(b)))
      throw std::runtime_error("invalid syntax span");
    auto boundary = [&](size_t i) {
      return i == text.size() || (uint8_t(text[i]) & 0xc0) != 0x80;
    };
    if (!boundary(size_t(a) - 1) || !boundary(size_t(b)))
      throw std::runtime_error("syntax span splits a UTF-8 character");
    previous = size_t(b);
    out.push_back({offset + uint32_t(a - 1), offset + uint32_t(b),
                   color(span.at(2).get<std::string>())});
  }
}
void DaemonLua::reload() {
  auto candidate = std::make_unique<Vm>(access);
  auto l = candidate->l;
  if (luaL_loadfile(l, path.c_str()))
    throw std::runtime_error(lua_tostring(l, -1) ? lua_tostring(l, -1)
                                                 : "failed to load daemon UI");
  lua_sethook(l, lua_budget_hook, LUA_MASKCOUNT, 2000000);
  int rc = lua_pcall(l, 0, 0, 0);
  lua_sethook(l, nullptr, 0, 0);
  if (rc)
    throw std::runtime_error(lua_tostring(l, -1) ? lua_tostring(l, -1)
                                                 : "failed to load daemon UI");
  vm = std::move(candidate);
  active = vm.get();
}
Json DaemonLua::list(bool resources) const {
  auto out = Json::array();
  if (vm)
    for (auto &[name, h] : resources ? vm->resources : vm->tools)
      out.push_back(h.spec);
  return out;
}
Json DaemonLua::call(bool resource, const std::string &name, const Json &args) {
  if (!vm)
    throw std::runtime_error("daemon script unavailable");
  auto &map = resource ? vm->resources : vm->tools;
  if (!map.contains(name))
    throw std::runtime_error("unknown tool or resource");
  return vm->invoke(map.at(name).ref, args);
}
void DaemonLua::event(std::string_view name, const Json &value) {
  if (!vm)
    return;
  auto it = vm->listeners.find(std::string(name));
  if (it == vm->listeners.end())
    return;
  auto refs = it->second;
  for (auto ref : refs)
    try {
      vm->invoke(ref, value);
    } catch (const std::exception &e) {
      SIDE2_LOG_WARN("lua", "daemon Lua event: " << e.what());
    }
}
} // namespace side2
