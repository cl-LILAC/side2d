#pragma once
#include "client/gfx/image_cache.hpp"
#include "client/hosts.hpp"
#include "client/windows.hpp"
#include <vector>
struct lua_State;
namespace side2::ui {
class Ui {
  lua_State *L{};
  int module{-1}, state{-1};
  std::string path;
  bool call(int ref, const char *name, int args, bool *handled = nullptr);

public:
  struct Timer {
    uint64_t due_ns{};
    int ref{};
  };
  std::vector<Timer> timers;
  Panes *panes;
  Windows &windows;
  HostManager *hosts{};
  WindowId current{};
  int space_chord_threshold_ms{85};
  bool instant_space_prefix{true};
  uint64_t space_chord_threshold_ns() const {
    return uint64_t(space_chord_threshold_ms) * 1000000;
  }
  std::string standalone_host_label;
  Scene *scene{};
  Font *font{};
  int base_font_px{14};
  int ui_font_px{13};
  float ui_scale{1.0f};
  std::string code_font_family{"monospace"};
  std::string ui_font_family{"sans-serif"};
  std::string chat_font_family;
  int chat_font_size{0};
  ImageCache *images{nullptr};
  std::string cursor_shape{"default"};
  int reloads{};
  std::string error;
  explicit Ui(Panes &, Windows &, std::string script,
              HostManager *hosts = nullptr, ImageCache *images = nullptr);
  ~Ui();
  void reload();
  int tick_timers();
  bool event(const char *kind, float x, float y, float delta = 0,
             const char *key = "", SDL_Keymod mods = SDL_KMOD_NONE,
             int button = 0, int clicks = 0);
  void notify(const char *name);
  void window_focus(bool gained);
  void window_closed(const std::string &role);
  void draw(Scene &, Font &, int w, int h);
  void focus(std::string name);
};
} // namespace side2::ui
