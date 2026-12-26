#include <ghostty/vt.h>
#include <pty.h>
#include <termios.h>
#include <unistd.h>

#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <string_view>
#include <vector>

static void check(bool value, const char *message) {
    if (!value) {
        std::fprintf(stderr, "FAIL: %s\n", message);
        std::exit(1);
    }
}
#define OK(call) check((call) == GHOSTTY_SUCCESS, #call)

struct Terminal {
    GhosttyTerminal vt{};
    int master{}, slave{};

    Terminal() {
        winsize size{.ws_row = 4, .ws_col = 20};
        check(openpty(&master, &slave, nullptr, nullptr, &size) == 0, "openpty");
        termios mode{};
        check(tcgetattr(slave, &mode) == 0, "tcgetattr");
        cfmakeraw(&mode);
        check(tcsetattr(slave, TCSANOW, &mode) == 0, "tcsetattr");
        OK(ghostty_terminal_new(nullptr, &vt, 20, 4));
    }
    ~Terminal() {
        ghostty_terminal_free(vt);
        close(slave);
        close(master);
    }
    void emit(std::string_view bytes) {
        // Fixtures fit in a PTY buffer. Small reads also exercise split UTF-8 and OSC.
        size_t written = 0;
        while (written < bytes.size()) {
            ssize_t n = write(slave, bytes.data() + written, bytes.size() - written);
            if (n < 0 && errno == EINTR) continue;
            check(n > 0, "PTY slave write");
            written += n;
        }
        size_t read_bytes = 0;
        uint8_t buf[3];
        while (read_bytes < written) {
            ssize_t n = read(master, buf, sizeof buf);
            if (n < 0 && errno == EINTR) continue;
            check(n > 0, "PTY master read");
            ghostty_terminal_vt_write(vt, buf, n);
            read_bytes += n;
        }
    }
    GhosttyGridRef ref(uint16_t x, uint32_t y, GhosttyPointTag tag = GHOSTTY_POINT_TAG_ACTIVE) {
        GhosttyGridRef r = GHOSTTY_INIT_SIZED(GhosttyGridRef);
        GhosttyPoint point{.tag = tag, .value = {.coordinate = {x, y}}};
        OK(ghostty_terminal_grid_ref(vt, point, &r));
        return r;
    }
    template<class T> T cell(uint16_t x, uint32_t y, GhosttyCellData field,
                             GhosttyPointTag tag = GHOSTTY_POINT_TAG_ACTIVE) {
        auto r = ref(x, y, tag);
        GhosttyCell c{};
        OK(ghostty_grid_ref_cell(&r, &c));
        T value{};
        OK(ghostty_cell_get(c, field, &value));
        return value;
    }
};

static void styles() {
    Terminal t;
    t.emit("\033[1;3;4;7;38;2;19;71;127;48;5;202mé界");
    auto r = t.ref(0, 0);
    GhosttyStyle s = GHOSTTY_INIT_SIZED(GhosttyStyle);
    OK(ghostty_grid_ref_style(&r, &s));
    check(s.bold && s.italic && s.inverse && s.underline == GHOSTTY_SGR_UNDERLINE_SINGLE, "SGR flags");
    auto fg = s.fg_color;
    check(fg.tag == GHOSTTY_STYLE_COLOR_RGB && fg.value.rgb.r == 19 &&
          fg.value.rgb.g == 71 && fg.value.rgb.b == 127, "RGB foreground");
    check(s.bg_color.tag == GHOSTTY_STYLE_COLOR_PALETTE && s.bg_color.value.palette == 202, "indexed background");
    check(t.cell<uint32_t>(0, 0, GHOSTTY_CELL_DATA_CODEPOINT) == U'é', "multibyte cell");
    check(t.cell<uint32_t>(1, 0, GHOSTTY_CELL_DATA_CODEPOINT) == U'界', "CJK cell");
    check(t.cell<GhosttyCellWide>(1, 0, GHOSTTY_CELL_DATA_WIDE) == GHOSTTY_CELL_WIDE_WIDE &&
          t.cell<GhosttyCellWide>(2, 0, GHOSTTY_CELL_DATA_WIDE) == GHOSTTY_CELL_WIDE_SPACER_TAIL, "wide cell pair");
    std::puts("PASS SGR, RGB, indexed palette, UTF-8 and wide cells");
}

