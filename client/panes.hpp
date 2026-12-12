#pragma once
#include "client/gfx/font.hpp"
#include "client/workspace.hpp"
#include <set>
struct SDL_KeyboardEvent;
namespace side2::ui {
std::string cell_text(const Cell &);
// The same clipped grid drives terminal painting, hit testing and copying.
// Rows borrow the current frame and scroll cache for the duration of an operation.
class TerminalGrid {
  Rect box;
  float cell, line;
  std::span<const Row> history, screen;

public:
  int cols;
  TerminalGrid(const TerminalFrame &t, std::span<const Row> scrollback, Rect bounds,
               float cell_width, float line_height)
      : box(bounds), cell(std::max(1.f, cell_width)), line(std::max(1.f, line_height)),
        cols(std::clamp(int(std::ceil(box.w / cell)), 0, int(t.cols))) {
    float height = std::max(0.f, box.h) / line;
    int budget = std::max<int>(t.rows, int(height)); // frame can lag a resize
    size_t visible = std::min(budget, int(std::ceil(height)));
    history = scrollback.first(std::min(scrollback.size(), visible));
    screen = std::span(t.changed).first(std::min(t.changed.size(), visible - history.size()));
  }
  int size() const { return int(history.size() + screen.size()); }
  const Row &operator[](size_t i) const {
    return i < history.size() ? history[i] : screen[i - history.size()];
  }
  std::pair<int, int> cell_at(float x, float y) const {
    return {std::clamp(int((x - box.x) / cell), 0, std::max(0, cols - 1)),
            std::clamp(int((y - box.y) / line), 0, std::max(0, size() - 1))};
  }
};

struct MountedView {
  PaneKind kind{PaneKind::Terminal};
  SessionId session_id;
  BufferId buffer_id;
  Rect box;
  float gutter{}; // editor line-number gutter width inside `box`
  BufferRev revision{};
  int left_px{};
  std::vector<uint32_t> rows; // Physical line for each painted screen row.
};
struct EditorFolds {
  BufferRev revision{};
  std::string path;
  bool loaded{};
  std::vector<size_t> starts;
  std::map<uint32_t, FoldRange> ranges;
  std::set<uint32_t> closed;
  std::optional<std::string>
      folded_text; // Only retained while there are closed headers.
  std::vector<uint32_t> visible;
  std::optional<uint32_t> passive_top;
  double wheel_remainder{};
  uint32_t line_at(size_t offset) const;
  int row_at(uint32_t line) const;
  void project();
};
struct Panes {
  Workspace *ws_ptr;
  explicit Panes(Workspace &w) : ws_ptr(&w) {}
  Workspace &ws() { return *ws_ptr; }
  const Workspace &ws() const { return *ws_ptr; }
  void rebind(Workspace &w) {
    ws_ptr = &w;
    mounted.clear();
    editor_box = terminal_box = {};
    highlight_cache.clear();
    fold_cache.clear();
    selection_buffer = {};
    selection_start = selection_end = 0;
    dragging_editor = dragging_terminal = false;
    term_sel_valid = false;
    last_drawn_buffer = {};
    navigated = false;
  }
  Rect editor_box, terminal_box;
  // Editor line-number gutter: shared by every window, toggled from Lua via
  // side2.editor.line_numbers(bool) / `:set number` / `:ln`.
  static inline bool line_numbers = true;
  float editor_gutter{};
  std::vector<MountedView> mounted;
  int editor_top{}, editor_left{};
  struct CachedHighlights {
    BufferHighlights data;
    int top{-1}, count{};
  };
  std::map<BufferId, CachedHighlights> highlight_cache;
  bool drives_size = true;
  bool follow = true, save_prompt{};
  std::string filename;
  BufferId selection_buffer{};
  size_t selection_start{}, selection_end{};
  size_t drag_anchor{};
  bool dragging_editor{}, dragging_terminal{};
  SessionId term_sel_session{};
  Rect drag_term_box{};
  float term_cell_width{1}, term_line_height{1};
  TerminalGrid selection_grid() const;
  int term_sel_ax{}, term_sel_ay{}, term_sel_bx{}, term_sel_by{};
  bool term_sel_valid{};
  // A navigation request can land between two draws of the modal keymap.
  // Only retain a previous buffer's selection when navigating to it explicitly.
  BufferId last_drawn_buffer{};
  bool navigated{};
  std::map<BufferId, EditorFolds> fold_cache;
  EditorFolds &folds_for(const BufferSnapshot &);
  void reveal_cursor();
  bool fold_toggle(std::optional<uint32_t> line,
                   std::optional<bool> close = {});
  void fold_all(bool close);
  void finish_fold_change(EditorFolds &);
  size_t fold_motion(size_t from, size_t to);
  size_t vertical_motion(size_t pos, bool down);
  size_t drag_view{};
  void editor(Scene &, Font &, Rect, BufferId id = {});
  void terminal(Scene &, Font &, Rect, SessionId id = {},
                std::optional<bool> allow_resize = std::nullopt);
  bool pointer_down(float x, float y, int clicks, Font &);
  bool pointer_move(float x, float y, Font &);
  void pointer_up();
  bool copy_selection();
  bool cut_selection();
  bool select_all();
  bool paste_clipboard();
  void text(std::string_view);
  void key(const SDL_KeyboardEvent &);
  void wheel(float x, float y, double lines);
};
} // namespace side2::ui
