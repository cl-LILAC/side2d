#include "shared/fleet_config.hpp"
#include <algorithm>
#include <cctype>
#include <fstream>
#include <memory>
#include <optional>
#include <utility>
#include <variant>

namespace side2 {
namespace {

std::string trim_ws(std::string_view sv) {
  size_t a = 0;
  while (a < sv.size() && std::isspace(static_cast<unsigned char>(sv[a])))
    ++a;
  size_t b = sv.size();
  while (b > a && std::isspace(static_cast<unsigned char>(sv[b - 1])))
    --b;
  return std::string(sv.substr(a, b - a));
}

struct TableNode;
struct TableVal {
  std::variant<std::monostate, bool, std::string, std::shared_ptr<TableNode>>
      data;
};
struct TableNode {
  std::vector<std::pair<std::string, TableVal>> entries;
};

struct TableLiteralParser {
  std::string_view src;
  size_t pos{};

  void skip_ws() {
    while (pos < src.size()) {
      unsigned char c = static_cast<unsigned char>(src[pos]);
      if (std::isspace(c)) {
        ++pos;
        continue;
      }
      if (pos + 1 < src.size() && src[pos] == '-' && src[pos + 1] == '-') {
        pos += 2;
        if (pos + 1 < src.size() && src[pos] == '[' && src[pos + 1] == '[') {
          pos += 2;
          auto end = src.find("]]", pos);
          pos = (end == src.npos) ? src.size() : end + 2;
        } else {
          while (pos < src.size() && src[pos] != '\n')
            ++pos;
        }
        continue;
      }
      break;
    }
  }

  bool consume(std::string_view kw) {
    skip_ws();
    if (src.substr(pos, kw.size()) != kw)
      return false;
    size_t after = pos + kw.size();
    if (!kw.empty() &&
        (std::isalnum(static_cast<unsigned char>(kw.back())) ||
         kw.back() == '_')) {
      if (after < src.size() &&
          (std::isalnum(static_cast<unsigned char>(src[after])) ||
           src[after] == '_'))
        return false;
    }
    pos = after;
    return true;
  }

  bool parse_string(std::string &out) {
    skip_ws();
    if (pos >= src.size())
      return false;
    char quote = src[pos];
    if (quote != '"' && quote != '\'')
      return false;
    ++pos;
    out.clear();
    while (pos < src.size()) {
      char c = src[pos++];
      if (c == quote)
        return true;
      if (c == '\\' && pos < src.size()) {
        char e = src[pos++];
        switch (e) {
        case 'n':
          out.push_back('\n');
          break;
        case 'r':
          out.push_back('\r');
          break;
        case 't':
          out.push_back('\t');
          break;
        case '\\':
          out.push_back('\\');
          break;
        case '"':
          out.push_back('"');
          break;
        case '\'':
          out.push_back('\'');
          break;
        default:
          if (e >= '0' && e <= '9') {
            int val = e - '0';
            for (int k = 0; k < 2 && pos < src.size() && src[pos] >= '0' &&
                            src[pos] <= '9';
                 ++k)
              val = val * 10 + (src[pos++] - '0');
            out.push_back(char(val & 0xFF));
          } else {
            out.push_back(e);
          }
          break;
        }
      } else {
        out.push_back(c);
      }
    }
    return false;
  }

  bool parse_ident(std::string &out) {
    skip_ws();
    if (pos >= src.size())
      return false;
    unsigned char first = static_cast<unsigned char>(src[pos]);
    if (!std::isalpha(first) && first != '_')
      return false;
    size_t start = pos++;
    while (pos < src.size() &&
           (std::isalnum(static_cast<unsigned char>(src[pos])) ||
            src[pos] == '_'))
      ++pos;
    out.assign(src.substr(start, pos - start));
    return true;
  }

  bool parse_value(TableVal &val, int depth = 0) {
    if (depth > 16)
      return false;
    skip_ws();
    if (pos >= src.size())
      return false;
    if (src[pos] == '{') {
      auto tbl = std::make_shared<TableNode>();
      if (!parse_table(*tbl, depth + 1))
        return false;
      val.data = std::move(tbl);
      return true;
    }
    if (src[pos] == '"' || src[pos] == '\'') {
      std::string s;
      if (!parse_string(s))
        return false;
      val.data = std::move(s);
      return true;
    }
    if (consume("true")) {
      val.data = true;
      return true;
    }
    if (consume("false")) {
      val.data = false;
      return true;
    }
    if (consume("nil")) {
      val.data = std::monostate{};
      return true;
    }
    if (src[pos] == '-' ||
        std::isdigit(static_cast<unsigned char>(src[pos]))) {
      size_t start = pos++;
      while (pos < src.size() &&
             (std::isalnum(static_cast<unsigned char>(src[pos])) ||
              src[pos] == '.' || src[pos] == '+' || src[pos] == '-'))
        ++pos;
      val.data = std::string(src.substr(start, pos - start));
      return true;
    }
    return false;
  }

