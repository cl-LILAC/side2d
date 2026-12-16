#include "daemon/search.hpp"
#include <algorithm>
#include <charconv>
#include <fcntl.h>
#include <filesystem>
#include <fnmatch.h>
#include <fstream>
#include <poll.h>
#include <set>
#include <spawn.h>
#include <sys/wait.h>
extern char **environ;
namespace side2 {
namespace fs = std::filesystem;
using Clock = std::chrono::steady_clock;
using namespace std::chrono_literals;
namespace {
int score(std::string_view target, std::string_view query) {
  int result = 0;
  size_t j = 0;
  bool adjacent = false;
  for (size_t i = 0; i < target.size() && j < query.size(); ++i) {
    if (tolower((unsigned char)target[i]) != tolower((unsigned char)query[j])) {
      adjacent = false;
      continue;
    }
    result += 8 + (adjacent ? 12 : 0) +
              (!i || target[i - 1] == '/' || target[i - 1] == '_' ||
                       target[i - 1] == '-'
                   ? 30
                   : 0) +
              (target[i] == query[j] ? 1 : 0);
    adjacent = true;
    ++j;
  }
  return j == query.size()
             ? 10000 + result - int(std::min<size_t>(target.size(), 2000))
             : -1;
}
uint32_t column(std::string_view line, size_t byte) {
  uint32_t col = 1;
  for (size_t i = 0; i < std::min(byte, line.size()); ++i)
    if ((uint8_t(line[i]) & 192) != 128)
      ++col;
  return col;
}
std::optional<std::string> ripgrep(const std::string &root,
                                   const std::string &q, unsigned limit) {
  std::string count = std::to_string(limit);
  const char *args[] = {"rg",
                        "--no-config",
                        "--no-require-git",
                        "--vimgrep",
                        "--no-heading",
                        "--smart-case",
                        "--fixed-strings",
                        "--null",
                        "--max-count",
                        count.c_str(),
                        "--max-columns",
                        "4096",
                        "-g",
                        "!.git",
                        "-g",
                        "!.tools",
                        "-g",
                        "!build",
                        "-g",
                        "!node_modules",
                        "--",
                        q.c_str(),
                        root.c_str(),
                        nullptr};
  return capture_command(args, limit);
}
} // namespace
// Use a pipe with a wall-clock and byte budget, including a child that produces
// no output.
std::optional<std::string> capture_command(const char *const args[],
                                           unsigned limit) {
  int fds[2];
  sys_check(pipe2(fds, O_CLOEXEC) == 0, "search pipe");
  Fd in(fds[0]), out(fds[1]);
  posix_spawn_file_actions_t act;
  posix_spawn_file_actions_init(&act);
  posix_spawn_file_actions_adddup2(&act, out.fd, 1);
  posix_spawn_file_actions_addopen(&act, 2, "/dev/null", O_WRONLY, 0);
  pid_t pid;
  int rc = posix_spawnp(&pid, args[0], &act, nullptr, const_cast<char **>(args),
                        environ);
  posix_spawn_file_actions_destroy(&act);
  if (rc == ENOENT)
    return {};
  if (rc)
    throw Problem(ErrorCode::Io, "cannot start subprocess");
  out = Fd{};
  std::string data;
  char block[8192];
  auto deadline = Clock::now() + 250ms;
  bool eof = false;
  size_t lines = 0;
  while (Clock::now() < deadline && data.size() < 1024 * 1024 &&
         lines < limit) {
    pollfd p{in.fd, POLLIN, 0};
    if (poll(&p, 1,
             std::max<int>(
                 1, std::chrono::duration_cast<std::chrono::milliseconds>(
                        deadline - Clock::now())
                        .count())) <= 0)
      break;
    auto n = read(in.fd, block, sizeof block);
    if (n <= 0) {
      eof = n == 0;
      break;
    }
    data.append(block, n);
    lines += std::count(block, block + n, '\n');
  }
  if (!eof)
    kill(pid, SIGKILL);
  while (waitpid(pid, nullptr, 0) < 0 && errno == EINTR) {
  }
  return data;
}

void Search::exclude_dir(std::string dir) {
  if (dir.empty())
    return;
  std::error_code ec;
  auto norm = fs::weakly_canonical(fs::path(dir), ec).lexically_normal().string();
  if (ec || norm.empty())
    norm = fs::absolute(dir).lexically_normal().string();
  while (norm.size() > 1 && norm.back() == '/')
    norm.pop_back();
  excluded_dirs.push_back(std::move(norm));
}

bool Search::is_excluded(const std::string &path) const {
  if (excluded_dirs.empty())
    return false;
  std::error_code ec;
  auto norm = fs::weakly_canonical(fs::path(path), ec).lexically_normal().string();
  if (ec || norm.empty())
    norm = fs::absolute(path).lexically_normal().string();
  for (const auto &ex : excluded_dirs) {
    if (norm == ex ||
        (norm.size() > ex.size() && norm.starts_with(ex) &&
         norm[ex.size()] == '/'))
      return true;
  }
  return false;
}

void Search::index(const std::string &dir) {
  if (root == dir && Clock::now() - indexed < 2s)
    return;
  root = dir;
  files.clear();
  auto until = Clock::now() + 160ms;
  struct Rule {
    std::string dir, pattern;
    bool include;
  };
  std::vector<Rule> rules;
  auto load = [&](const fs::path &p, std::string prefix) {
    std::ifstream f(p / ".gitignore");
    std::string s;
    while (rules.size() < 4096 && std::getline(f, s)) {
      if (s.empty() || s[0] == '#')
        continue;
      bool neg = s[0] == '!';
      if (neg)
        s.erase(0, 1);
      if (s.ends_with('/'))
        s.pop_back();
      if (!s.empty())
        rules.push_back({prefix, s, neg});
    }
  };
  load(dir, "");
  std::error_code ec;
  for (fs::recursive_directory_iterator
           it(dir, fs::directory_options::skip_permission_denied, ec),
       end;
       it != end && files.size() < 50000 && Clock::now() < until;
       it.increment(ec)) {
    auto name = it->path().filename().string(),
         rel = it->path().lexically_relative(dir).string();
    if (name == ".git" || name == ".tools" || name == "build" ||
        name == "node_modules" || is_excluded(it->path().string())) {
      it.disable_recursion_pending();
      continue;
    }
    bool ignored = false;
    for (auto &r : rules)
      if (rel.starts_with(r.dir)) {
        auto pat = r.pattern;
        bool path = pat.find('/') != pat.npos;
        if (pat.starts_with('/'))
          pat.erase(0, 1);
        if (!fnmatch(pat.c_str(),
                     path ? rel.c_str() + r.dir.size() : name.c_str(),
                     FNM_PATHNAME))
          ignored = !r.include;
      }
    if (ignored) {
      it.disable_recursion_pending();
      continue;
    }
    if (it->is_directory(ec))
      load(it->path(), rel + "/");
    else if (it->is_regular_file(ec) && valid_utf8(rel))
      files.push_back(rel);
  }
  indexed = Clock::now();
}
WorkspaceSearchResult
Search::run(const WorkspaceSearch &q, const Store &store,
            const std::vector<TerminalSummary> &sessions) {
  WorkspaceSearchResult result;
  auto &items = result.items;
  auto max = std::clamp(q.max_results, 1u, 200u);
  if (q.query.size() > 1024 || q.query.find('\0') != q.query.npos)
    throw Problem(ErrorCode::Invalid, "invalid search query");
  auto dir = fs::absolute(q.root_dir.empty() ? "." : q.root_dir)
                 .lexically_normal()
                 .string();
  auto add = [&](SearchItem item) {
    item.score = score(item.label, q.query);
    if (item.score >= 0)
      items.push_back(std::move(item));
  };
  if (q.mode == SearchMode::Sessions) {
    for (auto &t : sessions)
      add({"Terminal " + std::to_string(t.session_id.value),
           t.alive ? "running" : "exited", "", 1, 1, t.session_id});
  } else if (q.mode == SearchMode::Buffers) {
    for (auto &b : store.list())
      add({b.path.empty() ? "Scratch" : fs::path(b.path).filename().string(),
           b.path,
           b.path,
           1,
           1,
           {},
           b.buffer_id});
  } else if (q.mode == SearchMode::Symbols) {
    std::set<std::string> seen;
    auto collect = [&](const BufferSnapshot &b, const Syntax &syntax) {
      for (auto &d : syntax.definitions(b.text))
        add({d.name,
             b.path,
             b.path,
             d.line + 1,
             column(
                 std::string_view(b.text).substr(d.byte - d.column, d.column),
                 d.column),
             {},
             b.buffer_id});
    };
    for (auto &summary : store.list()) {
      auto &b = store.get(summary.buffer_id);
      seen.insert(b.path);
      collect(b, store.syntax(b.buffer_id));
    }
    if (q.scan_workspace) {
      index(dir);
      auto until = Clock::now() + 75ms;
      unsigned scanned = 0;
      for (auto &f : files) {
        if (Clock::now() > until || scanned >= 48)
          break;
        auto path = (fs::path(dir) / f).string();
        std::error_code ec;
        if (seen.contains(path) || fs::file_size(path, ec) > 128 * 1024 || ec)
          continue;
        BufferSnapshot b;
        b.path = path;
        std::ifstream in(path);
        b.text.assign(std::istreambuf_iterator<char>(in), {});
        Syntax syntax;
        syntax.open(b);
        collect(b, syntax);
        ++scanned;
      }
    }
  } else if (q.mode == SearchMode::Files) {
    index(dir);
    for (auto &f : files)
      add({f, "file", (fs::path(dir) / f).string(), 1, 1});
  } else if (q.mode == SearchMode::Grep && !q.query.empty()) {
    auto found = ripgrep(dir, q.query, max);
    if (found) {
      std::string_view data = *found;
      while (items.size() < max) {
        auto nul = data.find('\0');
        if (nul == data.npos)
          break;
        std::string path(data.substr(0, nul));
        data.remove_prefix(nul + 1);
        auto end = data.find('\n');
        if (end == data.npos)
          break;
        auto row = data.substr(0, end);
        data.remove_prefix(end + 1);
        uint32_t line = 0, byte = 0;
        auto parse = [&](uint32_t &n) {
          auto i = row.find(':');
          if (i == row.npos)
            return false;
          auto rc = std::from_chars(row.data(), row.data() + i, n);
          row.remove_prefix(i + 1);
          return rc.ec == std::errc{};
        };
        if (parse(line) && parse(byte) && valid_utf8(row) && valid_utf8(path) &&
            !is_excluded(path))
          items.push_back({std::string(row), path, path, line,
                           column(row, byte ? byte - 1 : 0)});
      }
    } else {
      index(dir);
      auto until = Clock::now() + 200ms;
      auto fold = [](std::string s) {
        for (char &c : s)
          c = tolower((unsigned char)c);
        return s;
      };
      bool insensitive = fold(q.query) == q.query;
      for (auto &f : files) {
        if (items.size() >= max || Clock::now() > until)
          break;
        auto path = (fs::path(dir) / f).string();
        std::error_code ec;
        if (fs::file_size(path, ec) > 1024 * 1024 || ec)
          continue;
        std::ifstream in(path);
        std::string line;
        uint32_t n = 0;
        while (items.size() < max && Clock::now() < until &&
               std::getline(in, line)) {
          ++n;
          auto p = (insensitive ? fold(line) : line).find(q.query);
          if (p != line.npos && line.size() < 4096 && valid_utf8(line))
            items.push_back({line, path, path, n, column(line, p)});
        }
      }
    }
  }
  if (q.mode != SearchMode::Grep)
    std::partial_sort(
        items.begin(), items.begin() + std::min<size_t>(max, items.size()),
        items.end(), [](auto &a, auto &b) {
          return a.score != b.score ? a.score > b.score : a.label < b.label;
        });
  if (items.size() > max)
    items.resize(max);
  return result;
}
} // namespace side2
