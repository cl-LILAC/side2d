#pragma once
#include "client/gfx/font.hpp"
#include "client/gfx/image_cache.hpp"
#include <SDL3/SDL.h>
namespace side2::ui {
class GfxBackend {
  struct Impl;
  std::unique_ptr<Impl> impl;

public:
  explicit GfxBackend(SDL_Window *);
  ~GfxBackend();
  void add_window(SDL_Window *);
  void destroy_window(SDL_WindowID);
  void sample_pixel(int x, int y);
  void enable_readback();
  void request_screenshot(std::string path);
  void resize(SDL_WindowID);
  bool present(SDL_WindowID, Scene &, Font &, ImageCache *images = nullptr);
};
} // namespace side2::ui
