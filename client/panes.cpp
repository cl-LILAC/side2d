#include "client/panes.hpp"
#include "client/theme.hpp"
#include <SDL3/SDL.h>
#include <cmath>
#include <ghostty/vt/key/event.h>
namespace side2::ui {
namespace {
size_t prev(std::string_view s, size_t n) {
  if (n)
    --n;
  while (n && ((unsigned char)s[n] & 192) == 128)
    --n;
  return n;
}
size_t next(std::string_view s, size_t n) {
  if (n < s.size())
    ++n;
  while (n < s.size() && ((unsigned char)s[n] & 192) == 128)
    ++n;
  return n;
}
size_t line_start(std::string_view s, size_t n) {
  if (!n)
    return 0;
  auto p = s.rfind('\n', n - 1);
  return p == s.npos ? 0 : p + 1;
}
size_t line_end(std::string_view s, size_t n) {
  auto p = s.find('\n', n);
  return p == s.npos ? s.size() : p;
}
std::string expand(std::string_view s) {
  std::string out;
  int column = 0;
  for (size_t i = 0; i < s.size();) {
    auto n = next(s, i);
    if (s[i] == '\t') {
      int width = 4 - column % 4;
      out.append(width, ' ');
      column += width;
    } else {
      out.append(s.substr(i, n - i));
      ++column;
    }
    i = n;
  }
  return out;
}
std::string utf8(const Cell &c) {
  std::string s;
  for (unsigned p : c.grapheme) {
    if (p < 128)
      s += char(p);
    else {
      int n = p < 2048 ? 1 : p < 65536 ? 2 : 3;
      s += char((n == 1 ? 192 : n == 2 ? 224 : 240) | (p >> (6 * n)));
      while (n--)
        s += char(128 | ((p >> (6 * n)) & 63));
    }
  }
  return s;
}
Tint paint(Color c, Tint fallback) {
  if (c.tag == ColorTag::Default)
    return fallback;
  auto rgb = [](int r, int g, int b) {
    return (uint32_t(r) << 24) | (g << 16) | (b << 8) | 255;
  };
  if (c.tag == ColorTag::RGB)
    return rgb(c.r, c.g, c.b);
  const auto &palette = theme().ansi;
  int i = c.index;
  if (i < 16)
    return palette[i];
  if (i >= 232) {
    int v = 8 + (i - 232) * 10;
    return rgb(v, v, v);
  }
  i -= 16;
  auto level = [](int v) { return v ? 55 + 40 * v : 0; };
  return rgb(level(i / 36), level(i / 6 % 6), level(i % 6));
}
float srgb_lum(Tint c) {
  auto lin = [](uint32_t u) {
    float v = float(u & 255u) / 255.0f;
    return v <= 0.04045f ? v / 12.92f : std::pow((v + 0.055f) / 1.055f, 2.4f);
  };
  return 0.2126f * lin(c >> 24) + 0.7152f * lin(c >> 16) +
         0.0722f * lin(c >> 8);
}
float contrast_ratio(float l1, float l2) {
  float hi = std::max(l1, l2), lo = std::min(l1, l2);
  return (hi + 0.05f) / (lo + 0.05f);
}
Tint ensure_contrast(Tint fg, Tint bg, float min_ratio) {
  if (min_ratio <= 1.0f)
    return fg;
  float lbg = srgb_lum(bg);
  float lfg = srgb_lum(fg);
  if (contrast_ratio(lfg, lbg) >= min_ratio)
    return fg;
  // Blend fg toward black on light backgrounds or white on dark backgrounds
  // until WCAG contrast meets min_ratio (or reaches the extreme).
  const float target = lbg > 0.1791f ? 0.0f : 255.0f;
  const float r0 = float((fg >> 24) & 255u);
  const float g0 = float((fg >> 16) & 255u);
  const float b0 = float((fg >> 8) & 255u);
  const uint32_t a = fg & 255u;
  auto mix_color = [&](float t) -> Tint {
    uint32_t r = uint32_t(std::clamp(std::lround(r0 + (target - r0) * t), 0L, 255L));
    uint32_t g = uint32_t(std::clamp(std::lround(g0 + (target - g0) * t), 0L, 255L));
    uint32_t b = uint32_t(std::clamp(std::lround(b0 + (target - b0) * t), 0L, 255L));
    return (r << 24) | (g << 16) | (b << 8) | a;
  };
  float lo = 0.0f, hi = 1.0f;
  for (int iter = 0; iter < 10; ++iter) {
    float mid = 0.5f * (lo + hi);
    if (contrast_ratio(srgb_lum(mix_color(mid)), lbg) >= min_ratio)
      hi = mid;
    else
      lo = mid;
  }
  return mix_color(hi);
}
uint32_t physical_key(SDL_Scancode s) {
  if (s >= SDL_SCANCODE_A && s <= SDL_SCANCODE_Z)
    return GHOSTTY_KEY_A + (s - SDL_SCANCODE_A);
  if (s >= SDL_SCANCODE_1 && s <= SDL_SCANCODE_9)
    return GHOSTTY_KEY_DIGIT_1 + (s - SDL_SCANCODE_1);
  if (s >= SDL_SCANCODE_F1 && s <= SDL_SCANCODE_F12)
    return GHOSTTY_KEY_F1 + (s - SDL_SCANCODE_F1);
  switch (s) {
#define MAP(a, b)                                                              \
  case SDL_SCANCODE_##a:                                                       \
    return GHOSTTY_KEY_##b
    MAP(0, DIGIT_0);
    MAP(RETURN, ENTER);
    MAP(KP_ENTER, NUMPAD_ENTER);
    MAP(ESCAPE, ESCAPE);
    MAP(TAB, TAB);
    MAP(SPACE, SPACE);
    MAP(BACKSPACE, BACKSPACE);
    MAP(DELETE, DELETE);
    MAP(UP, ARROW_UP);
    MAP(DOWN, ARROW_DOWN);
    MAP(LEFT, ARROW_LEFT);
    MAP(RIGHT, ARROW_RIGHT);
    MAP(HOME, HOME);
    MAP(END, END);
    MAP(PAGEUP, PAGE_UP);
    MAP(PAGEDOWN, PAGE_DOWN);
    MAP(INSERT, INSERT);
    MAP(MINUS, MINUS);
    MAP(EQUALS, EQUAL);
    MAP(LEFTBRACKET, BRACKET_LEFT);
    MAP(RIGHTBRACKET, BRACKET_RIGHT);
    MAP(BACKSLASH, BACKSLASH);
    MAP(SEMICOLON, SEMICOLON);
    MAP(APOSTROPHE, QUOTE);
    MAP(GRAVE, BACKQUOTE);
    MAP(COMMA, COMMA);
    MAP(PERIOD, PERIOD);
    MAP(SLASH, SLASH);
#undef MAP
  default:
    return 0;
  }
}
} // namespace
std::string cell_text(const Cell &c) { return utf8(c); }
namespace {
uint32_t mounted_line(const MountedView &view, Font &f, float y) {
  int row = int((y - view.box.y) / std::max(1.f, f.line));
  return view.rows[std::clamp(row, 0, int(view.rows.size()) - 1)];
}
size_t editor_offset_at(const BufferSnapshot &b, Font &f,
                        const MountedView &view, size_t offset, float x) {
  std::string_view s(b.text);
  auto end = line_end(s, offset);
  float rel_x = std::max(0.f, x - view.box.x - view.gutter + view.left_px);
  size_t best = offset;
  float best_dist = rel_x;
  size_t cur = offset;
  while (cur < end) {
    auto n = next(s, cur);
    float w = f.text(nullptr, 0, 0, expand(s.substr(offset, n - offset)), 0);
    float d = std::abs(w - rel_x);
    if (d <= best_dist) {
      best_dist = d;
      best = n;
    } else if (w > rel_x) {
      break;
    }
    cur = n;
  }
  return best;
}
bool word_char(unsigned char c) {
  return std::isalnum(c) || c == '_' || c >= 128;
}
} // namespace
uint32_t EditorFolds::line_at(size_t offset) const {
  return uint32_t(std::upper_bound(starts.begin(), starts.end(), offset) -
                  starts.begin() - 1);
}
int EditorFolds::row_at(uint32_t line) const {
  return int(std::upper_bound(visible.begin(), visible.end(), line) -
             visible.begin()) -
         1;
}
void EditorFolds::project() {
  visible.clear();
  auto fold = closed.begin();
  for (uint32_t line = 0; line < starts.size(); ++line) {
    visible.push_back(line);
    while (fold != closed.end() && *fold < line)
      ++fold;
    if (fold != closed.end() && *fold == line)
      line = ranges.at(*fold++).end_line;
  }
}
EditorFolds &Panes::folds_for(const BufferSnapshot &b) {
  auto &f = fold_cache[b.buffer_id];
  if (f.loaded && f.revision == b.buffer_rev && f.path == b.path)
    return f;

  BufferFolds data{b.buffer_id, b.buffer_rev, {}};
  if (b.buffer_id.value && ws().welcome.version >= fold_server_revision)
    data = std::get<BufferFolds>(ws().request(BufferFoldsRead{b.buffer_id}));
  f.loaded = data.buffer_rev == b.buffer_rev;
  f.revision = b.buffer_rev;
  f.path = b.path;
  // Keep headers anchored when edits insert/delete lines above them. A
  // replaced header inside the edited span opens, even if its old line number
  // now belongs to a different declaration.
  std::vector<size_t> anchors;
  if (f.folded_text) {
    const auto &old = *f.folded_text;
    size_t prefix = 0, suffix = 0, common = std::min(old.size(), b.text.size());
    while (prefix < common && old[prefix] == b.text[prefix])
      ++prefix;
    while (suffix < common - prefix &&
           old[old.size() - suffix - 1] == b.text[b.text.size() - suffix - 1])
      ++suffix;
    for (auto line : f.closed) {
      auto start = f.starts[line];
      if (start >= old.size() - suffix)
        anchors.push_back(b.text.size() - (old.size() - start));
      else if (line_end(old, start) <= prefix)
        anchors.push_back(start);
    }
  }
  f.starts.assign(1, 0);
  for (size_t i = 0; i < b.text.size(); ++i)
    if (b.text[i] == '\n')
      f.starts.push_back(i + 1);
  f.ranges.clear();
  if (f.loaded)
    for (auto r : data.ranges)
      if (r.start_line < r.end_line && r.end_line < f.starts.size())
        f.ranges.emplace(r.start_line, r);
  f.closed.clear();
  for (auto offset : anchors) {
    auto line = f.line_at(offset);
    if (f.starts[line] == offset && f.ranges.contains(line))
      f.closed.insert(line);
  }
  if (f.closed.empty())
    f.folded_text.reset();
  else
    f.folded_text = b.text;
  f.project();
  highlight_cache.erase(b.buffer_id);
  return f;
}
void Panes::reveal_cursor() {
  auto &b = ws().buffer;
  auto &f = folds_for(b);
  auto line = f.line_at(b.cursor_byte_offset);
  if (f.visible[f.row_at(line)] == line)
    return;
  std::erase_if(f.closed, [&](auto start) {
    return start < line && line <= f.ranges.at(start).end_line;
  });
  if (f.closed.empty())
    f.folded_text.reset();
  f.project();
  highlight_cache.erase(b.buffer_id);
}
void Panes::finish_fold_change(EditorFolds &f) {
  auto &b = ws().buffer;
  if (f.closed.empty())
    f.folded_text.reset();
  else if (!f.folded_text)
    f.folded_text = b.text;
  f.project();
  auto line = f.line_at(b.cursor_byte_offset);
  auto header = f.visible[f.row_at(line)];
  if (header != line)
    ws().set_cursor(f.starts[header]);
  highlight_cache.erase(b.buffer_id);
}
bool Panes::fold_toggle(std::optional<uint32_t> target,
                        std::optional<bool> close) {
  auto &b = ws().buffer;
  auto &f = folds_for(b);
  auto line = target.value_or(f.line_at(b.cursor_byte_offset));
  if (line >= f.starts.size())
    return false;
  line = f.visible[f.row_at(line)];
  for (auto it = f.ranges.upper_bound(line); it != f.ranges.begin();) {
    auto &[start, range] = *--it;
    if (range.end_line < line)
      continue;
    if (close.value_or(!f.closed.contains(start)))
      f.closed.insert(start);
    else
      f.closed.erase(start);
    finish_fold_change(f);
    return true;
  }
  return false;
}
void Panes::fold_all(bool close) {
  auto &f = folds_for(ws().buffer);
  f.closed.clear();
  if (close)
    for (auto &[start, range] : f.ranges)
      f.closed.insert(start);
  finish_fold_change(f);
}
// Relative movement passes over a folded body. Explicit jumps use
// reveal_cursor.
size_t Panes::fold_motion(size_t from, size_t to) {
  auto &b = ws().buffer;
  auto &f = folds_for(b);
  auto line = f.line_at(to);
  auto row = f.row_at(line);
  auto header = f.visible[row];
  if (header == line)
    return to;
  if (to > from && row + 1 < int(f.visible.size()))
    return f.starts[f.visible[row + 1]];
  return line_end(b.text, f.starts[header]);
}
size_t Panes::vertical_motion(size_t pos, bool down) {
  auto &b = ws().buffer;
  auto &f = folds_for(b);
  auto line = f.line_at(pos);
  int dest = f.row_at(line) + (down ? 1 : -1);
  if (dest < 0 || dest >= int(f.visible.size()))
    return pos;
  size_t out = f.starts[f.visible[dest]], end = line_end(b.text, out);
  for (size_t i = f.starts[line]; i < pos && out < end; i = next(b.text, i))
    out = next(b.text, out);
  return out;
}
void Panes::editor(Scene &scene, Font &f, Rect box, BufferId id) {
  auto &ws = *ws_ptr;
  bool active = !id.value || id == ws.buffer.buffer_id;
  const BufferSnapshot *ptr = active ? &ws.buffer : ws.buffer_for(id);
  if (!ptr || !ptr->buffer_id.value)
    return;
  const auto &b = *ptr;
  mounted.push_back({PaneKind::Editor, {}, b.buffer_id, box});
  if (active)
    editor_box = box;
  scene.push(box);
  if (active) {
    if (last_drawn_buffer != b.buffer_id && !navigated)
      selection_start = selection_end = 0;
    last_drawn_buffer = b.buffer_id;
    navigated = false;
  }
  if (active)
    reveal_cursor();
  auto &folds = folds_for(b);
  auto s = std::string_view(b.text);
  size_t cursor = std::min<size_t>(b.cursor_byte_offset, s.size());
  auto caret_line = folds.line_at(cursor);
  int caret_row = folds.row_at(caret_line);
  int total_lines = int(folds.visible.size());
  int visible = std::max(1, int(box.h / std::max(1.f, f.line)));
  int top = active              ? folds.row_at(std::max(0, editor_top))
            : folds.passive_top ? folds.row_at(*folds.passive_top)
                                : std::max(0, caret_row - visible / 2);
  int left_px = active ? editor_left : 0;
  // Line-number gutter: reserve digits for the last line (min 3) plus padding,
  // then lay the text out in the remaining box. Numbers are painted after the
  // text so horizontally scrolled lines never show through the gutter.
  Rect full = box;
  float gutter = 0;
  if (line_numbers && box.w > f.cell * 12) {
    int digits = 1;
    for (int n = int(folds.starts.size()); n >= 10; n /= 10)
      ++digits;
    gutter = float(std::max(3, digits) + 2) * f.cell;
    box = {box.x + gutter, box.y, box.w - gutter, box.h};
  }
  mounted.back().gutter = gutter;
  if (active)
    editor_gutter = gutter;
  std::vector<std::pair<float, unsigned>> gutter_rows;
  float cx = f.text(
      nullptr, 0, 0,
      expand(s.substr(line_start(s, cursor), cursor - line_start(s, cursor))),
      0);
  if (active && follow) {
    top = std::clamp(top, std::max(0, caret_row - visible + 1), caret_row);
    editor_left =
        std::max(0, int(std::clamp<float>(
                        editor_left, cx - std::max(1.f, box.w - f.cell), cx)));
    left_px = editor_left;
  }
  if (active)
    editor_top = int(folds.visible[top]);
  auto &view = mounted.back();
  view.left_px = left_px;
  view.revision = b.buffer_rev;
  auto &hc = highlight_cache[b.buffer_id];
  int stop = std::min(total_lines, top + visible + 1);
  if (hc.data.buffer_id != b.buffer_id || hc.data.buffer_rev != b.buffer_rev ||
      hc.top != top || hc.count != stop - top) {
    BufferHighlights viewport{b.buffer_id, b.buffer_rev, {}};
    // Batch nearby rows into one RPC over SSH, skipping large hidden bodies.
    const uint32_t batch_lines = 2 * uint32_t(stop - top);
    for (int i = top; i < stop;) {
      auto first = folds.visible[i++];
      auto last = first;
      while (i < stop && folds.visible[i] - first < batch_lines)
        last = folds.visible[i++];
      auto part = std::get<BufferHighlights>(ws.request(
          BufferHighlightsRead{b.buffer_id, first, last - first + 1}));
      if (part.buffer_rev != viewport.buffer_rev ||
          b.buffer_rev != viewport.buffer_rev)
        return scene.pop();
      viewport.spans.insert(viewport.spans.end(), part.spans.begin(),
                            part.spans.end());
    }
    hc.data = std::move(viewport);
    hc.top = top;
    hc.count = stop - top;
  }
  const auto &highlights = hc.data;
  auto span = highlights.spans.begin();
  int extra_rows = 0;
  for (int row = 0; row + extra_rows <= visible && top + row < total_lines;
       ++row) {
    auto line = folds.visible[top + row];
    size_t offset = folds.starts[line];
    auto end = line_end(s, offset);
    float y = box.y + (row + extra_rows) * f.line;
    auto virtual_line = [&](std::string_view text, Tint bg, Tint fg) {
      if (y < box.y + box.h) {
        scene.rect({box.x, y, box.w, float(f.line)}, bg);
        f.text(&scene, box.x - left_px, y, text, fg);
        view.rows.push_back(line);
      }
      y += f.line;
      ++extra_rows;
    };
    if (active) {
      for (const auto &proposal : ws.proposals.proposals)
        for (const auto &h : proposal.hunks) {
          if (h.start_byte >= offset && h.start_byte <= end) {
            virtual_line("[proposal: " + proposal.label +
                             "]  Space ha: accept   Space hr: reject",
                         0x303e48ff, 0xcad8dfff);
            std::string_view replacement = h.replacement_utf8;
            while (!replacement.empty() && y < box.y + box.h) {
              auto nl = replacement.find('\n');
              virtual_line(expand(replacement.substr(0, nl)), 0x274038ff,
                           0xa7dec5ff);
              if (nl == replacement.npos)
                break;
              replacement.remove_prefix(nl + 1);
            }
          }
          if (h.start_byte <= end && h.end_byte > offset &&
              h.start_byte != h.end_byte)
            scene.rect({box.x, y, box.w, float(f.line)}, 0x492f37ff);
        }
    }
    if (y >= box.y + box.h)
      break;
    view.rows.push_back(line);
    if (selection_buffer == b.buffer_id && selection_start <= end &&
        selection_end > offset && selection_end > selection_start) {
      auto width_to = [&](size_t p) {
        return f.text(
            nullptr, 0, 0,
            expand(s.substr(offset, std::clamp(p, offset, end) - offset)), 0);
      };
      float left = width_to(selection_start);
      float right =
          width_to(selection_end) + (selection_end > end ? f.cell : 0);
      scene.rect({box.x - left_px + left, y, right - left, float(f.line)},
                 theme().editor_selection);
    }
    auto line_text = expand(s.substr(offset, end - offset));
    const Tint ink = theme().editor_fg;
    std::vector<Tint> colors;
    while (span != highlights.spans.end() && span->end_byte <= offset)
      ++span;
    if (span != highlights.spans.end() && span->start_byte < end) {
      const auto &palette = theme().syntax;
      int col = 0;
      for (size_t i = offset; i < end;) {
        while (span != highlights.spans.end() && span->end_byte <= i)
          ++span;
        Tint tint = span != highlights.spans.end() && span->start_byte <= i
                        ? palette[unsigned(span->kind)]
                        : ink;
        auto n = next(s, i);
        int width = s[i] == '\t' ? 4 - col % 4 : 1;
        colors.insert(colors.end(), s[i] == '\t' ? width : n - i, tint);
        col += width;
        i = n;
      }
    }
    float width = f.text(&scene, box.x - left_px, y, line_text, ink, false,
                         false, 0, colors.empty() ? nullptr : &colors);
    if (folds.closed.contains(line)) {
      auto count = folds.ranges.at(line).end_line - line;
      auto label =
          " ··· " + std::to_string(count) + (count == 1 ? " line " : " lines ");
      float x = box.x - left_px + width + f.cell * .5f;
      scene.rect({x, y + 1, f.text(nullptr, 0, 0, label, 0), f.line - 2},
                 0x2a3946ff, 3);
      f.text(&scene, x, y, label, 0xb6c9d9ff);
    }
    if (active) {
      for (const auto &a : ws.annotations.items)
        if (a.line == line + 1) {
          float width =
              std::min(box.w * .48f, f.text(nullptr, 0, 0, a.text, 0) + 12);
          scene.rect({box.x + box.w - width, y, width, float(f.line)},
                     0x344a50ff, 3);
          scene.push({box.x + box.w - width, y, width, float(f.line)});
          f.text(&scene, box.x + box.w - width + 5, y, a.text, 0xb3dedcff);
          scene.pop();
        }
      unsigned line_number = line + 1;
      for (auto &diag : ws.diagnostics.items)
        if (diag.line <= line_number && diag.end_line >= line_number) {
          auto xpos = [&](uint32_t col) {
            size_t p = offset;
            for (uint32_t i = 1; i < col && p < end; ++i)
              p = next(s, p);
            return f.text(nullptr, 0, 0, expand(s.substr(offset, p - offset)),
                          0);
          };
          float left = diag.line == line_number ? xpos(diag.col) : 0,
                right = diag.end_line == line_number ? xpos(diag.end_col)
                                                     : xpos(UINT32_MAX);
          scene.rect({box.x - left_px + left, y + f.line - 2,
                      std::max(2.f, right - left), 1.5f},
                     diag.severity == 1 ? 0xe89b9bff : 0xe4c084ff);
        }
    }
    if (gutter > 0)
      gutter_rows.push_back({y, line + 1});
    if (active && ws.focus == "editor" && caret_line == line)
      scene.rect({box.x + cx - left_px, y, 2, float(f.line)},
                 theme().editor_cursor);
    if (end == s.size())
      break;
  }
  if (gutter > 0) {
    scene.rect({full.x, full.y, gutter, full.h}, theme().gutter_bg);
    scene.rect({full.x + gutter - 1, full.y, 1, full.h},
               theme().gutter_separator);
    for (auto [gy, number] : gutter_rows) {
      if (gy >= full.y + full.h)
        break;
      auto label = std::to_string(number);
      float w = f.text(nullptr, 0, 0, label, 0);
      bool current = number == caret_line + 1;
      if (folds.ranges.contains(number - 1))
        f.text(&scene, full.x + gutter - 1.35f * f.cell, gy,
               folds.closed.contains(number - 1) ? "▸" : "▾",
               theme().gutter_current);
      f.text(&scene, full.x + gutter - f.cell * 1.5f - w, gy, label,
             current ? theme().gutter_current : theme().gutter_fg);
    }
  }
  if (total_lines > visible && box.w > 12 && box.h > 20) {
    float frac = std::clamp(float(visible) / float(total_lines), 0.08f, 1.f);
    float thumb_h = std::max(18.f, box.h * frac);
    float scroll_frac =
        float(top) / float(std::max(1, total_lines - visible));
    float thumb_y = box.y + (box.h - thumb_h) * std::clamp(scroll_frac, 0.f, 1.f);
    scene.rect({box.x + box.w - 4, thumb_y, 3, thumb_h}, 0x5c707c88, 1.5f);
  }
  scene.pop();
}
TerminalGrid Panes::selection_grid() const {
  const auto &t = ws().screen;
  return {t, ws().history_for(t.session_id), drag_term_box, term_cell_width, term_line_height};
}

void Panes::terminal(Scene &scene, Font &f, Rect box, SessionId id,
                     std::optional<bool> allow_resize) {
  auto &ws = *ws_ptr;
  bool active = !id.value || id == ws.screen.session_id;
  const TerminalFrame *ptr = active ? &ws.screen : ws.screen_for(id);
  if (!ptr || !ptr->session_id.value)
    return;
  const auto &t = *ptr;
  bool duplicate_view = std::any_of(
      mounted.begin(), mounted.end(), [&](const MountedView &m) {
        return m.kind == PaneKind::Terminal && m.session_id == t.session_id;
      });
  mounted.push_back({PaneKind::Terminal, t.session_id, {}, box});
  if (term_sel_valid && t.session_id == term_sel_session && mounted.size() - 1 == drag_view) {
    drag_term_box = box;
    term_cell_width = f.cell;
    term_line_height = f.line;
  }
  if (active)
    terminal_box = box;
  scene.push(box);
  bool can_resize =
      drives_size && (allow_resize.has_value() ? *allow_resize : !duplicate_view);
  if (can_resize)
    ws.resize_session(t.session_id, int(box.w / std::max(1.f, f.cell)),
                      int(box.h / std::max(1.f, f.line)),
                      int(std::lround(f.cell * f.dpr)),
                      int(std::lround(f.line * f.dpr)));
  int sx0 = 0, sy0 = 0, sx1 = 0, sy1 = 0;
  bool has_sel = term_sel_valid && term_sel_session == t.session_id &&
                 (term_sel_ax != term_sel_bx || term_sel_ay != term_sel_by);
  if (has_sel) {
    if (term_sel_ay < term_sel_by ||
        (term_sel_ay == term_sel_by && term_sel_ax <= term_sel_bx)) {
      sx0 = term_sel_ax;
      sy0 = term_sel_ay;
      sx1 = term_sel_bx;
      sy1 = term_sel_by;
    } else {
      sx0 = term_sel_bx;
      sy0 = term_sel_by;
      sx1 = term_sel_ax;
      sy1 = term_sel_ay;
    }
  }
  const Tint term_fg = theme().terminal_fg;
  const Tint term_bg = theme().terminal_bg;
  const Tint term_sel = theme().terminal_selection;
  const Tint term_cur = theme().terminal_cursor;
  const float min_contrast = theme().min_contrast;
  TerminalGrid grid(t, ws.history_for(t.session_id), box, f.cell, f.line);
  for (int row_idx = 0; row_idx < grid.size(); ++row_idx) {
    const Row &row = grid[row_idx];
    float y = box.y + row_idx * f.line;
    float y0 = std::floor(y);
    float y1 = std::floor(box.y + (row_idx + 1) * f.line);
    float rh = std::max(1.0f, y1 - y0);
    // Merge contiguous horizontal runs of identical non-default cell backgrounds
    // with pixel-snapped edges so adjacent cells and rows tile with zero seams.
    size_t ncells = std::min(row.cells.size(), size_t(grid.cols));
    for (size_t i = 0; i < ncells;) {
      auto cell_bg = [&](size_t idx) -> Tint {
        const auto &c = row.cells[idx];
        return (c.attrs & Inverse) ? paint(c.fg, term_fg)
                                   : paint(c.bg, term_bg);
      };
      Tint bg = cell_bg(i);
      size_t j = i + 1;
      while (j < ncells && cell_bg(j) == bg)
        ++j;
      if (bg != term_bg) {
        float x0 = std::floor(box.x + i * f.cell);
        float x1 = std::floor(box.x + j * f.cell);
        scene.rect({x0, y0, std::max(1.0f, x1 - x0), rh}, bg);
      }
      i = j;
    }
    if (has_sel && row_idx >= sy0 && row_idx <= sy1 && ncells > 0) {
      int c0 = std::clamp(row_idx == sy0 ? sx0 : 0, 0, int(ncells));
      int c1 = std::clamp(row_idx == sy1 ? sx1 + 1 : int(ncells), c0, int(ncells));
      float x0 = std::floor(box.x + c0 * f.cell);
      float x1 = std::floor(box.x + c1 * f.cell);
      if (c1 > c0)
        scene.rect({x0, y0, std::max(1.0f, x1 - x0), rh}, term_sel);
    }
    for (size_t i = 0; i < ncells; ++i) {
      auto &c = row.cells[i];
      if (c.wide >= 2)
        continue;
      float x = box.x + i * f.cell;
      Tint fg = paint(c.fg, term_fg), bg = paint(c.bg, term_bg);
      if (c.attrs & Inverse)
        std::swap(fg, bg);
      bool intentionally_hidden =
          c.fg.tag != ColorTag::Default && c.bg.tag != ColorTag::Default &&
          fg == bg;
      if (!intentionally_hidden)
        fg = ensure_contrast(fg, bg, min_contrast);
      if (c.attrs & Faint)
        fg = (fg & 0xffffff00) | 140;
      float width = f.cell * (c.wide == 1 ? 2 : 1);
      if (!c.grapheme.empty())
        f.text(&scene, x, y, utf8(c), fg, c.attrs & Bold, c.attrs & Italic,
               width);
      if (c.underline)
        scene.rect({x, y + f.ascent + 1, width, 1}, fg);
      if (c.attrs & Strike)
        scene.rect({x, y + f.ascent / 2, width, 1}, fg);
    }
  }
  const auto scroll = ws.scroll_for(t.session_id);
  if (scroll > 0 && box.w > 12 && box.h > 20) {
    scene.rect({box.x + box.w - 4, box.y + 4, 3, std::min(32.f, box.h * 0.25f)},
               0x94dec399, 1.5f);
  }
  if (!scroll && t.cursor.visible && (!active || ws.focus == "terminal")) {
    Rect caret{box.x + t.cursor.x * f.cell, box.y + t.cursor.y * f.line,
               float(f.cell), float(f.line)};
    if (t.cursor.style == 0)
      caret.w = 2;
    if (t.cursor.style == 2) {
      caret.y += caret.h - 2;
      caret.h = 2;
    }
    Tint caret_tint =
        active ? with_alpha(term_cur, t.cursor.style == 1 ? 0x66 : 0xff)
               : with_alpha(term_cur, 0x33);
    if (t.cursor.style == 3 || !active) {
      scene.rect({caret.x, caret.y, caret.w, 1}, caret_tint);
      scene.rect({caret.x, caret.y + caret.h - 1, caret.w, 1}, caret_tint);
      scene.rect({caret.x, caret.y, 1, caret.h}, caret_tint);
      scene.rect({caret.x + caret.w - 1, caret.y, 1, caret.h}, caret_tint);
    } else
      scene.rect(caret, caret_tint);
  }
  scene.pop();
}
bool Panes::pointer_down(float x, float y, int clicks, Font &f) {
  auto &ws = *ws_ptr;
  dragging_editor = dragging_terminal = false;
  for (auto it = mounted.rbegin(); it != mounted.rend(); ++it) {
    if (!it->box.contains(x, y))
      continue;
    if (it->kind == PaneKind::Editor) {
      if (it->buffer_id != ws.buffer.buffer_id)
        ws.open(it->buffer_id);
      ws.focus = "editor";
      if (it->rows.empty() || it->revision != ws.buffer.buffer_rev)
        return true;
      auto line = mounted_line(*it, f, y);
      auto &folds = folds_for(ws.buffer);
      if (it->revision != ws.buffer.buffer_rev || line >= folds.starts.size())
        return true;
      float edge = it->box.x + it->gutter;
      if (it->gutter > 0 && x < edge && x >= edge - 1.5f * f.cell &&
          folds.ranges.contains(line)) {
        fold_toggle(line);
        return true;
      }
      drag_view = size_t(std::distance(it, mounted.rend()) - 1);
      size_t pos = editor_offset_at(ws.buffer, f, *it, folds.starts[line], x);
      if (clicks >= 2 && !ws.buffer.text.empty()) {
        size_t a = pos, b = pos;
        const auto &t = ws.buffer.text;
        while (a > 0 && word_char((unsigned char)t[a - 1]))
          --a;
        while (b < t.size() && word_char((unsigned char)t[b]))
          ++b;
        selection_buffer = ws.buffer.buffer_id;
        selection_start = a;
        selection_end = b;
        if (b != ws.buffer.cursor_byte_offset)
          ws.set_cursor(b);
      } else {
        selection_buffer = ws.buffer.buffer_id;
        selection_start = selection_end = drag_anchor = pos;
        dragging_editor = true;
        if (pos != ws.buffer.cursor_byte_offset)
          ws.set_cursor(pos);
      }
      term_sel_valid = false;
      follow = true;
      return true;
    }
    if (it->kind == PaneKind::Terminal) {
      if (it->session_id != ws.screen.session_id)
        ws.terminal(it->session_id);
      else
        ws.clear_flags(it->session_id);
      ws.claim_terminal_resize(it->session_id);
      ws.focus = "terminal";
      drag_view = size_t(std::distance(it, mounted.rend()) - 1);
      drag_term_box = it->box;
      term_cell_width = f.cell;
      term_line_height = f.line;
      auto [col, row] = selection_grid().cell_at(x, y);
      term_sel_session = it->session_id;
      term_sel_ax = term_sel_bx = col;
      term_sel_ay = term_sel_by = row;
      term_sel_valid = true;
      dragging_terminal = true;
      return true;
    }
  }
  return false;
}
bool Panes::pointer_move(float x, float y, Font &f) {
  auto &ws = *ws_ptr;
  if (dragging_editor) {
    if (drag_view >= mounted.size())
      return false;
    const auto &view = mounted[drag_view];
    if (view.buffer_id != ws.buffer.buffer_id || view.rows.empty() ||
        view.revision != ws.buffer.buffer_rev)
      return false;
    auto line = mounted_line(view, f, y);
    auto &folds = folds_for(ws.buffer);
    if (view.revision != ws.buffer.buffer_rev || line >= folds.starts.size())
      return false;
    size_t pos = editor_offset_at(ws.buffer, f, view, folds.starts[line], x);
    selection_buffer = ws.buffer.buffer_id;
    selection_start = std::min(drag_anchor, pos);
    selection_end = std::max(drag_anchor, pos);
    if (pos != ws.buffer.cursor_byte_offset)
      ws.set_cursor(pos);
    return true;
  }
  if (dragging_terminal) {
    if (term_sel_session != ws.screen.session_id)
      return false;
    auto [col, row] = selection_grid().cell_at(x, y);
    term_sel_bx = col;
    term_sel_by = row;
    return true;
  }
  return false;
}
void Panes::pointer_up() {
  dragging_editor = false;
  dragging_terminal = false;
}
bool Panes::copy_selection() {
  auto &ws = *ws_ptr;
  if (ws.focus == "terminal" && term_sel_valid &&
      term_sel_session == ws.screen.session_id &&
      (term_sel_ax != term_sel_bx || term_sel_ay != term_sel_by)) {
    int sx0 = term_sel_ax, sy0 = term_sel_ay, sx1 = term_sel_bx,
        sy1 = term_sel_by;
    if (sy0 > sy1 || (sy0 == sy1 && sx0 > sx1)) {
      std::swap(sx0, sx1);
      std::swap(sy0, sy1);
    }
    auto grid = selection_grid();
    std::string out;
    for (int r = sy0; r <= sy1 && r < grid.size(); ++r) {
      if (r > sy0)
        out += '\n';
      const auto &cells = grid[r].cells;
      int end = std::min<int>(grid.cols, cells.size());
      int c0 = std::clamp(r == sy0 ? sx0 : 0, 0, end);
      int c1 = std::clamp(r == sy1 ? sx1 + 1 : end, c0, end);
      std::string line;
      for (int c = c0; c < c1; ++c) {
        if (cells[c].wide >= 2)
          continue;
        line += cells[c].grapheme.empty() ? " " : utf8(cells[c]);
      }
      while (!line.empty() && line.back() == ' ')
        line.pop_back();
      out += line;
    }
    if (!out.empty()) {
      SDL_SetClipboardText(out.c_str());
      term_sel_valid = false;
      return true;
    }
    return false;
  }
  if (ws.focus == "editor" && selection_buffer == ws.buffer.buffer_id &&
      selection_end > selection_start &&
      selection_end <= ws.buffer.text.size()) {
    auto slice =
        ws.buffer.text.substr(selection_start, selection_end - selection_start);
    SDL_SetClipboardText(slice.c_str());
    return true;
  }
  return false;
}
bool Panes::cut_selection() {
  auto &ws = *ws_ptr;
  if (ws.focus != "editor" || save_prompt || !copy_selection())
    return false;
  size_t a = selection_start, b = selection_end;
  selection_start = selection_end = 0;
  ws.edit(a, b, {}, a);
  follow = true;
  return true;
}
bool Panes::select_all() {
  auto &ws = *ws_ptr;
  if (ws.focus != "editor" || save_prompt)
    return false;
  selection_buffer = ws.buffer.buffer_id;
  selection_start = 0;
  selection_end = ws.buffer.text.size();
  if (ws.buffer.cursor_byte_offset != selection_end)
    ws.set_cursor(selection_end);
  follow = true;
  return true;
}
bool Panes::paste_clipboard() {
  auto &ws = *ws_ptr;
  char *clip = SDL_GetClipboardText();
  if (!clip)
    return false;
  std::string data(clip);
  SDL_free(clip);
  if (data.empty())
    return false;
  if (ws.focus == "terminal") {
    if (!ws.terminal_exited && ws.screen.session_id.value) {
      ws.claim_terminal_resize(ws.screen.session_id);
      ws.paste_terminal(ws.screen.session_id, data);
    }
    return true;
  }
  if (save_prompt) {
    filename += data;
    return true;
  }
  size_t a = ws.buffer.cursor_byte_offset, b = a;
  if (selection_buffer == ws.buffer.buffer_id &&
      selection_end > selection_start &&
      selection_end <= ws.buffer.text.size()) {
    a = selection_start;
    b = selection_end;
    selection_start = selection_end = 0;
  }
  ws.edit(a, b, data, a + data.size());
  follow = true;
  return true;
}
void Panes::text(std::string_view value) {
  auto &ws = *ws_ptr;
  if (save_prompt) {
    filename += value;
    return;
  }
  if (ws.focus == "terminal") {
    ws.claim_terminal_resize(ws.screen.session_id);
    ws.request(TerminalInputBytes{ws.screen.session_id, std::string(value)});
    return;
  }
  auto pos = ws.buffer.cursor_byte_offset;
  ws.edit(pos, pos, std::string(value), pos + value.size());
  follow = true;
}
void Panes::key(const SDL_KeyboardEvent &k) {
  auto &ws = *ws_ptr;
  auto code = k.scancode;
  auto ctrl = k.mod & SDL_KMOD_CTRL;
  if (save_prompt) {
    if (code == SDL_SCANCODE_ESCAPE)
      save_prompt = false;
    else if (code == SDL_SCANCODE_BACKSPACE)
      filename.resize(prev(filename, filename.size()));
    else if (code == SDL_SCANCODE_RETURN && !filename.empty()) {
      ws.save(filename);
      save_prompt = false;
    }
    return;
  }
  if (ws.focus == "terminal") {
    auto key = physical_key(code);
    if (!key)
      return;
    bool special = code == SDL_SCANCODE_RETURN ||
                   code == SDL_SCANCODE_KP_ENTER || code == SDL_SCANCODE_TAB ||
                   code == SDL_SCANCODE_ESCAPE ||
                   code == SDL_SCANCODE_BACKSPACE ||
                   (code >= SDL_SCANCODE_F1 && code <= SDL_SCANCODE_UP);
    if (!special && !ctrl && !(k.mod & (SDL_KMOD_ALT | SDL_KMOD_GUI)))
      return;
    ws.claim_terminal_resize(ws.screen.session_id);
    uint16_t mods = (ctrl ? GHOSTTY_MODS_CTRL : 0) |
                    (k.mod & SDL_KMOD_SHIFT ? GHOSTTY_MODS_SHIFT : 0) |
                    (k.mod & SDL_KMOD_ALT ? GHOSTTY_MODS_ALT : 0) |
                    (k.mod & SDL_KMOD_GUI ? GHOSTTY_MODS_SUPER : 0);
    std::string unmodified;
    SDL_Keycode symbol = SDL_GetKeyFromScancode(code, SDL_KMOD_NONE, true);
    if (symbol >= 32 && symbol < 127)
      unmodified += static_cast<char>(symbol);
    ws.request(TerminalKeyEvent{ws.screen.session_id, key,
                                uint8_t(k.repeat ? 2 : 1), mods,
                                std::move(unmodified)});
    return;
  }
  auto &b = ws.buffer;
  size_t pos = b.cursor_byte_offset, to = pos;
  // Plain editor clipboard chords (fallback when no Lua keymap consumed them).
  if (ctrl && !(k.mod & (SDL_KMOD_ALT | SDL_KMOD_SHIFT | SDL_KMOD_GUI))) {
    switch (code) {
    case SDL_SCANCODE_C:
      copy_selection();
      return;
    case SDL_SCANCODE_X:
      cut_selection();
      return;
    case SDL_SCANCODE_V:
      paste_clipboard();
      return;
    case SDL_SCANCODE_A:
      select_all();
      return;
    default:
      break;
    }
  }
  if (ctrl && code == SDL_SCANCODE_S) {
    if (b.path.empty()) {
      save_prompt = true;
      filename.clear();
    } else
      ws.save({});
    return;
  }
  switch (code) {
  case SDL_SCANCODE_LEFT:
    to = fold_motion(pos, prev(b.text, pos));
    break;
  case SDL_SCANCODE_RIGHT:
    to = fold_motion(pos, next(b.text, pos));
    break;
  case SDL_SCANCODE_UP:
  case SDL_SCANCODE_DOWN:
    to = vertical_motion(pos, code == SDL_SCANCODE_DOWN);
    break;
  case SDL_SCANCODE_HOME:
    to = line_start(b.text, pos);
    break;
  case SDL_SCANCODE_END:
    to = line_end(b.text, pos);
    break;
  case SDL_SCANCODE_BACKSPACE:
    if (pos)
      ws.edit(prev(b.text, pos), pos, {}, prev(b.text, pos));
    break;
  case SDL_SCANCODE_DELETE:
    if (pos < b.text.size())
      ws.edit(pos, next(b.text, pos), {}, pos);
    break;
  case SDL_SCANCODE_RETURN:
  case SDL_SCANCODE_KP_ENTER:
    text("\n");
    break;
  case SDL_SCANCODE_TAB:
    text("\t");
    break;
  default:
    return;
  }
  if (to != pos)
    ws.set_cursor(to);
  follow = true;
}
void Panes::wheel(float x, float y, double lines) {
  if (!std::isfinite(lines) || lines == 0)
    return;
  auto &workspace = ws();
  for (auto it = mounted.rbegin(); it != mounted.rend(); ++it) {
    if (!it->box.contains(x, y))
      continue;
    if (it->kind == PaneKind::Terminal) {
      workspace.scroll_terminal(it->session_id, lines);
    } else if (it->kind == PaneKind::Editor && !it->rows.empty()) {
      auto &folds = fold_cache.at(it->buffer_id);
      bool active = it->buffer_id == workspace.buffer.buffer_id;
      auto top = active ? uint32_t(std::max(0, editor_top))
                        : folds.passive_top.value_or(it->rows.front());
      double delta = std::clamp(folds.wheel_remainder + lines, -1e9, 1e9);
      int step = int(delta);
      folds.wheel_remainder = delta - step;
      if (step) {
        auto row = std::clamp(folds.row_at(top) - step, 0,
                              int(folds.visible.size()) - 1);
        if (active) {
          editor_top = int(folds.visible[row]);
          follow = false;
        } else {
          folds.passive_top = folds.visible[row];
        }
      }
    }
    return;
  }
}
} // namespace side2::ui