static void damage() {
    Terminal t;
    GhosttyRenderState state{};
    GhosttyRenderStateRowIterator rows{};
    OK(ghostty_render_state_new(nullptr, &state));
    OK(ghostty_render_state_row_iterator_new(nullptr, &rows));
    auto refresh = [&] {
        OK(ghostty_render_state_update(state, t.vt));
        GhosttyRenderStateDirty dirty{};
        OK(ghostty_render_state_get(state, GHOSTTY_RENDER_STATE_DATA_DIRTY, &dirty));
        return dirty;
    };
    t.emit("P\033[2;4H");
    check(refresh() == GHOSTTY_RENDER_STATE_DIRTY_FULL, "first frame");
    OK(ghostty_render_state_clean(state));
    check(refresh() == GHOSTTY_RENDER_STATE_DIRTY_FALSE, "idle frame");
    t.emit("X");
    check(refresh() == GHOSTTY_RENDER_STATE_DIRTY_PARTIAL, "partial edit");
    OK(ghostty_render_state_get(state, GHOSTTY_RENDER_STATE_DATA_ROW_ITERATOR, &rows));
    uint16_t y{};
    check(ghostty_render_state_row_iterator_next_dirty(rows, &y) && y == 1, "edited row");
    check(!ghostty_render_state_row_iterator_next_dirty(rows, &y), "only edited row");
    GhosttyRenderStateCursor cursor = GHOSTTY_INIT_SIZED(GhosttyRenderStateCursor);
    OK(ghostty_render_state_get(state, GHOSTTY_RENDER_STATE_DATA_CURSOR, &cursor));
    check(cursor.viewport_has_value && cursor.viewport_x == 4 && cursor.viewport_y == 1, "cursor after edit");
    OK(ghostty_render_state_clean(state));
    t.emit("\033[?1049h\033[HA");
    GhosttyTerminalScreen screen{};
    OK(ghostty_terminal_get(t.vt, GHOSTTY_TERMINAL_DATA_ACTIVE_SCREEN, &screen));
    check(screen == GHOSTTY_TERMINAL_SCREEN_ALTERNATE && t.cell<uint32_t>(0, 0, GHOSTTY_CELL_DATA_CODEPOINT) == 'A', "alternate active");
    check(refresh() == GHOSTTY_RENDER_STATE_DIRTY_FULL, "alternate damage");
    t.emit("\033[?1049l");
    OK(ghostty_terminal_get(t.vt, GHOSTTY_TERMINAL_DATA_ACTIVE_SCREEN, &screen));
    check(screen == GHOSTTY_TERMINAL_SCREEN_PRIMARY && t.cell<uint32_t>(0, 0, GHOSTTY_CELL_DATA_CODEPOINT) == 'P' &&
          t.cell<uint32_t>(3, 1, GHOSTTY_CELL_DATA_CODEPOINT) == 'X', "restored primary");
    ghostty_render_state_row_iterator_free(rows);
    ghostty_render_state_free(state);
    std::puts("PASS damage, cursor, alternate screen and primary restoration");
}

static void history() {
    Terminal t;
    t.emit("0\r\n1\r\n2\r\n3\r\n4\r\n5\r\n6");
    size_t count{};
    OK(ghostty_terminal_get(t.vt, GHOSTTY_TERMINAL_DATA_SCROLLBACK_ROWS, &count));
    check(count == 3, "three history rows");
    for (uint32_t y = 0; y < count; ++y)
        check(t.cell<uint32_t>(0, y, GHOSTTY_CELL_DATA_CODEPOINT, GHOSTTY_POINT_TAG_HISTORY) == '0' + y, "historical row");
    check(t.cell<uint32_t>(0, 0, GHOSTTY_CELL_DATA_CODEPOINT) == '3', "first active row");
    std::puts("PASS scrollback length and history reads");
}

struct Events {
    std::vector<GhosttySemanticPromptKind> kinds;
    int bells{}, notifications{};
    bool exit_zero{};
    std::string body;
};
static void bell(GhosttyTerminal, void *ctx) { ++static_cast<Events*>(ctx)->bells; }
static void semantic(GhosttyTerminal, void *ctx, const GhosttyTerminalSemanticPrompt *ev) {
    auto &events = *static_cast<Events*>(ctx);
    events.kinds.push_back(ev->kind);
    if (ev->kind == GHOSTTY_SEMANTIC_PROMPT_COMMAND_END)
        events.exit_zero = ev->has_exit_code && ev->exit_code == 0;
}
static void notify(GhosttyTerminal, void *ctx, const GhosttyTerminalDesktopNotification *ev) {
    auto &events = *static_cast<Events*>(ctx);
    ++events.notifications;
    events.body.assign(reinterpret_cast<const char*>(ev->body.ptr), ev->body.len);
}
static void signals() {
    Events events;
    Terminal t;
    OK(ghostty_terminal_set(t.vt, GHOSTTY_TERMINAL_OPT_USERDATA, &events));
    OK(ghostty_terminal_set(t.vt, GHOSTTY_TERMINAL_OPT_SEMANTIC_PROMPT, reinterpret_cast<const void*>(semantic)));
    OK(ghostty_terminal_set(t.vt, GHOSTTY_TERMINAL_OPT_DESKTOP_NOTIFICATION, reinterpret_cast<const void*>(notify)));
    OK(ghostty_terminal_set(t.vt, GHOSTTY_TERMINAL_OPT_BELL, reinterpret_cast<const void*>(bell)));
    t.emit("\033]133;A\a$ \033]133;B\aecho\033]133;C\aok\033]133;D;0\a\033]9;test notification\a\a");
    std::vector<GhosttySemanticPromptKind> expected{GHOSTTY_SEMANTIC_PROMPT_PROMPT_START,
        GHOSTTY_SEMANTIC_PROMPT_INPUT_START, GHOSTTY_SEMANTIC_PROMPT_OUTPUT_START, GHOSTTY_SEMANTIC_PROMPT_COMMAND_END};
    check(events.kinds == expected && events.exit_zero, "OSC 133 A/B/C/D;0");
    check(events.notifications == 1 && events.body == "test notification", "OSC 9 body");
    check(events.bells == 1, "one standalone bell, OSC terminators excluded");
    std::puts("PASS OSC 133 A/B/C/D;0, OSC 9 and BEL callbacks");
}

int main() {
    styles();
    damage();
    history();
    signals();
}
