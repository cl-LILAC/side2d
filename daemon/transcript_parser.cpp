#include "daemon/transcript_parser.hpp"
#include <algorithm>
#include <array>
#include <cctype>
#include <charconv>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <filesystem>
#include <sys/stat.h>

namespace side2 {
namespace {
namespace fs = std::filesystem;
using json = nlohmann::json;

std::string to_lower_ascii(std::string_view s) {
  std::string out;
  out.reserve(s.size());
  for (unsigned char c : s)
    out.push_back(static_cast<char>(std::tolower(c)));
  return out;
}

std::string_view trim_view(std::string_view s) {
  while (!s.empty() &&
         std::isspace(static_cast<unsigned char>(s.front())) != 0)
    s.remove_prefix(1);
  while (!s.empty() &&
         std::isspace(static_cast<unsigned char>(s.back())) != 0)
    s.remove_suffix(1);
  return s;
}

std::string trim_str(std::string_view s) { return std::string(trim_view(s)); }

std::string sanitize_utf8(std::string_view s) {
  std::string out;
  out.reserve(s.size());
  size_t i = 0;
  const size_t n = s.size();
  while (i < n) {
    unsigned char b0 = static_cast<unsigned char>(s[i]);
    if (b0 < 0x80) {
      out.push_back(static_cast<char>(b0));
      ++i;
      continue;
    }
    auto is_cont = [&](size_t idx) {
      return idx < n &&
             (static_cast<unsigned char>(s[idx]) & 0xC0) == 0x80;
    };
    if ((b0 & 0xE0) == 0xC0 && is_cont(i + 1)) {
      uint32_t cp = ((b0 & 0x1F) << 6) |
                    (static_cast<unsigned char>(s[i + 1]) & 0x3F);
      if (cp >= 0x80) {
        out.append(s.substr(i, 2));
        i += 2;
        continue;
      }
    } else if ((b0 & 0xF0) == 0xE0 && is_cont(i + 1) && is_cont(i + 2)) {
      uint32_t cp =
          ((b0 & 0x0F) << 12) |
          ((static_cast<unsigned char>(s[i + 1]) & 0x3F) << 6) |
          (static_cast<unsigned char>(s[i + 2]) & 0x3F);
      if (cp >= 0x800 && !(cp >= 0xD800 && cp <= 0xDFFF)) {
        out.append(s.substr(i, 3));
        i += 3;
        continue;
      }
    } else if ((b0 & 0xF8) == 0xF0 && is_cont(i + 1) && is_cont(i + 2) &&
               is_cont(i + 3)) {
      uint32_t cp =
          ((b0 & 0x07) << 18) |
          ((static_cast<unsigned char>(s[i + 1]) & 0x3F) << 12) |
          ((static_cast<unsigned char>(s[i + 2]) & 0x3F) << 6) |
          (static_cast<unsigned char>(s[i + 3]) & 0x3F);
      if (cp >= 0x10000 && cp <= 0x10FFFF) {
        out.append(s.substr(i, 4));
        i += 4;
        continue;
      }
    }
    out.append("\xEF\xBF\xBD");
    ++i;
  }
  return out;
}

std::string cap_utf8(std::string_view s, size_t max_bytes) {
  std::string clean = sanitize_utf8(s);
  if (clean.size() <= max_bytes)
    return clean;
  size_t cut = max_bytes;
  while (cut > 0 &&
         (static_cast<unsigned char>(clean[cut]) & 0xC0) == 0x80) {
    --cut;
  }
  size_t omitted = clean.size() - cut;
  clean.resize(cut);
  clean.append("\n\xE2\x80\xA6 (");
  clean.append(std::to_string(omitted));
  clean.append(" more bytes)");
  return clean;
}

std::string first_line(std::string_view s) {
  s = trim_view(s);
  size_t nl = s.find('\n');
  if (nl != std::string_view::npos)
    s = s.substr(0, nl);
  if (!s.empty() && s.back() == '\r')
    s.remove_suffix(1);
  return sanitize_utf8(s);
}

std::string get_string(const json &obj, std::string_view key) {
  if (!obj.is_object())
    return {};
  auto it = obj.find(std::string(key));
  if (it == obj.end() || !it->is_string())
    return {};
  return it->get<std::string>();
}

bool get_bool(const json &obj, std::string_view key, bool fallback = false) {
  if (!obj.is_object())
    return fallback;
  auto it = obj.find(std::string(key));
  if (it == obj.end() || !it->is_boolean())
    return fallback;
  return it->get<bool>();
}

std::optional<int64_t> get_int64(const json &obj, std::string_view key) {
  if (!obj.is_object())
    return std::nullopt;
  auto it = obj.find(std::string(key));
  if (it == obj.end())
    return std::nullopt;
  if (it->is_number_integer())
    return it->get<int64_t>();
  if (it->is_number_unsigned())
    return static_cast<int64_t>(it->get<uint64_t>());
  return std::nullopt;
}

std::string format_timestamp(const json &v) {
  if (v.is_string()) {
    const std::string &s = v.get_ref<const std::string &>();
    auto match_hm = [&](size_t pos) -> std::string {
      if (pos + 5 <= s.size() &&
          std::isdigit(static_cast<unsigned char>(s[pos])) &&
          std::isdigit(static_cast<unsigned char>(s[pos + 1])) &&
          s[pos + 2] == ':' &&
          std::isdigit(static_cast<unsigned char>(s[pos + 3])) &&
          std::isdigit(static_cast<unsigned char>(s[pos + 4]))) {
        return s.substr(pos, 5);
      }
      return {};
    };
    if (s.size() == 5) {
      auto hm = match_hm(0);
      if (!hm.empty())
        return hm;
    }
    for (size_t i = 0; i + 6 <= s.size(); ++i) {
      if (s[i] == 'T' || s[i] == ' ') {
        auto hm = match_hm(i + 1);
        if (!hm.empty())
          return hm;
      }
    }
  } else if (v.is_number()) {
    double raw = v.get<double>();
    if (raw > 0) {
      time_t sec =
          static_cast<time_t>(raw > 1e12 ? (raw / 1000.0) : raw);
      struct tm tm_buf {};
      if (gmtime_r(&sec, &tm_buf) != nullptr) {
        char buf[8];
        if (std::strftime(buf, sizeof buf, "%H:%M", &tm_buf) == 5)
          return std::string(buf, 5);
      }
    }
  }
  return {};
}

std::optional<std::string_view> extract_tag_inner(std::string_view text,
                                                  std::string_view tag) {
  std::string open = "<" + std::string(tag) + ">";
  std::string close = "</" + std::string(tag) + ">";
  size_t b = text.find(close);
  if (b == std::string_view::npos)
    return std::nullopt;
  size_t a = text.rfind(open, b);
  if (a == std::string_view::npos)
    return std::nullopt;
  size_t start = a + open.size();
  return text.substr(start, b - start);
}

bool is_codex_injected(std::string_view text) {
  auto t = trim_view(text);
  if (t.starts_with("# AGENTS.md instructions"))
    return true;
  if (t.size() >= 4 && t.front() == '<') {
    size_t i = 1;
    while (i < t.size() &&
           (std::isalnum(static_cast<unsigned char>(t[i])) || t[i] == '_' ||
            t[i] == '-')) {
      ++i;
    }
    if (i > 1) {
      std::string_view tag = t.substr(1, i - 1);
      size_t gt = t.find('>', i);
      if (gt != std::string_view::npos) {
        std::string close = "</" + std::string(tag) + ">";
        if (t.ends_with(close))
          return true;
      }
    }
  }
  return false;
}

std::optional<int> extract_exit_code(std::string_view text) {
  auto parse_after = [&](std::string_view needle) -> std::optional<int> {
    size_t pos = text.find(needle);
    if (pos == std::string_view::npos)
      return std::nullopt;
    pos += needle.size();
    while (pos < text.size() && text[pos] == ' ')
      ++pos;
    int val = 0;
    const char *begin = text.data() + pos;
    const char *end = text.data() + text.size();
    auto [ptr, ec] = std::from_chars(begin, end, val);
    if (ec == std::errc() && ptr != begin)
      return val;
    return std::nullopt;
  };
  if (auto c = parse_after("Process exited with code "))
    return c;
  if (auto c = parse_after("Command exited with code "))
    return c;
  if (auto c = parse_after("\"exit_code\":"))
    return c;
  return std::nullopt;
}

std::string decode_percent(std::string_view s) {
  std::string out;
  out.reserve(s.size());
  for (size_t i = 0; i < s.size(); ++i) {
    if (s[i] == '%' && i + 2 < s.size() &&
        std::isxdigit(static_cast<unsigned char>(s[i + 1])) &&
        std::isxdigit(static_cast<unsigned char>(s[i + 2]))) {
      auto hex = [](char ch) -> int {
        if (ch >= '0' && ch <= '9')
          return ch - '0';
        if (ch >= 'a' && ch <= 'f')
          return ch - 'a' + 10;
        return ch - 'A' + 10;
      };
      out.push_back(static_cast<char>((hex(s[i + 1]) << 4) | hex(s[i + 2])));
      i += 2;
    } else {
      out.push_back(s[i]);
    }
  }
  return out;
}

std::string mime_from_image_ext(std::string_view path) {
  size_t q = path.find_first_of("?#");
  if (q != std::string_view::npos)
    path = path.substr(0, q);
  size_t dot = path.rfind('.');
  if (dot == std::string_view::npos || dot + 1 >= path.size())
    return {};
  auto ext = to_lower_ascii(path.substr(dot + 1));
  if (ext == "png")
    return "image/png";
  if (ext == "jpg" || ext == "jpeg")
    return "image/jpeg";
  if (ext == "gif")
    return "image/gif";
  if (ext == "bmp")
    return "image/bmp";
  if (ext == "webp")
    return "image/webp";
  return {};
}

bool inside_root(const fs::path &path, const fs::path &root) {
  auto rel = path.lexically_relative(root);
  return !rel.empty() && rel != "." && *rel.begin() != "..";
}

bool is_allowed_image_path(const fs::path &real,
                           const std::optional<fs::path> &home,
                           const fs::path &tmp_root,
                           const fs::path &var_tmp_root,
                           const std::optional<fs::path> &cwd_root) {
  for (const char *forbidden : {"/etc", "/proc", "/sys", "/dev"}) {
    fs::path fp(forbidden);
    if (real == fp || inside_root(real, fp))
      return false;
  }
  bool in_root = (home && inside_root(real, *home)) ||
                 inside_root(real, tmp_root) ||
                 inside_root(real, var_tmp_root) ||
                 (cwd_root && inside_root(real, *cwd_root));
  if (!in_root)
    return false;
  if (home && inside_root(real, *home)) {
    static constexpr std::array<const char *, 11> sensitive = {
        ".ssh",           ".gnupg", ".aws",    ".kube",
        ".docker",        ".netrc", ".npmrc",  ".pypirc",
        ".git-credentials", ".password-store", ".pki"};
    auto rel = real.lexically_relative(*home);
    if (!rel.empty()) {
      auto first = rel.begin()->string();
      for (const char *s : sensitive)
        if (first == s)
          return false;
    }
    auto keyrings = *home / ".local/share/keyrings";
    if (real == keyrings || inside_root(real, keyrings))
      return false;
  }
  return true;
}

struct ValidatedImagePath {
  std::string resolved_path;
  std::string mime;
};

std::optional<ValidatedImagePath>
validate_safe_image_path(std::string_view raw_in, std::string_view session_cwd,
                         std::string_view explicit_mime) {
  std::string raw = trim_str(raw_in);
  if (raw.empty() || raw.size() > 4096 ||
      raw.find('\0') != std::string::npos)
    return std::nullopt;
  std::string lower = to_lower_ascii(raw);
  if (lower.starts_with("http://") || lower.starts_with("https://") ||
      lower.starts_with("data:"))
    return std::nullopt;
  if (lower.starts_with("file://")) {
    raw = decode_percent(std::string_view(raw).substr(7));
  } else if (raw.find("://") != std::string::npos) {
    return std::nullopt;
  }
  size_t q = raw.find_first_of("?#");
  if (q != std::string::npos)
    raw.resize(q);
  if (raw.empty())
    return std::nullopt;

  std::string mime = mime_from_image_ext(raw);
  if (mime.empty()) {
    std::string low_mime = to_lower_ascii(trim_view(explicit_mime));
    if (low_mime.starts_with("image/"))
      mime = std::move(low_mime);
    else
      return std::nullopt;
  }

  std::optional<fs::path> home;
  if (const char *env = std::getenv("HOME");
      env && fs::path(env).is_absolute()) {
    std::error_code ec;
    auto h = fs::canonical(env, ec);
    if (!ec)
      home = std::move(h);
  }

  std::error_code ec;
  fs::path tmp_root = fs::canonical("/tmp", ec);
  if (ec)
    tmp_root = "/tmp";
  ec.clear();
  fs::path var_tmp_root = fs::canonical("/var/tmp", ec);
  if (ec)
    var_tmp_root = "/var/tmp";

  std::optional<fs::path> cwd_root;
  if (!session_cwd.empty() && session_cwd.size() <= 4096 &&
      session_cwd.find('\0') == std::string_view::npos) {
    ec.clear();
    auto canon_cwd = fs::canonical(fs::path(session_cwd), ec);
    if (!ec &&
        ((home && (canon_cwd == *home || inside_root(canon_cwd, *home))) ||
         canon_cwd == tmp_root || inside_root(canon_cwd, tmp_root) ||
         canon_cwd == var_tmp_root || inside_root(canon_cwd, var_tmp_root))) {
      cwd_root = std::move(canon_cwd);
    }
  }

  fs::path candidate;
  if (raw == "~" || raw.starts_with("~/")) {
    if (!home)
      return std::nullopt;
    candidate = raw.size() > 2 ? (*home / raw.substr(2)) : *home;
  } else {
    fs::path p(raw);
    if (p.is_absolute()) {
      candidate = std::move(p);
    } else if (!session_cwd.empty() && fs::path(session_cwd).is_absolute()) {
      candidate = fs::path(session_cwd) / p;
    } else {
      return std::nullopt;
    }
  }

  ec.clear();
  auto weak = fs::weakly_canonical(candidate, ec);
  if (ec)
    return std::nullopt;
  if (!is_allowed_image_path(weak, home, tmp_root, var_tmp_root, cwd_root))
    return std::nullopt;

  // If the target exists on disk, canonicalize symlinks and re-verify policy
  // plus regular file type so a symlink inside HOME cannot escape to /etc.
  ec.clear();
  if (fs::exists(candidate, ec) && !ec) {
    ec.clear();
    auto real = fs::canonical(candidate, ec);
    if (ec)
      return std::nullopt;
    if (!is_allowed_image_path(real, home, tmp_root, var_tmp_root, cwd_root))
      return std::nullopt;
    struct stat st {};
    if (lstat(real.c_str(), &st) != 0 || !S_ISREG(st.st_mode))
      return std::nullopt;
    return ValidatedImagePath{real.string(), std::move(mime)};
  }

  return ValidatedImagePath{weak.string(), std::move(mime)};
}

std::optional<std::pair<std::string, std::string>>
parse_data_uri(std::string_view uri) {
  if (!uri.starts_with("data:"))
    return std::nullopt;
  size_t semi = uri.find(";base64,");
  if (semi == std::string_view::npos)
    return std::nullopt;
  std::string media = to_lower_ascii(uri.substr(5, semi - 5));
  std::string_view b64 = uri.substr(semi + 8);
  if (!media.starts_with("image/") || b64.empty())
    return std::nullopt;
  return std::make_pair(std::move(media), std::string(b64));
}

enum class JsonCheck { Ok, Malformed, TooDeep };

JsonCheck check_json_structure(std::string_view raw, size_t max_depth) {
  auto s = trim_view(raw);
  if (s.size() < 2 || s.front() != '{' || s.back() != '}')
    return JsonCheck::Malformed;

  // First non-whitespace token inside '{' must be '"' or '}'.
  size_t first = 1;
  while (first < s.size() &&
         std::isspace(static_cast<unsigned char>(s[first])) != 0)
    ++first;
  if (first >= s.size() || (s[first] != '"' && s[first] != '}'))
    return JsonCheck::Malformed;

  bool in_string = false;
  bool escaped = false;
  size_t depth = 0;
  for (size_t i = 0; i < s.size(); ++i) {
    char c = s[i];
    if (in_string) {
      if (escaped) {
        escaped = false;
      } else if (c == '\\') {
        escaped = true;
      } else if (c == '"') {
        in_string = false;
      }
      continue;
    }
    if (c == '"') {
      in_string = true;
    } else if (c == '{' || c == '[') {
      ++depth;
      if (depth > max_depth)
        return JsonCheck::TooDeep;
    } else if (c == '}' || c == ']') {
      if (depth == 0)
        return JsonCheck::Malformed;
      --depth;
      if (depth == 0 && i + 1 < s.size()) {
        // Trailing data after root object.
        return JsonCheck::Malformed;
      }
    }
  }
  if (in_string || depth != 0)
    return JsonCheck::Malformed;
  return JsonCheck::Ok;
}

std::string extract_json_string_field_fast(std::string_view line,
                                           std::string_view key) {
  std::string needle = "\"" + std::string(key) + "\":\"";
  size_t pos = line.find(needle);
  if (pos == std::string_view::npos)
    return {};
  pos += needle.size();
  std::string out;
  for (size_t i = pos; i < line.size(); ++i) {
    if (line[i] == '\\' && i + 1 < line.size()) {
      out.push_back(line[i + 1]);
      ++i;
    } else if (line[i] == '"') {
      return out;
    } else {
      out.push_back(line[i]);
    }
  }
  return {};
}

// Fast-path check for very large known non-display records (e.g. giant
// api-request-blob or session_meta) so we avoid allocating huge JSON DOMs while
// still keeping strict validation for normal lines.
bool fast_skip_huge_record(std::string_view harness, std::string_view line,
                           TranscriptMeta &meta) {
  constexpr size_t huge_threshold = 64 * 1024;
  if (line.size() < huge_threshold)
    return false;
  if (harness == "claude") {
    if (line.starts_with("{\"type\":\"api-request-blob\"") ||
        line.starts_with("{\"type\":\"permission-mode\"") ||
        line.starts_with("{\"type\":\"last-prompt\"") ||
        line.starts_with("{\"type\":\"system\""))
      return true;
  } else if (harness == "codex") {
    if (line.find("\"type\":\"session_meta\"") != std::string_view::npos &&
        line.find("\"type\":\"response_item\"") == std::string_view::npos) {
      if (auto cwd = extract_json_string_field_fast(line, "cwd"); !cwd.empty())
        meta.cwd = std::move(cwd);
      if (auto id = extract_json_string_field_fast(line, "id"); !id.empty())
        meta.session_id = std::move(id);
      return true;
    }
    if (line.find("\"type\":\"token_count\"") != std::string_view::npos ||
        line.find("\"type\":\"token_usage_record\"") != std::string_view::npos)
      return true;
  } else if (harness == "agy") {
    if (line.find("\"type\":\"CONVERSATION_HISTORY\"") !=
            std::string_view::npos ||
        line.find("\"type\":\"EPHEMERAL_MESSAGE\"") != std::string_view::npos)
      return true;
  }
  return false;
}

std::string tool_summary_for(std::string_view /*name*/, const json &input) {
  if (input.is_string()) {
    const std::string &s = input.get_ref<const std::string &>();
    // Codex JS-wrapped exec_command({cmd:"..."})
    size_t pos = s.find("exec_command(");
    if (pos != std::string::npos) {
      size_t cmd_pos = s.find("cmd", pos);
      if (cmd_pos != std::string::npos) {
        size_t q = s.find_first_of("\"`", cmd_pos + 3);
        if (q != std::string::npos) {
          char quote = s[q];
          std::string extracted;
          for (size_t i = q + 1; i < s.size(); ++i) {
            if (s[i] == '\\' && i + 1 < s.size()) {
              if (s[i + 1] == 'n')
                extracted.push_back('\n');
              else
                extracted.push_back(s[i + 1]);
              ++i;
            } else if (s[i] == quote) {
              return "$ " + first_line(extracted);
            } else {
              extracted.push_back(s[i]);
            }
          }
        }
      }
    }
    return first_line(s);
  }
  if (!input.is_object())
    return {};

  static constexpr std::array<const char *, 17> preferred_keys = {
      "command",     "cmd",         "CommandLine", "pattern",   "Pattern",
      "Query",       "query",       "file_path",   "path",      "Path",
      "AbsolutePath","TargetFile",  "url",         "Url",       "description",
      "prompt",      "SearchPath"};
  for (const char *k : preferred_keys) {
    auto it = input.find(k);
    if (it == input.end())
      continue;
    if (it->is_string() && !it->get_ref<const std::string &>().empty())
      return first_line(it->get_ref<const std::string &>());
    if (it->is_array()) {
      std::string joined;
      for (const auto &el : *it) {
        if (el.is_string()) {
          if (!joined.empty())
            joined.push_back(' ');
          joined.append(el.get_ref<const std::string &>());
        }
      }
      if (!joined.empty())
        return first_line(joined);
    }
  }
  for (const auto &[k, v] : input.items()) {
    if (v.is_string() && !v.get_ref<const std::string &>().empty())
      return first_line(v.get_ref<const std::string &>());
  }
  return {};
}

std::pair<std::string, std::string> tool_edit_details(std::string_view name,
                                                      const json &input) {
  if (input.is_string()) {
    const std::string &s = input.get_ref<const std::string &>();
    for (const char *prefix :
         {"*** Update File: ", "*** Add File: ", "*** Delete File: "}) {
      size_t pos = s.find(prefix);
      if (pos != std::string::npos) {
        size_t start = pos + std::strlen(prefix);
        size_t nl = s.find('\n', start);
        std::string target =
            nl == std::string::npos ? s.substr(start)
                                    : s.substr(start, nl - start);
        return {trim_str(target), s};
      }
    }
    return {};
  }
  if (!input.is_object())
    return {};

  std::string target;
  for (const char *k :
       {"file_path", "path", "TargetFile", "AbsolutePath", "Path",
        "filePath"}) {
    if (auto s = get_string(input, k); !s.empty()) {
      target = std::move(s);
      break;
    }
  }

  std::vector<std::string> diff_lines;
  auto append_prefixed = [&](char prefix, const std::string &text) {
    if (text.empty())
      return;
    size_t pos = 0;
    while (pos < text.size()) {
      size_t nl = text.find('\n', pos);
      std::string_view line =
          nl == std::string::npos ? std::string_view(text).substr(pos)
                                  : std::string_view(text).substr(pos, nl - pos);
      std::string row;
      row.reserve(1 + line.size());
      row.push_back(prefix);
      row.append(line);
      diff_lines.push_back(std::move(row));
      if (nl == std::string::npos)
        break;
      pos = nl + 1;
    }
  };

  auto process_edit = [&](const json &edit) {
    if (!edit.is_object())
      return;
    std::optional<std::string> old_s;
    std::optional<std::string> new_s;
    for (const char *k : {"old_string", "old_text", "TargetContent"}) {
      auto it = edit.find(k);
      if (it != edit.end() && it->is_string()) {
        old_s = it->get<std::string>();
        break;
      }
    }
    for (const char *k : {"new_string", "new_text", "ReplacementContent"}) {
      auto it = edit.find(k);
      if (it != edit.end() && it->is_string()) {
        new_s = it->get<std::string>();
        break;
      }
    }
    if (name == "Write" || name == "write" || name == "write_to_file" ||
        name == "write_file") {
      for (const char *k : {"content", "CodeContent", "Content"}) {
        auto it = input.find(k);
        if (it != input.end() && it->is_string()) {
          new_s = it->get<std::string>();
          break;
        }
      }
    }
    if (old_s || new_s) {
      if (auto sl = get_int64(edit, "StartLine")) {
        diff_lines.push_back("@@ line " + std::to_string(*sl) + " @@");
      } else {
        diff_lines.push_back("@@");
      }
      if (old_s)
        append_prefixed('-', *old_s);
      if (new_s)
        append_prefixed('+', *new_s);
    }
  };

  if (auto it = input.find("edits"); it != input.end() && it->is_array()) {
    for (const auto &e : *it)
      process_edit(e);
  } else if (auto it2 = input.find("ReplacementChunks");
             it2 != input.end() && it2->is_array()) {
    for (const auto &e : *it2)
      process_edit(e);
  } else {
    process_edit(input);
  }

  std::string diff;
  for (size_t i = 0; i < diff_lines.size(); ++i) {
    if (i > 0)
      diff.push_back('\n');
    diff.append(diff_lines[i]);
  }
  return {std::move(target), std::move(diff)};
}

json agy_decode_args(const json &args) {
  if (!args.is_object())
    return args;
  json out = json::object();
  for (const auto &[k, v] : args.items()) {
    if (v.is_string()) {
      const std::string &s = v.get_ref<const std::string &>();
      if (!s.empty() && (s.front() == '"' || s.front() == '[' ||
                         s.front() == '{')) {
        json decoded = json::parse(s, nullptr, false);
        if (!decoded.is_discarded() && !decoded.is_null()) {
          out[k] = std::move(decoded);
          continue;
        }
      }
    }
    out[k] = v;
  }
  return out;
}

std::string agy_strip_header(std::string_view s) {
  for (int i = 0; i < 4; ++i) {
    if (s.starts_with("Created At: ") || s.starts_with("Completed At: ")) {
      size_t nl = s.find('\n');
      if (nl == std::string_view::npos) {
        s = {};
        break;
      }
      s.remove_prefix(nl + 1);
    } else {
      break;
    }
  }
  return trim_str(s);
}

std::string codex_output_text(const json &out) {
  if (out.is_object()) {
    if (auto it = out.find("output"); it != out.end() && !it->is_null())
      return codex_output_text(*it);
    if (auto it = out.find("text"); it != out.end() && it->is_string())
      return it->get<std::string>();
    return out.dump();
  }
  if (out.is_array()) {
    std::string joined;
    for (const auto &el : out) {
      std::string piece;
      if (el.is_string())
        piece = el.get<std::string>();
      else if (el.is_object() && el.contains("text") && el["text"].is_string())
        piece = el["text"].get<std::string>();
      if (!piece.empty()) {
        if (!joined.empty())
          joined.push_back('\n');
        joined.append(piece);
      }
    }
    return joined;
  }
  if (out.is_string()) {
    const std::string &s = out.get_ref<const std::string &>();
    if (!s.empty() && s.front() == '{') {
      json nested = json::parse(s, nullptr, false);
      if (nested.is_object() && nested.contains("output") &&
          !nested["output"].is_null())
        return codex_output_text(nested["output"]);
    }
    return s;
  }
  if (out.is_null())
    return {};
  return out.dump();
}

} // namespace

std::string canonical_harness(std::string_view harness) {
  auto low = to_lower_ascii(trim_view(harness));
  if (low == "claude" || low == "claude-code" || low == "claude_code")
    return "claude";
  if (low == "codex" || low == "codex-cli" || low == "codex_cli")
    return "codex";
  if (low == "agy" || low == "antigravity" || low == "antigravity-cli" ||
      low == "gemini")
    return "agy";
  return low;
}

std::string classify_tool_category(std::string_view tool_name) {
  auto low = to_lower_ascii(trim_view(tool_name));
  if (low.empty())
    return "generic";

  if (low.starts_with("mcp__") || low == "call_mcp_tool" ||
      low == "list_resources")
    return "mcp";

  if (low == "bash" || low == "exec_command" || low == "run_command" ||
      low == "shell" || low == "local_shell" || low == "local_shell_call" ||
      low == "terminal" || low == "command_status" ||
      low == "send_command_input" || low == "run_shell_command")
    return "bash";

  if (low == "edit" || low == "multiedit" || low == "multi_edit" ||
      low == "write" || low == "notebookedit" || low == "apply_patch" ||
      low == "edit_file" || low == "write_file" || low == "write_to_file" ||
      low == "replace_file_content" || low == "multi_replace_file_content" ||
      low == "patch")
    return "edit";

  if (low == "read" || low == "read_file" || low == "view_file" ||
      low == "view_file_outline" || low == "view_code_item" ||
      low == "list_dir" || low == "ls" || low == "cat" ||
      low == "read_terminal" || low == "read_resource")
    return "read";

  if (low == "grep" || low == "glob" || low == "grep_search" ||
      low == "find_by_name" || low == "search_web" || low == "web_search" ||
      low == "websearch" || low == "webfetch" || low == "web_fetch" ||
      low == "read_url_content" || low == "search_files" || low == "ripgrep")
    return "search";

  if (low == "agent" || low == "task" || low == "invoke_subagent" ||
      low == "define_subagent" || low == "manage_subagents" ||
      low == "send_message" || low == "swarm" || low == "spawn_agent")
    return "subagent";

  return "generic";
}

json to_json(const TranscriptImageRef &ref) {
  return json{
      {"ref_id", ref.ref_id},
      {"mime", ref.mime},
      {"label", ref.label},
  };
}

json to_json(const TranscriptMeta &meta) {
  return json{
      {"harness", meta.harness},
      {"model", cap_utf8(meta.model, 8192)},
      {"session_id", cap_utf8(meta.session_id, 8192)},
      {"cwd", cap_utf8(meta.cwd, 8192)},
      {"status_hint", cap_utf8(meta.status_hint, 8192)},
      {"lines_processed", meta.lines_processed},
      {"bad_lines", meta.bad_lines},
      {"dropped_entries", meta.dropped_entries},
      {"first_display_pos", meta.dropped_entries},
      {"history_truncated", meta.history_truncated},
  };
}

json to_json(const ChatEntry &entry) {
  json images = json::array();
  for (const auto &img : entry.images)
    images.push_back(to_json(img));

  json out{
      {"epoch", entry.epoch},
      {"change_cursor", entry.change_cursor},
      {"uid", entry.uid},
      {"display_pos", entry.display_pos},
      {"rev", entry.rev},
      {"role", entry.role},
      {"markdown", entry.markdown},
      {"tool_name", entry.tool_name},
      {"tool_category", entry.tool_category},
      {"tool_summary", entry.tool_summary},
      {"tool_args_json", entry.tool_args_json},
      {"tool_result", entry.tool_result},
      {"status", entry.status},
      {"images", std::move(images)},
      {"truncated_line", entry.truncated_line},
  };
  if (!entry.subtype.empty())
    out["subtype"] = entry.subtype;
  if (!entry.timestamp.empty())
    out["timestamp"] = entry.timestamp;
  if (!entry.tool_call_id.empty())
    out["tool_call_id"] = entry.tool_call_id;
  if (!entry.tool_target.empty())
    out["tool_target"] = entry.tool_target;
  if (!entry.tool_diff.empty())
    out["tool_diff"] = entry.tool_diff;
  if (entry.exit_code.has_value())
    out["exit_code"] = *entry.exit_code;
  else
    out["exit_code"] = nullptr;
  if (entry.thinking_duration_ms.has_value())
    out["thinking_duration_ms"] = *entry.thinking_duration_ms;
  return out;
}

json to_json(const ChatDelta &delta) {
  json arr = json::array();
  for (const auto &e : delta.entries)
    arr.push_back(to_json(e));
  return json{
      {"path", delta.path},
      {"epoch", delta.epoch},
      {"change_cursor", delta.change_cursor},
      {"reset", delta.reset},
      {"meta", to_json(delta.meta)},
      {"entries", std::move(arr)},
  };
}

json to_json(const TranscriptSnapshot &snap) {
  json arr = json::array();
  for (const auto &e : snap.entries)
    arr.push_back(to_json(e));
  return json{
      {"path", snap.path},
      {"harness", snap.harness},
      {"epoch", snap.epoch},
      {"watermark_cursor", snap.watermark_cursor},
      {"resync_required", snap.resync_required},
      {"meta", to_json(snap.meta)},
      {"entries", std::move(arr)},
  };
}

// ---------------------------------------------------------------------------
// TranscriptStream
// ---------------------------------------------------------------------------

TranscriptStream::TranscriptStream(std::string harness, std::string path,
                                   TranscriptStreamOptions opts)
    : harness_(canonical_harness(harness)), path_(std::move(path)), opts_(opts) {
  meta_.harness = harness_;
  if (opts_.max_entries == 0)
    opts_.max_entries = 1;
  if (opts_.max_change_ring == 0)
    opts_.max_change_ring = 1;
  if (opts_.max_line_bytes < 64)
    opts_.max_line_bytes = 64;
  if (opts_.max_json_depth < 4)
    opts_.max_json_depth = 4;
}

void TranscriptStream::reset_epoch() {
  ++epoch_;
  next_change_cursor_ = 1;
  oldest_retained_cursor_ = 1;
  next_display_pos_ = 0;
  next_uid_seq_ = 1;
  next_image_seq_ = 1;
  entries_.clear();
  batch_start_cursor_ = 1;
  encoded_sizes_.clear();
  window_bytes_ = 0;
  by_call_.clear();
  agy_steps_.clear();
  agy_pending_.clear();
  partial_line_.clear();
  discarding_oversized_line_ = false;
  oversized_discarded_bytes_ = 0;
  cur_timestamp_.clear();
  meta_ = TranscriptMeta{};
  meta_.harness = harness_;
}

ChatEntry *TranscriptStream::find_entry(uint64_t display_pos) {
  if (entries_.empty())
    return nullptr;
  uint64_t base = entries_.front().display_pos;
  if (display_pos < base || display_pos - base >= entries_.size())
    return nullptr;
  return &entries_[static_cast<size_t>(display_pos - base)];
}

const ChatEntry *TranscriptStream::find_entry(uint64_t display_pos) const {
  if (entries_.empty())
    return nullptr;
  uint64_t base = entries_.front().display_pos;
  if (display_pos < base || display_pos - base >= entries_.size())
    return nullptr;
  return &entries_[static_cast<size_t>(display_pos - base)];
}

ChatEntry &TranscriptStream::push_entry(ChatEntry entry) {
  entry.epoch = epoch_;
  entry.display_pos = next_display_pos_++;
  entry.rev = 1;
  entry.uid = "e" + std::to_string(epoch_) + "-" +
              std::to_string(next_uid_seq_++);
  entry.change_cursor = next_change_cursor_++;
  if (entry.timestamp.empty() && !cur_timestamp_.empty())
    entry.timestamp = cur_timestamp_;
  if (entry.status.empty())
    entry.status = "complete";

  entries_.push_back(std::move(entry));
  ChatEntry &stored = entries_.back();
  if (stored.role == "tool" && !stored.tool_call_id.empty())
    by_call_[stored.tool_call_id] = stored.display_pos;

  encoded_sizes_.push_back(0);
  trim_window();
  return entries_.back();
}

void TranscriptStream::trim_window() {
  while (entries_.size() > 1 && (entries_.size() > opts_.max_entries ||
                                window_bytes_ > opts_.max_window_bytes)) {
    const ChatEntry &old = entries_.front();
    if (!old.tool_call_id.empty()) {
      auto it = by_call_.find(old.tool_call_id);
      if (it != by_call_.end() && it->second == old.display_pos)
        by_call_.erase(it);
    }
    if (!agy_steps_.empty())
      std::erase_if(agy_steps_, [&](const auto &step) { return step.second <= old.display_pos; });
    while (!agy_pending_.empty() && agy_pending_.front() <= old.display_pos)
      agy_pending_.pop_front();
    window_bytes_ -= encoded_sizes_.front();
    encoded_sizes_.pop_front();
    entries_.pop_front();
    ++meta_.dropped_entries;
  }
}

void TranscriptStream::touch_entry(ChatEntry &entry) {
  entry.rev += 1;
  entry.change_cursor = next_change_cursor_++;
}

ChatEntry *TranscriptStream::push_text(std::string role, std::string_view text,
                                       std::vector<TranscriptImageRef> images,
                                       std::string subtype,
                                       std::string status) {
  std::string trimmed = trim_str(text);
  if (trimmed.empty() && images.empty())
    return nullptr;
  ChatEntry e;
  e.role = std::move(role);
  e.subtype = std::move(subtype);
  e.markdown = cap_utf8(trimmed, opts_.max_text_bytes);
  e.status = std::move(status);
  e.images = std::move(images);
  return &push_entry(std::move(e));
}

ChatEntry &TranscriptStream::push_tool(std::string_view name, const json &input,
                                       std::string_view call_id) {
  ChatEntry e;
  e.role = "tool";
  e.tool_name = name.empty() ? "tool" : sanitize_utf8(name);
  e.tool_category = classify_tool_category(e.tool_name);
  e.tool_call_id = std::string(call_id);
  e.tool_summary = tool_summary_for(e.tool_name, input);
  auto [target, diff] = tool_edit_details(e.tool_name, input);
  e.tool_target = sanitize_utf8(target);
  e.tool_diff = cap_utf8(diff, opts_.max_text_bytes);
  if (!input.is_null()) {
    try {
      e.tool_args_json = cap_utf8(input.dump(), opts_.max_text_bytes);
    } catch (const std::exception &) {
      e.tool_args_json = "{}";
    }
  }
  e.status = "running";
  return push_entry(std::move(e));
}

ChatEntry &
TranscriptStream::apply_tool_result(std::string_view call_id,
                                    std::string_view output, bool is_error,
                                    std::optional<int> exit_code,
                                    std::vector<TranscriptImageRef> images) {
  ChatEntry *target = nullptr;
  if (!call_id.empty()) {
    auto it = by_call_.find(std::string(call_id));
    if (it != by_call_.end())
      target = find_entry(it->second);
  }
  if (!target) {
    ChatEntry created;
    created.role = "tool";
    created.tool_name = "result";
    created.tool_category = "generic";
    created.tool_call_id = std::string(call_id);
    created.status = "running";
    target = &push_entry(std::move(created));
  }
  target->tool_result = cap_utf8(output, opts_.max_result_bytes);
  if (exit_code.has_value())
    target->exit_code = exit_code;
  bool failed = is_error || (exit_code.has_value() && *exit_code != 0);
  target->status = failed ? "failed" : "complete";
  for (auto &img : images)
    target->images.push_back(std::move(img));
  touch_entry(*target);
  return *target;
}

std::optional<TranscriptImageRef>
TranscriptStream::register_image_path(std::string_view raw_path,
                                      std::string_view explicit_mime,
                                      std::string_view label) {
  auto validated = validate_safe_image_path(raw_path, meta_.cwd, explicit_mime);
  if (!validated)
    return std::nullopt;
  TranscriptImageRef ref;
  ref.ref_id = "img-" + std::to_string(epoch_) + "-" +
               std::to_string(next_image_seq_++);
  ref.mime = std::move(validated->mime);
  ref.label = sanitize_utf8(label);
  if (ref.label.empty())
    ref.label = fs::path(validated->resolved_path).filename().string();
  ref.resolved_path = std::move(validated->resolved_path);
  return ref;
}

std::optional<TranscriptImageRef>
TranscriptStream::register_inline_image(std::string_view mime,
                                        std::string_view base64_data,
                                        std::string_view label) {
  std::string low_mime = to_lower_ascii(trim_view(mime));
  if (!low_mime.starts_with("image/") || base64_data.empty())
    return std::nullopt;
  TranscriptImageRef ref;
  ref.ref_id = "img-" + std::to_string(epoch_) + "-" +
               std::to_string(next_image_seq_++);
  ref.mime = std::move(low_mime);
  ref.label = label.empty() ? "inline-image" : sanitize_utf8(label);
  ref.resolved_path.clear();
  return ref;
}

std::optional<TranscriptImageRef>
TranscriptStream::register_image_block(const json &c) {
  if (!c.is_object())
    return std::nullopt;
  std::string type = get_string(c, "type");
  if (type != "image" && type != "input_image" && type != "image_url")
    return std::nullopt;
  std::string alt = get_string(c, "alt");

  // Claude style: {type:"image", source:{type:"base64", media_type, data}} or
  // source:{path|url}
  if (auto sit = c.find("source"); sit != c.end() && sit->is_object()) {
    const json &src = *sit;
    if (get_string(src, "type") == "base64") {
      std::string data = get_string(src, "data");
      std::string media = get_string(src, "media_type");
      if (media.empty())
        media = "image/png";
      return register_inline_image(media, data, alt);
    }
    std::string spath = get_string(src, "path");
    if (spath.empty())
      spath = get_string(src, "url");
    if (!spath.empty()) {
      if (auto parsed = parse_data_uri(spath))
        return register_inline_image(parsed->first, parsed->second, alt);
      return register_image_path(spath, get_string(src, "media_type"), alt);
    }
  }

  // OpenAI / Codex style: {type:"image_url"|"input_image", image_url:{url} |
  // string}
  if (auto iit = c.find("image_url"); iit != c.end()) {
    std::string url;
    if (iit->is_string())
      url = iit->get<std::string>();
    else if (iit->is_object())
      url = get_string(*iit, "url");
    if (!url.empty()) {
      if (auto parsed = parse_data_uri(url))
        return register_inline_image(parsed->first, parsed->second, alt);
      return register_image_path(url, {}, alt);
    }
  }

  // Flat base64: {type:"image", data:..., media_type|mime_type:...}
  if (auto data = get_string(c, "data"); !data.empty()) {
    if (auto parsed = parse_data_uri(data))
      return register_inline_image(parsed->first, parsed->second, alt);
    std::string media = get_string(c, "media_type");
    if (media.empty())
      media = get_string(c, "mime_type");
    if (media.empty())
      media = "image/png";
    return register_inline_image(media, data, alt);
  }

  // Flat path: {type:"image", path:...}
  if (auto p = get_string(c, "path"); !p.empty())
    return register_image_path(p, get_string(c, "media_type"), alt);

  return std::nullopt;
}

void TranscriptStream::emit_truncated_marker(std::string message) {
  ++meta_.bad_lines;
  ChatEntry e;
  e.role = "system";
  e.subtype = "truncated";
  e.markdown = cap_utf8(message, opts_.max_text_bytes);
  e.status = "unknown";
  e.truncated_line = true;
  push_entry(std::move(e));
}

// ---------------------------------------------------------------------------
// Claude Code parser
// ---------------------------------------------------------------------------

ChatEntry *TranscriptStream::claude_user_string(
    std::string_view text, const json &obj,
    std::vector<TranscriptImageRef> &pending_imgs) {
  auto t = trim_view(text);
  if (t.empty() && pending_imgs.empty())
    return nullptr;
  if (get_bool(obj, "isMeta", false))
    return nullptr;

  if (auto cmd = extract_tag_inner(t, "command-name")) {
    std::string cmd_text = trim_str(*cmd);
    if (auto args = extract_tag_inner(t, "command-args")) {
      std::string args_str = trim_str(*args);
      if (!args_str.empty()) {
        cmd_text.push_back(' ');
        cmd_text.append(args_str);
      }
    }
    ChatEntry e;
    e.role = "system";
    e.subtype = "meta";
    e.markdown = trim_str(cmd_text);
    e.status = "complete";
    return &push_entry(std::move(e));
  }

  if (t.starts_with("<local-command-stdout>")) {
    if (auto inner = extract_tag_inner(t, "local-command-stdout")) {
      auto trimmed = trim_view(*inner);
      if (!trimmed.empty())
        return push_text("system", cap_utf8(trimmed, 4000));
    }
    return nullptr;
  }

  if (t.starts_with("<local-command-caveat>") ||
      t.starts_with("<system-reminder>"))
    return nullptr;

  if (t.starts_with("[Request interrupted by user")) {
    ChatEntry e;
    e.role = "system";
    e.subtype = "interrupted";
    e.markdown = "Interrupted by user";
    e.status = "interrupted";
    return &push_entry(std::move(e));
  }

  if (t.starts_with("<bash-input>")) {
    if (auto inner = extract_tag_inner(t, "bash-input")) {
      return push_text("user", "! " + std::string(*inner));
    }
  }

  if (t.starts_with("<bash-stdout>")) {
    if (auto inner = extract_tag_inner(t, "bash-stdout")) {
      auto trimmed = trim_view(*inner);
      if (!trimmed.empty())
        return push_text("system", cap_utf8(trimmed, 4000));
    }
    return nullptr;
  }

  auto imgs = std::move(pending_imgs);
  pending_imgs.clear();
  return push_text("user", t, std::move(imgs));
}

void TranscriptStream::parse_claude(const json &obj) {
  if (get_bool(obj, "isSidechain", false))
    return;
  if (auto sid = get_string(obj, "sessionId"); !sid.empty())
    meta_.session_id = std::move(sid);
  if (auto cwd = get_string(obj, "cwd"); !cwd.empty())
    meta_.cwd = std::move(cwd);

  std::string type = get_string(obj, "type");
  if (type != "user" && type != "assistant")
    return;

  auto mit = obj.find("message");
  if (mit == obj.end() || !mit->is_object())
    return;
  const json &msg = *mit;

  if (type == "user") {
    auto cit = msg.find("content");
    if (cit == msg.end())
      return;
    if (cit->is_string()) {
      std::vector<TranscriptImageRef> none;
      claude_user_string(cit->get_ref<const std::string &>(), obj, none);
      meta_.status_hint = "working";
    } else if (cit->is_array()) {
      std::optional<uint64_t> user_pos;
      std::vector<TranscriptImageRef> pending_imgs;
      bool is_meta = get_bool(obj, "isMeta", false);

      auto attach_img = [&](TranscriptImageRef img) {
        if (user_pos.has_value()) {
          if (auto *e = find_entry(*user_pos)) {
            e->images.push_back(std::move(img));
            touch_entry(*e);
            return;
          }
        }
        pending_imgs.push_back(std::move(img));
      };

      for (const auto &c : *cit) {
        if (!c.is_object())
          continue;
        std::string ct = get_string(c, "type");
        if (ct == "tool_result") {
          std::string out_text;
          std::vector<TranscriptImageRef> tr_imgs;
          auto trc = c.find("content");
          if (trc != c.end()) {
            if (trc->is_string()) {
              out_text = trc->get<std::string>();
            } else if (trc->is_array()) {
              for (const auto &item : *trc) {
                if (item.is_string()) {
                  if (!out_text.empty())
                    out_text.push_back('\n');
                  out_text.append(item.get_ref<const std::string &>());
                } else if (item.is_object()) {
                  if (auto img = register_image_block(item)) {
                    tr_imgs.push_back(std::move(*img));
                  } else if (auto txt = get_string(item, "text");
                             !txt.empty()) {
                    if (!out_text.empty())
                      out_text.push_back('\n');
                    out_text.append(txt);
                  } else {
                    std::string itype = get_string(item, "type");
                    if (itype == "image" || itype == "input_image" ||
                        itype == "image_url") {
                      if (!out_text.empty())
                        out_text.push_back('\n');
                      out_text.append("[image]");
                    }
                  }
                }
              }
            }
          }
          bool is_err = get_bool(c, "is_error", false);
          auto exit_c = extract_exit_code(out_text);
          apply_tool_result(get_string(c, "tool_use_id"), out_text, is_err,
                            exit_c, std::move(tr_imgs));
        } else if (ct == "text" && !is_meta) {
          auto *pushed =
              claude_user_string(get_string(c, "text"), obj, pending_imgs);
          if (pushed && pushed->role == "user")
            user_pos = pushed->display_pos;
          meta_.status_hint = "working";
        } else if ((ct == "image" || ct == "input_image" ||
                    ct == "image_url") &&
                   !is_meta) {
          if (auto img = register_image_block(c)) {
            attach_img(std::move(*img));
          } else {
            push_text("user", "[image]");
          }
          meta_.status_hint = "working";
        }
      }
      if (!pending_imgs.empty())
        push_text("user", "", std::move(pending_imgs));
    }
  } else if (type == "assistant") {
    std::string model = get_string(msg, "model");
    if (!model.empty() && model != "<synthetic>")
      meta_.model = std::move(model);

    auto cit = msg.find("content");
    if (cit == msg.end())
      return;

    json content_arr;
    if (cit->is_string()) {
      content_arr = json::array({json{{"type", "text"}, {"text", *cit}}});
    } else if (cit->is_array()) {
      content_arr = *cit;
    } else {
      return;
    }

    std::optional<uint64_t> last_asst_pos;
    for (const auto &c : content_arr) {
      if (!c.is_object())
        continue;
      std::string ct = get_string(c, "type");
      if (ct == "text") {
        if (auto *e = push_text("assistant", get_string(c, "text")))
          last_asst_pos = e->display_pos;
      } else if (ct == "image" || ct == "input_image" || ct == "image_url") {
        if (auto img = register_image_block(c)) {
          if (last_asst_pos.has_value()) {
            if (auto *e = find_entry(*last_asst_pos)) {
              e->images.push_back(std::move(*img));
              touch_entry(*e);
              continue;
            }
          }
          std::vector<TranscriptImageRef> imgs;
          imgs.push_back(std::move(*img));
          if (auto *e = push_text("assistant", "", std::move(imgs)))
            last_asst_pos = e->display_pos;
        } else {
          if (auto *e = push_text("assistant", "[image]"))
            last_asst_pos = e->display_pos;
        }
      } else if (ct == "thinking" || ct == "redacted_thinking") {
        ChatEntry e;
        e.role = "thinking";
        e.markdown = ct == "thinking"
                         ? cap_utf8(trim_view(get_string(c, "thinking")),
                                    opts_.max_text_bytes)
                         : std::string{};
        e.status = "complete";
        if (auto dur = get_int64(obj, "thinkingDurationMs");
            dur.has_value() && *dur >= 0) {
          e.thinking_duration_ms = static_cast<uint64_t>(*dur);
        }
        push_entry(std::move(e));
      } else if (ct == "tool_use" || ct == "server_tool_use") {
        auto iit = c.find("input");
        const json &input = (iit != c.end()) ? *iit : json::object();
        push_tool(get_string(c, "name"), input, get_string(c, "id"));
      }
    }

    std::string stop_reason = get_string(msg, "stop_reason");
    if (stop_reason == "end_turn")
      meta_.status_hint = "idle";
    else if (stop_reason == "tool_use")
      meta_.status_hint = "working";
  }
}

// ---------------------------------------------------------------------------
// OpenAI Codex parser
// ---------------------------------------------------------------------------

void TranscriptStream::parse_codex(const json &obj) {
  std::string type = get_string(obj, "type");
  auto pit = obj.find("payload");
  if (pit == obj.end() || !pit->is_object())
    return;
  const json &p = *pit;

  if (type == "session_meta") {
    if (auto cwd = get_string(p, "cwd"); !cwd.empty())
      meta_.cwd = std::move(cwd);
    std::string sid = get_string(p, "id");
    if (sid.empty())
      sid = get_string(p, "session_id");
    if (!sid.empty())
      meta_.session_id = std::move(sid);
    return;
  }

  if (type == "turn_context") {
    if (auto model = get_string(p, "model"); !model.empty())
      meta_.model = std::move(model);
    if (auto cwd = get_string(p, "cwd"); !cwd.empty())
      meta_.cwd = std::move(cwd);
    return;
  }

  if (type == "event_msg") {
    std::string pt = get_string(p, "type");
    if (pt == "task_started") {
      meta_.status_hint = "working";
    } else if (pt == "task_complete") {
      meta_.status_hint = "idle";
    } else if (pt == "turn_aborted") {
      meta_.status_hint = "idle";
      ChatEntry e;
      e.role = "system";
      e.subtype = "interrupted";
      e.markdown = "Turn interrupted";
      e.status = "interrupted";
      push_entry(std::move(e));
    }
    return;
  }

  if (type != "response_item")
    return;

  std::string pt = get_string(p, "type");
  if (pt == "message") {
    std::string role = get_string(p, "role");
    if (role == "developer")
      return;

    std::string text;
    std::vector<TranscriptImageRef> imgs;
    if (auto cit = p.find("content"); cit != p.end()) {
      if (cit->is_string()) {
        text = cit->get<std::string>();
      } else if (cit->is_array()) {
        for (const auto &c : *cit) {
          if (c.is_string()) {
            if (!text.empty())
              text.push_back('\n');
            text.append(c.get_ref<const std::string &>());
          } else if (c.is_object()) {
            if (auto img = register_image_block(c)) {
              imgs.push_back(std::move(*img));
            } else if (auto txt = get_string(c, "text"); !txt.empty()) {
              if (!text.empty())
                text.push_back('\n');
              text.append(txt);
            }
          }
        }
      }
    }

    if (role == "user") {
      bool injected = is_codex_injected(text);
      if (!imgs.empty() || !injected)
        push_text("user", injected ? std::string_view{} : std::string_view(text),
                  std::move(imgs));
    } else if (role == "assistant") {
      push_text("assistant", text, std::move(imgs));
    }
  } else if (pt == "reasoning") {
    std::string joined;
    if (auto sit = p.find("summary"); sit != p.end() && sit->is_array()) {
      for (const auto &s : *sit) {
        if (s.is_object()) {
          if (auto txt = get_string(s, "text"); !txt.empty()) {
            if (!joined.empty())
              joined.append("\n\n");
            joined.append(txt);
          }
        }
      }
    }
    auto trimmed = trim_view(joined);
    // Skip empty encrypted-only reasoning records; surface non-empty summary.
    if (trimmed.empty())
      return;
    push_text("thinking", trimmed);
  } else if (pt == "function_call") {
    json args;
    if (auto ait = p.find("arguments"); ait != p.end()) {
      if (ait->is_string()) {
        json parsed = json::parse(ait->get_ref<const std::string &>(), nullptr,
                                  false);
        args = parsed.is_discarded() ? *ait : std::move(parsed);
      } else {
        args = *ait;
      }
    }
    std::string name = get_string(p, "name");
    if (name.empty())
      name = "function";
    std::string cid = get_string(p, "call_id");
    if (cid.empty())
      cid = get_string(p, "id");
    push_tool(name, args, cid);
  } else if (pt == "custom_tool_call") {
    std::string name = get_string(p, "name");
    if (name.empty())
      name = "tool";
    std::string cid = get_string(p, "call_id");
    if (cid.empty())
      cid = get_string(p, "id");
    auto iit = p.find("input");
    const json &input = (iit != p.end()) ? *iit : json();
    push_tool(name, input, cid);
  } else if (pt == "local_shell_call") {
    std::string cmd;
    if (auto ait = p.find("action"); ait != p.end() && ait->is_object()) {
      if (auto cit = ait->find("command"); cit != ait->end()) {
        if (cit->is_string()) {
          cmd = cit->get<std::string>();
        } else if (cit->is_array()) {
          for (const auto &el : *cit) {
            if (el.is_string()) {
              if (!cmd.empty())
                cmd.push_back(' ');
              cmd.append(el.get_ref<const std::string &>());
            }
          }
        }
      }
    }
    std::string cid = get_string(p, "call_id");
    if (cid.empty())
      cid = get_string(p, "id");
    push_tool("shell", json(cmd), cid);
  } else if (pt == "web_search_call") {
    std::string q;
    if (auto ait = p.find("action"); ait != p.end() && ait->is_object()) {
      q = get_string(*ait, "query");
      if (q.empty())
        q = get_string(*ait, "url");
    }
    std::string cid = get_string(p, "call_id");
    if (cid.empty())
      cid = get_string(p, "id");
    auto &e = push_tool("web_search", json(q), cid);
    e.status = "complete";
    touch_entry(e);
  } else if (pt == "function_call_output" || pt == "custom_tool_call_output" ||
             pt == "local_shell_call_output") {
    std::string out_text;
    bool is_err = false;
    if (auto oit = p.find("output"); oit != p.end()) {
      out_text = codex_output_text(*oit);
      if (oit->is_object() && oit->contains("success") &&
          (*oit)["success"].is_boolean() && !(*oit)["success"].get<bool>()) {
        is_err = true;
      }
    }
    auto exit_c = extract_exit_code(out_text);
    if (exit_c.has_value() && *exit_c != 0)
      is_err = true;
    apply_tool_result(get_string(p, "call_id"), out_text, is_err, exit_c);
  }
}

// ---------------------------------------------------------------------------
// Antigravity (agy) parser
// ---------------------------------------------------------------------------

void TranscriptStream::parse_agy(const json &obj) {
  std::string type = get_string(obj, "type");
  if (type == "CONVERSATION_HISTORY" || type == "EPHEMERAL_MESSAGE")
    return;

  auto extract_media_imgs =
      [&](const json &media) -> std::vector<TranscriptImageRef> {
    std::vector<TranscriptImageRef> imgs;
    if (!media.is_array())
      return imgs;
    for (const auto &m : media) {
      if (!m.is_object())
        continue;
      std::string mime = get_string(m, "mime_type");
      std::string data = get_string(m, "data");
      std::string uri = get_string(m, "uri");
      if (!data.empty()) {
        if (auto ref =
                register_inline_image(mime.empty() ? "image/png" : mime, data,
                                      ""))
          imgs.push_back(std::move(*ref));
      } else if (!uri.empty()) {
        if (auto parsed = parse_data_uri(uri)) {
          if (auto ref =
                  register_inline_image(parsed->first, parsed->second, ""))
            imgs.push_back(std::move(*ref));
        } else if (auto ref = register_image_path(uri, mime, "")) {
          imgs.push_back(std::move(*ref));
        }
      }
    }
    return imgs;
  };

  if (type == "USER_INPUT") {
    std::string c = get_string(obj, "content");
    if (auto inner = extract_tag_inner(c, "USER_REQUEST"))
      c = std::string(*inner);
    std::vector<TranscriptImageRef> imgs;
    if (auto mit = obj.find("media"); mit != obj.end())
      imgs = extract_media_imgs(*mit);
    push_text("user", c, std::move(imgs));
    meta_.status_hint = "working";
    return;
  }

  if (type == "THINKING" || type == "REASONING") {
    std::string text = get_string(obj, "summary");
    if (text.empty())
      text = get_string(obj, "content");
    push_text("thinking", text);
    return;
  }

  if (type == "PLANNER_RESPONSE") {
    if (auto model = get_string(obj, "model"); !model.empty())
      meta_.model = std::move(model);
    if (auto thinking = get_string(obj, "thinking");
        !trim_view(thinking).empty()) {
      push_text("thinking", thinking);
    }
    if (auto content = get_string(obj, "content"); !content.empty())
      push_text("assistant", content);

    // Planner boundary: close any previously pending tool calls that never
    // reported output.
    for (uint64_t pos : agy_pending_) {
      if (auto *old = find_entry(pos)) {
        if (old->status == "running" && old->tool_result.empty()) {
          old->status = "complete";
          touch_entry(*old);
        }
      }
    }
    agy_pending_.clear();

    auto step_idx = get_int64(obj, "step_index");
    size_t call_count = 0;
    if (auto tcit = obj.find("tool_calls");
        tcit != obj.end() && tcit->is_array()) {
      call_count = tcit->size();
      int64_t i = 0;
      for (const auto &call : *tcit) {
        ++i;
        if (!call.is_object())
          continue;
        std::string name = get_string(call, "name");
        json decoded_args = json::object();
        if (auto ait = call.find("args"); ait != call.end())
          decoded_args = agy_decode_args(*ait);
        auto &entry = push_tool(name, decoded_args, {});
        agy_pending_.push_back(entry.display_pos);
        if (step_idx.has_value())
          agy_steps_[*step_idx + i] = entry.display_pos;
      }
    }
    meta_.status_hint = call_count > 0 ? "working" : "idle";
    return;
  }

  if (type == "SYSTEM_MESSAGE" || type == "ERROR_MESSAGE") {
    std::string c = get_string(obj, "content");
    if (c.empty())
      c = get_string(obj, "error");
    if (auto inner = extract_tag_inner(c, "SYSTEM_MESSAGE"))
      c = std::string(*inner);
    if (size_t pos = c.find("content="); pos != std::string::npos)
      c = c.substr(pos + 8);
    if (type == "ERROR_MESSAGE") {
      std::string err = get_string(obj, "error");
      c = "Error: " + (err.empty() ? c : err);
    }
    push_text("system", cap_utf8(trim_view(c), 2000));
    return;
  }

  if (type == "CHECKPOINT") {
    ChatEntry e;
    e.role = "system";
    e.subtype = "meta";
    e.markdown = "Context compacted";
    e.status = "complete";
    push_entry(std::move(e));
    return;
  }

  if (get_string(obj, "source") == "MODEL") {
    auto step_idx = get_int64(obj, "step_index");
    ChatEntry *entry = nullptr;
    if (step_idx.has_value()) {
      auto sit = agy_steps_.find(*step_idx);
      if (sit != agy_steps_.end()) {
        entry = find_entry(sit->second);
        // Remove matched entry from agy_pending_ if present.
        for (auto it = agy_pending_.begin(); it != agy_pending_.end(); ++it) {
          if (*it == sit->second) {
            agy_pending_.erase(it);
            break;
          }
        }
      }
    }
    if (!entry) {
      // Unlabelled GENERIC FIFO pairing within the turn.
      while (!agy_pending_.empty() && !entry) {
        uint64_t pos = agy_pending_.front();
        agy_pending_.pop_front();
        entry = find_entry(pos);
      }
      if (!entry) {
        std::string fallback_name =
            type.empty() ? "step" : to_lower_ascii(type);
        entry = &push_tool(fallback_name, json(), {});
      }
      if (step_idx.has_value())
        agy_steps_[*step_idx] = entry->display_pos;
    }

    std::string out = agy_strip_header(get_string(obj, "content"));
    if (auto mit = obj.find("media");
        mit != obj.end() && mit->is_array() && !mit->empty() &&
        (*mit)[0].is_object()) {
      std::string mm = get_string((*mit)[0], "mime_type");
      std::string mu = get_string((*mit)[0], "uri");
      if (mm.empty())
        mm = "media";
      out.append("\n[" + mm + "] " + mu);
      for (auto &img : extract_media_imgs(*mit))
        entry->images.push_back(std::move(img));
    }

    std::string step_status = get_string(obj, "status");
    bool has_error_field =
        obj.contains("error") && !obj["error"].is_null() &&
        (!obj["error"].is_string() ||
         !obj["error"].get_ref<const std::string &>().empty());
    auto explicit_ec = get_int64(obj, "exit_code");
    std::optional<int> exit_code;
    if (explicit_ec.has_value())
      exit_code = static_cast<int>(*explicit_ec);
    else
      exit_code = extract_exit_code(out);

    bool is_error = (step_status == "ERROR") || has_error_field ||
                    (exit_code.has_value() && *exit_code != 0);
    if (step_status == "ERROR" && out.empty() && has_error_field) {
      out = obj["error"].is_string() ? obj["error"].get<std::string>()
                                     : obj["error"].dump();
    }

    // Background tasks stay RUNNING forever in Agy logs; mark as complete.
    bool is_bg = out.find("running as a background") != std::string::npos;
    bool is_done = (step_status != "RUNNING") || is_bg;

    entry->tool_result = cap_utf8(out, opts_.max_result_bytes);
    if (exit_code.has_value())
      entry->exit_code = exit_code;
    if (is_error)
      entry->status = "failed";
    else if (is_done)
      entry->status = "complete";
    else
      entry->status = "running";

    touch_entry(*entry);
  }
}

// ---------------------------------------------------------------------------
// Line dispatch & incremental byte ingestion
// ---------------------------------------------------------------------------

void TranscriptStream::process_line(std::string_view raw_line) {
  if (!raw_line.empty() && raw_line.back() == '\r')
    raw_line.remove_suffix(1);
  if (trim_view(raw_line).empty())
    return;

  ++meta_.lines_processed;

  auto structure = check_json_structure(raw_line, opts_.max_json_depth);
  if (structure == JsonCheck::TooDeep) {
    emit_truncated_marker(
        "[Transcript line omitted: exceeded max JSON nesting depth]");
    return;
  }
  if (structure == JsonCheck::Malformed) {
    emit_truncated_marker("[Malformed transcript line omitted]");
    return;
  }

  if (fast_skip_huge_record(harness_, raw_line, meta_))
    return;

  json obj = json::parse(raw_line, nullptr, false);
  if (obj.is_discarded() || !obj.is_object()) {
    emit_truncated_marker("[Malformed transcript line omitted]");
    return;
  }

  cur_timestamp_.clear();
  if (auto it = obj.find("timestamp"); it != obj.end())
    cur_timestamp_ = format_timestamp(*it);
  else if (auto it2 = obj.find("created_at"); it2 != obj.end())
    cur_timestamp_ = format_timestamp(*it2);

  if (harness_ == "claude") {
    parse_claude(obj);
  } else if (harness_ == "codex") {
    parse_codex(obj);
  } else if (harness_ == "agy") {
    parse_agy(obj);
  }
  cur_timestamp_.clear();
}

ChatDelta TranscriptStream::build_batch_delta(bool reset) {
  ChatDelta delta;
  delta.path = path_;
  delta.epoch = epoch_;
  delta.change_cursor = watermark_cursor();
  delta.reset = reset;
  // A resume needs only the newest revision per retained UID. The last
  // change cursor on each entry gives us that without keeping up to 2,048
  // more (possibly large) copies. Charge JSON escaping as well as text.
  if (delta.change_cursor >= batch_start_cursor_) {
    if (delta.change_cursor >= opts_.max_change_ring)
      oldest_retained_cursor_ = delta.change_cursor - opts_.max_change_ring + 1;
    for (size_t i = 0; i < entries_.size(); ++i) {
      auto &entry = entries_[i];
      if (entry.change_cursor < batch_start_cursor_)
        continue;
      auto size = to_json(entry).dump().size() + 1;
      if (size > opts_.max_window_bytes) {
        // Even a single record with a huge tool identifier or image list
        // must not make every future subscribe fail at the frame limit.
        if (auto it = by_call_.find(entry.tool_call_id);
            it != by_call_.end() && it->second == entry.display_pos)
          by_call_.erase(it);
        ChatEntry marker;
        marker.uid = entry.uid;
        marker.display_pos = entry.display_pos;
        marker.epoch = entry.epoch;
        marker.change_cursor = entry.change_cursor;
        marker.rev = entry.rev;
        marker.role = "system";
        marker.subtype = "truncated";
        marker.markdown = "[Transcript entry omitted: exceeded window size]";
        marker.status = "unknown";
        marker.truncated_line = true;
        entry = std::move(marker);
        ++meta_.bad_lines;
        size = to_json(entry).dump().size() + 1;
      }
      window_bytes_ -= encoded_sizes_[i];
      window_bytes_ += size;
      encoded_sizes_[i] = size;
    }
    trim_window();
    for (const auto &entry : entries_)
      if (entry.change_cursor >= batch_start_cursor_)
        delta.entries.push_back(entry);
    std::sort(delta.entries.begin(), delta.entries.end(),
              [](const ChatEntry &a, const ChatEntry &b) {
                return a.change_cursor < b.change_cursor;
              });
  }
  delta.meta = meta_;
  return delta;
}

ChatDelta TranscriptStream::ingest_bytes(std::string_view bytes,
                                         bool truncated_or_reset, bool history_truncated) {
  batch_start_cursor_ = next_change_cursor_;

  if (truncated_or_reset)
    reset_epoch();
  if (history_truncated)
    meta_.history_truncated = true;

  size_t pos = 0;
  const size_t n = bytes.size();
  while (pos < n) {
    size_t nl = bytes.find('\n', pos);
    if (discarding_oversized_line_) {
      if (nl == std::string_view::npos) {
        oversized_discarded_bytes_ += (n - pos);
        break;
      }
      oversized_discarded_bytes_ += (nl - pos);
      ++meta_.lines_processed;
      emit_truncated_marker(
          "[Transcript line omitted: exceeded max record size (" +
          std::to_string(oversized_discarded_bytes_) + " bytes)]");
      discarding_oversized_line_ = false;
      oversized_discarded_bytes_ = 0;
      pos = nl + 1;
      continue;
    }

    if (nl == std::string_view::npos) {
      size_t rem = n - pos;
      if (partial_line_.size() + rem > opts_.max_line_bytes) {
        oversized_discarded_bytes_ = partial_line_.size() + rem;
        partial_line_.clear();
        discarding_oversized_line_ = true;
      } else {
        partial_line_.append(bytes.substr(pos));
      }
      break;
    }

    size_t seg_len = nl - pos;
    if (partial_line_.size() + seg_len > opts_.max_line_bytes) {
      size_t total = partial_line_.size() + seg_len;
      partial_line_.clear();
      ++meta_.lines_processed;
      emit_truncated_marker(
          "[Transcript line omitted: exceeded max record size (" +
          std::to_string(total) + " bytes)]");
      pos = nl + 1;
      continue;
    }

    if (partial_line_.empty()) {
      process_line(bytes.substr(pos, seg_len));
    } else {
      partial_line_.append(bytes.substr(pos, seg_len));
      process_line(partial_line_);
      partial_line_.clear();
    }
    pos = nl + 1;
  }

  return build_batch_delta(truncated_or_reset);
}

ChatDelta TranscriptStream::flush_partial() {
  batch_start_cursor_ = next_change_cursor_;

  if (discarding_oversized_line_) {
    ++meta_.lines_processed;
    emit_truncated_marker(
        "[Transcript line omitted: exceeded max record size (" +
        std::to_string(oversized_discarded_bytes_) + " bytes)]");
    discarding_oversized_line_ = false;
    oversized_discarded_bytes_ = 0;
  } else if (!partial_line_.empty()) {
    std::string line = std::move(partial_line_);
    partial_line_.clear();
    process_line(line);
  }
  return build_batch_delta(false);
}

TranscriptSnapshot TranscriptStream::snapshot(uint64_t from_epoch,
                                              uint64_t from_cursor,
                                              size_t limit) const {
  TranscriptSnapshot snap;
  snap.path = path_;
  snap.harness = harness_;
  snap.epoch = epoch_;
  snap.watermark_cursor = watermark_cursor();
  snap.meta = meta_;

  auto fill_latest_snapshot = [&]() {
    size_t total = entries_.size();
    size_t start = (limit > 0 && total > limit) ? (total - limit) : 0;
    snap.entries.reserve(total - start);
    for (size_t i = start; i < total; ++i)
      snap.entries.push_back(entries_[i]);
  };

  // Fresh initial subscribe (from_epoch == 0).
  if (from_epoch == 0) {
    snap.resync_required = false;
    fill_latest_snapshot();
    return snap;
  }

  // Epoch changed or client cursor is ahead of daemon watermark -> force resync.
  if (from_epoch != epoch_ || from_cursor > snap.watermark_cursor) {
    snap.resync_required = true;
    fill_latest_snapshot();
    return snap;
  }

  // Already caught up.
  if (from_cursor == snap.watermark_cursor) {
    snap.resync_required = false;
    return snap;
  }

  // Keep the same resume horizon even when changes are coalesced.
  if (from_cursor + 1 < oldest_retained_cursor_) {
    snap.resync_required = true;
    fill_latest_snapshot();
    return snap;
  }

  // Incremental resume: collect all changes with cursor > from_cursor,
  // deduplicated by uid keeping the latest revision (including in-place updates
  // to entries at earlier display_pos!).
  std::vector<ChatEntry> ordered;
  for (const auto &entry : entries_)
    if (entry.change_cursor > from_cursor)
      ordered.push_back(entry);
  std::sort(ordered.begin(), ordered.end(),
            [](const ChatEntry &a, const ChatEntry &b) {
              return a.change_cursor < b.change_cursor;
            });

  if (limit > 0 && ordered.size() > limit) {
    ordered.resize(limit);
    snap.watermark_cursor = ordered.back().change_cursor;
  }
  snap.resync_required = false;
  snap.entries = std::move(ordered);
  return snap;
}

std::optional<TranscriptImageRef>
TranscriptStream::resolve_image_ref(const std::string &ref_id) const {
  // Only expose references still attached to retained entries.
  for (const auto &entry : entries_)
    for (const auto &image : entry.images)
      if (image.ref_id == ref_id)
        return image;
  return std::nullopt;
}

// ---------------------------------------------------------------------------
// TranscriptStreamManager
// ---------------------------------------------------------------------------

TranscriptStreamManager::TranscriptStreamManager(
    TranscriptStreamOptions default_opts)
    : default_opts_(default_opts) {}

TranscriptSnapshot TranscriptStreamManager::subscribe(
    uint64_t sub_id, const std::string &harness, const std::string &path,
    uint64_t from_epoch, uint64_t from_cursor, size_t limit,
    uint64_t client_id) {
  if (subs_.contains(sub_id))
    unsubscribe(sub_id);

  auto [sit, inserted] = streams_.try_emplace(path, harness, path, default_opts_);
  (void)inserted;
  auto snap = sit->second.snapshot(from_epoch, from_cursor, limit);

  Subscription sub;
  sub.sub_id = sub_id;
  sub.client_id = client_id;
  sub.path = path;
  sub.last_epoch = snap.epoch;
  sub.last_cursor = snap.watermark_cursor;

  subs_[sub_id] = std::move(sub);
  path_subs_[path].insert(sub_id);
  if (client_id != 0)
    client_subs_[client_id].insert(sub_id);
  return snap;
}

std::vector<TranscriptStreamManager::SubscriberDelta>
TranscriptStreamManager::ingest_bytes(const std::string &path,
                                      std::string_view bytes,
                                      bool truncated_or_reset, bool history_truncated) {
  std::vector<SubscriberDelta> out;
  auto sit = streams_.find(path);
  if (sit == streams_.end())
    return out;

  ChatDelta delta = sit->second.ingest_bytes(bytes, truncated_or_reset, history_truncated);
  if (!delta.reset && delta.entries.empty())
    return out;

  auto pit = path_subs_.find(path);
  if (pit == path_subs_.end())
    return out;

  out.reserve(pit->second.size());
  for (uint64_t sub_id : pit->second) {
    auto sub_it = subs_.find(sub_id);
    if (sub_it == subs_.end())
      continue;
    sub_it->second.last_epoch = delta.epoch;
    sub_it->second.last_cursor = delta.change_cursor;
    out.push_back(SubscriberDelta{sub_id, sub_it->second.client_id, delta});
  }
  return out;
}

std::vector<TranscriptStreamManager::SubscriberDelta>
TranscriptStreamManager::flush_partial(const std::string &path) {
  std::vector<SubscriberDelta> out;
  auto sit = streams_.find(path);
  if (sit == streams_.end())
    return out;

  ChatDelta delta = sit->second.flush_partial();
  if (!delta.reset && delta.entries.empty())
    return out;

  auto pit = path_subs_.find(path);
  if (pit == path_subs_.end())
    return out;

  out.reserve(pit->second.size());
  for (uint64_t sub_id : pit->second) {
    auto sub_it = subs_.find(sub_id);
    if (sub_it == subs_.end())
      continue;
    sub_it->second.last_epoch = delta.epoch;
    sub_it->second.last_cursor = delta.change_cursor;
    out.push_back(SubscriberDelta{sub_id, sub_it->second.client_id, delta});
  }
  return out;
}

TranscriptSnapshot TranscriptStreamManager::resume(uint64_t sub_id,
                                                   uint64_t client_epoch,
                                                   uint64_t client_cursor,
                                                   size_t limit) {
  auto sub_it = subs_.find(sub_id);
  if (sub_it == subs_.end()) {
    TranscriptSnapshot missing;
    missing.resync_required = true;
    return missing;
  }
  auto sit = streams_.find(sub_it->second.path);
  if (sit == streams_.end()) {
    TranscriptSnapshot missing;
    missing.path = sub_it->second.path;
    missing.resync_required = true;
    return missing;
  }
  auto snap = sit->second.snapshot(client_epoch, client_cursor, limit);
  sub_it->second.last_epoch = snap.epoch;
  sub_it->second.last_cursor = snap.watermark_cursor;
  return snap;
}

void TranscriptStreamManager::unsubscribe(uint64_t sub_id) {
  auto sub_it = subs_.find(sub_id);
  if (sub_it == subs_.end())
    return;
  std::string path = sub_it->second.path;
  uint64_t client_id = sub_it->second.client_id;
  subs_.erase(sub_it);

  if (client_id != 0) {
    if (auto cit = client_subs_.find(client_id); cit != client_subs_.end()) {
      cit->second.erase(sub_id);
      if (cit->second.empty())
        client_subs_.erase(cit);
    }
  }

  if (auto pit = path_subs_.find(path); pit != path_subs_.end()) {
    pit->second.erase(sub_id);
    if (pit->second.empty()) {
      path_subs_.erase(pit);
      streams_.erase(path);
    }
  }
}

void TranscriptStreamManager::remove_client(uint64_t client_id) {
  auto cit = client_subs_.find(client_id);
  if (cit == client_subs_.end())
    return;
  std::vector<uint64_t> ids(cit->second.begin(), cit->second.end());
  for (uint64_t id : ids)
    unsubscribe(id);
}

const TranscriptStream *
TranscriptStreamManager::find_stream(const std::string &path) const {
  auto it = streams_.find(path);
  return it == streams_.end() ? nullptr : &it->second;
}

std::optional<TranscriptImageRef>
TranscriptStreamManager::resolve_image_ref(const std::string &path,
                                           const std::string &ref_id) const {
  auto *s = find_stream(path);
  return s ? s->resolve_image_ref(ref_id) : std::nullopt;
}

} // namespace side2
