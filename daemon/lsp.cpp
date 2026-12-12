#include "daemon/lsp.hpp"
#include <algorithm>
#include <charconv>
#include <chrono>
#include <fcntl.h>
#include <filesystem>
#include <iomanip>
#include <nlohmann/json.hpp>
#include <poll.h>
#include <spawn.h>
#include <sstream>
#include <sys/epoll.h>
#include <sys/wait.h>
extern char **environ;
namespace side2 {
using Json = nlohmann::json;
using Clock = std::chrono::steady_clock;
using namespace std::chrono_literals;
namespace fs = std::filesystem;
namespace {
std::string language(const std::string &p) {
  auto e = fs::path(p).extension();
  if (e == ".cpp" || e == ".hpp" || e == ".cc" || e == ".cxx" || e == ".c" ||
      e == ".h")
    return "cpp";
  if (e == ".lua")
    return "lua";
  return {};
}
std::string workspace(const std::string &p) {
  auto dir = fs::path(p).parent_path();
  std::error_code ec;
  for (auto at = dir; at != at.root_path(); at = at.parent_path())
    if (fs::exists(at / ".git", ec) ||
        fs::exists(at / "compile_commands.json", ec))
      return at.string();
  return dir.string();
}
std::string uri(std::string_view p) {
  std::string out = "file://";
  constexpr char hex[] = "0123456789ABCDEF";
  for (unsigned char c : p)
    if (isalnum(c) || c == '/' || c == '-' || c == '_' || c == '.' || c == '~')
      out += c;
    else {
      out += '%';
      out += hex[c >> 4];
      out += hex[c & 15];
    }
  return out;
}
std::string path_for(std::string_view u) {
  if (!u.starts_with("file:///"))
    return {};
  std::string p;
  for (size_t i = 7; i < u.size(); ++i) {
    if (u[i] != '%') {
      p += u[i];
      continue;
    }
    unsigned v = 0;
    if (i + 2 >= u.size() ||
        std::from_chars(u.data() + i + 1, u.data() + i + 3, v, 16).ec !=
            std::errc{} ||
        !v)
      return {};
    p += char(v);
    i += 2;
  }
  return p;
}
std::string_view line_at(std::string_view t, size_t row) {
  while (row--) {
    auto n = t.find('\n');
    if (n == t.npos)
      return {};
    t.remove_prefix(n + 1);
  }
  return t.substr(0, t.find('\n'));
}
uint32_t convert(std::string_view t, uint32_t n, bool to_utf16) {
  uint32_t input = 0, output = 0;
  for (unsigned char c : t) {
    if (input >= n)
      break;
    if ((c & 192) == 128)
      continue;
    auto units = c >= 240 ? 2 : 1;
    input += to_utf16 ? 1 : units;
    output += to_utf16 ? units : 1;
  }
  return output;
}
std::string frame(Json j) {
  j["jsonrpc"] = "2.0";
  auto s = j.dump();
  return "Content-Length: " + std::to_string(s.size()) + "\r\n\r\n" + s;
}
std::string markup(const Json &j) {
  if (j.is_string())
    return j.get<std::string>();
  if (j.is_object())
    return j.value("value", std::string());
  if (j.is_array()) {
    std::string s;
    for (auto &v : j)
      s += markup(v) + "\n";
    return s;
  }
  return {};
}
struct Pending {
  BufferId doc;
  int op;
  Lsp::Reply reply;
  Clock::time_point until;
  Json msg;
  bool sent{};
};
struct Process {
  pid_t pid{-1};
  Fd in, out;
  std::string root, lang, rx, tx;
  bool ready{}, alive{true};
  std::map<BufferId, std::pair<std::string, BufferRev>> docs;
  std::map<uint64_t, Pending> pending;
  uint64_t seq{1};
  Clock::time_point started = Clock::now();
  int failures{};
  Clock::time_point next_retry{};
  Clock::time_point last_ready{};
};
} // namespace
struct Lsp::Impl {
  Store &store;
  int ep;
  std::map<std::string, std::string> commands;
  Publish publish;
  std::map<std::pair<std::string, std::string>, Process> pool;
  std::map<int, Process *> fds;
  std::map<BufferId, Process *> owners;
  std::map<BufferId, BufferDiagnostics> reports;
  Impl(Store &s, int fd, std::map<std::string, std::string> cmds, Publish p)
      : store(s), ep(fd), commands(std::move(cmds)), publish(std::move(p)) {}
  void watch(int fd, uint32_t flags, int op) {
    epoll_event e{};
    e.events = flags;
    e.data.fd = fd;
    sys_check(epoll_ctl(ep, op, fd, &e) == 0, "LSP epoll");
  }
  void send(Process &p, Json obj) {
    if (!p.alive)
      return;
    auto bytes = frame(std::move(obj));
    if (p.tx.size() + bytes.size() > 32 * 1024 * 1024) {
      fail(p, "LSP writer exceeded queue limit");
      return;
    }
    p.tx += bytes;
    watch(p.in.fd, EPOLLOUT, EPOLL_CTL_MOD);
  }
  void schedule_retry(Process &p) {
    p.failures = std::min(p.failures + 1, 6);
    auto delay = std::min<std::chrono::milliseconds>(
        10000ms, 200ms * (1 << (p.failures - 1)));
    p.next_retry = Clock::now() + delay;
  }
  void fail(Process &p, std::string reason) {
    if (!p.alive)
      return;
    p.alive = false;
    p.ready = false;
    fds.erase(p.in.fd);
    fds.erase(p.out.fd);
    p.in = {};
    p.out = {};
    p.rx.clear();
    p.tx.clear();
    if (p.pid > 0)
      kill(p.pid, SIGKILL);
    auto pending = std::move(p.pending);
    p.pending.clear();
    for (auto &[id, r] : pending)
      r.reply(ErrorResponse{ErrorCode::Io, reason});
    for (auto &[id, doc] : p.docs) {
      doc.second = {};
      reports.erase(id);
      publish({id, {}});
    }
    schedule_retry(p);
  }
  bool maybe_restart(Process &p) {
    if (p.alive)
      return true;
    if (p.docs.empty())
      return false;
    auto cit = commands.find(p.lang);
    if (cit == commands.end() || cit->second.empty())
      return false;
    if (Clock::now() < p.next_retry)
      return false;
    p.alive = true;
    p.ready = false;
    p.rx.clear();
    p.tx.clear();
    p.seq = 1;
    p.started = Clock::now();
    for (auto &[_, doc] : p.docs)
      doc.second = {};
    start(p, cit->second);
    if (!p.alive)
      schedule_retry(p);
    return p.alive;
  }
  void start(Process &p, const std::string &cmd) {
    int a[2], b[2];
    sys_check(pipe2(a, O_CLOEXEC) == 0, "LSP stdin");
    Fd readin(a[0]);
    p.in = Fd(a[1]);
    sys_check(pipe2(b, O_CLOEXEC) == 0, "LSP stdout");
    p.out = Fd(b[0]);
    Fd writeout(b[1]);
    posix_spawn_file_actions_t actions;
    posix_spawn_file_actions_init(&actions);
    posix_spawn_file_actions_adddup2(&actions, readin.fd, 0);
    posix_spawn_file_actions_adddup2(&actions, writeout.fd, 1);
    posix_spawn_file_actions_addchdir_np(&actions, p.root.c_str());
    std::istringstream stream(cmd);
    std::vector<std::string> words;
    for (std::string w; stream >> std::quoted(w);)
      words.push_back(w);
    std::vector<char *> args;
    for (auto &w : words)
      args.push_back(w.data());
    args.push_back(nullptr);
    posix_spawnattr_t attr;
    posix_spawnattr_init(&attr);
    sigset_t mask;
    sigemptyset(&mask);
    posix_spawnattr_setsigmask(&attr, &mask);
    posix_spawnattr_setflags(&attr, POSIX_SPAWN_SETSIGMASK);
    pid_t pid = -1;
    int rc = words.empty() ? ENOENT
                           : posix_spawnp(&pid, args[0], &actions, &attr,
                                          args.data(), environ);
    posix_spawnattr_destroy(&attr);
    posix_spawn_file_actions_destroy(&actions);
    if (rc) {
      p.alive = false;
      p.in = {};
      p.out = {};
      return;
    }
    p.pid = pid;
    for (int fd : {p.in.fd, p.out.fd}) {
      fcntl(fd, F_SETFL, fcntl(fd, F_GETFL) | O_NONBLOCK);
      fds[fd] = &p;
    }
    watch(p.in.fd, 0, EPOLL_CTL_ADD);
    watch(p.out.fd, EPOLLIN, EPOLL_CTL_ADD);
    send(p, {{"id", 1},
             {"method", "initialize"},
             {"params",
              {{"processId", getpid()},
               {"rootUri", uri(p.root)},
               {"capabilities", Json::object()}}}});
  }
  void document(Process &p, BufferId id, bool save) {
    auto &b = store.get(id);
    auto &doc = p.docs[id];
    bool fresh = doc.second.value == 0;
    if (!p.ready)
      return;
    if (fresh) {
      doc.first = uri(b.path);
      send(p, {{"method", "textDocument/didOpen"},
               {"params",
                {{"textDocument",
                  {{"uri", doc.first},
                   {"languageId", p.lang},
                   {"version", b.buffer_rev.value},
                   {"text", b.text}}}}}});
    } else if (!save && doc.second != b.buffer_rev)
      send(p, {{"method", "textDocument/didChange"},
               {"params",
                {{"textDocument",
                  {{"uri", doc.first}, {"version", b.buffer_rev.value}}},
                 {"contentChanges", Json::array({{{"text", b.text}}})}}}});
    if (save)
      send(p, {{"method", "textDocument/didSave"},
               {"params", {{"textDocument", {{"uri", doc.first}}}}}});
    if (!save || fresh)
      doc.second = b.buffer_rev;
  }
  void detach(BufferId id) {
    auto it = owners.find(id);
    if (it == owners.end())
      return;
    auto &p = *it->second;
    if (p.alive && p.ready)
      send(p, {{"method", "textDocument/didClose"},
               {"params", {{"textDocument", {{"uri", p.docs[id].first}}}}}});
    p.docs.erase(id);
    owners.erase(it);
    reports.erase(id);
    publish({id, {}});
  }
  void sync(BufferId id, bool save) {
    auto &b = store.get(id);
    auto lang = language(b.path);
    if (auto it = owners.find(id); it != owners.end()) {
      auto &p = *it->second;
      if (p.lang == lang && p.docs[id].first == uri(b.path)) {
        if (!p.alive)
          maybe_restart(p);
        if (p.alive)
          document(p, id, save);
        return;
      }
      detach(id);
    }
    if (!commands.contains(lang) || commands.at(lang).empty())
      return;
    auto root = workspace(b.path);
    auto [it, newp] = pool.try_emplace({root, lang});
    auto &p = it->second;
    owners[id] = &p;
    p.docs[id].first = uri(b.path);
    if (newp) {
      p.root = root;
      p.lang = lang;
      p.started = Clock::now();
      start(p, commands.at(lang));
      if (!p.alive)
        schedule_retry(p);
    } else if (!p.alive) {
      maybe_restart(p);
    }
    if (!p.alive)
      return;
    document(p, id, save);
  }
  Json pos(const BufferSnapshot &b, uint32_t line, uint32_t col) {
    uint32_t row = line ? line - 1 : 0;
    return {
        {"line", row},
        {"character", convert(line_at(b.text, row), col ? col - 1 : 0, true)}};
  }
  void decode(Process &p, const Json &j) {
    if (j.contains("method")) {
      auto method = j.at("method").get<std::string>();
      if (method == "textDocument/publishDiagnostics") {
        auto &v = j.at("params");
        for (auto &[id, doc] : p.docs)
          if (doc.first == v.at("uri").get<std::string>()) {
            if (v.contains("version") && v["version"].is_number() &&
                v["version"] != doc.second.value)
              break;
            BufferDiagnostics report{id, {}};
            auto &b = store.get(id);
            for (auto &item : v.at("diagnostics")) {
              if (report.items.size() >= 256)
                break;
              auto &r = item.at("range");
              auto start = r.at("start"), end = r.at("end");
              uint32_t l = start.at("line"), z = end.at("line");
              report.items.push_back(
                  {l + 1,
                   1 + convert(line_at(b.text, l), start.at("character"),
                               false),
                   z + 1,
                   1 + convert(line_at(b.text, z), end.at("character"), false),
                   item.value("severity", 1u),
                   item.at("message").get<std::string>().substr(0, 4096)});
            }
            reports[id] = report;
            publish(report);
            break;
          }
      } else if (j.contains("id"))
        send(p,
             {{"id", j["id"]},
              {"error",
               {{"code", -32601}, {"message", "unsupported client request"}}}});
      return;
    }
    uint64_t id = j.at("id");
    if (id == 1) {
      if (!j.contains("result"))
        throw std::runtime_error("LSP initialize rejected");
      p.ready = true;
      p.last_ready = Clock::now();
      send(p, {{"method", "initialized"}, {"params", Json::object()}});
      std::vector<BufferId> open_docs;
      open_docs.reserve(p.docs.size());
      for (auto &[doc, _] : p.docs)
        open_docs.push_back(doc);
      for (auto doc : open_docs) {
        try {
          document(p, doc, false);
        } catch (const Problem &) {
          p.docs.erase(doc);
          owners.erase(doc);
        }
      }
      for (auto &[_, req] : p.pending) {
        send(p, req.msg);
        req.sent = true;
      }
      return;
    }
    auto it = p.pending.find(id);
    if (it == p.pending.end())
      return;
    auto &r = it->second;
    Message out;
    if (j.contains("error"))
      out = ErrorResponse{ErrorCode::Io,
                          j["error"].value("message", "LSP error")};
    else {
      auto v = j.at("result");
      if (r.op == 0)
        out = LspHoverResult{v.is_object() ? markup(v.value("contents", Json()))
                                           : std::string()};
      else if (r.op == 1) {
        LspLocations locs;
        if (v.is_object())
          v = Json::array({v});
        for (auto &loc : v) {
          if (locs.locations.size() >= 64)
            break;
          bool link = loc.contains("targetUri");
          auto path =
              path_for(loc.at(link ? "targetUri" : "uri").get<std::string>());
          if (path.empty())
            continue;
          auto at = loc.at(link ? "targetSelectionRange" : "range").at("start");
          uint32_t line = at.at("line"), col = at.at("character");
          std::string target;
          for (auto &b : store.list())
            if (b.path == path) {
              target = store.get(b.buffer_id).text;
              break;
            }
          if (target.empty())
            try {
              target = Store::disk_text(path);
            } catch (const std::exception &) {
            }
          locs.locations.push_back(
              {path, line + 1, 1 + convert(line_at(target, line), col, false)});
        }
        out = std::move(locs);
      } else {
        LspCompletions result;
        if (v.is_object())
          v = v.at("items").get<Json>();
        for (auto &i : v) {
          if (result.items.size() >= 128)
            break;
          auto label = i.at("label").get<std::string>();
          result.items.push_back(
              {label, i.value("detail", ""), i.value("insertText", label)});
        }
        out = std::move(result);
      }
    }
    r.reply(std::move(out));
    p.pending.erase(it);
  }
  void io(Process &p, int fd, uint32_t flags) {
    if (fd == p.in.fd) {
      if (flags & (EPOLLERR | EPOLLHUP))
        throw std::runtime_error("language server closed stdin");
      auto n = write(fd, p.tx.data(), std::min<size_t>(p.tx.size(), 65536));
      if (n > 0)
        p.tx.erase(0, n);
      else if (n < 0 && errno != EINTR && errno != EAGAIN)
        throw std::runtime_error("LSP write");
      if (p.tx.empty())
        watch(fd, 0, EPOLL_CTL_MOD);
      return;
    }
    char data[65536];
    auto n = read(fd, data, sizeof data);
    if (n < 0 && (errno == EAGAIN || errno == EINTR))
      return;
    if (n <= 0)
      throw std::runtime_error("language server exited");
    p.rx.append(data, n);
    for (;;) {
      auto end = p.rx.find("\r\n\r\n");
      if (end == p.rx.npos) {
        if (p.rx.size() > 8192)
          throw std::runtime_error("invalid LSP header");
        break;
      }
      auto key = p.rx.find("Content-Length:");
      if (key >= end)
        throw std::runtime_error("missing LSP length");
      key += 15;
      while (key < end && p.rx[key] == ' ')
        ++key;
      size_t len = 0;
      auto parsed = std::from_chars(p.rx.data() + key, p.rx.data() + end, len);
      if (parsed.ec != std::errc{} || len > 16 * 1024 * 1024)
        throw std::runtime_error("invalid LSP length");
      if (p.rx.size() < end + 4 + len)
        break;
      auto j =
          Json::parse(p.rx.begin() + end + 4, p.rx.begin() + end + 4 + len);
      p.rx.erase(0, end + 4 + len);
      decode(p, j);
    }
  }
};
Lsp::Lsp(Store &s, int ep, std::map<std::string, std::string> commands,
         Publish pub)
    : impl(std::make_unique<Impl>(s, ep, std::move(commands), std::move(pub))) {
}
void Lsp::sync(BufferId id, bool save) { impl->sync(id, save); }
void Lsp::close(BufferId id) { impl->detach(id); }
BufferDiagnostics Lsp::diagnostics(BufferId id) const {
  auto i = impl->reports.find(id);
  return i == impl->reports.end() ? BufferDiagnostics{id, {}} : i->second;
}
bool Lsp::request(const Message &m, Reply reply) {
  BufferId id;
  uint32_t line, col;
  int op;
  if (auto r = std::get_if<LspHover>(&m)) {
    id = r->buffer_id;
    line = r->line;
    col = r->col;
    op = 0;
  } else if (auto r = std::get_if<LspDefinition>(&m)) {
    id = r->buffer_id;
    line = r->line;
    col = r->col;
    op = 1;
  } else if (auto r = std::get_if<LspComplete>(&m)) {
    id = r->buffer_id;
    line = r->line;
    col = r->col;
    op = 2;
  } else
    return false;
  auto &b = impl->store.get(id);
  if (!impl->owners.contains(id))
    impl->sync(id, false);
  if (impl->owners.contains(id) && !impl->owners[id]->alive)
    impl->maybe_restart(*impl->owners[id]);
  if (!impl->owners.contains(id) || !impl->owners[id]->alive)
    throw Problem(ErrorCode::Missing, "language server unavailable");
  auto &p = *impl->owners[id];
  if (p.pending.size() >= 128)
    throw Problem(ErrorCode::Limit, "LSP request limit");
  const char *methods[] = {"textDocument/hover", "textDocument/definition",
                           "textDocument/completion"};
  auto seq = ++p.seq;
  Json msg = {{"id", seq},
              {"method", methods[op]},
              {"params",
               {{"textDocument", {{"uri", uri(b.path)}}},
                {"position", impl->pos(b, line, col)}}}};
  p.pending.emplace(
      seq, Pending{id, op, std::move(reply), Clock::now() + 3s, msg, p.ready});
  if (p.ready)
    impl->send(p, std::move(msg));
  return true;
}
bool Lsp::event(int fd, uint32_t flags) {
  auto it = impl->fds.find(fd);
  if (it == impl->fds.end())
    return false;
  auto &p = *it->second;
  try {
    impl->io(p, fd, flags);
  } catch (const std::exception &e) {
    impl->fail(p, e.what());
  }
  return true;
}
void Lsp::reaped(pid_t pid) {
  for (auto &[_, p] : impl->pool)
    if (p.pid == pid)
      p.pid = -1;
}
int Lsp::timeout() const {
  int wait = -1;
  auto now = Clock::now();
  for (auto &[_, p] : impl->pool) {
    if (p.alive && (!p.ready || !p.pending.empty()))
      wait = wait < 0 ? 100 : std::min(wait, 100);
    else if (!p.alive && !p.docs.empty()) {
      auto rem = std::chrono::duration_cast<std::chrono::milliseconds>(
                     p.next_retry - now)
                     .count();
      int ms = rem <= 0 ? 10 : int(std::min<int64_t>(rem, 1000));
      wait = wait < 0 ? ms : std::min(wait, ms);
    }
  }
  return wait;
}
void Lsp::tick() {
  auto now = Clock::now();
  for (auto &[_, p] : impl->pool) {
    if (!p.alive) {
      impl->maybe_restart(p);
      continue;
    }
    if (p.ready && p.failures > 0 && now - p.last_ready > 10s)
      p.failures = 0;
    if (!p.ready && now - p.started > 5s) {
      impl->fail(p, "language server initialization timed out");
      continue;
    }
    std::erase_if(p.pending, [&](auto &e) {
      if (e.second.until > now)
        return false;
      e.second.reply(
          ErrorResponse{ErrorCode::Io, "language server request timed out"});
      return true;
    });
  }
}
Lsp::~Lsp() {
  for (auto &[_, p] : impl->pool)
    if (p.pid > 0 && p.alive) {
      auto shutdown =
          frame({{"id", ++p.seq}, {"method", "shutdown"}, {"params", nullptr}});
      p.tx += shutdown;
      auto deadline = Clock::now() + 200ms;
      bool ack = false;
      std::string received;
      while (Clock::now() < deadline && !ack) {
        pollfd fds[] = {{p.in.fd, short(p.tx.empty() ? 0 : POLLOUT), 0},
                        {p.out.fd, POLLIN, 0}};
        if (poll(fds, 2, 15) < 0)
          break;
        if (fds[0].revents & POLLOUT) {
          auto n = write(p.in.fd, p.tx.data(), p.tx.size());
          if (n > 0)
            p.tx.erase(0, n);
        }
        if (fds[1].revents & POLLIN) {
          char buf[8192];
          auto n = read(p.out.fd, buf, sizeof buf);
          if (n <= 0)
            break;
          received.append(buf, n);
          auto end = received.find("\r\n\r\n");
          if (end != received.npos) {
            auto j = Json::parse(received.substr(end + 4), nullptr, false);
            ack = j.is_object() && j.value("id", uint64_t{}) == p.seq;
          }
        }
      }
      auto exit = frame({{"method", "exit"}});
      (void)write(p.in.fd, exit.data(), exit.size());
      p.in = {};
      for (int i = 0; i < 10; ++i) {
        if (waitpid(p.pid, nullptr, WNOHANG) != 0) {
          p.pid = -1;
          break;
        }
        usleep(5000);
      }
      if (p.pid > 0) {
        kill(p.pid, SIGKILL);
        waitpid(p.pid, nullptr, 0);
      }
    }
}
} // namespace side2