  bool parse_table(TableNode &out, int depth = 0) {
    skip_ws();
    if (pos >= src.size() || src[pos] != '{')
      return false;
    ++pos;
    out.entries.clear();
    while (true) {
      skip_ws();
      if (pos >= src.size())
        return false;
      if (src[pos] == '}') {
        ++pos;
        return true;
      }
      if (src[pos] == ',' || src[pos] == ';') {
        ++pos;
        continue;
      }
      size_t saved = pos;
      std::string key;
      bool has_key = false;
      if (src[pos] == '[') {
        ++pos;
        skip_ws();
        if (parse_string(key)) {
          skip_ws();
          if (pos < src.size() && src[pos] == ']') {
            ++pos;
            skip_ws();
            if (pos < src.size() && src[pos] == '=') {
              ++pos;
              has_key = true;
            }
          }
        }
        if (!has_key)
          pos = saved;
      } else if (parse_ident(key)) {
        skip_ws();
        if (pos < src.size() && src[pos] == '=') {
          ++pos;
          has_key = true;
        } else {
          key.clear();
          pos = saved;
        }
      }
      TableVal v;
      if (!parse_value(v, depth + 1))
        return false;
      out.entries.emplace_back(has_key ? std::move(key) : std::string{},
                               std::move(v));
      skip_ws();
      if (pos < src.size() && (src[pos] == ',' || src[pos] == ';'))
        ++pos;
    }
  }
};

const TableVal *table_get(const TableNode &t, std::string_view key) {
  for (const auto &[k, v] : t.entries)
    if (k == key)
      return &v;
  return nullptr;
}

std::string table_str(const TableNode &t, std::string_view key) {
  if (const auto *v = table_get(t, key))
    if (const auto *s = std::get_if<std::string>(&v->data))
      return *s;
  return {};
}

std::optional<bool> table_bool(const TableNode &t, std::string_view key) {
  if (const auto *v = table_get(t, key))
    if (const auto *b = std::get_if<bool>(&v->data))
      return *b;
  return std::nullopt;
}

} // namespace

std::vector<FleetConfigEntry>
parse_fleet_config_entries(std::string_view src) {
  std::vector<FleetConfigEntry> out;
  TableLiteralParser p{src, 0};
  p.consume("return");
  TableNode root;
  if (!p.parse_table(root))
    return out;

  const TableNode *list = &root;
  if (const auto *hosts_v = table_get(root, "hosts")) {
    if (const auto *hosts_t =
            std::get_if<std::shared_ptr<TableNode>>(&hosts_v->data);
        hosts_t && *hosts_t)
      list = hosts_t->get();
  }

  for (const auto &[k, v] : list->entries) {
    if (!k.empty())
      continue;
    const auto *entry_p = std::get_if<std::shared_ptr<TableNode>>(&v.data);
    if (!entry_p || !*entry_p)
      continue;
    const TableNode *entry = entry_p->get();

    FleetConfigEntry e;
    e.id = trim_ws(table_str(*entry, "id"));
    e.label = trim_ws(table_str(*entry, "label"));
    e.hostname = trim_ws(table_str(*entry, "hostname"));
    e.expected_hostname = trim_ws(table_str(*entry, "expected_hostname"));
    e.ssh = trim_ws(table_str(*entry, "ssh"));
    e.tailscale = trim_ws(table_str(*entry, "tailscale"));
    e.tailscale_host = trim_ws(table_str(*entry, "tailscale_host"));
    e.tailscale_ip = trim_ws(table_str(*entry, "tailscale_ip"));
    e.color = trim_ws(table_str(*entry, "color"));
    e.auto_connect = table_bool(*entry, "auto_connect").value_or(true);
    e.disabled = table_bool(*entry, "disabled").value_or(false);
    e.no_tailscale_fallback =
        table_bool(*entry, "no_tailscale_fallback").value_or(false);

    auto push_fb = [&](std::string fb) {
      fb = trim_ws(fb);
      if (!fb.empty() && std::find(e.ssh_fallbacks.begin(),
                                   e.ssh_fallbacks.end(),
                                   fb) == e.ssh_fallbacks.end())
        e.ssh_fallbacks.push_back(std::move(fb));
    };

    if (const auto *fbs = table_get(*entry, "ssh_fallbacks")) {
      if (const auto *fbt =
              std::get_if<std::shared_ptr<TableNode>>(&fbs->data);
          fbt && *fbt) {
        for (const auto &[fk, fv] : (*fbt)->entries) {
          if (const auto *s = std::get_if<std::string>(&fv.data))
            push_fb(*s);
        }
      } else if (const auto *s = std::get_if<std::string>(&fbs->data)) {
        push_fb(*s);
      }
    }
    push_fb(table_str(*entry, "ssh_fallback"));

    out.push_back(std::move(e));
  }
  return out;
}

std::vector<FleetConfigEntry>
read_fleet_config_file(const std::filesystem::path &path) {
  std::error_code ec;
  if (!std::filesystem::is_regular_file(path, ec) || ec)
    return {};
  auto sz = std::filesystem::file_size(path, ec);
  if (ec || sz == 0 || sz > 1024 * 1024)
    return {};
  std::ifstream in(path, std::ios::binary);
  if (!in)
    return {};
  std::string src((std::istreambuf_iterator<char>(in)), {});
  if (in.bad())
    return {};
  return parse_fleet_config_entries(src);
}

} // namespace side2
