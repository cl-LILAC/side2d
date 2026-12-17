#include "daemon/syntax.hpp"
#include "daemon/log.hpp"
#include <algorithm>
#include <cctype>
#include <filesystem>
#include <string_view>
extern "C" {
const TSLanguage *tree_sitter_c(), *tree_sitter_cpp(), *tree_sitter_lua(),
    *tree_sitter_json(), *tree_sitter_markdown(), *tree_sitter_bash();
}
namespace side2 {
namespace {
const TSLanguage *detect(const std::string &path) {
  auto ext = std::filesystem::path(path).extension();
  if (ext == ".c" || ext == ".h")
    return tree_sitter_c();
  if (ext == ".cpp" || ext == ".cc" || ext == ".cxx" || ext == ".hpp" ||
      ext == ".hh")
    return tree_sitter_cpp();
  if (ext == ".lua")
    return tree_sitter_lua();
  if (ext == ".json")
    return tree_sitter_json();
  if (ext == ".md" || ext == ".markdown" || ext == ".mdown")
    return tree_sitter_markdown();
  if (ext == ".sh" || ext == ".bash")
    return tree_sitter_bash();
  return nullptr;
}
TSPoint advance_point(TSPoint point, std::string_view text) {
  for (char c : text) {
    if (c == '\n') {
      ++point.row;
      point.column = 0;
    } else
      ++point.column;
  }
  return point;
}
// Walk iteratively so heavily nested source cannot exhaust the daemon stack.
// Returning false skips a subtree, including children outside the viewport.
template <class Fn> void walk(TSNode root, Fn fn) {
  auto cur = ts_tree_cursor_new(root);
  for (;;) {
    if (fn(ts_tree_cursor_current_node(&cur)) &&
        ts_tree_cursor_goto_first_child(&cur))
      continue;
    while (!ts_tree_cursor_goto_next_sibling(&cur)) {
      if (!ts_tree_cursor_goto_parent(&cur)) {
        ts_tree_cursor_delete(&cur);
        return;
      }
    }
  }
}
TSNode field(TSNode n, std::string_view key) {
  return ts_node_child_by_field_name(n, key.data(), key.size());
}
std::optional<HighlightKind> kind(TSNode node) {
  using K = HighlightKind;
  std::string_view n = ts_node_type(node);
  if (n.find("comment") != n.npos)
    return K::Comment;
  if (n == "string" || n == "string_literal" || n == "char_literal" ||
      n == "raw_string" || n == "raw_string_literal" ||
      n == "system_lib_string" || n == "fenced_code_block")
    return K::String;
  if (n == "number" || n == "number_literal")
    return K::Number;
  if (n == "true" || n == "false" || n == "null" || n == "nil" ||
      n == "nullptr")
    return K::Constant;
  if (n == "primitive_type" || n == "type_identifier" ||
      n == "sized_type_specifier" || n == "namespace_identifier" ||
      n == "auto")
    return K::Type;
  if (n == "preproc_directive" || n == "#include" || n == "#define" ||
      n == "#ifdef" || n == "#ifndef" || n == "#if" || n == "#else" ||
      n == "#elif" || n == "#endif" || n == "#pragma")
    return K::Keyword;
  if (n == "field_identifier" || n == "property_identifier")
    return K::Property;
  if (n == "command_name" || n == "atx_heading" || n == "setext_heading")
    return K::Function;
  auto parent = ts_node_parent(node);
  if (!ts_node_is_null(parent)) {
    if (ts_node_eq(node, field(parent, "key")))
      return K::Property;
    std::string_view pt = ts_node_type(parent);
    if ((pt == "function_declarator" &&
         ts_node_eq(node, field(parent, "declarator"))) ||
        ((pt == "function_declaration" || pt == "function_definition" ||
          pt == "function_call") &&
         ts_node_eq(node, field(parent, "name"))) ||
        (pt == "call_expression" &&
         ts_node_eq(node, field(parent, "function"))))
      return K::Function;
  }
  if (!ts_node_is_named(node) && !n.empty())
    return std::isalpha(static_cast<unsigned char>(n.front())) ? K::Keyword
                                                               : K::Operator;
  return {};
}
} // namespace
Syntax::~Syntax() {
  ts_tree_delete(tree);
  ts_parser_delete(parser);
}
void Syntax::open(const BufferSnapshot &b) {
  auto lang = detect(b.path);
  if (language == lang && (tree || !lang))
    return;
  ts_tree_delete(tree);
  tree = nullptr;
  language = lang;
  if (!lang)
    return;
  if (!parser)
    parser = ts_parser_new();
  if (!ts_parser_set_language(parser, lang))
    throw Problem(ErrorCode::Invalid, "incompatible grammar ABI");
  tree = ts_parser_parse_string(parser, nullptr, b.text.data(), b.text.size());
}
void Syntax::edit(const BufferSnapshot &old, const BufferEdit &e,
                  const BufferSnapshot &next) {
  if (!tree)
    return;
  auto start =
      advance_point({}, std::string_view(old.text).substr(0, e.start_byte));
  TSInputEdit change{
      uint32_t(e.start_byte),
      uint32_t(e.end_byte),
      uint32_t(e.start_byte + e.replacement_utf8.size()),
      start,
      advance_point(start, std::string_view(old.text).substr(
                               e.start_byte, e.end_byte - e.start_byte)),
      advance_point(start, e.replacement_utf8)};
  ts_tree_edit(tree, &change);
  auto updated =
      ts_parser_parse_string(parser, tree, next.text.data(), next.text.size());
  ts_tree_delete(tree);
  tree = updated;
}
namespace {
std::optional<FoldKind> fold_kind(std::string_view type) {
  using K = FoldKind;
  if (type == "function_definition" || type == "function_declaration" ||
      type == "lambda_expression")
    return K::Function;
  if (type == "class_specifier" || type == "struct_specifier" ||
      type == "enum_specifier" || type == "union_specifier" ||
      type == "namespace_definition")
    return K::Type;
  if (type == "object" || type == "array" || type == "initializer_list" ||
      type == "table_constructor" || type == "argument_list" ||
      type == "parameter_list" || type == "arguments")
    return K::Collection;
  if (type == "section")
    return K::Heading; // Markdown grammar nests by heading level.
  if (type == "compound_statement" || type == "field_declaration_list" ||
      type == "enumerator_list" || type == "declaration_list" ||
      type == "if_statement" || type == "while_statement" ||
      type == "repeat_statement" || type == "for_statement" ||
      type == "do_statement" || type == "case_statement" ||
      type == "fenced_code_block" || type == "preproc_if" ||
      type == "preproc_ifdef")
    return K::Block;
  return {};
}

void indent_ranges(std::string_view text, std::vector<FoldRange> &ranges) {
  struct Header {
    uint32_t line;
    size_t indent;
  };
  std::vector<Header> open;
  std::optional<Header> previous;
  auto close = [&] {
    ranges.push_back({open.back().line, previous->line, FoldKind::Indent});
    open.pop_back();
  };
  for (uint32_t line = 0; !text.empty(); ++line) {
    auto nl = text.find('\n');
    auto body = text.substr(0, nl);
    size_t indent = 0, i = 0;
    for (; i < body.size() && (body[i] == ' ' || body[i] == '\t'); ++i)
      indent += body[i] == ' ' ? 1 : 8 - indent % 8;
    if (i < body.size() && body[i] != '\r') {
      while (!open.empty() && indent <= open.back().indent)
        close();
      if (previous && indent > previous->indent)
        open.push_back(*previous);
      previous = Header{line, indent};
    }
    if (nl == text.npos)
      break;
    text.remove_prefix(nl + 1);
  }
  while (!open.empty())
    close();
}
} // namespace

BufferFolds Syntax::folds(const BufferSnapshot &b) const {
  BufferFolds out{b.buffer_id, b.buffer_rev, {}};
  if (!tree) {
    indent_ranges(b.text, out.ranges);
  } else {
    std::optional<FoldRange> imports;
    auto finish_imports = [&] {
      if (imports && imports->end_line > imports->start_line)
        out.ranges.push_back(*imports);
    };
    walk(ts_tree_root_node(tree), [&](TSNode node) {
      auto start = ts_node_start_point(node), end = ts_node_end_point(node);
      auto type = std::string_view(ts_node_type(node));
      uint32_t last = end.row - (end.row > start.row && end.column == 0);
      if (type == "preproc_include" || type == "import_declaration") {
        if (imports && start.row == imports->end_line + 1) {
          imports->end_line = last;
        } else {
          finish_imports();
          imports = FoldRange{start.row, last, FoldKind::Import};
        }
        return false;
      }
      if (last <= start.row)
        return false;
      if (auto kind = fold_kind(type)) {
        // The initial heading-less Markdown preamble is also a section.
        if (*kind == FoldKind::Heading) {
          auto child = ts_node_named_child(node, 0);
          if (ts_node_is_null(child) ||
              std::string_view(ts_node_type(child)) != "atx_heading")
            return true;
        }
        out.ranges.push_back({start.row, last, *kind});
      }
      return true;
    });
    finish_imports();
  }
  // One gutter control per header. A declaration takes precedence over a
  // coincident body, and hiding that header collapses its entire outer range.
  std::sort(out.ranges.begin(), out.ranges.end(), [](auto &a, auto &b) {
    if (a.start_line != b.start_line)
      return a.start_line < b.start_line;
    if (a.end_line != b.end_line)
      return a.end_line > b.end_line;
    return a.kind < b.kind;
  });
  auto same_header = [](auto &a, auto &b) {
    return a.start_line == b.start_line;
  };
  out.ranges.erase(
      std::unique(out.ranges.begin(), out.ranges.end(), same_header),
      out.ranges.end());
  // V1 wire vectors have a one-million-element limit.
  if (out.ranges.size() > 1'000'000)
    out.ranges.resize(1'000'000);
  return out;
}
void color_markdown_inline(std::string_view text, size_t base_offset,
                           std::vector<HighlightSpan> &spans) {
  auto mark = [&](size_t a, size_t b, HighlightKind k) {
    if (b > a && spans.size() < 100000)
      spans.push_back(
          {uint32_t(base_offset + a), uint32_t(base_offset + b), k});
  };
  size_t start = 0;
  while (start < text.size() && spans.size() < 100000) {
    size_t stop = text.find('\n', start);
    if (stop == text.npos)
      stop = text.size();
    std::string_view line = text.substr(start, stop - start);
    size_t pos = 0;
    // Blockquote prefix: ^\s*>[>\s]*
    {
      size_t q = pos;
      while (q < line.size() &&
             std::isspace(static_cast<unsigned char>(line[q])))
        ++q;
      if (q < line.size() && line[q] == '>') {
        size_t qend = q + 1;
        while (qend < line.size() &&
               (line[qend] == '>' ||
                std::isspace(static_cast<unsigned char>(line[qend]))))
          ++qend;
        mark(start, start + qend, HighlightKind::Comment);
        pos = qend;
      }
    }
    // List bullet: ^\s*([-*+]|\d+[.)])\s+
    {
      size_t a = pos;
      while (a < line.size() &&
             std::isspace(static_cast<unsigned char>(line[a])))
        ++a;
      size_t b = a;
      if (b < line.size() &&
          (line[b] == '-' || line[b] == '*' || line[b] == '+')) {
        ++b;
      } else if (b < line.size() &&
                 std::isdigit(static_cast<unsigned char>(line[b]))) {
        while (b < line.size() &&
               std::isdigit(static_cast<unsigned char>(line[b])))
          ++b;
        if (b < line.size() && (line[b] == '.' || line[b] == ')'))
          ++b;
        else
          b = a;
      }
      if (b > a && b < line.size() &&
          std::isspace(static_cast<unsigned char>(line[b]))) {
        while (b < line.size() &&
               std::isspace(static_cast<unsigned char>(line[b])))
          ++b;
        mark(start + pos, start + b, HighlightKind::Operator);
        pos = b;
      }
    }
    // Inline code, emphasis, bold, links
    while (pos < line.size() && spans.size() < 100000) {
      size_t i = line.find_first_of("`[*_\\", pos);
      if (i == line.npos)
        break;
      char ch = line[i];
      if (ch == '\\') {
        pos = std::min(line.size(), i + 2);
        continue;
      }
      if (ch == '[') {
        size_t rb = line.find(']', i + 1);
        if (rb != line.npos && rb + 1 < line.size() && line[rb + 1] == '(') {
          size_t rp = line.find(')', rb + 2);
          if (rp != line.npos) {
            mark(start + i, start + rp + 1, HighlightKind::Property);
            pos = rp + 1;
            continue;
          }
        }
        pos = i + 1;
        continue;
      }
      size_t j = i;
      while (j + 1 < line.size() && line[j + 1] == ch)
        ++j;
      size_t dlen = j - i + 1;
      std::string_view delim = line.substr(i, dlen);
      bool opening =
          ch == '`' ||
          (j + 1 < line.size() &&
           !std::isspace(static_cast<unsigned char>(line[j + 1])) &&
           (ch != '_' || i == 0 ||
            !std::isalnum(static_cast<unsigned char>(line[i - 1]))));
      size_t finish = line.npos;
      if (opening && j + 1 < line.size()) {
        size_t close = line.find(delim, j + 1);
        if (close != line.npos && close > j + 1)
          finish = close + dlen;
      }
      if (finish != line.npos) {
        HighlightKind k =
            ch == '`' ? HighlightKind::String
                      : (dlen >= 2 ? HighlightKind::Keyword
                                   : HighlightKind::Type);
        mark(start + i, start + finish, k);
        pos = finish;
      } else {
        pos = j + 1;
      }
    }
    start = stop + 1;
  }
}

BufferHighlights Syntax::highlights(const BufferSnapshot &b, uint32_t first,
                                    uint32_t count) const {
  BufferHighlights out{b.buffer_id, b.buffer_rev, {}};
  if (!count)
    return out;
  auto extension = std::filesystem::path(b.path).extension().string();
  for (auto &c : extension)
    c = char(std::tolower(static_cast<unsigned char>(c)));
  if (tree &&
      (extension == ".md" || extension == ".markdown" || extension == ".mdown")) {
    auto text = std::string_view(b.text);
    auto after_lines = [&](size_t pos, uint32_t lines) {
      while (lines-- && pos < text.size()) {
        auto nl = text.find('\n', pos);
        pos = nl == text.npos ? text.size() : nl + 1;
      }
      return pos;
    };
    size_t pos = after_lines(0, first), end = after_lines(pos, count);
    if (pos == end)
      return out;
    if (end - pos <= 256 * 1024) {
      std::vector<HighlightSpan> blocks;
      walk(ts_tree_root_node(tree), [&](TSNode n) {
        auto a = ts_node_start_byte(n), e = ts_node_end_byte(n);
        if (a >= end || e <= pos || a == e)
          return false;
        std::string_view nt = ts_node_type(n);
        std::optional<HighlightKind> k;
        if (nt == "atx_heading" || nt == "setext_heading")
          k = HighlightKind::Function;
        else if (nt == "fenced_code_block" || nt == "indented_code_block")
          k = HighlightKind::String;
        if (!k)
          return true;
        blocks.push_back(
            {std::max(a, uint32_t(pos)), std::min(e, uint32_t(end)), *k});
        return false;
      });
      for (const auto &block : blocks) {
        if (block.start_byte > pos)
          color_markdown_inline(text.substr(pos, block.start_byte - pos), pos,
                                out.spans);
        out.spans.push_back(block);
        pos = block.end_byte;
      }
      if (end > pos)
        color_markdown_inline(text.substr(pos, end - pos), pos, out.spans);
      return out;
    }
  }
  if (!tree) {
    // Fast viewport-bounded fallback lexer for languages without a compiled grammar
    // (Python, Rust, TypeScript/JS, Go, Kotlin, Java, YAML, TOML, CMake, GLSL, etc.)
    auto ext = std::filesystem::path(b.path).extension().string();
    auto base = std::filesystem::path(b.path).filename().string();
    for (auto &c : ext)
      c = char(std::tolower(static_cast<unsigned char>(c)));
    bool hash_comment =
        (ext == ".py" || ext == ".rb" || ext == ".yaml" || ext == ".yml" ||
         ext == ".toml" || ext == ".cmake" || ext == ".mk" || ext == ".conf" ||
         ext == ".ini" || base == "CMakeLists.txt" || base == "Makefile" ||
         base == "Dockerfile" || base == "Containerfile");
    bool dash_comment = (ext == ".sql" || ext == ".hs");
    static const std::initializer_list<std::string_view> kws = {
        "if",       "else",     "elif",     "for",      "while",    "loop",
        "match",    "switch",   "case",     "default",  "break",    "continue",
        "return",   "yield",    "def",      "fn",       "func",     "function",
        "class",    "struct",   "enum",     "trait",    "impl",     "interface",
        "type",     "pub",      "public",   "private",  "protected","static",
        "const",    "let",      "var",      "val",      "mut",      "async",
        "await",    "try",      "catch",    "except",   "finally",  "throw",
        "raise",    "import",   "from",     "export",   "package",  "use",
        "mod",      "as",       "in",       "not",      "and",      "or",
        "with",     "pass",     "lambda",   "new",      "delete",   "sizeof",
        "where",    "unsafe",   "extern",   "void",     "uniform",  "layout",
        "out",      "select",   "project",  "set",      "add_executable",
        "add_library", "target_link_libraries", "FROM", "RUN", "COPY", "ENV",
        "WORKDIR",  "ARG",      "ENTRYPOINT", "CMD"};
    static const std::initializer_list<std::string_view> consts = {
        "true", "false", "True", "False", "None", "null", "nil", "undefined",
        "self", "this", "super", "NaN", "Infinity"};
    static const std::initializer_list<std::string_view> types = {
        "int",   "uint",  "float", "double","bool",  "char",  "str",   "string",
        "usize", "isize", "u8",    "u16",   "u32",   "u64",   "i8",    "i16",
        "i32",   "i64",   "f32",   "f64",   "vec2",  "vec3",  "vec4",  "mat4",
        "sampler2D", "Option", "Result", "Vec", "String", "Self", "Any",
        "dict", "list", "tuple", "set", "bytes", "byte", "error", "any"};
    auto in_list = [](std::string_view tok,
                      std::initializer_list<std::string_view> lst) {
      for (auto v : lst)
        if (v == tok)
          return true;
      return false;
    };
    const std::string &t = b.text;
    size_t pos = 0;
    uint32_t row = 0;
    while (pos < t.size() && row < first) {
      auto nl = t.find('\n', pos);
      if (nl == t.npos)
        return out;
      pos = nl + 1;
      ++row;
    }
    uint32_t end_row = first + count;
    while (pos < t.size() && row < end_row && out.spans.size() < 100000) {
      auto nl = t.find('\n', pos);
      size_t lend = (nl == t.npos) ? t.size() : nl;
      size_t i = pos;
      while (i < lend) {
        unsigned char c = static_cast<unsigned char>(t[i]);
        if (c == ' ' || c == '\t' || c == '\r') {
          ++i;
          continue;
        }
        // Line comments
        if ((hash_comment && c == '#') ||
            (c == '/' && i + 1 < lend && t[i + 1] == '/') ||
            (dash_comment && c == '-' && i + 1 < lend && t[i + 1] == '-')) {
          out.spans.push_back(
              {uint32_t(i), uint32_t(lend), HighlightKind::Comment});
          break;
        }
        // Block comment on line
        if (c == '/' && i + 1 < lend && t[i + 1] == '*') {
          auto close = t.find("*/", i + 2);
          size_t end_c = (close == t.npos) ? lend : std::min(lend, close + 2);
          out.spans.push_back(
              {uint32_t(i), uint32_t(end_c), HighlightKind::Comment});
          i = end_c;
          continue;
        }
        // Preprocessor / GLSL #directive or decorator @foo
        if ((c == '#' && !hash_comment) || c == '@') {
          size_t j = i + 1;
          while (j < lend &&
                 (std::isalnum(static_cast<unsigned char>(t[j])) || t[j] == '_'))
            ++j;
          out.spans.push_back(
              {uint32_t(i), uint32_t(j), HighlightKind::Keyword});
          i = j;
          continue;
        }
        // Strings
        if (c == '"' || c == '\'' || c == '`') {
          size_t j = i + 1;
          while (j < lend) {
            if (t[j] == '\\' && j + 1 < lend)
              j += 2;
            else if (static_cast<unsigned char>(t[j]) == c) {
              ++j;
              break;
            } else
              ++j;
          }
          out.spans.push_back(
              {uint32_t(i), uint32_t(j), HighlightKind::String});
          i = j;
          continue;
        }
        // Numbers
        if (std::isdigit(c)) {
          size_t j = i + 1;
          while (j < lend &&
                 (std::isalnum(static_cast<unsigned char>(t[j])) || t[j] == '.' ||
                  t[j] == '_'))
            ++j;
          out.spans.push_back(
              {uint32_t(i), uint32_t(j), HighlightKind::Number});
          i = j;
          continue;
        }
        // Identifiers / keywords / types / functions / YAML-TOML keys
        if (std::isalpha(c) || c == '_') {
          size_t j = i + 1;
          while (j < lend &&
                 (std::isalnum(static_cast<unsigned char>(t[j])) || t[j] == '_'))
            ++j;
          std::string_view tok(t.data() + i, j - i);
          size_t look = j;
          while (look < lend && t[look] == ' ')
            ++look;
          if (in_list(tok, kws))
            out.spans.push_back(
                {uint32_t(i), uint32_t(j), HighlightKind::Keyword});
          else if (in_list(tok, consts))
            out.spans.push_back(
                {uint32_t(i), uint32_t(j), HighlightKind::Constant});
          else if (in_list(tok, types) ||
                   (tok.size() >= 2 && std::isupper(static_cast<unsigned char>(tok[0])) &&
                    std::any_of(tok.begin() + 1, tok.end(), [](char ch) {
                      return std::islower(static_cast<unsigned char>(ch));
                    })))
            out.spans.push_back(
                {uint32_t(i), uint32_t(j), HighlightKind::Type});
          else if (look < lend && t[look] == '(')
            out.spans.push_back(
                {uint32_t(i), uint32_t(j), HighlightKind::Function});
          else if (look < lend && (t[look] == ':' || (hash_comment && t[look] == '=')))
            out.spans.push_back(
                {uint32_t(i), uint32_t(j), HighlightKind::Property});
          i = j;
          continue;
        }
        // Operators / punctuation
        if (std::ispunct(c)) {
          out.spans.push_back(
              {uint32_t(i), uint32_t(i + 1), HighlightKind::Operator});
        }
        ++i;
      }
      if (nl == t.npos)
        break;
      pos = nl + 1;
      ++row;
    }
    return out;
  }
  walk(ts_tree_root_node(tree), [&](TSNode n) {
    if (ts_node_end_point(n).row < first ||
        ts_node_start_point(n).row >= uint64_t(first) + count ||
        out.spans.size() >= 100000)
      return false;
    auto k = kind(n);
    if (k && ts_node_end_byte(n) > ts_node_start_byte(n)) {
      out.spans.push_back({ts_node_start_byte(n), ts_node_end_byte(n), *k});
      return false;
    }
    return true;
  });
  return out;
}
std::vector<Definition> Syntax::definitions(std::string_view text) const {
  std::vector<Definition> defs;
  if (tree)
    walk(ts_tree_root_node(tree), [&](TSNode n) {
      std::string_view type = ts_node_type(n);
      if (type == "function_definition" || type == "function_declaration" ||
          type == "class_specifier" || type == "struct_specifier" ||
          type == "atx_heading") {
        TSNode name = field(n, "name");
        if (type == "atx_heading")
          name = n;
        if (ts_node_is_null(name)) {
          name = field(n, "declarator");
          while (!ts_node_is_null(name)) {
            auto child = field(name, "declarator");
            if (ts_node_is_null(child))
              break;
            name = child;
          }
        }
        if (!ts_node_is_null(name)) {
          auto pos = ts_node_start_point(n);
          defs.push_back({std::string(text.substr(
                              ts_node_start_byte(name),
                              std::min(256u, ts_node_end_byte(name) -
                                                 ts_node_start_byte(name)))),
                          ts_node_start_byte(n), pos.row, pos.column});
        }
      }
      return true;
    });
  return defs;
}
uint64_t Syntax::move(const BufferSnapshot &b, const BufferAstMove &m) const {
  uint32_t pos = std::min<uint64_t>(m.cursor_byte, b.text.size());
  if (!tree)
    return pos;
  if (m.op == AstOp::PrevDef || m.op == AstOp::NextDef) {
    auto defs = definitions(b.text);
    if (m.op == AstOp::NextDef) {
      for (auto &d : defs)
        if (d.byte > pos)
          return d.byte;
    } else {
      for (auto i = defs.rbegin(); i != defs.rend(); ++i)
        if (i->byte < pos)
          return i->byte;
    }
    return pos;
  }
  auto node = ts_node_named_descendant_for_byte_range(ts_tree_root_node(tree),
                                                      pos, pos);
  if (ts_node_is_null(node))
    return pos;
  switch (m.op) {
  case AstOp::ParentNode:
    node = ts_node_parent(node);
    break;
  case AstOp::NextSibling:
    node = ts_node_next_named_sibling(node);
    break;
  case AstOp::PrevSibling:
    node = ts_node_prev_named_sibling(node);
    break;
  default:
    throw Problem(ErrorCode::Invalid, "unknown AST motion");
  }
  return ts_node_is_null(node) ? pos : ts_node_start_byte(node);
}
BufferRange Syntax::function_range(const BufferSnapshot &b,
                                   const BufferAstRange &req) const {
  BufferRange out{b.buffer_rev, 0, 0, false};
  if (!tree)
    return out;
  uint32_t pos = std::min<uint64_t>(req.cursor_byte, b.text.size());
  TSNode node = ts_node_named_descendant_for_byte_range(ts_tree_root_node(tree),
                                                        pos, pos);
  while (!ts_node_is_null(node)) {
    std::string_view t = ts_node_type(node);
    if (t == "function_definition" || t == "function_declaration" ||
        t == "lambda_expression" || t == "method_definition") {
      uint32_t s = ts_node_start_byte(node);
      uint32_t e = ts_node_end_byte(node);
      if (req.inner) {
        TSNode body = field(node, "body");
        if (!ts_node_is_null(body)) {
          s = ts_node_start_byte(body);
          e = ts_node_end_byte(body);
          if (e > s + 1 && s < b.text.size() && e <= b.text.size() &&
              b.text[s] == '{' && b.text[e - 1] == '}') {
            ++s;
            --e;
          }
        }
      }
      out.start_byte = s;
      out.end_byte = e;
      out.found = true;
      return out;
    }
    node = ts_node_parent(node);
  }
  return out;
}
} // namespace side2
