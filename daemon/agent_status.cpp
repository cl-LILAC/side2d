#include "daemon/agent_status.hpp"
#include <algorithm>
#include <cctype>
#include <charconv>
#include <filesystem>
#include <fstream>
#include <sstream>
#include <sys/socket.h>
#include <unistd.h>

namespace side2 {
namespace {
std::string to_lower(std::string_view s) {
  std::string out(s);
  for (auto &c : out)
    c = char(std::tolower(static_cast<unsigned char>(c)));
  return out;
}

std::string trim(std::string_view s) {
  size_t a = 0, b = s.size();
  while (a < b && std::isspace(static_cast<unsigned char>(s[a])))
    ++a;
  while (b > a && std::isspace(static_cast<unsigned char>(s[b - 1])))
    --b;
  return std::string(s.substr(a, b - a));
}

void append_utf8(std::string &out, uint32_t cp) {
  if (cp == 0)
    return;
  if (cp < 0x80) {
    out.push_back(char(cp));
  } else if (cp < 0x800) {
    out.push_back(char(0xC0 | (cp >> 6)));
    out.push_back(char(0x80 | (cp & 0x3F)));
  } else if (cp < 0x10000) {
    out.push_back(char(0xE0 | (cp >> 12)));
    out.push_back(char(0x80 | ((cp >> 6) & 0x3F)));
    out.push_back(char(0x80 | (cp & 0x3F)));
  } else if (cp <= 0x10FFFF) {
    out.push_back(char(0xF0 | (cp >> 18)));
    out.push_back(char(0x80 | ((cp >> 12) & 0x3F)));
    out.push_back(char(0x80 | ((cp >> 6) & 0x3F)));
    out.push_back(char(0x80 | (cp & 0x3F)));
  }
}

// Lightweight JSON string/uint extractor for flat OSC 7501 objects.
std::optional<std::string> json_string_field(std::string_view j,
                                             std::string_view key) {
  std::string pat = "\"" + std::string(key) + "\"";
  size_t pos = j.find(pat);
  if (pos == std::string_view::npos)
    return {};
  pos += pat.size();
  while (pos < j.size() && std::isspace(static_cast<unsigned char>(j[pos])))
    ++pos;
  if (pos >= j.size() || j[pos] != ':')
    return {};
  ++pos;
  while (pos < j.size() && std::isspace(static_cast<unsigned char>(j[pos])))
    ++pos;
  if (pos >= j.size() || j[pos] != '"')
    return {};
  ++pos;
  std::string out;
  while (pos < j.size()) {
    char c = j[pos++];
    if (c == '\\' && pos < j.size()) {
      char n = j[pos++];
      if (n == 'n')
        out.push_back('\n');
      else if (n == 't')
        out.push_back('\t');
      else
        out.push_back(n);
    } else if (c == '"') {
      return out;
    } else {
      out.push_back(c);
    }
  }
  return {};
}

std::optional<uint64_t> json_uint_field(std::string_view j,
                                        std::string_view key) {
  std::string pat = "\"" + std::string(key) + "\"";
  size_t pos = j.find(pat);
  if (pos == std::string_view::npos)
    return {};
  pos += pat.size();
  while (pos < j.size() && std::isspace(static_cast<unsigned char>(j[pos])))
    ++pos;
  if (pos >= j.size() || j[pos] != ':')
    return {};
  ++pos;
  while (pos < j.size() && std::isspace(static_cast<unsigned char>(j[pos])))
    ++pos;
  uint64_t val = 0;
  auto [ptr, ec] = std::from_chars(j.data() + pos, j.data() + j.size(), val);
  if (ec == std::errc())
    return val;
  return {};
}

bool contains_ci(std::string_view hay, std::string_view needle) {
  return to_lower(hay).find(to_lower(needle)) != std::string::npos;
}

bool starts_with_ci(std::string_view s, std::string_view prefix) {
  if (s.size() < prefix.size())
    return false;
  return to_lower(s.substr(0, prefix.size())) == to_lower(prefix);
}

std::string truncate_utf8(std::string_view s, size_t max_bytes = 96) {
  if (s.size() <= max_bytes)
    return std::string(s);
  size_t n = max_bytes;
  while (n > 0 && (static_cast<unsigned char>(s[n]) & 0xC0) == 0x80)
    --n;
  return std::string(s.substr(0, n));
}

bool is_numbered_option_line(std::string_view line) {
  size_t i = 0;
  auto skip_ws = [&] {
    while (i < line.size() &&
           std::isspace(static_cast<unsigned char>(line[i])))
      ++i;
  };
  skip_ws();
  // Optional selection cursor / bullet prefix (`>`, `❯`, `›`, `●`, `○`, `☐`, `☑`, `*`, `•`)
  static constexpr std::string_view prefixes[] = {
      ">", "*", "❯", "›", "●", "○", "☐", "☑", "•", "▸", "▶"};
  for (auto p : prefixes) {
    if (line.substr(i).starts_with(p)) {
      i += p.size();
      skip_ws();
      break;
    }
  }
  size_t digit_start = i;
  while (i < line.size() &&
         std::isdigit(static_cast<unsigned char>(line[i])))
    ++i;
  if (i == digit_start || i >= line.size())
    return false;
  if (line[i] != '.' && line[i] != ')')
    return false;
  ++i;
  return i == line.size() ||
         std::isspace(static_cast<unsigned char>(line[i]));
}

// Strip optional TUI selection cursor (`>`, `❯`, `›`, etc.) and optional
// numbered option prefix (`1. `, `2) `) from a lowercased trimmed line.
// Returns empty view if the line did not start with a cursor or numbered option.
std::string_view strip_approval_option_prefix(std::string_view lower_line) {
  size_t i = 0;
  auto skip_ws = [&] {
    while (i < lower_line.size() &&
           std::isspace(static_cast<unsigned char>(lower_line[i])))
      ++i;
  };
  skip_ws();
  bool saw_marker = false;
  static constexpr std::string_view prefixes[] = {
      ">", "*", "❯", "›", "●", "○", "☐", "☑", "•", "▸", "▶"};
  for (auto p : prefixes) {
    if (lower_line.substr(i).starts_with(p)) {
      i += p.size();
      skip_ws();
      saw_marker = true;
      break;
    }
  }
  size_t digit_start = i;
  while (i < lower_line.size() &&
         std::isdigit(static_cast<unsigned char>(lower_line[i])))
    ++i;
  if (i > digit_start && i < lower_line.size() &&
      (lower_line[i] == '.' || lower_line[i] == ')')) {
    ++i;
    if (i == lower_line.size() ||
        std::isspace(static_cast<unsigned char>(lower_line[i]))) {
      skip_ws();
      return lower_line.substr(i);
    }
  }
  return saw_marker ? lower_line.substr(i) : std::string_view{};
}

bool is_question_counter_line(std::string_view line) {
  if (!starts_with_ci(line, "question "))
    return false;
  size_t i = 9;
  while (i < line.size() &&
         std::isspace(static_cast<unsigned char>(line[i])))
    ++i;
  size_t d1 = i;
  while (i < line.size() &&
         std::isdigit(static_cast<unsigned char>(line[i])))
    ++i;
  if (i == d1 || i >= line.size() || line[i] != '/')
    return false;
  ++i;
  size_t d2 = i;
  while (i < line.size() &&
         std::isdigit(static_cast<unsigned char>(line[i])))
    ++i;
  if (i == d2)
    return false;
  return i == line.size() || line[i] == ':' ||
         std::isspace(static_cast<unsigned char>(line[i]));
}

bool starts_with_braille_spinner(std::string_view s);

bool is_live_interrupt_status_line(std::string_view line,
                                   bool above_upper_rule) {
  if (!contains_ci(line, "esc to interrupt"))
    return false;
  if (!above_upper_rule)
    return true;
  // Above the upper input rule, real Codex/Claude status lines end with
  // `esc to interrupt)` / `esc to interrupt` or a structured chrome suffix
  // like `) · 1 background terminal running · /ps to view · /stop to close`
  // (never inside quoted prose like `'... (13m 12s • esc to interrupt)'`)
  // and start with a status/spinner glyph.
  auto trimmed = trim(line);
  auto low = to_lower(trimmed);
  constexpr std::string_view kEsc = "esc to interrupt";
  auto pos = low.rfind(kEsc);
  if (pos == std::string::npos)
    return false;
  if (pos > 0 &&
      (low[pos - 1] == '\'' || low[pos - 1] == '"' || low[pos - 1] == '`'))
    return false;
  auto tail = std::string_view(low).substr(pos + kEsc.size());
  bool valid_tail = tail.empty() || tail == ")" ||
                    tail.starts_with(") · ") || tail.starts_with(") • ") ||
                    tail.starts_with(" · ") || tail.starts_with(" • ");
  if (!valid_tail)
    return false;
  if (!trimmed.empty() && (trimmed.back() == '\'' || trimmed.back() == '"' ||
                           trimmed.back() == '`'))
    return false;
  if (trimmed.ends_with("')") || trimmed.ends_with("\")") ||
      trimmed.ends_with("`)"))
    return false;
  if (starts_with_braille_spinner(trimmed))
    return true;
  static constexpr std::string_view status_prefixes[] = {
      "◦ ", "• ", "· ", "* ", "✳ ", "✶ ", "✻ ", "✽ ", "✢ ", "○ ", "● "};
  for (auto p : status_prefixes) {
    if (trimmed.starts_with(p))
      return true;
  }
  return false;
}

// Codex can keep running underneath its answer editor. Match the paired
// controls at the bottom, never a question mark or an option in prose.
// The input is trimmed, bottom first, with blank rows omitted.
std::optional<AgentState>
codex_inline_question(const std::vector<std::string> &recent) {
  size_t header = 0;
  while (header < recent.size() &&
         recent[header] != "• Queued follow-up inputs")
    ++header;

  // Each footer hint is a key binding and an exact action. Matching the
  // words independently also matches prose explaining those very controls.
  auto hint = [](std::string_view part, std::string_view label) {
    auto split = part.find(' ');
    return split != 0 && split != part.npos && part.substr(split + 1) == label;
  };
  bool compact = false;
  for (size_t i = 0; i < std::min<size_t>(header, 8); ++i) {
    std::string_view row = recent[i];
    if (!row.starts_with("? "))
      continue;
    row.remove_prefix(2);
    unsigned n{};
    auto [end, ec] = std::from_chars(row.data(), row.data() + row.size(), n);
    if (ec != std::errc{} || !n)
      continue;
    row.remove_prefix(end - row.data());
    std::string_view label = n == 1 ? " question" : " questions";
    if (!row.starts_with(label))
      continue;
    row.remove_prefix(label.size());
    if (!row.empty() && !row.starts_with(" · "))
      continue;
    // A remapped or unbound shortcut can remove the answer hint. The
    // header can in turn be clipped by a tall draft.
    if ((i && hint(recent[i - 1], "to answer")) ||
        (header < recent.size() && header == i + 1)) {
      compact = true;
      break;
    }
  }
  if (!compact) {
    bool submit = false, skip = false, back = false;
    for (size_t i = 0; i < std::min<size_t>(header, 4); ++i) {
      std::string_view row = recent[i];
      while (!row.empty()) {
        auto split = row.find("  ");
        auto part = row.substr(0, split);
        submit |= hint(part, "submit");
        skip |= hint(part, "skip");
        back |= hint(part, "main prompt") || hint(part, "prev question");
        if (split == row.npos)
          break;
        row.remove_prefix(split);
        while (row.starts_with(' '))
          row.remove_prefix(1);
      }
    }
    if (!submit || !skip || !back)
      return std::nullopt;
  }
  // Ignore all question text and draft rows, including approval phrases,
  // numbered options and the editor's selection caret. Check for activity
  // above the queue and for the main prompt below a collapsed question.
  if (header < recent.size() && header + 1 < recent.size() &&
      is_live_interrupt_status_line(recent[header + 1], true))
    return AgentState::Working;
  if (compact)
    for (size_t i = 0; i < std::min<size_t>(header, 5); ++i)
      if (recent[i].starts_with("›"))
        return AgentState::Idle;
  return AgentState::Unknown;
}

bool is_question_footer_line(std::string_view line, size_t numbered_options) {
  bool has_nav_arrows = contains_ci(line, "↑/↓ navigate") ||
                        contains_ci(line, "↑/↓ to navigate");
  bool has_nav_word =
      has_nav_arrows || contains_ci(line, "navigate") ||
      contains_ci(line, "↑/↓");
  bool has_select = contains_ci(line, "enter select") ||
                    contains_ci(line, "enter to select");
  bool has_toggle = contains_ci(line, "space toggle") ||
                    contains_ci(line, "space to toggle");
  bool has_submit = contains_ci(line, "enter submit") ||
                    contains_ci(line, "enter to submit") ||
                    contains_ci(line, "enter confirm");
  bool has_skip_or_cancel = contains_ci(line, "esc skip") ||
                            contains_ci(line, "esc to cancel") ||
                            contains_ci(line, "esc to interrupt");

  if (has_nav_arrows &&
      (has_select || has_toggle || has_submit || contains_ci(line, "esc skip") ||
       contains_ci(line, "→ next")))
    return true;
  if (has_select && (has_nav_word || has_skip_or_cancel))
    return true;
  if (has_toggle && (has_nav_word || has_submit || has_skip_or_cancel))
    return true;
  if (has_submit && numbered_options >= 2 &&
      (has_nav_word || has_skip_or_cancel ||
       contains_ci(line, "tab to add notes")))
    return true;
  return false;
}

bool starts_with_braille_spinner(std::string_view s) {
  // Real terminal spinner lines start with a single Braille glyph (U+2800..U+28FF:
  // UTF-8 E2 A0 80 .. E2 A3 BF) followed by whitespace or end-of-line.
  // Require start-of-line so Braille glyphs quoted inside reply prose never
  // latch screen:working.
  if (s.size() < 3)
    return false;
  uint8_t b0 = uint8_t(s[0]), b1 = uint8_t(s[1]);
  if (b0 != 0xE2 || b1 < 0xA0 || b1 > 0xA3)
    return false;
  if (s.size() == 3)
    return true;
  unsigned char next = static_cast<unsigned char>(s[3]);
  return next == ' ' || next == '\t';
}

bool is_horizontal_rule(std::string_view s) {
  if (s.size() < 6)
    return false;
  size_t glyphs = 0;
  for (size_t i = 0; i < s.size();) {
    unsigned char c = static_cast<unsigned char>(s[i]);
    if (c == '-' || c == '_' || c == '=' || c == ' ') {
      if (c != ' ')
        ++glyphs;
      ++i;
      continue;
    }
    // UTF-8 box-drawing horizontal rules: ─ (E2 94 80), ━ (E2 94 81),
    // ┄..┉ (E2 94 84..89), ═ (E2 95 90), ‾ (E2 80 BE)
    if (i + 2 < s.size() && c == 0xE2) {
      uint8_t b1 = uint8_t(s[i + 1]), b2 = uint8_t(s[i + 2]);
      if ((b1 == 0x94 && (b2 == 0x80 || b2 == 0x81 || (b2 >= 0x84 && b2 <= 0x8B))) ||
          (b1 == 0x95 && b2 == 0x90) || (b1 == 0x80 && b2 == 0xBE)) {
        ++glyphs;
        i += 3;
        continue;
      }
    }
    return false;
  }
  return glyphs >= 4;
}

std::filesystem::path proc(pid_t pid) {
  return std::filesystem::path("/proc") / std::to_string(pid);
}

std::vector<pid_t> children(pid_t pid) {
  std::ifstream in(proc(pid) / "task" / std::to_string(pid) / "children");
  std::vector<pid_t> result;
  pid_t child;
  while (result.size() < 64 && in >> child && child > 0)
    result.push_back(child);
  return result;
}

struct TtyProcess {
  pid_t group{}, session{}, foreground{};
  int tty{};
};

TtyProcess tty_process(pid_t pid) {
  // comm can contain whitespace and parentheses, unlike the numeric fields.
  std::ifstream file(proc(pid) / "stat");
  std::string stat;
  std::getline(file, stat, '\0');
  auto end = stat.rfind(')');
  if (end == std::string::npos)
    return {};
  std::istringstream fields(stat.substr(end + 1));
  char state;
  pid_t parent;
  TtyProcess p;
  if (fields >> state >> parent >> p.group >> p.session >> p.tty >>
      p.foreground)
    return p;
  return {};
}

std::string process_cwd(pid_t pid) {
  std::error_code ec;
  return std::filesystem::read_symlink(proc(pid) / "cwd", ec).string();
}

uint64_t boot_time_sec() {
  static uint64_t cached = []() -> uint64_t {
    std::ifstream in("/proc/stat");
    std::string line;
    while (std::getline(in, line)) {
      if (line.starts_with("btime ")) {
        uint64_t val = 0;
        auto [ptr, ec] =
            std::from_chars(line.data() + 6, line.data() + line.size(), val);
        if (ec == std::errc())
          return val;
      }
    }
    return 0;
  }();
  return cached;
}

uint64_t process_start_time_ms(pid_t pid) {
  uint64_t btime = boot_time_sec();
  long clk = sysconf(_SC_CLK_TCK);
  if (!btime || clk <= 0)
    return 0;
  std::ifstream file(proc(pid) / "stat");
  std::string stat;
  std::getline(file, stat, '\0');
  auto end = stat.rfind(')');
  if (end == std::string::npos || end + 2 >= stat.size())
    return 0;
  std::istringstream fields(stat.substr(end + 2));
  std::string tok;
  // Field 3 (state) is index 0 after ') '; field 22 (starttime) is index 19.
  for (int idx = 0; idx < 20; ++idx) {
    if (!(fields >> tok))
      return 0;
  }
  uint64_t ticks = 0;
  auto [ptr, ec] = std::from_chars(tok.data(), tok.data() + tok.size(), ticks);
  if (ec != std::errc())
    return 0;
  return btime * 1000ULL + (ticks * 1000ULL) / uint64_t(clk);
}

constexpr std::string_view kSessionIdChars =
    "abcdefghijklmnopqrstuvwxyzABCDEFGHIJKLMNOPQRSTUVWXYZ0123456789._-";

bool valid_session_id(std::string_view id) {
  return !id.empty() && id.size() <= 256 && !id.starts_with('-') &&
         id != "." && id != ".." &&
         id.find_first_not_of(kSessionIdChars) == std::string_view::npos;
}

std::string open_fd_session_id(pid_t pid, std::string_view harness) {
  std::error_code ec;
  auto fd_dir = proc(pid) / "fd";
  std::filesystem::directory_iterator it(
      fd_dir, std::filesystem::directory_options::skip_permission_denied, ec);
  if (ec)
    return {};
  size_t seen = 0;
  std::string fallback;
  for (std::filesystem::directory_iterator end;
       !ec && it != end && seen < 256; it.increment(ec), ++seen) {
    auto target = std::filesystem::read_symlink(it->path(), ec);
    if (ec) {
      ec.clear();
      continue;
    }
    auto id = session_id_from_fd_path(harness, target.native());
    if (id.empty())
      continue;
    // Prefer direct lock / rollout files over auxiliary task dirs when multiple
    // fds match on the same process.
    if (target.native().ends_with(".lock") ||
        target.native().ends_with(".jsonl"))
      return id;
    if (fallback.empty())
      fallback = std::move(id);
  }
  return fallback;
}

ForegroundAgent command_identity(pid_t pid) {
  // Only inspect the selected PTY's foreground job, never the global process
  // list or its environment. Keep unrelated arguments out of diagnostics.
  std::ifstream in(proc(pid) / "cmdline", std::ios::binary);
  std::string raw(32768, '\0');
  in.read(raw.data(), raw.size());
  raw.resize(size_t(in.gcount()));
  std::vector<std::string_view> args;
  for (size_t pos = 0; pos < raw.size();) {
    auto end = raw.find('\0', pos);
    if (end == raw.npos)
      break;
    args.emplace_back(raw.data() + pos, end - pos);
    pos = end + 1;
  }
  if (args.empty())
    return {};
  auto basename = [](std::string_view path) {
    return path.substr(path.rfind('/') + 1);
  };
  auto name = basename(args.front());
  size_t command = 0;
  if ((name == "node" || name == "nodejs" || name == "bun") &&
      args.size() > 1) {
    command = 1;
    name = basename(args[1]);
    if (name == "cli.js" &&
        args[1].find("/@anthropic-ai/claude-code/") != args[1].npos)
      name = "claude";
    if (name.ends_with(".js"))
      name.remove_suffix(3);
  }
  auto known = [](std::string_view h) {
    return h == "claude" || h == "codex" || h == "agy";
  };
  // Native CLIs can rewrite argv[0] to a title or a version. The executable
  // link survives that change (Claude's standalone installer uses versions/).
  std::string executable_name;
  if (!known(name)) {
    std::error_code ec;
    auto exe = std::filesystem::read_symlink(proc(pid) / "exe", ec);
    auto dir = exe.parent_path();
    executable_name =
        dir.filename() == "versions" && dir.parent_path().filename() == "claude"
            ? "claude"
            : exe.filename().string();
    if (!known(executable_name))
      return {};
    name = executable_name;
    command = 0;
  }
  ForegroundAgent found{std::string(name), {}, process_cwd(pid), pid,
                        process_start_time_ms(pid)};
  for (size_t i = command + 1; i < args.size(); ++i) {
    auto arg = args[i];
    std::string_view id;
    if (arg == "--")
      break;
    if (arg == "--resume" || arg == "--conversation" ||
        (name == "codex" && arg == "resume")) {
      if (i + 1 < args.size())
        id = args[i + 1];
    } else if (arg.starts_with("--conversation=") ||
               arg.starts_with("--resume=")) {
      id = arg.substr(arg.find('=') + 1);
    }
    if (valid_session_id(id)) {
      found.external_session_id = std::string(id);
      break;
    }
  }
  if (found.external_session_id.empty())
    found.external_session_id = open_fd_session_id(pid, found.harness);
  return found;
}
} // namespace

std::string session_id_from_fd_path(std::string_view harness,
                                    std::string_view target_path) {
  constexpr std::string_view kDeleted = " (deleted)";
  if (target_path.ends_with(kDeleted))
    target_path.remove_suffix(kDeleted.size());
  if (target_path.empty() || target_path.front() != '/')
    return {};

  auto take_single = [](std::string_view s) -> std::string {
    if (s.find('/') != std::string_view::npos || !valid_session_id(s))
      return {};
    return std::string(s);
  };

  if (harness == "agy") {
    constexpr std::string_view kPresence = "/.gemini/antigravity-cli/presence/";
    if (auto p = target_path.find(kPresence); p != std::string_view::npos) {
      auto rest = target_path.substr(p + kPresence.size());
      if (rest.ends_with(".lock")) {
        rest.remove_suffix(5);
        return take_single(rest);
      }
    }
    constexpr std::string_view kBrain = "/.gemini/antigravity-cli/brain/";
    if (auto p = target_path.find(kBrain); p != std::string_view::npos) {
      auto rest = target_path.substr(p + kBrain.size());
      auto slash = rest.find('/');
      if (slash != std::string_view::npos) {
        auto cid = rest.substr(0, slash);
        auto tail = rest.substr(slash + 1);
        if (tail == ".system_generated/logs/transcript.jsonl" ||
            tail == ".system_generated/logs/transcript_full.jsonl")
          return take_single(cid);
      }
    }
    return {};
  }

  if (harness == "codex") {
    constexpr std::string_view kLocks = "/.codex/thread-writer-locks/";
    if (auto p = target_path.find(kLocks); p != std::string_view::npos) {
      auto rest = target_path.substr(p + kLocks.size());
      if (rest.ends_with(".lock")) {
        rest.remove_suffix(5);
        return take_single(rest);
      }
    }
    constexpr std::string_view kSessions = "/.codex/sessions/";
    if (auto p = target_path.find(kSessions); p != std::string_view::npos) {
      auto slash = target_path.rfind('/');
      auto file = target_path.substr(slash + 1);
      constexpr std::string_view kPrefix = "rollout-";
      constexpr size_t kStampEnd =
          kPrefix.size() + sizeof("YYYY-MM-DDTHH-MM-SS") - 1;
      if (file.starts_with(kPrefix) && file.ends_with(".jsonl")) {
        auto stem = file.substr(0, file.size() - 6);
        if (stem.size() > kStampEnd + 1 && stem[kStampEnd] == '-')
          return take_single(stem.substr(kStampEnd + 1));
      }
    }
    return {};
  }

  if (harness == "claude") {
    constexpr std::string_view kProjects = "/.claude/projects/";
    if (auto p = target_path.find(kProjects); p != std::string_view::npos) {
      auto rest = target_path.substr(p + kProjects.size());
      auto slash = rest.find('/');
      if (slash != std::string_view::npos) {
        auto file = rest.substr(slash + 1);
        if (file.ends_with(".jsonl")) {
          file.remove_suffix(6);
          return take_single(file);
        }
      }
    }
    constexpr std::string_view kTmpPrefix = "/tmp/claude-";
    if (target_path.starts_with(kTmpPrefix)) {
      // /tmp/claude-<uid>/<project>/<session_id>/tasks
      auto rest = target_path.substr(kTmpPrefix.size());
      auto s1 = rest.find('/');
      if (s1 != std::string_view::npos) {
        auto after_uid = rest.substr(s1 + 1);
        auto s2 = after_uid.find('/');
        if (s2 != std::string_view::npos) {
          auto after_proj = after_uid.substr(s2 + 1);
          auto s3 = after_proj.find('/');
          auto cid = s3 == std::string_view::npos ? after_proj
                                                  : after_proj.substr(0, s3);
          if (cid.size() >= 8 && cid != "tasks" && cid != "subagents")
            return take_single(cid);
        }
      }
    }
    return {};
  }

  return {};
}

pid_t holder_pty_child(int fd) {
  ucred cred{};
  socklen_t len = sizeof cred;
  if (getsockopt(fd, SOL_SOCKET, SO_PEERCRED, &cred, &len) || cred.pid <= 0 ||
      cred.uid != geteuid())
    return -1;
  for (pid_t child : children(cred.pid)) {
    auto p = tty_process(child);
    if (p.session == child && p.tty)
      return child;
  }
  return -1;
}

ForegroundAgent inspect_pty_foreground(pid_t root) {
  if (root <= 0)
    return {};
  auto tty = tty_process(root);
  if (tty.session != root || !tty.tty)
    return {};
  ForegroundAgent fallback{{}, {}, process_cwd(root)};
  if (tty.foreground <= 0)
    return fallback;
  // A non-job-control shell and pipelines may share a process group. Walk
  // only this session, preferring the foreground group leader and its child.
  std::vector<pid_t> work{tty.foreground};
  if (root != tty.foreground)
    work.push_back(root);
  for (size_t i = 0; i < work.size(); ++i) {
    pid_t pid = work[i];
    auto p = tty_process(pid);
    if (p.session != root || p.tty != tty.tty)
      continue;
    if (p.group == tty.foreground) {
      auto agent = command_identity(pid);
      if (!agent.external_session_id.empty())
        return agent;
      if (!agent.harness.empty() && fallback.harness.empty())
        fallback = std::move(agent);
      else if (pid == tty.foreground && fallback.harness.empty()) {
        auto cwd = process_cwd(pid);
        if (!cwd.empty())
          fallback.cwd = std::move(cwd);
      }
    } else if (pid != root) {
      continue;
    }
    for (pid_t child : children(pid))
      if (work.size() < 64 &&
          std::find(work.begin(), work.end(), child) == work.end())
        work.push_back(child);
  }
  return fallback;
}

bool native_agent_path(std::string_view path, std::string_view harness) {
  if (harness != "codex" && harness != "claude" && harness != "agy")
    return false;
  std::filesystem::path exe(path);
  if (exe.filename() == harness)
    return true;
  // The native Claude installer points its symlink at a version number.
  auto dir = exe.parent_path();
  return harness == "claude" && dir.filename() == "versions" &&
         dir.parent_path().filename() == "claude" && !exe.filename().empty() &&
         exe.filename().string().find_first_not_of("0123456789.") == std::string::npos;
}

bool direct_agent(pid_t root, std::string_view harness) {
  if (root <= 0)
    return false;
  auto tty = tty_process(root);
  if (tty.session != root || tty.foreground != root || !tty.tty)
    return false;
  std::error_code ec;
  auto actual = std::filesystem::read_symlink(proc(root) / "exe", ec);
  return !ec && native_agent_path(actual.native(), harness);
}

bool empty_agent_prompt(const TerminalFrame &frame, std::string_view harness,
                        bool prompt_v2) {
  if (!frame.is_full_snapshot || !frame.cursor.visible ||
      frame.changed.size() != frame.rows || frame.cursor.y >= frame.rows ||
      frame.cursor.x > 2 || frame.cursor.x >= frame.cols)
    return false;
  for (size_t i = 0; i < frame.changed.size(); ++i)
    if (frame.changed[i].y != i || frame.changed[i].cells.size() != frame.cols)
      return false;
  const auto lines = frame_plain_lines(frame);
  const size_t y = frame.cursor.y;
  const bool padded = lines.size() - y > 6;
  // Match exactly the single NBSP painted by Claude after its chevron.
  // Never trim Unicode whitespace from a draft or from another harness.
  const bool nbsp = harness == "claude" && lines[y] == "❯\u00a0";
  if (padded || nbsp) {
    if (!prompt_v2 || frame.cursor.x != 2 || !y || y + 1 >= lines.size() ||
        !is_horizontal_rule(lines[y - 1]) || !is_horizontal_rule(lines[y + 1]))
      return false;
    // agy can leave unused rows below its own footer. Require a complete,
    // adjacent prompt box, the shortcuts footer and only blank rows after it.
    if (padded) {
      const auto &footer = lines[y + 2];
      if (harness != "agy" || lines[y] != ">" ||
          !(footer == "? for shortcuts" || footer.starts_with("? for shortcuts  ")) ||
          std::any_of(lines.begin() + y + 3, lines.end(),
                      [](const auto &row) { return !row.empty(); }))
        return false;
    }
    // An explicit idle report cannot overrule visible approval or activity.
    AgentStatusTracker visible(frame.session_id);
    visible.set_identity(std::string(harness), "");
    visible.observe_screen(lines);
    if (visible.status().state != AgentState::Idle)
      return false;
  }
  auto prompt = trim(lines[y]);
  bool empty = (harness == "codex" &&
                (prompt == "›" || prompt == "› Ask Codex to do anything")) ||
               (harness == "claude" && (prompt == "❯" || nbsp)) ||
               (harness == "agy" && prompt == ">");
  if (!empty)
    return false;
  // A cursor at the start of a draft, pending submit, or running round is
  // not a ready prompt. Check chrome independently of explicit hook status.
  bool upper_rule = false;
  for (size_t i = y > 6 ? y - 6 : 0; i < lines.size(); ++i) {
    auto line = trim(lines[i]);
    if (i < y && is_horizontal_rule(line))
      upper_rule = true;
    if (contains_ci(line, "esc to interrupt") ||
        contains_ci(line, "esc to cancel") ||
        contains_ci(line, "tab to queue") ||
        contains_ci(line, "pasted content") ||
        contains_ci(line, "queued follow-up"))
      return false;
  }
  // Reject a continuation line inside the input box, even with an empty
  // first line. An absent frame is insufficient evidence of a blank input.
  if (!upper_rule || y == 0 || !is_horizontal_rule(trim(lines[y - 1])))
    return false;
  for (size_t i = y + 1; i < lines.size(); ++i) {
    auto line = trim(lines[i]);
    if (!line.empty())
      return is_horizontal_rule(line);
  }
  return false;
}

std::string visible_agent_harness(const std::vector<std::string> &lines) {
  // A branded banner outweighs another model mentioned in a conversation
  // or a shared mode label in the footer.
  std::string model;
  bool accept_edits = false;
  for (auto it = lines.rbegin(); it != lines.rend(); ++it) {
    auto s = to_lower(*it);
    if (s.find("claude code") != s.npos)
      return "claude";
    if (s.find("openai codex") != s.npos || s.find("ask codex") != s.npos)
      return "codex";
    if (s.find("antigravity") != s.npos)
      return "agy";
    accept_edits |= s.find("accept-edits") != s.npos;
    if (model.empty()) {
      if (s.find("gemini 4") != s.npos)
        model = "agy";
      else if (s.find("gpt-6") != s.npos)
        model = "codex";
      else if (s.find("opus ") != s.npos || s.find("sonnet ") != s.npos)
        model = "claude";
    }
  }
  return model.empty() && accept_edits ? "agy" : model;
}

AgentStatusUpdate with_detected_identity(AgentStatusUpdate status,
                                         const ForegroundAgent &process,
                                         const std::string &screen_harness) {
  if (status.harness.empty())
    status.harness = process.harness.empty() ? screen_harness : process.harness;
  if (status.external_session_id.empty() && status.harness == process.harness)
    status.external_session_id = process.external_session_id;
  return status;
}

const char *agent_state_name(AgentState s) {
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

std::optional<AgentState> parse_agent_state(std::string_view s) {
  auto low = to_lower(trim(s));
  if (low == "unknown" || low == "none")
    return AgentState::Unknown;
  if (low == "idle" || low == "ready" || low == "waiting" || low == "done")
    return AgentState::Idle;
  if (low == "working" || low == "busy" || low == "running" ||
      low == "thinking")
    return AgentState::Working;
  if (low == "blocked" || low == "attention" || low == "approval" ||
      low == "needs_input" || low == "prompt")
    return AgentState::Blocked;
  if (low == "exited" || low == "stopped")
    return AgentState::Exited;
  return {};
}

std::optional<AgentReport> parse_osc7501_payload(SessionId sid,
                                                 std::string_view raw) {
  auto body = trim(raw);
  if (body.empty() || body.size() > 4096)
    return {};
  AgentReport r;
  r.session_id = sid;
  r.source = "osc7501";
  if (body.front() == '{') {
    if (auto st = json_string_field(body, "state")) {
      if (auto parsed = parse_agent_state(*st))
        r.state = *parsed;
      else
        return {};
    } else {
      return {};
    }
    if (auto d = json_string_field(body, "detail"))
      r.detail = *d;
    if (auto h = json_string_field(body, "harness"))
      r.harness = *h;
    if (auto src = json_string_field(body, "source"))
      r.source = *src;
    if (auto ext = json_string_field(body, "session_id"))
      r.external_session_id = *ext;
    if (auto seq = json_uint_field(body, "seq"))
      r.seq = *seq;
    return r;
  }
  // Key=value;key2=value2 form
  bool found_state = false;
  size_t pos = 0;
  while (pos < body.size()) {
    size_t semi = body.find(';', pos);
    if (semi == std::string::npos)
      semi = body.size();
    auto part = body.substr(pos, semi - pos);
    pos = semi + 1;
    size_t eq = part.find('=');
    if (eq == std::string::npos) {
      if (!found_state) {
        if (auto parsed = parse_agent_state(part)) {
          r.state = *parsed;
          found_state = true;
        }
      }
      continue;
    }
    auto k = to_lower(trim(part.substr(0, eq)));
    auto v = trim(part.substr(eq + 1));
    if (k == "state" || k == "status") {
      if (auto parsed = parse_agent_state(v)) {
        r.state = *parsed;
        found_state = true;
      }
    } else if (k == "detail" || k == "msg" || k == "message") {
      r.detail = v;
    } else if (k == "harness") {
      r.harness = v;
    } else if (k == "source") {
      r.source = v;
    } else if (k == "session_id") {
      r.external_session_id = v;
    } else if (k == "seq") {
      uint64_t seq_val = 0;
      auto [ptr, ec] =
          std::from_chars(v.data(), v.data() + v.size(), seq_val);
      if (ec == std::errc())
        r.seq = seq_val;
    }
  }
  if (!found_state)
    return {};
  return r;
}

std::vector<AgentReport>
Osc7501Scanner::feed(SessionId sid, std::span<const uint8_t> bytes) {
  std::vector<AgentReport> out;
  for (uint8_t b : bytes) {
    switch (phase) {
    case Phase::Ground:
      if (b == 0x1B)
        phase = Phase::Esc;
      break;
    case Phase::Esc:
      if (b == ']') {
        phase = Phase::OscNum;
        num_buf.clear();
      } else {
        phase = (b == 0x1B) ? Phase::Esc : Phase::Ground;
      }
      break;
    case Phase::OscNum:
      if (b >= '0' && b <= '9' && num_buf.size() < 8) {
        num_buf.push_back(char(b));
      } else if (b == ';' && num_buf == "7501") {
        phase = Phase::Payload;
        payload.clear();
      } else {
        phase = (b == 0x1B) ? Phase::Esc : Phase::Ground;
      }
      break;
    case Phase::Payload:
      if (b == 0x07) {
        if (auto rep = parse_osc7501_payload(sid, payload))
          out.push_back(std::move(*rep));
        payload.clear();
        phase = Phase::Ground;
      } else if (b == 0x1B) {
        phase = Phase::PayloadEsc;
      } else if (payload.size() < 4096) {
        payload.push_back(char(b));
      } else {
        payload.clear();
        phase = Phase::Ground;
      }
      break;
    case Phase::PayloadEsc:
      if (b == '\\') {
        if (auto rep = parse_osc7501_payload(sid, payload))
          out.push_back(std::move(*rep));
        payload.clear();
        phase = Phase::Ground;
      } else {
        payload.clear();
        phase = (b == ']') ? Phase::OscNum : Phase::Ground;
        num_buf.clear();
      }
      break;
    }
  }
  return out;
}

std::vector<std::string> frame_plain_lines(const TerminalFrame &frame) {
  std::vector<std::string> lines;
  lines.reserve(frame.changed.size());
  for (const auto &row : frame.changed) {
    std::string line;
    line.reserve(row.cells.size());
    for (const auto &cell : row.cells) {
      if (cell.grapheme.empty()) {
        line.push_back(' ');
      } else {
        for (uint32_t cp : cell.grapheme)
          append_utf8(line, cp);
      }
    }
    while (!line.empty() && line.back() == ' ')
      line.pop_back();
    lines.push_back(std::move(line));
  }
  return lines;
}

AgentStatusTracker::AgentStatusTracker(SessionId id) : sid(id) {
  resolved.session_id = sid;
  resolved.state = AgentState::Unknown;
  resolved.source = "unknown";
}

void AgentStatusTracker::set_identity(std::string h, std::string ext_id) {
  if (!h.empty())
    harness = std::move(h);
  if (!ext_id.empty())
    external_session_id = std::move(ext_id);
  recompute();
}

void AgentStatusTracker::set_alive(bool is_alive) {
  alive = is_alive;
  recompute();
}

void AgentStatusTracker::apply_report(const AgentReport &r) {
  bool is_hook = (to_lower(r.source) == "hook");
  if (is_hook) {
    // Reject stale hook sequence numbers
    if (has_hook && r.seq > 0 && hook_report.seq > 0 &&
        r.seq < hook_report.seq)
      return;
    // If we know the session's external_session_id and hook specifies a
    // different one, ignore mismatched hook events!
    if (!external_session_id.empty() && !r.external_session_id.empty() &&
        external_session_id != r.external_session_id)
      return;
    if (!r.harness.empty())
      harness = r.harness;
    if (!r.external_session_id.empty())
      external_session_id = r.external_session_id;
    has_hook = true;
    hook_report = r;
  } else {
    if (has_explicit && r.seq > 0 && explicit_report.seq > 0 &&
        r.seq < explicit_report.seq)
      return;
    if (!r.harness.empty())
      harness = r.harness;
    if (!r.external_session_id.empty())
      external_session_id = r.external_session_id;
    has_explicit = true;
    explicit_report = r;
    if (explicit_report.source.empty())
      explicit_report.source = "report";
  }
  recompute();
}

void AgentStatusTracker::observe_screen(const std::vector<std::string> &lines) {
  screen_state = AgentState::Unknown;
  screen_source.clear();
  screen_detail.clear();
  screen_is_approval = false;
  screen_question_pending = false;

  // Scan bottom ~16 non-empty lines for approval prompts, spinners, and prompts
  std::vector<std::string> recent;
  for (auto it = lines.rbegin(); it != lines.rend() && recent.size() < 16;
       ++it) {
    auto t = trim(*it);
    if (!t.empty())
      recent.push_back(std::move(t));
  }

  if (harness == "codex") {
    if (auto activity = codex_inline_question(recent)) {
      screen_question_pending = true;
      screen_state = *activity;
      if (*activity != AgentState::Unknown)
        screen_source = *activity == AgentState::Working ? "screen:working"
                                                        : "screen:prompt";
      recompute();
      return;
    }
  }

  bool has_idle_shortcuts_footer = false;
  for (size_t i = 0; i < std::min<size_t>(recent.size(), 3); ++i) {
    if (contains_ci(recent[i], "? for shortcuts") ||
        contains_ci(recent[i], "shift+tab") ||
        contains_ci(recent[i], "ctrl+c to exit")) {
      has_idle_shortcuts_footer = true;
      break;
    }
  }
  bool idle_prompt_visible = false;
  if (has_idle_shortcuts_footer) {
    for (size_t i = 0; i < std::min<size_t>(recent.size(), 5); ++i) {
      const auto &l = recent[i];
      if (l == ">" || (l.starts_with("> ") && !is_numbered_option_line(l)) ||
          (l.starts_with("❯") && !is_numbered_option_line(l)) ||
          (l.starts_with("›") && !is_numbered_option_line(l)) ||
          l.starts_with("codex>") || l.starts_with("agy>")) {
        idle_prompt_visible = true;
        break;
      }
    }
  }

  // 1. High-priority approval / confirmation prompt detection
  // Lowercase literals let us fold each line once and keep its original detail.
  // Classic markers always apply (also relied on by empty_agent_prompt safety);
  // agy-specific dialog headers/options are gated on !idle_prompt_visible so
  // reply prose quoting them above an idle `>` + `? for shortcuts` prompt
  // cannot false-trigger Blocked.
  static constexpr std::string_view approval_headers[] = {
      "run this command?",
      "accept this file edit?",
      "allow calling this tool?",
      "allow access to this file?",
      "allow access to this url?",
      "allow creation of this file?",
      "allow administrator elevation?",
      "allow remote debugging?",
      "allow sandbox bypass for command execution?",
  };
  static constexpr std::string_view classic_approval_markers[] = {
      "do you want to proceed",
      "allow once",
      "allow for this session",
      "allow always",
      "approve this",
      "approve tool",
      "permission requested",
      "waiting for approval",
      "waiting for confirmation",
      "yes, allow",
      "[y/n]",
      "[y/n/a]",
  };
  static constexpr std::string_view agy_approval_markers[] = {
      "allow for this conversation",
      "allow for this task",
      "yes, and always allow",
      "yes, and always grant permission",
      "yes, grant permission",
      "yes, accept this change",
      "no, and always deny",
      "edit/expand command",
      "scroll full command",
  };
  static constexpr std::string_view option_approval_prefixes[] = {
      "yes, proceed",
      "yes, approve",
      "yes, elevate",
      "no, reject this change",
      "no, deny permission",
      "no, deny access",
      "no, deny creation",
      "no, deny tool call",
  };
  {
    std::string header_detail;
    std::string marker_detail;
    for (const auto &line : recent) {
      const auto lower = to_lower(line);
      if (!idle_prompt_visible && header_detail.empty()) {
        for (auto hdr : approval_headers) {
          if (lower.find(hdr) != std::string::npos) {
            header_detail = truncate_utf8(line, 96);
            break;
          }
        }
      }
      if (marker_detail.empty()) {
        bool matched = false;
        for (auto pat : classic_approval_markers) {
          if (lower.find(pat) != std::string::npos) {
            matched = true;
            break;
          }
        }
        if (!matched && !idle_prompt_visible) {
          for (auto pat : agy_approval_markers) {
            if (lower.find(pat) != std::string::npos) {
              matched = true;
              break;
            }
          }
          if (!matched) {
            auto opt = strip_approval_option_prefix(lower);
            if (!opt.empty()) {
              for (auto pref : option_approval_prefixes) {
                if (opt.starts_with(pref)) {
                  matched = true;
                  break;
                }
              }
              if (!matched && opt.starts_with("no, and tell ") &&
                  opt.find("what to do differently") != std::string_view::npos) {
                matched = true;
              }
            }
          }
        }
        if (matched)
          marker_detail = truncate_utf8(line, 96);
      }
    }
    if (!header_detail.empty() || !marker_detail.empty()) {
      // If a tall multi-line command pushed the approval header above the bottom
      // 16 lines, look slightly further up (up to 28 non-empty lines) for it so
      // the notification body still shows e.g. "Run this command?".
      if (header_detail.empty() && !idle_prompt_visible) {
        size_t non_empty = 0;
        for (auto it = lines.rbegin(); it != lines.rend() && non_empty < 28;
             ++it) {
          auto t = trim(*it);
          if (t.empty())
            continue;
          ++non_empty;
          if (non_empty <= recent.size())
            continue;
          const auto lower = to_lower(t);
          for (auto hdr : approval_headers) {
            if (lower.find(hdr) != std::string::npos) {
              header_detail = truncate_utf8(t, 96);
              break;
            }
          }
          if (!header_detail.empty())
            break;
        }
      }
      screen_state = AgentState::Blocked;
      screen_source = "screen:approval";
      screen_detail = !header_detail.empty() ? std::move(header_detail)
                                             : std::move(marker_detail);
      screen_is_approval = true;
      recompute();
      return;
    }
  }

  // 1b. Interactive multi-choice question TUI detection (agy ask_question,
  //     Claude Code AskUserQuestion, Codex request_user_input).
  {
    const size_t footer_n = std::min<size_t>(recent.size(), 4);

    size_t numbered_options = 0;
    for (const auto &line : recent) {
      if (is_numbered_option_line(line))
        ++numbered_options;
    }

    bool is_question_tui = false;
    if (!has_idle_shortcuts_footer) {
      for (size_t i = 0; i < footer_n; ++i) {
        if (is_question_footer_line(recent[i], numbered_options)) {
          is_question_tui = true;
          break;
        }
      }
      // Structural fallback for agy `Question` + horizontal rule + `Question N/M:`
      // (e.g. if the footer wrapped/clipped on a narrow terminal).
      if (!is_question_tui && recent.size() >= 3) {
        std::vector<std::string_view> chrono(recent.rbegin(), recent.rend());
        bool saw_header_rule = false;
        bool saw_counter = false;
        for (size_t k = 0; k < chrono.size(); ++k) {
          auto low = to_lower(chrono[k]);
          if ((low == "question" || low == "questions") &&
              k + 1 < chrono.size() && is_horizontal_rule(chrono[k + 1])) {
            saw_header_rule = true;
          } else if (saw_header_rule && is_question_counter_line(chrono[k])) {
            saw_counter = true;
          }
        }
        bool has_cancel_footer = false;
        for (size_t i = 0; i < std::min<size_t>(recent.size(), 2); ++i) {
          if (contains_ci(recent[i], "esc to cancel") ||
              contains_ci(recent[i], "esc skip"))
            has_cancel_footer = true;
        }
        if (saw_counter && (numbered_options >= 2 || has_cancel_footer))
          is_question_tui = true;
      }
    }

    if (is_question_tui) {
      std::vector<std::string_view> chrono(recent.rbegin(), recent.rend());
      std::string detail;
      // Priority 1: `Question N/M: <text>` (or `Question N/M` + next line)
      for (size_t k = 0; k < chrono.size(); ++k) {
        if (!is_question_counter_line(chrono[k]))
          continue;
        auto colon = chrono[k].find(':');
        if (colon != std::string_view::npos &&
            !trim(chrono[k].substr(colon + 1)).empty()) {
          detail = truncate_utf8(chrono[k], 96);
        } else if (k + 1 < chrono.size() && !is_horizontal_rule(chrono[k + 1]) &&
                   !is_numbered_option_line(chrono[k + 1]) &&
                   !is_question_footer_line(chrono[k + 1], numbered_options)) {
          detail = truncate_utf8(
              std::string(chrono[k]) + ": " + std::string(chrono[k + 1]), 96);
        } else {
          detail = truncate_utf8(chrono[k], 96);
        }
        break;
      }
      // Priority 2: question prompt line directly above the first numbered option
      if (detail.empty()) {
        std::optional<size_t> first_opt;
        for (size_t k = 0; k < chrono.size(); ++k) {
          if (is_numbered_option_line(chrono[k])) {
            first_opt = k;
            break;
          }
        }
        if (first_opt && *first_opt > 0) {
          std::string fallback_line;
          for (size_t k = *first_opt; k-- > 0;) {
            auto line = chrono[k];
            if (is_horizontal_rule(line))
              break;
            auto low = to_lower(line);
            if (low == "question" || low == "questions")
              break;
            if (line.ends_with('?')) {
              detail = truncate_utf8(line, 96);
              break;
            }
            if (fallback_line.empty() && !line.starts_with("☐") &&
                !line.starts_with("☑"))
              fallback_line = truncate_utf8(line, 96);
          }
          if (detail.empty() && !fallback_line.empty())
            detail = std::move(fallback_line);
        }
      }
      if (detail.empty())
        detail = "Waiting for answer";

      screen_state = AgentState::Blocked;
      screen_source = "screen:question";
      screen_detail = std::move(detail);
      screen_is_approval = true;
      recompute();
      return;
    }
  }

  // 2. Harness-aware screen classifier (working vs idle — NEVER collapses
  //    arbitrary shell output into idle!)
  std::string detected_harness = visible_agent_harness(recent);
  std::string effective_harness =
      !harness.empty() ? harness : detected_harness;
  bool known_harness = !effective_harness.empty();
  for (const auto &line : recent) {
    if (contains_ci(line, "claude code") || contains_ci(line, "codex") ||
        contains_ci(line, "antigravity") ||
        contains_ci(line, "esc to interrupt") ||
        contains_ci(line, "esc to cancel"))
      known_harness = true;
  }

  if (known_harness) {
    // Only inspect the bottom status/prompt chrome (<= 6 non-empty lines) so
    // prose above the input separator mentioning spinners or "thinking..."
    // cannot pin screen:working.
    const size_t chrome_n = std::min<size_t>(recent.size(), 6);
    bool has_rule = false;
    bool has_shortcuts_footer = false;
    for (size_t i = 0; i < chrome_n; ++i) {
      if (is_horizontal_rule(recent[i]))
        has_rule = true;
      if (i < 4 && (contains_ci(recent[i], "? for shortcuts") ||
                    contains_ci(recent[i], "shift+tab") ||
                    contains_ci(recent[i], "ctrl+c to exit")))
        has_shortcuts_footer = true;
    }

    auto is_idle_prompt_line = [&](std::string_view line) -> bool {
      if (line.starts_with("❯") || line.starts_with("›") ||
          line.starts_with("codex>") || line.starts_with("agy>") ||
          contains_ci(line, "try \""))
        return true;
      // Antigravity (`agy`) renders a plain ASCII `>` prompt between horizontal
      // rules with `? for shortcuts` in the footer.
      if ((line == ">" || line.starts_with("> ")) &&
          (has_rule || has_shortcuts_footer))
        return true;
      return false;
    };

    // Locate any visible idle prompt in the bottom 5 lines first, and track
    // whether the live chrome explicitly shows `esc to interrupt`.
    std::optional<size_t> prompt_idx;
    for (size_t i = 0; i < std::min<size_t>(recent.size(), 5); ++i) {
      if (is_idle_prompt_line(recent[i])) {
        prompt_idx = i;
        break;
      }
    }

    // Find the upper horizontal rule framing the input box (if any) so prose
    // printed above the input box is ignored when idle.
    std::optional<size_t> upper_rule_idx;
    if (prompt_idx) {
      for (size_t i = *prompt_idx + 1;
           i < std::min<size_t>(recent.size(), 8); ++i) {
        if (is_horizontal_rule(recent[i])) {
          upper_rule_idx = i;
          break;
        }
      }
    }

    size_t work_scan_n = std::min<size_t>(recent.size(), chrome_n);
    if (upper_rule_idx) {
      size_t detail_top = *upper_rule_idx + 1;
      while (detail_top <
                 std::min<size_t>(recent.size(), *upper_rule_idx + 8) &&
             (recent[detail_top].starts_with("└") ||
              recent[detail_top].starts_with("├") ||
              recent[detail_top].starts_with("│"))) {
        ++detail_top;
      }
      work_scan_n = std::min<size_t>(
          recent.size(),
          std::min<size_t>(std::max<size_t>(*upper_rule_idx + 4, detail_top + 2),
                           14));
    }

    // Antigravity (`agy`) keeps its framed `>` input box visible while working,
    // printing `esc to cancel` in the bottom footer (below upper_rule_idx) and
    // the live spinner above the upper rule.
    bool has_cancel_footer = false;
    for (size_t i = 0; i < std::min<size_t>(recent.size(), 3); ++i) {
      if (upper_rule_idx && i >= *upper_rule_idx)
        break;
      if (contains_ci(recent[i], "esc to cancel")) {
        has_cancel_footer = true;
        break;
      }
    }
    if (has_cancel_footer) {
      std::string detail = "Working";
      for (size_t i = 0; i < std::min<size_t>(recent.size(), 10); ++i) {
        const auto &line = recent[i];
        if (starts_with_braille_spinner(line) ||
            starts_with_ci(line, "thinking…") ||
            starts_with_ci(line, "thinking...") ||
            starts_with_ci(line, "working…") ||
            starts_with_ci(line, "working...")) {
          detail = truncate_utf8(line, 96);
          break;
        }
      }
      screen_state = AgentState::Working;
      screen_source = "screen:working";
      screen_detail = std::move(detail);
      recompute();
      return;
    }

    for (size_t i = 0; i < work_scan_n; ++i) {
      const auto &line = recent[i];
      bool above_rule = (upper_rule_idx && i > *upper_rule_idx);
      bool explicit_interrupt =
          is_live_interrupt_status_line(line, above_rule);
      // Ignore prose sitting strictly above the input box's upper rule unless
      // it is an unquoted live `esc to interrupt` status line (e.g. Codex).
      if (above_rule && !explicit_interrupt)
        continue;
      if (starts_with_braille_spinner(line) || explicit_interrupt ||
          starts_with_ci(line, "thinking…") ||
          starts_with_ci(line, "thinking...") ||
          starts_with_ci(line, "working…") ||
          starts_with_ci(line, "working...")) {
        screen_state = AgentState::Working;
        screen_source = "screen:working";
        screen_detail = truncate_utf8(line, 96);
        recompute();
        return;
      }
    }

    if (prompt_idx) {
      screen_state = AgentState::Idle;
      screen_source = "screen:prompt";
      screen_detail = "Ready for input";
      recompute();
      return;
    }
  }

  // Default: explicit Unknown (never collapsed into Idle!)
  recompute();
}

void AgentStatusTracker::observe_frame(const TerminalFrame &frame) {
  observe_screen(frame_plain_lines(frame));
}

void AgentStatusTracker::recompute() {
  AgentStatusUpdate next;
  next.session_id = sid;
  next.harness = harness;
  next.external_session_id = external_session_id;

  if (!alive) {
    next.state = AgentState::Exited;
    next.source = "process";
    next.detail = "Process exited";
  } else if (has_explicit && explicit_report.state != AgentState::Unknown) {
    // Precedence 1: Explicit OSC 7501 or structured AgentReport
    // (Exception: if explicit is Working and a visible approval prompt appears
    // AFTER? No: explicit OSC 7501 is authoritative by contract; harnesses
    // emitting OSC 7501 emit blocked themselves, while non-OSC harnesses don't
    // have has_explicit set.)
    next.state = explicit_report.state;
    next.source = explicit_report.source;
    next.detail = explicit_report.detail;
    next.seq = explicit_report.seq;
  } else if (screen_is_approval) {
    // Precedence 2: Visible approval / blocked prompt on screen
    next.state = AgentState::Blocked;
    next.source = screen_source;
    next.detail = screen_detail;
  } else if (has_hook && hook_report.state != AgentState::Unknown) {
    // Precedence 3: Hook state
    next.state = hook_report.state;
    next.source = hook_report.source;
    next.detail = hook_report.detail;
    next.seq = hook_report.seq;
  } else if (screen_state != AgentState::Unknown) {
    // Precedence 4: Screen classifier
    next.state = screen_state;
    next.source = screen_source;
    next.detail = screen_detail;
  } else {
    // Precedence 5: Explicit Unknown (never collapsed into Idle!)
    next.state = AgentState::Unknown;
    next.source = "unknown";
    next.detail.clear();
  }

  if (screen_question_pending && harness == "codex")
    mark_question_pending(next);

  if (next.state != resolved.state || next.source != resolved.source ||
      next.detail != resolved.detail || next.harness != resolved.harness ||
      next.external_session_id != resolved.external_session_id ||
      next.seq != resolved.seq) {
    resolved = std::move(next);
    dirty = true;
  }
}

bool AgentStatusTracker::take_changed() {
  bool was = dirty;
  dirty = false;
  return was;
}

} // namespace side2
