#include "client/gfx/backend.hpp"
#include "client/lua/ui.hpp"
#include "shared/embedded_assets.hpp"
#include <algorithm>
#include <array>
#include <chrono>
#include <cstdio>
#include <fcntl.h>
#include <filesystem>
#include <iostream>
#include <poll.h>
#include <sys/inotify.h>
#include <thread>
#include <unistd.h>
#include <unordered_map>
namespace fs = std::filesystem;
using namespace side2;
using namespace side2::ui;
namespace {
constexpr char title[] = "SIDE2 · Editor & Terminal";
struct Options {
  std::string socket = default_socket(), ui, font, screenshot;
  bool check{};
  int frames{}, sample_x = -1, sample_y = -1;
  int width{}, height{};
  float scale{0.f};
};
Options options(int argc, char **argv) {
  Options o;
  if (auto p = getenv("SIDE2_FONT"))
    o.font = p;
  if (auto p = getenv("SIDE2_UI"))
    o.ui = p;
  if (auto p = getenv("SIDE2_SCALE"))
    o.scale = std::stof(p);
  for (int i = 1; i < argc; i++) {
    std::string arg = argv[i];
    auto value = [&] {
      if (++i == argc)
        throw std::runtime_error("missing value for " + arg);
      return std::string(argv[i]);
    };
    if (arg == "--socket")
      o.socket = value();
    else if (arg == "--ui")
      o.ui = value();
    else if (arg == "--font")
      o.font = value();
    else if (arg == "--screenshot")
      o.screenshot = value();
    else if (arg == "--scale")
      o.scale = std::stof(value());
    else if (arg == "--width")
      o.width = std::stoi(value());
    else if (arg == "--height")
      o.height = std::stoi(value());
    else if (arg == "--hydrate-check")
      o.check = true;
    else if (arg == "--sample-pixel") {
      o.sample_x = std::stoi(value());
      o.sample_y = std::stoi(value());
    } else if (arg == "--smoke-frames") {
      o.frames = std::stoi(value());
      if (o.frames < 1)
        throw std::runtime_error("frame count must be positive");
    } else
      throw std::runtime_error("unknown option " + arg);
  }
  if (!o.screenshot.empty() && o.frames == 0)
    o.frames = 3;
  if (o.ui.empty()) {
    o.ui = "lua/ui/init.lua";
    if (!fs::exists(o.ui)) {
      auto exe_rel = fs::read_symlink("/proc/self/exe").parent_path() / o.ui;
      if (fs::exists(exe_rel))
        o.ui = exe_rel.string();
      else {
        auto emb = materialize_embedded_assets();
        if (!emb.empty())
          o.ui = (fs::path(emb) / o.ui).string();
      }
    }
  }
  return o;
}
uint64_t fingerprint(std::string_view s) {
  uint64_t h = 14695981039346656037ull;
  for (unsigned char c : s) {
    h ^= c;
    h *= 1099511628211ull;
  }
  return h;
}
void diagnostic(const Workspace &ws) {
  // Fingerprint codepoints in screen order for verification without logging
  // file/terminal contents.
  std::string grid;
  for (auto &row : ws.screen.changed) {
    for (auto &c : row.cells)
      for (auto cp : c.grapheme) {
        for (int shift : {24, 16, 8, 0})
          grid += char(cp >> shift);
      }
    grid += '\n';
  }
  std::cout << "terminal=" << ws.screen.session_id.value
            << " buffer=" << ws.buffer.buffer_id.value
            << " dirty=" << ws.buffer.dirty
            << " cursor=" << ws.buffer.cursor_byte_offset
            << " revision=" << ws.buffer.buffer_rev.value
            << " text_hash=" << fingerprint(ws.buffer.text)
            << " layout_hash=" << fingerprint(ws.layout.blob)
            << " grid_hash=" << fingerprint(grid) << " focus=" << ws.focus
            << "\n";
}
struct Video {
  ~Video() { SDL_Quit(); }
};
struct CursorCache {
  std::unordered_map<std::string, SDL_Cursor *> cursors;
  std::string current{"default"};
  ~CursorCache() {
    for (auto &[_, c] : cursors)
      if (c)
        SDL_DestroyCursor(c);
  }
  void apply(const std::string &shape) {
    if (shape == current)
      return;
    current = shape;
    auto it = cursors.find(shape);
    if (it == cursors.end()) {
      SDL_SystemCursor sys = SDL_SYSTEM_CURSOR_DEFAULT;
      if (shape == "pointer")
        sys = SDL_SYSTEM_CURSOR_POINTER;
      else if (shape == "text")
        sys = SDL_SYSTEM_CURSOR_TEXT;
      else if (shape == "ew-resize")
        sys = SDL_SYSTEM_CURSOR_EW_RESIZE;
      else if (shape == "ns-resize")
        sys = SDL_SYSTEM_CURSOR_NS_RESIZE;
      it = cursors.emplace(shape, SDL_CreateSystemCursor(sys)).first;
    }
    if (it->second)
      SDL_SetCursor(it->second);
  }
};
struct AutoReloader {
  int inotify_fd{-1};
  int stop_pipe[2]{-1, -1};
  std::thread worker;
  AutoReloader(const std::string &ui_script, uint32_t reload_ev) {
    if (!reload_ev)
      return;
    inotify_fd = inotify_init1(IN_NONBLOCK | IN_CLOEXEC);
    if (inotify_fd < 0)
      return;
    if (pipe2(stop_pipe, O_NONBLOCK | O_CLOEXEC) != 0) {
      close(inotify_fd);
      inotify_fd = -1;
      return;
    }
    auto add_dir = [&](const fs::path &p) {
      std::error_code ec;
      if (fs::is_directory(p, ec))
        inotify_add_watch(inotify_fd, p.c_str(),
                          IN_CLOSE_WRITE | IN_MOVED_TO | IN_CREATE);
    };
    fs::path ui_dir = fs::absolute(ui_script).parent_path();
    add_dir(ui_dir);
    add_dir(ui_dir / "panes");
    add_dir(ui_dir / "overlays");
    add_dir(ui_dir.parent_path().parent_path() / "shaders" / "effects");
    if (const char *home = getenv("HOME")) {
      fs::path cfg = fs::path(home) / ".config" / "side2";
      if (const char *xdg = getenv("XDG_CONFIG_HOME"); xdg && *xdg)
        add_dir(fs::path(xdg) / "side2");
      add_dir(cfg);
      add_dir(cfg / "panes");
    }
    worker = std::thread([this, reload_ev] {
      std::array<char, 4096> buf{};
      bool pending = false;
      auto deadline = std::chrono::steady_clock::now();
      for (;;) {
        int timeout = -1;
        if (pending) {
          auto now = std::chrono::steady_clock::now();
          if (now >= deadline) {
            pending = false;
            SDL_Event ev{};
            ev.type = reload_ev;
            SDL_PushEvent(&ev);
          } else {
            timeout = int(std::chrono::duration_cast<std::chrono::milliseconds>(
                              deadline - now)
                              .count());
          }
        }
        pollfd pfds[2]{{stop_pipe[0], POLLIN, 0}, {inotify_fd, POLLIN, 0}};
        int rc = poll(pfds, 2, timeout);
        if (rc < 0)
          continue;
        if (pfds[0].revents & POLLIN)
          break;
        if (pfds[1].revents & POLLIN) {
          bool triggered = false;
          for (;;) {
            ssize_t n = read(inotify_fd, buf.data(), buf.size());
            if (n <= 0)
              break;
            size_t off = 0;
            while (off + sizeof(inotify_event) <= size_t(n)) {
              auto *ev = reinterpret_cast<const inotify_event *>(buf.data() + off);
              if (ev->len > 0) {
                std::string_view name(ev->name);
                // Do not reload the entire Lua VM when Settings auto-saves settings.lua / keybinds.lua
                if ((name.ends_with(".lua") || name.ends_with(".frag")) &&
                    name != "settings.lua" && name != "keybinds.lua" &&
                    !name.ends_with(".tmp"))
                  triggered = true;
              }
              off += sizeof(inotify_event) + ev->len;
            }
          }
          if (triggered) {
            pending = true;
            deadline =
                std::chrono::steady_clock::now() + std::chrono::milliseconds(60);
          }
        }
      }
    });
  }
  ~AutoReloader() {
    if (stop_pipe[1] >= 0) {
      char c = 1;
      (void)write(stop_pipe[1], &c, 1);
    }
    if (worker.joinable())
      worker.join();
    if (stop_pipe[0] >= 0)
      close(stop_pipe[0]);
    if (stop_pipe[1] >= 0)
      close(stop_pipe[1]);
    if (inotify_fd >= 0)
      close(inotify_fd);
  }
};
int run(const Options &o) {
  Video video;
  uint32_t wake = 0, reload_ev = 0;
  if (!o.check) {
    // Prefer native Wayland when WAYLAND_DISPLAY is active (SDL3 otherwise
    // falls back to XWayland on compositors without wp_fifo_manager_v1).
    // Respects any explicit SDL_VIDEO_DRIVER / SDL_VIDEODRIVER env override.
    if (const char *wl = getenv("WAYLAND_DISPLAY");
        wl && *wl && !getenv("SDL_VIDEO_DRIVER") &&
        !getenv("SDL_VIDEODRIVER")) {
      SDL_SetHint(SDL_HINT_VIDEO_DRIVER, "wayland,x11");
    }
    if (!SDL_Init(SDL_INIT_VIDEO))
      throw std::runtime_error(SDL_GetError());
    wake = SDL_RegisterEvents(2);
    if (!wake)
      throw std::runtime_error(SDL_GetError());
    reload_ev = wake + 1;
  }
  auto start = std::chrono::steady_clock::now();
  auto wake_fn = [wake] {
    if (wake) {
      SDL_Event e{};
      e.type = wake;
      SDL_PushEvent(&e);
    }
  };
  std::unique_ptr<Workspace> ws_holder;
  try {
    ws_holder = std::make_unique<Workspace>(o.socket, wake_fn);
  } catch (const std::system_error &e) {
    throw std::runtime_error("cannot connect to side2d on " + o.socket +
                             " (start the daemon with 'side2d' or 'side2d "
                             "daemon'): " +
                             e.what());
  }
  Workspace &ws = *ws_holder;
  ws.prompts = std::get<PromptListing>(ws.request(PromptsRead{})).prompts;
  Panes panes{ws};
  Windows windows(ws);
  HostManager hosts(ws, wake_fn, [&](Workspace &next_ws) {
    panes.rebind(next_ws);
    windows.rebind(next_ws);
    windows.invalidate();
  });
  if (!o.check) {
    WindowOptions wo{};
    if (o.width > 0)
      wo.width = o.width;
    if (o.height > 0)
      wo.height = o.height;
    windows.open(wo);
  }
  ImageCache images;
  Ui ui(panes, windows, o.ui, &hosts, &images);
  if (!o.font.empty())
    ui.code_font_family = o.font;
  double ms = std::chrono::duration<double, std::milli>(
                  std::chrono::steady_clock::now() - start)
                  .count();
  std::cout << "hydrate_ms=" << ms << "\n" << std::flush;
  if (o.check) {
    if (!ui.error.empty() || !ws.screen.session_id.value ||
        !ws.buffer.buffer_id.value)
      return 1;
    diagnostic(ws);
    return 0;
  }
  std::unique_ptr<AutoReloader> reloader;
  if (!o.frames && !getenv("SIDE2_NO_AUTORELOAD"))
    reloader = std::make_unique<AutoReloader>(o.ui, reload_ev);
  CursorCache cursors;
  std::unique_ptr<Font> font;
  if (o.sample_x >= 0)
    windows.gfx->sample_pixel(o.sample_x, o.sample_y);
  if (!o.screenshot.empty())
    windows.gfx->enable_readback();
  struct FontKey {
    std::string code_fam, ui_fam, chat_fam;
    int code_px{}, ui_px{}, chat_px{}, dpr_milli{};
    bool operator==(const FontKey &) const = default;
  };
  FontKey cur_font_key{};
  bool running = true, layout_changed = false;
  auto win_dpr = [&](SDL_Window *target) {
    float raw = o.scale > 0.f ? o.scale : SDL_GetWindowDisplayScale(target);
    return std::clamp(raw * ui.ui_scale, 0.5f, 4.0f);
  };
  auto use_window = [&](WindowId id) {
    ui.current = id;
    ui.panes = id ? &windows.all.at(id).panes : &panes;
  };
  auto process = [&](SDL_Event &e) {
    if (e.type == SDL_EVENT_QUIT) {
      running = false;
      return;
    }
    if (e.type == wake) {
      ws.drain();
      hosts.tick();
      windows.invalidate();
      return;
    }
    if (e.type == reload_ev) {
      use_window(windows.active);
      ui.reload();
      windows.invalidate();
      return;
    }
    auto *target = SDL_GetWindowFromEvent(&e);
    if (!target)
      return;
    auto id = SDL_GetWindowID(target);
    auto it = windows.all.find(id);
    if (it == windows.all.end() || it->second.closing)
      return;
    auto &win = it->second;
    auto &panes = win.panes;
    use_window(id);
    if (e.type == SDL_EVENT_WINDOW_CLOSE_REQUESTED) {
      win.closing = true;
      return;
    }
    if (e.type == SDL_EVENT_WINDOW_FOCUS_GAINED) {
      windows.active = id;
      panes.ws().claim_terminal_resize(SessionId{});
      ui.window_focus(true);
      windows.invalidate();
      return;
    }
    if (e.type == SDL_EVENT_WINDOW_FOCUS_LOST) {
      win.space_chord = {};
      ui.window_focus(false);
      return;
    }
    if (e.type == SDL_EVENT_WINDOW_RESIZED)
      layout_changed = true;
    if (e.type == SDL_EVENT_WINDOW_PIXEL_SIZE_CHANGED ||
        e.type == SDL_EVENT_WINDOW_RESTORED ||
        e.type == SDL_EVENT_WINDOW_DISPLAY_SCALE_CHANGED) {
      windows.gfx->resize(id);
      win.dirty = true;
      return;
    }
    if (e.type == SDL_EVENT_WINDOW_EXPOSED) {
      win.dirty = true;
      return;
    }
    // Modifier transitions change the which-key display without advancing a chord.
    if ((e.type == SDL_EVENT_KEY_DOWN || e.type == SDL_EVENT_KEY_UP) &&
        e.key.scancode >= SDL_SCANCODE_LCTRL && e.key.scancode <= SDL_SCANCODE_RGUI) {
      win.dirty = true;
      return;
    }
    int w, h, lw, lh;
    SDL_GetWindowSizeInPixels(target, &w, &h);
    SDL_GetWindowSize(target, &lw, &lh);
    auto xy = [&](float x, float y) {
      float dpr = win_dpr(target);
      return std::pair{x * w / std::max(1, lw) / dpr,
                       y * h / std::max(1, lh) / dpr};
    };
    try {
      auto &active_ws = panes.ws();
      switch (e.type) {
      case SDL_EVENT_MOUSE_MOTION: {
        auto [x, y] = xy(e.motion.x, e.motion.y);
        auto mods = SDL_GetModState();
        if (!ui.event("move", x, y, 0, "", mods, int(e.motion.state), 0) &&
            font)
          panes.pointer_move(x, y, *font);
        break;
      }
      case SDL_EVENT_MOUSE_BUTTON_UP: {
        auto [x, y] = xy(e.button.x, e.button.y);
        auto mods = SDL_GetModState();
        ui.event("up", x, y, 0, "", mods, e.button.button, e.button.clicks);
        panes.pointer_up();
        // Immediate-mode Lua widgets mutate state during draw() when handling
        // `clicked`/`rclicked`; schedule one follow-up frame so the post-click
        // state renders immediately without waiting for mouse motion or output.
        win.post_click_redraw = true;
        break;
      }
      case SDL_EVENT_MOUSE_BUTTON_DOWN: {
        auto [x, y] = xy(e.button.x, e.button.y);
        auto mods = SDL_GetModState();
        if (ui.event("down", x, y, 0, "", mods, e.button.button,
                     e.button.clicks))
          break;
        if (e.button.button == SDL_BUTTON_LEFT && font) {
          if (panes.pointer_down(x, y, e.button.clicks, *font))
            ui.focus(active_ws.focus);
        } else {
          if (panes.editor_box.contains(x, y))
            ui.focus("editor");
          if (panes.terminal_box.contains(x, y))
            ui.focus("terminal");
        }
        break;
      }
      case SDL_EVENT_MOUSE_WHEEL: {
        auto [x, y] = xy(e.wheel.mouse_x, e.wheel.mouse_y);
        float amount =
            e.wheel.y * (e.wheel.direction == SDL_MOUSEWHEEL_FLIPPED ? -1 : 1);
        if (ui.event("wheel", x, y, amount, "", SDL_GetModState()))
          break;
        panes.wheel(x, y, double(amount) * 3);
        break;
      }
      case SDL_EVENT_KEY_DOWN: {
        auto k = e.key;
        auto &sc = win.space_chord;
        if (k.repeat && sc.state == DesktopWindow::SpaceChord::State::Consumed &&
            k.scancode == sc.nested_key.scancode) {
          sc.swallow_nested_text = true;
          break;
        }
        if (k.scancode != SDL_SCANCODE_CAPSLOCK && !k.repeat)
          sc.swallow_nested_text = false;
        auto emit_space = [&]() {
          if (!ui.event("text", 0, 0, 0, " "))
            panes.text(" ");
        };
        auto replay_nested = [&]() {
          emit_space();
          if (sc.state == DesktopWindow::SpaceChord::State::Nested) {
            auto nk = sc.nested_key;
            auto nt = std::move(sc.nested_text);
            sc = {};
            if (!ui.event("key", 0, 0, 0, SDL_GetScancodeName(nk.scancode),
                          nk.mod))
              panes.key(nk);
            if (!nt.empty() && !ui.event("text", 0, 0, 0, nt.c_str()))
              panes.text(nt);
          } else {
            sc = {};
          }
        };
        bool ctrl = (k.mod & SDL_KMOD_CTRL) != 0;
        bool shift = (k.mod & SDL_KMOD_SHIFT) != 0;
        bool alt = (k.mod & SDL_KMOD_ALT) != 0;
        bool gui = (k.mod & SDL_KMOD_GUI) != 0;
        if (k.scancode == SDL_SCANCODE_SPACE && !ctrl && !alt && !gui && !shift) {
          if (sc.state == DesktopWindow::SpaceChord::State::Idle) {
            sc.swallow_space_text = false;
            if (!k.repeat &&
                ui.event("space_hold_allowed", 0, 0, 0, "Space", k.mod)) {
              sc.state = DesktopWindow::SpaceChord::State::Holding;
              sc.down_ns = SDL_GetTicksNS();
              sc.swallow_space_text = true;
              break;
            }
          } else {
            // Suppress the companion text for repeated leader presses, too.
            sc.swallow_space_text = true;
            break;
          }
        } else if (sc.state == DesktopWindow::SpaceChord::State::Holding &&
                   k.scancode != SDL_SCANCODE_CAPSLOCK) {
          if (!k.repeat &&
              ui.event("space_chord_probe", 0, 0, 0,
                       SDL_GetScancodeName(k.scancode), k.mod)) {
            sc.nested_key = k;
            if (ui.instant_space_prefix ||
                SDL_GetTicksNS() - sc.down_ns >= ui.space_chord_threshold_ns()) {
              ui.event("space_chord", 0, 0, 0, SDL_GetScancodeName(k.scancode),
                       k.mod);
              sc.state = DesktopWindow::SpaceChord::State::Consumed;
              sc.swallow_nested_text = true;
            } else {
              sc.state = DesktopWindow::SpaceChord::State::Nested;
              sc.nested_text.clear();
            }
            break;
          }
          replay_nested();
        } else if (sc.state == DesktopWindow::SpaceChord::State::Nested &&
                   k.scancode != SDL_SCANCODE_CAPSLOCK) {
          replay_nested();
        }
        // Emergency failsafe reload if Lua has a syntax/runtime error.
        if (!ui.error.empty() && ctrl && shift &&
            k.scancode == SDL_SCANCODE_R) {
          if (!k.repeat) {
            ui.reload();
            windows.invalidate();
          }
          break;
        }
        // Let Lua command/keymap/overlay handlers consume keys first.
        if (ui.event("key", 0, 0, 0, SDL_GetScancodeName(k.scancode), k.mod))
          break;
        // Fallback chords for minimal scripts / default muscle memory.
        if (ctrl && shift && k.scancode == SDL_SCANCODE_M) {
          if (!k.repeat) {
            active_ws.request(DaemonReload{});
            for (auto &[_, w] : windows.all)
              w.panes.highlight_cache.clear();
            windows.invalidate();
          }
        } else if (ctrl && shift && k.scancode == SDL_SCANCODE_C) {
          if (!k.repeat) {
            if (!panes.copy_selection()) {
              ui.notify("on_crt");
              windows.invalidate();
            }
          }
        } else if (ctrl && alt && k.scancode == SDL_SCANCODE_C) {
          if (!k.repeat) {
            ui.notify("on_crt");
            windows.invalidate();
          }
        } else if (ctrl && shift && k.scancode == SDL_SCANCODE_V) {
          panes.paste_clipboard();
        } else if (ctrl && shift && k.scancode == SDL_SCANCODE_R) {
          if (!k.repeat) {
            ui.reload();
            windows.invalidate();
          }
        } else if (ctrl && shift && k.scancode == SDL_SCANCODE_N) {
          if (!k.repeat)
            ui.notify("on_new_window");
        } else if (ctrl && !alt &&
                   (k.scancode == SDL_SCANCODE_EQUALS ||
                    k.scancode == SDL_SCANCODE_KP_PLUS)) {
          ui.base_font_px = std::clamp(ui.base_font_px + 1, 9, 32);
          windows.invalidate();
        } else if (ctrl && !alt &&
                   (k.scancode == SDL_SCANCODE_MINUS ||
                    k.scancode == SDL_SCANCODE_KP_MINUS)) {
          ui.base_font_px = std::clamp(ui.base_font_px - 1, 9, 32);
          windows.invalidate();
        } else if (ctrl && !alt && !shift && k.scancode == SDL_SCANCODE_0) {
          ui.base_font_px = 14;
          windows.invalidate();
        } else if (ctrl && k.scancode == SDL_SCANCODE_TAB) {
          ui.focus(active_ws.focus == "editor" ? "terminal" : "editor");
        } else {
          // Alt+H/J/K/L are spatial pane focus (Lua `pane.focus_*`); no
          // editor/terminal fallback here so Lua owns them (and minimal
          // scripts pass them through to the terminal as Meta keys).
          panes.key(k);
        }
        break;
      }
      case SDL_EVENT_KEY_UP: {
        auto k = e.key;
        auto &sc = win.space_chord;
        if (k.scancode == SDL_SCANCODE_SPACE) {
          if (sc.state == DesktopWindow::SpaceChord::State::Holding) {
            sc.state = DesktopWindow::SpaceChord::State::Idle;
            if (!ui.event("text", 0, 0, 0, " "))
              panes.text(" ");
          } else if (sc.state == DesktopWindow::SpaceChord::State::Nested) {
            auto nk = sc.nested_key;
            auto nt = std::move(sc.nested_text);
            sc = {};
            if (!ui.event("text", 0, 0, 0, " "))
              panes.text(" ");
            if (!ui.event("key", 0, 0, 0, SDL_GetScancodeName(nk.scancode),
                          nk.mod))
              panes.key(nk);
            if (!nt.empty() && !ui.event("text", 0, 0, 0, nt.c_str()))
              panes.text(nt);
          } else if (sc.state == DesktopWindow::SpaceChord::State::Consumed) {
            // SDL text can trail the key-up. Keep a pending suppression until
            // the corresponding text or the next key-down.
            sc.state = DesktopWindow::SpaceChord::State::Idle;
          }
          break;
        }
        if (sc.state == DesktopWindow::SpaceChord::State::Nested &&
            k.scancode == sc.nested_key.scancode) {
          auto nk = sc.nested_key;
          sc.state = DesktopWindow::SpaceChord::State::Consumed;
          sc.swallow_nested_text = sc.nested_text.empty();
          sc.nested_text.clear();
          ui.event("space_chord", 0, 0, 0, SDL_GetScancodeName(nk.scancode),
                   nk.mod);
          break;
        }
        return;
      }
      case SDL_EVENT_TEXT_INPUT: {
        auto &sc = win.space_chord;
        if (e.text.text) {
          if (sc.swallow_space_text && std::string_view(e.text.text) == " ") {
            sc.swallow_space_text = false;
            break;
          }
          if (sc.swallow_nested_text) {
            sc.swallow_nested_text = false;
            break;
          }
          if (sc.state == DesktopWindow::SpaceChord::State::Nested) {
            sc.nested_text += e.text.text;
            break;
          }
          if (!ui.event("text", 0, 0, 0, e.text.text))
            panes.text(e.text.text);
        }
        break;
      }
      default:
        return;
      }
    } catch (const Problem &err) {
      panes.ws().notice = err.what();
    }
    win.dirty = true;
  };
  // Keep distinct Lua hit targets and windows separate. Dispatch each burst
  // before later input (especially a key that snaps the terminal to bottom).
  std::vector<SDL_Event> wheel_events;
  auto flush_wheels = [&] {
    for (auto &wheel : wheel_events)
      process(wheel);
    wheel_events.clear();
  };
  auto dispatch = [&](SDL_Event &e) {
    if (e.type != SDL_EVENT_MOUSE_WHEEL) {
      if (e.type != wake && e.type != SDL_EVENT_MOUSE_MOTION)
        flush_wheels();
      process(e);
      return;
    }
    auto &w = e.wheel;
    auto same_target = [&](const SDL_Event &other) {
      return other.wheel.windowID == w.windowID &&
             other.wheel.mouse_x == w.mouse_x &&
             other.wheel.mouse_y == w.mouse_y &&
             other.wheel.direction == w.direction;
    };
    auto it =
        std::find_if(wheel_events.begin(), wheel_events.end(), same_target);
    if (it == wheel_events.end())
      wheel_events.push_back(e);
    else
      it->wheel.y += w.y;
  };
  size_t count = windows.all.size();
  while (!windows.all.empty()) {
    // Pane pop-outs belong to the workspace windows. Closing the last
    // workspace also retires its pop-outs; other workspace windows stay open.
    bool closing_workspace = false, open_workspace = false;
    for (auto &[id, win] : windows.all) {
      if (!win.options.role.starts_with("pane:")) {
        closing_workspace |= win.closing;
        open_workspace |= !win.closing;
      }
    }
    if (!running || (closing_workspace && !open_workspace))
      for (auto &[id, win] : windows.all)
        win.closing = true;
    for (auto it = windows.all.begin(); it != windows.all.end();) {
      auto closing = it++;
      if (closing->second.closing) {
        use_window(closing->first);
        ui.window_closed(closing->second.options.role);
        windows.destroy(closing->first);
        layout_changed = true;
      }
    }
    use_window(windows.active);
    if (windows.all.empty() || !running)
      break;
    int hms = hosts.tick();
    auto &cur_ws = hosts.active();
    if (cur_ws.navigation) {
      auto n = *cur_ws.navigation;
      cur_ws.navigation.reset();
      try {
        cur_ws.open(n.buffer_id);
        cur_ws.focus = "editor";
        auto active = windows.all.find(windows.active);
        if (active == windows.all.end())
          active = windows.all.begin();
        auto &p = active->second.panes;
        p.navigated = true;
        p.selection_buffer = n.buffer_id;
        p.selection_start = n.cursor;
        p.selection_end = n.end;
        p.follow = true;
        SDL_RaiseWindow(active->second.handle.get());
      } catch (const Problem &err) {
        cur_ws.notice = err.what();
      }
      windows.invalidate();
    }
    if (layout_changed || count != windows.all.size()) {
      count = windows.all.size();
      ui.notify("on_windows");
      layout_changed = false;
      windows.invalidate();
    }
    float max_dpr = 1.0f;
    for (auto &[id, win] : windows.all)
      max_dpr = std::max(max_dpr, win_dpr(win.handle.get()));
    FontKey want_font{ui.code_font_family, ui.ui_font_family,
                      ui.chat_font_family, ui.base_font_px, ui.ui_font_px,
                      ui.chat_font_size, int(std::lround(max_dpr * 1000.f))};
    if (!font) {
      font = std::make_unique<Font>(ui.code_font_family, ui.base_font_px,
                                    ui.ui_font_family, ui.ui_font_px, max_dpr,
                                    ui.chat_font_family, ui.chat_font_size);
      cur_font_key = want_font;
      windows.invalidate();
    } else if (want_font != cur_font_key) {
      font->reconfigure(ui.code_font_family, ui.base_font_px, ui.ui_font_family,
                        ui.ui_font_px, max_dpr, ui.chat_font_family,
                        ui.chat_font_size);
      cur_font_key = want_font;
      windows.invalidate();
    }
    int delay = ui.tick_timers();
    if (hms >= 0)
      delay = delay < 0 ? hms : std::min(delay, hms);
    bool retry = false, done = o.frames > 0;
    for (auto &[id, win] : windows.all) {
      if (win.closing) {
        retry = true;
        continue;
      }
      if (win.dirty || (win.next_frame && SDL_GetTicksNS() >= win.next_frame) ||
          (o.frames && win.frames < o.frames)) {
        auto *target = win.handle.get();
        int w, h;
        SDL_GetWindowSizeInPixels(target, &w, &h);
        float scale = win_dpr(target);
        int vw = std::max(1, int(std::lround(w / scale)));
        int vh = std::max(1, int(std::lround(h / scale)));
        if (hosts.active_id() != "local" && !hosts.active().healthy())
          hosts.tick();
        font->begin_frame();
        Scene scene(vw, vh);
        use_window(id);
        win.panes.drives_size = windows.active == id;
        ui.draw(scene, *font, vw, vh);
        if (windows.active == id) {
          cursors.apply(ui.cursor_shape);
          auto &p = win.panes;
          auto &aws = p.ws();
          bool selected = p.selection_buffer == aws.buffer.buffer_id;
          EditorContext context{id,
                                aws.focus,
                                aws.buffer.buffer_id,
                                aws.screen.session_id,
                                selected ? p.selection_start : 0,
                                selected ? p.selection_end : 0};
          if (aws.last_context != context) {
            aws.request(context);
            aws.last_context = context;
          }
        }
        auto scaled = [scale](Rect &r) {
          r.x *= scale;
          r.y *= scale;
          r.w *= scale;
          r.h *= scale;
        };
        for (auto &q : scene.quads) {
          scaled(q.box);
          if (q.radius > 0)
            q.radius *= scale;
          q.shear *= scale;
          q.width *= scale;
        }
        for (auto &b : scene.batches)
          scaled(b.clip);
        for (auto &fx : scene.effects) {
          scaled(fx.area);
          scaled(fx.cursor);
        }
        if (!o.screenshot.empty() && o.frames > 0 &&
            win.frames + 1 == o.frames && windows.active == id) {
          windows.gfx->request_screenshot(o.screenshot);
        }
        bool presented = windows.gfx->present(id, scene, *font, &images);
        if (presented) {
          ++win.frames;
          if (o.frames)
            std::cout << "window=" << id << " presented=" << win.frames << "\n";
        }
        win.dirty =
            !presented && !(SDL_GetWindowFlags(target) & SDL_WINDOW_MINIMIZED);
        if (presented && win.post_click_redraw) {
          win.post_click_redraw = false;
          win.dirty = true;
        }
        if (scene.diagnostic != win.shader_error) {
          auto &aws = win.panes.ws();
          if (aws.notice == win.shader_error || !scene.diagnostic.empty())
            aws.notice = scene.diagnostic;
          win.shader_error = scene.diagnostic;
          win.dirty = true;
          if (!scene.diagnostic.empty())
            std::cerr << "GLSL: " << scene.diagnostic << "\n";
        }
        win.next_frame =
            scene.animate && presented ? SDL_GetTicksNS() + 16666667 : 0;
        retry |= win.dirty || win.closing;
      }
      if (win.space_chord.state ==
          DesktopWindow::SpaceChord::State::Nested) {
        const auto threshold_ns = ui.space_chord_threshold_ns();
        uint64_t now_ns = SDL_GetTicksNS();
        if (now_ns - win.space_chord.down_ns >= threshold_ns) {
          auto nk = win.space_chord.nested_key;
          win.space_chord.state = DesktopWindow::SpaceChord::State::Consumed;
          win.space_chord.swallow_nested_text =
              win.space_chord.nested_text.empty();
          win.space_chord.nested_text.clear();
          use_window(id);
          ui.event("space_chord", 0, 0, 0, SDL_GetScancodeName(nk.scancode),
                   nk.mod);
          win.dirty = true;
          retry = true;
        } else {
          int ms = std::max<int64_t>(
              1, (int64_t(win.space_chord.down_ns + threshold_ns) -
                  int64_t(now_ns) + 999999) /
                     1000000);
          delay = delay < 0 ? ms : std::min(ms, delay);
        }
      }
      if (win.next_frame) {
        int ms = std::max<int64_t>(
            0, (int64_t(win.next_frame) - int64_t(SDL_GetTicksNS()) + 999999) /
                   1000000);
        delay = delay < 0 ? ms : std::min(ms, delay);
      }
      done &= win.frames >= o.frames;
    }
    if (done && std::none_of(windows.all.begin(), windows.all.end(),
                            [](const auto &entry) { return entry.second.closing; }))
      return ui.error.empty() ? 0 : 1;
    if (count != windows.all.size())
      retry = true;
    SDL_Event e;
    if (o.frames || retry || delay >= 0) {
      if (SDL_WaitEventTimeout(&e, delay >= 0 ? std::min(delay, 16) : 16))
        dispatch(e);
    } else {
      if (!SDL_WaitEvent(&e))
        throw std::runtime_error(SDL_GetError());
      dispatch(e);
    }
    while (running && SDL_PollEvent(&e))
      dispatch(e);
    flush_wheels();
  }
  return 0;
}
} // namespace
#ifdef SIDE2_UNIFIED_BINARY
int side2_client_main(int argc, char **argv) {
#else
int main(int argc, char **argv) {
#endif
  if (argc == 2 && std::string_view(argv[1]) == "--help") {
    std::cout << "side2d ui launch --gui [--socket PATH] [--ui FILE] "
                 "[--font FAMILY_OR_PATH] [--scale FLOAT] "
                 "[--width W --height H] [--screenshot PATH] "
                 "[--hydrate-check | --smoke-frames N]\n";
    return 0;
  }
  try {
    return run(options(argc, argv));
  } catch (const std::exception &e) {
    std::cerr << "side2: " << e.what() << "\n";
    return 1;
  }
}
