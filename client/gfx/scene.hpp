#pragma once
#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <string>
#include <vector>
namespace side2::ui {
using Tint = uint32_t; // RRGGBBAA
struct Rect {
  float x{}, y{}, w{}, h{};
  bool contains(float px, float py) const {
    return px >= x && py >= y && px < x + w && py < y + h;
  }
  bool operator==(const Rect &) const = default;
};
struct Quad {
  Rect box;
  float uv[4]{};
  Tint color;
  float radius{}, shear{};
  Tint secondary{};
  uint32_t kind{}; // 1 border, 2 vertical or 3 horizontal gradient, 4 shadow, 5
                   // segment, 6 RGBA image texture
  float width{};
};
struct Batch {
  Rect clip;
  uint32_t first{}, count{};
  uint32_t tex_id{}; // 0 = font atlas, >0 = cached RGBA image texture
};
struct ShaderScope {
  std::string path;
  Rect area, cursor;
  std::array<float, 8> uniforms{};
  uint32_t begin{}, end{};
  int parent = -1;
};
struct Scene {
  std::vector<ShaderScope> effects;
  int scope = -1, epoch = 0;
  bool animate{};
  std::string diagnostic;
  void push_shader(ShaderScope fx) {
    fx.area = clips.back();
    fx.begin = quads.size();
    fx.parent = scope;
    scope = int(effects.size());
    effects.push_back(std::move(fx));
  }
  void pop_shader() {
    if (scope >= 0) {
      effects[scope].end = quads.size();
      scope = effects[scope].parent;
    }
  }

  std::vector<Quad> quads;
  std::vector<Batch> batches;
  std::vector<Rect> clips;
  Scene(int w, int h) : clips{{0, 0, float(w), float(h)}} {}
  void push(Rect r) {
    auto p = clips.back();
    float x = std::max(r.x, p.x), y = std::max(r.y, p.y);
    clips.push_back({x, y, std::max(0.f, std::min(r.x + r.w, p.x + p.w) - x),
                     std::max(0.f, std::min(r.y + r.h, p.y + p.h) - y)});
  }
  void pop() {
    if (clips.size() > 1)
      clips.pop_back();
  }
  void add(Quad q, uint32_t tex_id = 0) {
    auto c = clips.back(), b = q.box;
    if (c.w <= 0 || c.h <= 0 || b.w <= 0 || b.h <= 0 || b.x >= c.x + c.w ||
        b.x + b.w + q.shear <= c.x || b.y >= c.y + c.h || b.y + b.h <= c.y)
      return;
    if (batches.empty() || batches.back().clip != c ||
        batches.back().tex_id != tex_id)
      batches.push_back({c, uint32_t(quads.size()), 0, tex_id});
    ++batches.back().count;
    quads.push_back(q);
  }
  void rect(Rect r, Tint color, float radius = 0) {
    add({r, {}, color, radius, 0});
  }
  void image(Rect r, uint32_t tex_id, float radius = 0,
             Tint tint = 0xffffffff) {
    if (!tex_id)
      return;
    add({r, {0.f, 0.f, 1.f, 1.f}, tint, radius, 0, 0, 6u, 0.f}, tex_id);
  }
};
} // namespace side2::ui
