#include "client/gfx/font.hpp"
#include <algorithm>
#include <cmath>
#include <filesystem>
#include <fontconfig/fontconfig.h>
#include <ft2build.h>
#include FT_FREETYPE_H
#include <hb-ft.h>
#include <map>
#include <set>
#include <stdexcept>
#include <tuple>
namespace side2::ui {
namespace {
std::string match_font(const std::string &family, uint32_t cp) {
  FcPattern *p = FcPatternCreate();
  const char *fam = family.empty() ? "monospace" : family.c_str();
  FcPatternAddString(p, FC_FAMILY, reinterpret_cast<const FcChar8 *>(fam));
  if (cp) {
    auto chars = FcCharSetCreate();
    FcCharSetAddChar(chars, cp);
    FcPatternAddCharSet(p, FC_CHARSET, chars);
    FcCharSetDestroy(chars);
  }
  FcConfigSubstitute(nullptr, p, FcMatchPattern);
  FcDefaultSubstitute(p);
  FcResult result;
  auto f = FcFontMatch(nullptr, p, &result);
  FcPatternDestroy(p);
  FcChar8 *path = nullptr;
  std::string out;
  if (f && FcPatternGetString(f, FC_FILE, 0, &path) == FcResultMatch)
    out = reinterpret_cast<const char *>(path);
  if (f)
    FcPatternDestroy(f);
  return out;
}

std::string resolve_spec(const std::string &spec, const std::string &fallback) {
  if (!spec.empty()) {
    std::error_code ec;
    if (std::filesystem::is_regular_file(spec, ec))
      return spec;
    auto matched = match_font(spec, 0);
    if (!matched.empty())
      return matched;
  }
  return match_font(fallback, 0);
}

uint32_t scalar(std::string_view s, size_t &i) {
  unsigned c = (unsigned char)s[i++];
  if (c < 128)
    return c;
  int n = c < 224 ? 1 : c < 240 ? 2 : 3;
  c &= (1u << (6 - n)) - 1;
  while (n-- && i < s.size())
    c = (c << 6) | ((unsigned char)s[i++] & 63);
  return c;
}
struct Face {
  FT_Face ft{};
  hb_font_t *hb{};
  float scale{1};
  int pixel_size{};
  ~Face() {
    if (hb)
      hb_font_destroy(hb);
    if (ft)
      FT_Done_Face(ft);
  }
};
struct Placement {
  Face *face;
  unsigned glyph;
  size_t cluster;
  float dx, dy, advance;
};
struct Glyph {
  int x{}, y{}, w{}, h{}, left{}, top{};
};
} // namespace

std::vector<FontFamily> list_font_families(bool reload) {
  static std::vector<FontFamily> cached;
  if (reload) {
    FcInitReinitialize();
    cached.clear();
  }
  if (!cached.empty())
    return cached;
  std::map<std::string, bool> by_name;
  FcPattern *pat = FcPatternCreate();
  FcObjectSet *os = FcObjectSetBuild(FC_FAMILY, FC_SPACING, nullptr);
  FcFontSet *fs = FcFontList(nullptr, pat, os);
  if (fs) {
    for (int i = 0; i < fs->nfont; ++i) {
      FcChar8 *fam = nullptr;
      int spacing = FC_PROPORTIONAL;
      if (FcPatternGetString(fs->fonts[i], FC_FAMILY, 0, &fam) ==
              FcResultMatch &&
          fam) {
        FcPatternGetInteger(fs->fonts[i], FC_SPACING, 0, &spacing);
        std::string name = reinterpret_cast<const char *>(fam);
        bool mono = (spacing == FC_MONO || spacing == FC_DUAL ||
                     spacing == FC_CHARCELL);
        auto it = by_name.find(name);
        if (it == by_name.end())
          by_name.emplace(std::move(name), mono);
        else
          it->second = it->second || mono;
      }
    }
    FcFontSetDestroy(fs);
  }
  FcObjectSetDestroy(os);
  FcPatternDestroy(pat);
  std::vector<FontFamily> out;
  out.reserve(by_name.size());
  for (auto &[name, mono] : by_name)
    out.push_back({name, mono});
  cached = out;
  return cached;
}

struct Font::Impl {
  FT_Library ft{};
  int x = 1, y = 1, shelf{}, high_water_y{0};
  bool full{};
  float dpr{1.0f};
  std::string code_family{"monospace"}, ui_family{"sans-serif"},
      chat_family{"sans-serif"};
  std::map<std::pair<std::string, std::string>, std::string> resolved_paths;
  std::map<std::pair<std::string, uint32_t>, std::string> fallback_paths;
  std::map<std::pair<std::string, int>, Face> faces;
  std::map<std::pair<Face *, uint32_t>, Face *> fallbacks;
  std::map<std::pair<Face *, unsigned>, Glyph> glyphs;
  Face *code_base{};
  Face *ui_base{};
  Face *chat_base{};
  std::map<std::pair<Face *, std::string>, std::vector<Placement>> runs;
  std::vector<Placement> shape(Face *base_face, const std::string &fam,
                               int px_size, std::string_view);
  Impl() {
    if (FT_Init_FreeType(&ft))
      throw std::runtime_error("FreeType initialization failed");
  }
  ~Impl() {
    faces.clear();
    FT_Done_FreeType(ft);
  }
  const std::string &resolve_cached(const std::string &spec,
                                    const std::string &fallback) {
    auto key = std::make_pair(spec, fallback);
    auto [it, fresh] = resolved_paths.try_emplace(key);
    if (fresh)
      it->second = resolve_spec(spec, fallback);
    return it->second;
  }
  Face &load(const std::string &path, int px_size) {
    if (faces.size() > 48) {
      // Prune stale sizes not currently active
      for (auto it = faces.begin(); it != faces.end();) {
        if (&it->second != code_base && &it->second != ui_base &&
            &it->second != chat_base)
          it = faces.erase(it);
        else
          ++it;
      }
      fallbacks.clear();
      glyphs.clear();
      runs.clear();
    }
    auto key = std::make_pair(path, px_size);
    auto [it, fresh] = faces.try_emplace(key);
    auto &f = it->second;
    if (fresh) {
      f.pixel_size = px_size;
      if (FT_New_Face(ft, path.c_str(), 0, &f.ft))
        throw std::runtime_error("cannot open font " + path);
      if (FT_Set_Pixel_Sizes(f.ft, 0, px_size)) {
        if (!f.ft->num_fixed_sizes || FT_Select_Size(f.ft, 0))
          throw std::runtime_error("font has no usable size");
        f.scale = float(px_size) / f.ft->size->metrics.y_ppem;
      }
      f.hb = hb_ft_font_create_referenced(f.ft);
    }
    return f;
  }
  Face *face(Face *base_face, const std::string &fam, int px_size,
             uint32_t cp) {
    if (FT_Get_Char_Index(base_face->ft, cp) || cp == 0xfe0f || cp == 0x200d)
      return base_face;
    auto key = std::make_pair(base_face, cp);
    auto [it, fresh] = fallbacks.try_emplace(key, base_face);
    if (fresh) {
      auto fp_key = std::make_pair(fam, cp);
      auto [fit, fp_fresh] = fallback_paths.try_emplace(fp_key);
      if (fp_fresh)
        fit->second = match_font(fam, cp);
      if (!fit->second.empty())
        it->second = &load(fit->second, px_size);
    }
    return it->second;
  }
  Glyph raster(Font &font, Face &f, unsigned index) {
    auto key = std::make_pair(&f, index);
    if (auto it = glyphs.find(key); it != glyphs.end())
      return it->second;
    if (FT_Load_Glyph(f.ft, index, FT_LOAD_RENDER | FT_LOAD_COLOR))
      return {};
    auto slot = f.ft->glyph;
    auto &b = slot->bitmap;
    int w = std::lround(b.width * f.scale), h = std::lround(b.rows * f.scale);
    if (x + w + 1 > atlas_size) {
      x = 1;
      y += shelf + 1;
      shelf = 0;
    }
    if (y + h + 1 > atlas_size || w + 2 > atlas_size) {
      full = true;
      return {};
    }
    Glyph g{x,
            y,
            w,
            h,
            int(std::lround(slot->bitmap_left * f.scale)),
            int(std::lround(slot->bitmap_top * f.scale))};
    for (int j = 0; j < h; ++j)
      for (int i = 0; i < w; ++i) {
        int sx = i * b.width / w, sy = j * b.rows / h;
        auto row = b.buffer + sy * b.pitch;
        uint8_t v = b.pixel_mode == FT_PIXEL_MODE_BGRA ? row[4 * sx + 3]
                    : b.pixel_mode == FT_PIXEL_MODE_MONO
                        ? ((row[sx / 8] & (128 >> (sx % 8))) ? 255 : 0)
                        : row[sx];
        font.pixels[(y + j) * atlas_size + x + i] = v;
      }
    x += w + 1;
    shelf = std::max(shelf, h);
    high_water_y = std::max(high_water_y, y + h + 1);
    glyphs[key] = g;
    if (w && h) {
      font.dirty = true;
      font.dirty_y_min = std::min(font.dirty_y_min, y);
      font.dirty_y_max = std::max(font.dirty_y_max, y + h);
    }
    return g;
  }
  float draw_run(Font &font, Face *base_face, const std::string &fam,
                 float base_ascent, float base_line, Scene *scene, float x,
                 float y, std::string_view s, Tint color, bool bold,
                 bool italic, float max_width,
                 const std::vector<Tint> *byte_colors) {
    const float origin = x;
    const float inv = 1.f / dpr;
    std::vector<Placement> long_run;
    const std::vector<Placement> *run;
    if (s.size() <= 128) {
      auto key = std::make_pair(base_face, std::string(s));
      auto it = runs.find(key);
      if (it == runs.end()) {
        if (runs.size() >= 6144)
          runs.clear();
        it = runs.emplace(std::move(key),
                          shape(base_face, fam, base_face->pixel_size, s))
                 .first;
      }
      run = &it->second;
    } else {
      long_run = shape(base_face, fam, base_face->pixel_size, s);
      run = &long_run;
    }
    for (const auto &placed : *run) {
      if (scene) {
        auto g = raster(font, *placed.face, placed.glyph);
        float left = x + (g.left + placed.dx) * inv;
        float top = y + base_ascent - (g.top + placed.dy) * inv;
        float w = g.w * inv, h = g.h * inv;
        if (max_width > 0 && w > max_width) {
          h *= max_width / w;
          w = max_width;
          top = y + (base_line - h) / 2;
        }
        constexpr float uv = 1.f / atlas_size;
        Quad q{{std::round(left * dpr) * inv, std::round(top * dpr) * inv, w, h},
               {g.x * uv, g.y * uv, (g.x + g.w) * uv, (g.y + g.h) * uv},
               byte_colors ? byte_colors->at(placed.cluster) : color,
               -1,
               italic ? h * .16f : 0};
        scene->add(q);
        if (bold) {
          q.box.x += inv;
          scene->add(q);
        }
      }
      x += placed.advance * inv;
    }
    return x - origin;
  }
};

Font::Font(std::string code_spec, int code_px, std::string ui_spec, int ui_px,
           float scale_dpr, std::string chat_spec, int chat_px)
    : dpr(std::max(0.5f, scale_dpr)), pixels(atlas_size * atlas_size),
      impl(std::make_unique<Impl>()) {
  reconfigure(std::move(code_spec), code_px, std::move(ui_spec), ui_px,
              scale_dpr, std::move(chat_spec), chat_px);
  dirty = true;
  dirty_y_min = 0;
  dirty_y_max = atlas_size;
}

void Font::reconfigure(std::string code_spec, int code_px, std::string ui_spec,
                       int ui_px, float scale_dpr, std::string chat_spec,
                       int chat_px) {
  dpr = std::max(0.5f, scale_dpr);
  impl->dpr = dpr;
  impl->code_family = code_spec.empty() ? "monospace" : code_spec;
  impl->ui_family = ui_spec.empty() ? "sans-serif" : ui_spec;
  int phys_code = std::max(8, int(std::lround(code_px * dpr)));
  const auto &cpath = impl->resolve_cached(code_spec, "monospace");
  auto &cf = impl->load(cpath, phys_code);
  impl->code_base = &cf;
  FT_Load_Char(cf.ft, 'M', FT_LOAD_DEFAULT);
  float phys_cell = std::max(1.f, float(cf.ft->glyph->advance.x + 32) / 64.f);
  float phys_ascent = float(cf.ft->size->metrics.ascender + 63) / 64.f;
  float phys_line =
      std::max(float(phys_code), float(cf.ft->size->metrics.height + 63) / 64.f) +
      2.f * dpr;
  cell = std::max(1.f, std::round(phys_cell) / dpr);
  ascent = phys_ascent / dpr;
  line = std::max(float(code_px), std::round(phys_line) / dpr);

  if (ui_px > 0) {
    int phys_ui = std::max(8, int(std::lround(ui_px * dpr)));
    const auto &upath = impl->resolve_cached(ui_spec, "sans-serif");
    auto &uf = impl->load(upath, phys_ui);
    impl->ui_base = &uf;
    float phys_u_asc = float(uf.ft->size->metrics.ascender + 63) / 64.f;
    float phys_u_line =
        std::max(float(phys_ui),
                 float(uf.ft->size->metrics.height + 63) / 64.f) +
        2.f * dpr;
    ui_ascent = phys_u_asc / dpr;
    ui_line = std::max(float(ui_px), std::round(phys_u_line) / dpr);
  } else {
    impl->ui_base = impl->code_base;
    ui_ascent = ascent;
    ui_line = line;
  }

  if (chat_spec.empty() && chat_px <= 0) {
    impl->chat_family = impl->ui_family;
    impl->chat_base = impl->ui_base;
    chat_ascent = ui_ascent;
    chat_line = ui_line;
  } else {
    int eff_chat_px = chat_px > 0 ? chat_px : (ui_px > 0 ? ui_px : code_px);
    const std::string &eff_chat_spec =
        chat_spec.empty() ? impl->ui_family : chat_spec;
    impl->chat_family = eff_chat_spec;
    int phys_chat = std::max(8, int(std::lround(eff_chat_px * dpr)));
    const auto &chpath = impl->resolve_cached(eff_chat_spec, "sans-serif");
    auto &chf = impl->load(chpath, phys_chat);
    impl->chat_base = &chf;
    float phys_c_asc = float(chf.ft->size->metrics.ascender + 63) / 64.f;
    float phys_c_line =
        std::max(float(phys_chat),
                 float(chf.ft->size->metrics.height + 63) / 64.f) +
        2.f * dpr;
    chat_ascent = phys_c_asc / dpr;
    chat_line = std::max(float(eff_chat_px), std::round(phys_c_line) / dpr);
  }

  // Fast incremental reset: clear only the previously occupied top rows!
  int clear_rows = std::min(atlas_size, std::max(impl->high_water_y, 1));
  if (clear_rows > 0) {
    std::fill_n(pixels.begin(), size_t(clear_rows) * atlas_size, uint8_t(0));
    dirty_y_min = 0;
    dirty_y_max = std::max(dirty_y_max, clear_rows);
    dirty = true;
  }
  impl->glyphs.clear();
  impl->runs.clear();
  impl->x = 1;
  impl->y = 1;
  impl->shelf = 0;
  impl->high_water_y = 0;
  impl->full = false;
}

Font::~Font() = default;

void Font::begin_frame() {
  if (impl->full) {
    impl->glyphs.clear();
    impl->x = impl->y = 1;
    impl->shelf = 0;
    impl->high_water_y = 0;
    impl->full = false;
    std::fill(pixels.begin(), pixels.end(), 0);
    dirty = true;
    dirty_y_min = 0;
    dirty_y_max = atlas_size;
  }
}

std::vector<Placement> Font::Impl::shape(Face *base_face,
                                         const std::string &fam, int px_size,
                                         std::string_view s) {
  std::vector<Placement> placements;
  size_t start = 0;
  while (start < s.size()) {
    size_t end = start;
    Face *f = this->face(base_face, fam, px_size, scalar(s, end));
    while (end < s.size()) {
      size_t next = end;
      auto cp = scalar(s, next);
      if (cp != 0xfe0f && cp != 0x200d &&
          this->face(base_face, fam, px_size, cp) != f)
        break;
      end = next;
    }
    auto b = hb_buffer_create();
    hb_buffer_add_utf8(b, s.data() + start, end - start, 0, end - start);
    hb_buffer_guess_segment_properties(b);
    hb_shape(f->hb, b, nullptr, 0);
    unsigned count = 0;
    auto info = hb_buffer_get_glyph_infos(b, &count);
    auto p = hb_buffer_get_glyph_positions(b, &count);
    for (unsigned i = 0; i < count; ++i) {
      float unit = f->scale / 64.f;
      placements.push_back({f, info[i].codepoint, start + info[i].cluster,
                            p[i].x_offset * unit, p[i].y_offset * unit,
                            p[i].x_advance * unit});
    }
    hb_buffer_destroy(b);
    start = end;
  }
  return placements;
}

float Font::text(Scene *scene, float x, float y, std::string_view s, Tint color,
                 bool bold, bool italic, float max_width,
                 const std::vector<Tint> *byte_colors) {
  return impl->draw_run(*this, impl->code_base, impl->code_family, ascent, line,
                        scene, x, y, s, color, bold, italic, max_width,
                        byte_colors);
}

float Font::ui_text(Scene *scene, float x, float y, std::string_view s,
                    Tint color, bool bold) {
  return impl->draw_run(*this, impl->ui_base, impl->ui_family, ui_ascent,
                        ui_line, scene, x, y, s, color, bold, false, 0,
                        nullptr);
}

float Font::chat_text(Scene *scene, float x, float y, std::string_view s,
                      Tint color, bool bold, bool italic) {
  return impl->draw_run(*this, impl->chat_base, impl->chat_family, chat_ascent,
                        chat_line, scene, x, y, s, color, bold, italic, 0,
                        nullptr);
}
} // namespace side2::ui
