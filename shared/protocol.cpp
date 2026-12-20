#include "shared/protocol.hpp"
#include <bit>
#include <limits>
#include <type_traits>

namespace side2 {
namespace {
[[noreturn]] void malformed() {
  throw Problem(ErrorCode::Invalid, "malformed IPC payload");
}
struct Writer {
  Bytes out;
  void room(size_t n) {
    if (n > max_frame + 4 - out.size())
      throw Problem(ErrorCode::Limit, "IPC payload too large");
  }
  template <class T> void put(const T &v) {
    if constexpr (std::is_same_v<T, bool>)
      put(uint8_t(v));
    else if constexpr (std::is_enum_v<T>)
      put(static_cast<std::underlying_type_t<T>>(v));
    else if constexpr (std::is_integral_v<T>) {
      room(sizeof(T));
      auto u = static_cast<std::make_unsigned_t<T>>(v);
      for (size_t i = sizeof(T); i; --i)
        out.push_back(uint8_t(u >> ((i - 1) * 8)));
    } else if constexpr (requires { v.fields(); }) {
      std::apply([this](const auto &...f) { (put(f), ...); }, v.fields());
    } else if constexpr (requires { v.has_value(); }) {
      put(v.has_value());
      if (v)
        put(*v);
    } else {
      if (v.size() > max_frame)
        throw Problem(ErrorCode::Limit, "field too large");
      put(uint32_t(v.size()));
      if constexpr (std::is_same_v<T, std::string>) {
        room(v.size());
        out.insert(out.end(), v.begin(), v.end());
      } else
        for (const auto &item : v)
          put(item);
    }
  }
};
struct Reader {
  std::span<const uint8_t> in;
  template <class T> void get(T &v) {
    if constexpr (std::is_same_v<T, bool>) {
      uint8_t b;
      get(b);
      if (b > 1)
        malformed();
      v = b;
    } else if constexpr (std::is_enum_v<T>) {
      std::underlying_type_t<T> n;
      get(n);
      v = static_cast<T>(n);
    } else if constexpr (std::is_integral_v<T>) {
      if (in.size() < sizeof(T))
        malformed();
      std::make_unsigned_t<T> u{};
      for (size_t i = 0; i < sizeof(T); ++i)
        u = (u << 8) | in[i];
      v = std::bit_cast<T>(u);
      in = in.subspan(sizeof(T));
    } else if constexpr (requires { v.fields(); }) {
      std::apply([this](auto &...f) { (get(f), ...); }, v.fields());
    } else if constexpr (requires { v.has_value(); }) {
      bool present;
      get(present);
      if (present)
        get(v.emplace());
      else
        v.reset();
    } else {
      uint32_t n;
      get(n);
      if (n > in.size())
        malformed();
      if constexpr (std::is_same_v<T, std::string>) {
        v.assign(reinterpret_cast<const char *>(in.data()), n);
        in = in.subspan(n);
      } else {
        if (n > 1'000'000)
          malformed();
        for (uint32_t i = 0; i < n; i++)
          get(v.emplace_back());
      }
    }
  }
  template <size_t I = 0> void body(uint16_t op, Message &msg) {
    if constexpr (I == std::variant_size_v<Message>)
      malformed();
    else if (op == I)
      get(msg.emplace<I>());
    else
      body<I + 1>(op, msg);
  }
};
} // namespace
Bytes encode(const Packet &packet) {
  Writer w;
  w.put(uint32_t(0));
  w.put(uint16_t(packet.message.index()));
  w.put(packet.request_id);
  std::visit([&](const auto &v) { w.put(v); }, packet.message);
  auto n = uint32_t(w.out.size() - 4);
  for (unsigned i = 0; i < 4; i++)
    w.out[i] = n >> (24 - i * 8);
  return std::move(w.out);
}
uint32_t payload_size(std::span<const uint8_t> p) {
  Reader r{p};
  uint32_t n;
  r.get(n);
  if (n < 10 || n > max_frame)
    throw Problem(ErrorCode::Limit, "invalid frame length");
  return n;
}
Packet decode(std::span<const uint8_t> p) {
  if (p.size() > max_frame)
    malformed();
  Reader r{p};
  Packet packet;
  uint16_t op;
  r.get(op);
  r.get(packet.request_id);
  r.body(op, packet.message);
  if (!r.in.empty())
    malformed();
  return packet;
}
bool valid_utf8(std::string_view text) {
  for (size_t i = 0; i < text.size();) {
    unsigned b = uint8_t(text[i++]);
    if (b < 128)
      continue;
    unsigned n, min, cp;
    if (b >= 0xc2 && b <= 0xdf) {
      n = 1;
      min = 128;
      cp = b & 31;
    } else if (b >= 0xe0 && b <= 0xef) {
      n = 2;
      min = 2048;
      cp = b & 15;
    } else if (b >= 0xf0 && b <= 0xf4) {
      n = 3;
      min = 65536;
      cp = b & 7;
    } else
      return false;
    if (n > text.size() - i)
      return false;
    while (n--) {
      b = uint8_t(text[i++]);
      if ((b & 192) != 128)
        return false;
      cp = (cp << 6) | (b & 63);
    }
    if (cp < min || cp > 0x10ffff || (cp >= 0xd800 && cp <= 0xdfff))
      return false;
  }
  return true;
}

namespace {
void append_utf8_cp(std::string &out, uint32_t cp) {
  if (cp > 0x10ffff || (cp >= 0xd800 && cp <= 0xdfff))
    cp = 0xfffd;
  if (cp < 0x80) {
    out.push_back(char(cp));
  } else if (cp < 0x800) {
    out.push_back(char(0xc0 | (cp >> 6)));
    out.push_back(char(0x80 | (cp & 0x3f)));
  } else if (cp < 0x10000) {
    out.push_back(char(0xe0 | (cp >> 12)));
    out.push_back(char(0x80 | ((cp >> 6) & 0x3f)));
    out.push_back(char(0x80 | (cp & 0x3f)));
  } else {
    out.push_back(char(0xf0 | (cp >> 18)));
    out.push_back(char(0x80 | ((cp >> 12) & 0x3f)));
    out.push_back(char(0x80 | ((cp >> 6) & 0x3f)));
    out.push_back(char(0x80 | (cp & 0x3f)));
  }
}

bool next_utf8_cp(std::string_view s, size_t &i, uint32_t &cp) {
  if (i >= s.size())
    return false;
  unsigned b = uint8_t(s[i++]);
  if (b < 0x80) {
    cp = b;
    return true;
  }
  unsigned n = 0, min = 0;
  if (b >= 0xc2 && b <= 0xdf) {
    n = 1;
    min = 0x80;
    cp = b & 0x1f;
  } else if (b >= 0xe0 && b <= 0xef) {
    n = 2;
    min = 0x800;
    cp = b & 0x0f;
  } else if (b >= 0xf0 && b <= 0xf4) {
    n = 3;
    min = 0x10000;
    cp = b & 0x07;
  } else {
    malformed();
  }
  if (n > s.size() - i)
    malformed();
  while (n--) {
    b = uint8_t(s[i++]);
    if ((b & 0xc0) != 0x80)
      malformed();
    cp = (cp << 6) | (b & 0x3f);
  }
  if (cp < min || cp > 0x10ffff || (cp >= 0xd800 && cp <= 0xdfff))
    malformed();
  return true;
}

uint64_t style_key(const CellStyle &s) {
  uint64_t k = uint64_t(s.fg.tag) | (uint64_t(s.fg.index) << 2) |
               (uint64_t(s.fg.r) << 10) | (uint64_t(s.fg.g) << 18) |
               (uint64_t(s.fg.b) << 26);
  k ^= (uint64_t(s.bg.tag) | (uint64_t(s.bg.index) << 2) |
        (uint64_t(s.bg.r) << 10) | (uint64_t(s.bg.g) << 18) |
        (uint64_t(s.bg.b) << 26)) *
       0x9e3779b97f4a7c15ULL;
  k ^= (uint64_t(s.attrs) | (uint64_t(s.underline) << 8) |
        (uint64_t(s.wide) << 16)) *
       0xbf58476d1ce4e5b9ULL;
  return k;
}
} // namespace

CompactTerminalFrame pack_frame(const TerminalFrame &frame) {
  CompactTerminalFrame out;
  out.session_id = frame.session_id;
  out.generation = frame.generation;
  out.is_full_snapshot = frame.is_full_snapshot;
  out.cols = frame.cols;
  out.rows = frame.rows;
  out.active_screen = frame.active_screen;
  out.cursor = frame.cursor;
  out.changed.reserve(frame.changed.size());

  // Small linear/bucketed palette: typical terminal frames have < 32 unique styles.
  std::vector<uint64_t> style_hashes;
  auto intern_style = [&](const Cell &c) -> uint16_t {
    CellStyle st{c.fg, c.bg, c.attrs, c.underline, c.wide};
    uint64_t h = style_key(st);
    for (size_t i = 0; i < out.styles.size(); ++i) {
      if (style_hashes[i] == h && out.styles[i] == st)
        return uint16_t(i);
    }
    if (out.styles.size() >= 65535)
      throw Problem(ErrorCode::Limit, "too many styles in compact frame");
    uint16_t idx = uint16_t(out.styles.size());
    out.styles.push_back(st);
    style_hashes.push_back(h);
    return idx;
  };

  for (const auto &row : frame.changed) {
    CompactRow crow;
    crow.y = row.y;
    for (const auto &cell : row.cells) {
      uint16_t sidx = intern_style(cell);
      if (cell.grapheme.empty()) {
        if (!crow.runs.empty() && crow.runs.back().mode == 0 &&
            crow.runs.back().style_idx == sidx &&
            crow.runs.back().count < 65535) {
          ++crow.runs.back().count;
        } else {
          crow.runs.push_back(CompactRun{sidx, 0, 1, {}});
        }
      } else if (cell.grapheme.size() == 1 && cell.grapheme[0] == 0x20) {
        if (!crow.runs.empty() && crow.runs.back().mode == 1 &&
            crow.runs.back().style_idx == sidx &&
            crow.runs.back().count < 65535) {
          ++crow.runs.back().count;
        } else {
          crow.runs.push_back(CompactRun{sidx, 1, 1, {}});
        }
      } else if (cell.grapheme.size() == 1) {
        if (!crow.runs.empty() && crow.runs.back().mode == 2 &&
            crow.runs.back().style_idx == sidx &&
            crow.runs.back().count < 65535) {
          append_utf8_cp(crow.runs.back().utf8, cell.grapheme[0]);
          ++crow.runs.back().count;
        } else {
          CompactRun run{sidx, 2, 1, {}};
          append_utf8_cp(run.utf8, cell.grapheme[0]);
          crow.runs.push_back(std::move(run));
        }
      } else {
        std::string utf8;
        for (uint32_t cp : cell.grapheme)
          append_utf8_cp(utf8, cp);
        if (!crow.runs.empty() && crow.runs.back().mode == 3 &&
            crow.runs.back().style_idx == sidx &&
            crow.runs.back().utf8 == utf8 && crow.runs.back().count < 65535) {
          ++crow.runs.back().count;
        } else {
          crow.runs.push_back(CompactRun{sidx, 3, 1, std::move(utf8)});
        }
      }
    }
    out.changed.push_back(std::move(crow));
  }
  return out;
}

TerminalFrame unpack_frame(const CompactTerminalFrame &frame) {
  TerminalFrame out;
  out.session_id = frame.session_id;
  out.generation = frame.generation;
  out.is_full_snapshot = frame.is_full_snapshot;
  out.cols = frame.cols;
  out.rows = frame.rows;
  out.active_screen = frame.active_screen;
  out.cursor = frame.cursor;
  out.changed.reserve(frame.changed.size());

  constexpr size_t max_row_cells = 16384;
  for (const auto &crow : frame.changed) {
    Row row;
    row.y = crow.y;
    for (const auto &run : crow.runs) {
      if (run.style_idx >= frame.styles.size())
        malformed();
      const auto &st = frame.styles[run.style_idx];
      if (run.mode == 0) {
        if (row.cells.size() + run.count > max_row_cells)
          malformed();
        Cell blank{{}, st.fg, st.bg, st.attrs, st.underline, st.wide};
        row.cells.insert(row.cells.end(), run.count, blank);
      } else if (run.mode == 1) {
        if (row.cells.size() + run.count > max_row_cells)
          malformed();
        Cell space{{0x20}, st.fg, st.bg, st.attrs, st.underline, st.wide};
        row.cells.insert(row.cells.end(), run.count, space);
      } else if (run.mode == 2) {
        size_t pos = 0;
        uint32_t decoded = 0;
        uint32_t cp = 0;
        while (next_utf8_cp(run.utf8, pos, cp)) {
          if (row.cells.size() >= max_row_cells)
            malformed();
          row.cells.push_back(
              Cell{{cp}, st.fg, st.bg, st.attrs, st.underline, st.wide});
          ++decoded;
        }
        if (decoded != run.count)
          malformed();
      } else if (run.mode == 3) {
        if (row.cells.size() + run.count > max_row_cells)
          malformed();
        std::vector<uint32_t> grapheme;
        size_t pos = 0;
        uint32_t cp = 0;
        while (next_utf8_cp(run.utf8, pos, cp))
          grapheme.push_back(cp);
        if (grapheme.empty())
          malformed();
        Cell cluster{std::move(grapheme), st.fg, st.bg, st.attrs, st.underline,
                     st.wide};
        row.cells.insert(row.cells.end(), run.count, cluster);
      } else {
        malformed();
      }
    }
    out.changed.push_back(std::move(row));
  }
  return out;
}

PromptOpened downgrade_prompt_v1(const PromptV2Opened &p) {
  PromptOpened out;
  out.daemon_id = p.daemon_id;
  out.session_id = p.session_id;
  out.prompt_id = p.prompt_id;
  out.prompt_epoch = p.prompt_epoch;
  if (!p.questions.empty()) {
    const auto &q0 = p.questions[0];
    out.question = q0.question;
    out.options.reserve(q0.options.size());
    for (const auto &opt : q0.options)
      out.options.push_back(opt.label);
  } else {
    out.question = p.title;
  }
  return out;
}

PromptV2Opened upgrade_prompt_v1(const PromptOpened &p) {
  PromptV2Opened out;
  out.daemon_id = p.daemon_id;
  out.session_id = p.session_id;
  out.prompt_id = p.prompt_id;
  out.prompt_epoch = p.prompt_epoch;
  PromptQuestionSpec q;
  q.id = "q1";
  q.question = p.question;
  q.multi_select = false;
  q.allow_custom = false;
  q.options.reserve(p.options.size());
  for (const auto &label : p.options)
    q.options.push_back(PromptOptionSpec{label, {}, false});
  out.questions.push_back(std::move(q));
  return out;
}

PromptResult downgrade_result_v1(const PromptV2Result &r) {
  return PromptResult{r.prompt_id, r.prompt_epoch, r.status, r.option_index};
}

PromptV2Result upgrade_result_v1(const PromptResult &r,
                                 const PromptV2Opened *prompt) {
  PromptV2Result out;
  out.prompt_id = r.prompt_id;
  out.prompt_epoch = r.prompt_epoch;
  out.status = r.status;
  out.option_index = r.option_index;
  if (r.status == "answered" && r.option_index >= 0) {
    PromptQuestionResult qr;
    qr.id = (prompt && !prompt->questions.empty()) ? prompt->questions[0].id
                                                   : "q1";
    qr.question_index = 0;
    qr.option_index = r.option_index;
    qr.selected_indices.push_back(r.option_index);
    if (prompt && !prompt->questions.empty() &&
        size_t(r.option_index) < prompt->questions[0].options.size()) {
      const auto &lbl =
          prompt->questions[0].options[size_t(r.option_index)].label;
      qr.selected_labels.push_back(lbl);
      qr.answer = lbl;
    }
    out.answers.push_back(std::move(qr));
  }
  return out;
}

PromptV2Answer upgrade_answer_v1(const PromptAnswer &a) {
  PromptV2Answer out;
  out.prompt_id = a.prompt_id;
  out.prompt_epoch = a.prompt_epoch;
  out.request_id = a.request_id;
  if (a.option_index == -1) {
    out.cancel = true;
  } else {
    out.cancel = false;
    PromptQuestionAnswer qa;
    qa.question_index = 0;
    qa.option_index = a.option_index;
    qa.selected_indices.push_back(a.option_index);
    out.answers.push_back(std::move(qa));
  }
  return out;
}
} // namespace side2
