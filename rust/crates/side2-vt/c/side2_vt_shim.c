#include <ghostty/vt.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

typedef void (*Side2BellCb)(void *ctx);
typedef void (*Side2NotifyCb)(void *ctx, const uint8_t *title, size_t title_len, const uint8_t *body, size_t body_len);
typedef void (*Side2SemanticPromptCb)(void *ctx, uint8_t kind, bool has_exit_code, int32_t exit_code);
typedef void (*Side2WritePtyCb)(void *ctx, const uint8_t *bytes, size_t len);
typedef void (*Side2RenderHoldCb)(void *ctx, bool held);

typedef struct Side2VtCallbacks {
    void *ctx;
    Side2BellCb bell;
    Side2NotifyCb notify;
    Side2SemanticPromptCb semantic_prompt;
    Side2WritePtyCb write_pty;
    Side2RenderHoldCb render_hold;
} Side2VtCallbacks;

typedef struct Side2Vt {
    GhosttyTerminal vt;
    GhosttyRenderState render;
    GhosttyRenderStateRowIterator iter;
    GhosttyRenderStateRowCells row_cells;
    GhosttyKeyEncoder encoder;
    GhosttyKeyEvent event;
    uint16_t cols;
    uint16_t rows;
    Side2VtCallbacks cbs;
} Side2Vt;

typedef struct Side2VtColor {
    uint8_t tag;
    uint8_t index;
    uint8_t r;
    uint8_t g;
    uint8_t b;
} Side2VtColor;

typedef void (*Side2CellCb)(
    void *ctx,
    uint32_t y,
    const uint32_t *grapheme,
    uint32_t grapheme_len,
    Side2VtColor fg,
    Side2VtColor bg,
    uint8_t attrs,
    uint8_t underline,
    uint8_t wide);

typedef struct Side2CaptureMeta {
    uint8_t dirty;
    uint8_t active_screen;
    uint16_t cursor_x;
    uint16_t cursor_y;
    uint8_t cursor_visible;
    uint8_t cursor_style;
} Side2CaptureMeta;

static Side2VtColor convert_color(GhosttyStyleColor c) {
    Side2VtColor out = {0, 0, 0, 0, 0};
    if (c.tag == GHOSTTY_STYLE_COLOR_RGB) {
        out.tag = 2;
        out.r = c.value.rgb.r;
        out.g = c.value.rgb.g;
        out.b = c.value.rgb.b;
    } else if (c.tag == GHOSTTY_STYLE_COLOR_PALETTE) {
        out.tag = 1;
        out.index = c.value.palette;
    }
    return out;
}

static void on_bell(GhosttyTerminal vt, void *ud) {
    (void)vt;
    Side2Vt *s = (Side2Vt *)ud;
    if (s && s->cbs.bell) s->cbs.bell(s->cbs.ctx);
}

static void on_notify(GhosttyTerminal vt, void *ud, const GhosttyTerminalDesktopNotification *e) {
    (void)vt;
    Side2Vt *s = (Side2Vt *)ud;
    if (s && s->cbs.notify && e) {
        s->cbs.notify(s->cbs.ctx, e->title.ptr, e->title.len, e->body.ptr, e->body.len);
    }
}

static void on_semantic_prompt(GhosttyTerminal vt, void *ud, const GhosttyTerminalSemanticPrompt *e) {
    (void)vt;
    Side2Vt *s = (Side2Vt *)ud;
    if (!s || !s->cbs.semantic_prompt || !e) return;
    uint8_t kind = 255;
    switch (e->kind) {
        case GHOSTTY_SEMANTIC_PROMPT_PROMPT_START: kind = 0; break;
        case GHOSTTY_SEMANTIC_PROMPT_INPUT_START:  kind = 1; break;
        case GHOSTTY_SEMANTIC_PROMPT_OUTPUT_START: kind = 2; break;
        case GHOSTTY_SEMANTIC_PROMPT_COMMAND_END:  kind = 3; break;
        default: return;
    }
    s->cbs.semantic_prompt(s->cbs.ctx, kind, e->has_exit_code, e->exit_code);
}

static void on_write_pty(GhosttyTerminal vt, void *ud, const uint8_t *b, size_t n) {
    (void)vt;
    Side2Vt *s = (Side2Vt *)ud;
    if (s && s->cbs.write_pty && b && n > 0) {
        s->cbs.write_pty(s->cbs.ctx, b, n);
    }
}

static void on_render_hold(GhosttyTerminal vt, void *ud, bool held) {
    (void)vt;
    Side2Vt *s = (Side2Vt *)ud;
    if (s && s->cbs.render_hold) {
        s->cbs.render_hold(s->cbs.ctx, held);
    }
}

Side2Vt *side2_vt_new(uint16_t cols, uint16_t rows) {
    Side2Vt *s = (Side2Vt *)calloc(1, sizeof(Side2Vt));
    if (!s) return NULL;
    s->cols = cols;
    s->rows = rows;
    if (ghostty_terminal_new(NULL, &s->vt, cols, rows) != GHOSTTY_SUCCESS) goto fail;
    if (ghostty_render_state_new(NULL, &s->render) != GHOSTTY_SUCCESS) goto fail;
    if (ghostty_render_state_row_iterator_new(NULL, &s->iter) != GHOSTTY_SUCCESS) goto fail;
    if (ghostty_render_state_row_cells_new(NULL, &s->row_cells) != GHOSTTY_SUCCESS) goto fail;
    if (ghostty_key_encoder_new(NULL, &s->encoder) != GHOSTTY_SUCCESS) goto fail;
    if (ghostty_key_event_new(NULL, &s->event) != GHOSTTY_SUCCESS) goto fail;
    if (ghostty_terminal_set(s->vt, GHOSTTY_TERMINAL_OPT_USERDATA, s) != GHOSTTY_SUCCESS) goto fail;
    if (ghostty_terminal_set(s->vt, GHOSTTY_TERMINAL_OPT_BELL, (const void *)on_bell) != GHOSTTY_SUCCESS) goto fail;
    if (ghostty_terminal_set(s->vt, GHOSTTY_TERMINAL_OPT_DESKTOP_NOTIFICATION, (const void *)on_notify) != GHOSTTY_SUCCESS) goto fail;
    if (ghostty_terminal_set(s->vt, GHOSTTY_TERMINAL_OPT_SEMANTIC_PROMPT, (const void *)on_semantic_prompt) != GHOSTTY_SUCCESS) goto fail;
    if (ghostty_terminal_set(s->vt, GHOSTTY_TERMINAL_OPT_WRITE_PTY, (const void *)on_write_pty) != GHOSTTY_SUCCESS) goto fail;
    if (ghostty_terminal_set(s->vt, GHOSTTY_TERMINAL_OPT_RENDER_HOLD, (const void *)on_render_hold) != GHOSTTY_SUCCESS) goto fail;
    return s;

fail:
    if (s->event) ghostty_key_event_free(s->event);
    if (s->encoder) ghostty_key_encoder_free(s->encoder);
    if (s->row_cells) ghostty_render_state_row_cells_free(s->row_cells);
    if (s->iter) ghostty_render_state_row_iterator_free(s->iter);
    if (s->render) ghostty_render_state_free(s->render);
    if (s->vt) ghostty_terminal_free(s->vt);
    free(s);
    return NULL;
}

void side2_vt_set_callbacks(Side2Vt *s, const Side2VtCallbacks *cbs) {
    if (!s) return;
    if (cbs) {
        s->cbs = *cbs;
    } else {
        memset(&s->cbs, 0, sizeof(s->cbs));
    }
}

void side2_vt_free(Side2Vt *s) {
    if (!s) return;
    memset(&s->cbs, 0, sizeof(s->cbs));
    ghostty_key_event_free(s->event);
    ghostty_key_encoder_free(s->encoder);
    ghostty_render_state_row_cells_free(s->row_cells);
    ghostty_render_state_row_iterator_free(s->iter);
    ghostty_render_state_free(s->render);
    ghostty_terminal_free(s->vt);
    free(s);
}

void side2_vt_write(Side2Vt *s, const uint8_t *bytes, size_t len) {
    if (!s || !bytes || len == 0) return;
    ghostty_terminal_vt_write(s->vt, bytes, len);
}

void side2_vt_release_render_hold(Side2Vt *s) {
    if (!s) return;
    GhosttyTerminalModeConfig mode = {0};
    mode.mode = GHOSTTY_MODE_SYNC_OUTPUT;
    mode.value = false;
    (void)ghostty_terminal_set(s->vt, GHOSTTY_TERMINAL_OPT_MODE, &mode);
}

bool side2_vt_bracketed_paste_enabled(Side2Vt *s) {
    if (!s) return false;
    GhosttyTerminalModeConfig mode = {0};
    mode.mode = GHOSTTY_MODE_BRACKETED_PASTE;
    if (ghostty_terminal_get(s->vt, GHOSTTY_TERMINAL_DATA_MODE, &mode) != GHOSTTY_SUCCESS)
        return false;
    return mode.value;
}

int side2_vt_resize(Side2Vt *s, uint16_t cols, uint16_t rows, uint16_t cell_w_px, uint16_t cell_h_px) {
    if (!s) return -1;
    GhosttyResult r = ghostty_terminal_resize(s->vt, cols, rows, cell_w_px, cell_h_px);
    if (r == GHOSTTY_SUCCESS) {
        s->cols = cols;
        s->rows = rows;
        return 0;
    }
    return (int)r;
}

uint8_t side2_vt_active_screen(Side2Vt *s) {
    if (!s) return 0;
    GhosttyTerminalScreen active = GHOSTTY_TERMINAL_SCREEN_PRIMARY;
    (void)ghostty_terminal_get(s->vt, GHOSTTY_TERMINAL_DATA_ACTIVE_SCREEN, &active);
    return (uint8_t)active;
}

void *side2_vt_track_cursor_anchor(Side2Vt *s, uint8_t *screen_out) {
    if (!s) return NULL;
    uint16_t y = 0;
    GhosttyTerminalScreen screen = GHOSTTY_TERMINAL_SCREEN_PRIMARY;
    if (ghostty_terminal_get(s->vt, GHOSTTY_TERMINAL_DATA_CURSOR_Y, &y) != GHOSTTY_SUCCESS)
        return NULL;
    if (ghostty_terminal_get(s->vt, GHOSTTY_TERMINAL_DATA_ACTIVE_SCREEN, &screen) != GHOSTTY_SUCCESS)
        return NULL;
    GhosttyPoint pt = {0};
    pt.tag = GHOSTTY_POINT_TAG_ACTIVE;
    pt.value.coordinate.x = 0;
    pt.value.coordinate.y = y;
    GhosttyTrackedGridRef ref = NULL;
    if (ghostty_terminal_grid_ref_track(s->vt, pt, &ref) != GHOSTTY_SUCCESS)
        return NULL;
    if (screen_out) *screen_out = (uint8_t)screen;
    return (void *)ref;
}

void side2_vt_anchor_free(void *anchor) {
    if (anchor) {
        ghostty_tracked_grid_ref_free((GhosttyTrackedGridRef)anchor);
    }
}

int32_t side2_vt_anchor_active_y(void *anchor) {
    if (!anchor) return -1;
    GhosttyPointCoordinate pt = {0};
    if (ghostty_tracked_grid_ref_point((GhosttyTrackedGridRef)anchor, GHOSTTY_POINT_TAG_ACTIVE, &pt) == GHOSTTY_SUCCESS)
        return (int32_t)pt.y;
    return -1;
}

size_t side2_vt_scrollback_rows(Side2Vt *s) {
    if (!s) return 0;
    size_t n = 0;
    if (ghostty_terminal_get(s->vt, GHOSTTY_TERMINAL_DATA_SCROLLBACK_ROWS, &n) != GHOSTTY_SUCCESS)
        return 0;
    return n;
}

int side2_vt_read_history_row(Side2Vt *s, uint32_t y, Side2CellCb cb, void *ctx) {
    if (!s || !cb) return -1;
    uint32_t small_buf[16];
    for (uint16_t x = 0; x < s->cols; ++x) {
        GhosttyGridRef ref = GHOSTTY_INIT_SIZED(GhosttyGridRef);
        GhosttyPoint pt = {0};
        pt.tag = GHOSTTY_POINT_TAG_HISTORY;
        pt.value.coordinate.x = x;
        pt.value.coordinate.y = y;
        if (ghostty_terminal_grid_ref(s->vt, pt, &ref) != GHOSTTY_SUCCESS) return -1;
        GhosttyCell raw = 0;
        if (ghostty_grid_ref_cell(&ref, &raw) != GHOSTTY_SUCCESS) return -1;
        GhosttyCellWide wide = 0;
        if (ghostty_cell_get(raw, GHOSTTY_CELL_DATA_WIDE, &wide) != GHOSTTY_SUCCESS) return -1;
        GhosttyStyle style = GHOSTTY_INIT_SIZED(GhosttyStyle);
        if (ghostty_grid_ref_style(&ref, &style) != GHOSTTY_SUCCESS) return -1;
        Side2VtColor fg = convert_color(style.fg_color);
        Side2VtColor bg = convert_color(style.bg_color);
        GhosttyCellContentTag content = 0;
        if (ghostty_cell_get(raw, GHOSTTY_CELL_DATA_CONTENT_TAG, &content) != GHOSTTY_SUCCESS) return -1;
        if (content == GHOSTTY_CELL_CONTENT_BG_COLOR_PALETTE) {
            GhosttyColorPaletteIndex idx = 0;
            if (ghostty_cell_get(raw, GHOSTTY_CELL_DATA_COLOR_PALETTE, &idx) != GHOSTTY_SUCCESS) return -1;
            bg = (Side2VtColor){1, idx, 0, 0, 0};
        } else if (content == GHOSTTY_CELL_CONTENT_BG_COLOR_RGB) {
            GhosttyColorRgb rgb = {0, 0, 0};
            if (ghostty_cell_get(raw, GHOSTTY_CELL_DATA_COLOR_RGB, &rgb) != GHOSTTY_SUCCESS) return -1;
            bg = (Side2VtColor){2, 0, rgb.r, rgb.g, rgb.b};
        }
        uint8_t attrs = (style.bold ? 1 : 0)
                      | (style.italic ? 2 : 0)
                      | (style.inverse ? 4 : 0)
                      | (style.strikethrough ? 8 : 0)
                      | (style.faint ? 16 : 0);
        size_t count = 0;
        uint32_t *gptr = small_buf;
        uint32_t *heap_buf = NULL;
        GhosttyResult res = ghostty_grid_ref_graphemes(&ref, small_buf, 16, &count);
        if (res == GHOSTTY_OUT_OF_SPACE) {
            heap_buf = (uint32_t *)malloc(count * sizeof(uint32_t));
            if (!heap_buf) return -1;
            gptr = heap_buf;
            if (ghostty_grid_ref_graphemes(&ref, heap_buf, count, &count) != GHOSTTY_SUCCESS) {
                free(heap_buf);
                return -1;
            }
        } else if (res != GHOSTTY_SUCCESS) {
            return -1;
        }
        cb(ctx, y, count ? gptr : NULL, (uint32_t)count, fg, bg, attrs, (uint8_t)style.underline, (uint8_t)wide);
        free(heap_buf);
    }
    return 0;
}

static int emit_row(Side2Vt *s, uint32_t y, Side2CellCb cb, void *ctx) {
    if (ghostty_render_state_row_get(s->iter, GHOSTTY_RENDER_STATE_ROW_DATA_CELLS, &s->row_cells) != GHOSTTY_SUCCESS)
        return -1;

    uint32_t small_buf[16];
    while (ghostty_render_state_row_cells_next(s->row_cells)) {
        GhosttyCell raw = 0;
        if (ghostty_render_state_row_cells_get(s->row_cells, GHOSTTY_RENDER_STATE_ROW_CELLS_DATA_RAW, &raw) != GHOSTTY_SUCCESS)
            return -1;
        GhosttyCellWide wide = 0;
        if (ghostty_cell_get(raw, GHOSTTY_CELL_DATA_WIDE, &wide) != GHOSTTY_SUCCESS)
            return -1;

        Side2VtColor fg = {0, 0, 0, 0, 0};
        Side2VtColor bg = {0, 0, 0, 0, 0};
        uint8_t attrs = 0;
        uint8_t underline = 0;
        bool has_styling = false;
        if (ghostty_render_state_row_cells_get(s->row_cells, GHOSTTY_RENDER_STATE_ROW_CELLS_DATA_HAS_STYLING, &has_styling) != GHOSTTY_SUCCESS)
            return -1;
        if (has_styling) {
            GhosttyStyle style = GHOSTTY_INIT_SIZED(GhosttyStyle);
            if (ghostty_render_state_row_cells_get(s->row_cells, GHOSTTY_RENDER_STATE_ROW_CELLS_DATA_STYLE, &style) != GHOSTTY_SUCCESS)
                return -1;
            fg = convert_color(style.fg_color);
            bg = convert_color(style.bg_color);
            underline = (uint8_t)style.underline;
            attrs = (style.bold ? 1 : 0)
                  | (style.italic ? 2 : 0)
                  | (style.inverse ? 4 : 0)
                  | (style.strikethrough ? 8 : 0)
                  | (style.faint ? 16 : 0);
        }

        GhosttyCellContentTag content = 0;
        if (ghostty_cell_get(raw, GHOSTTY_CELL_DATA_CONTENT_TAG, &content) != GHOSTTY_SUCCESS)
            return -1;
        if (content == GHOSTTY_CELL_CONTENT_BG_COLOR_PALETTE) {
            GhosttyColorPaletteIndex idx = 0;
            if (ghostty_cell_get(raw, GHOSTTY_CELL_DATA_COLOR_PALETTE, &idx) != GHOSTTY_SUCCESS)
                return -1;
            bg = (Side2VtColor){1, idx, 0, 0, 0};
        } else if (content == GHOSTTY_CELL_CONTENT_BG_COLOR_RGB) {
            GhosttyColorRgb rgb = {0, 0, 0};
            if (ghostty_cell_get(raw, GHOSTTY_CELL_DATA_COLOR_RGB, &rgb) != GHOSTTY_SUCCESS)
                return -1;
            bg = (Side2VtColor){2, 0, rgb.r, rgb.g, rgb.b};
        }

        uint32_t glen = 0;
        if (ghostty_render_state_row_cells_get(s->row_cells, GHOSTTY_RENDER_STATE_ROW_CELLS_DATA_GRAPHEMES_LEN, &glen) != GHOSTTY_SUCCESS)
            return -1;
        uint32_t *gptr = small_buf;
        uint32_t *heap_buf = NULL;
        if (glen > 0) {
            if (glen > 16) {
                heap_buf = (uint32_t *)malloc((size_t)glen * sizeof(uint32_t));
                if (!heap_buf) return -1;
                gptr = heap_buf;
            }
            if (ghostty_render_state_row_cells_get(s->row_cells, GHOSTTY_RENDER_STATE_ROW_CELLS_DATA_GRAPHEMES_BUF, gptr) != GHOSTTY_SUCCESS) {
                free(heap_buf);
                return -1;
            }
        }
        cb(ctx, y, glen ? gptr : NULL, glen, fg, bg, attrs, underline, (uint8_t)wide);
        free(heap_buf);
    }
    return 0;
}

int side2_vt_capture(Side2Vt *s, bool full_override, Side2CaptureMeta *meta_out, Side2CellCb cb, void *ctx) {
    if (!s || !meta_out) return -1;
    if (ghostty_render_state_update(s->render, s->vt) != GHOSTTY_SUCCESS) return -1;

    GhosttyRenderStateDirty dirty = GHOSTTY_RENDER_STATE_DIRTY_FALSE;
    if (ghostty_render_state_get(s->render, GHOSTTY_RENDER_STATE_DATA_DIRTY, &dirty) != GHOSTTY_SUCCESS) return -1;

    GhosttyRenderStateCursor cur = GHOSTTY_INIT_SIZED(GhosttyRenderStateCursor);
    if (ghostty_render_state_get(s->render, GHOSTTY_RENDER_STATE_DATA_CURSOR, &cur) != GHOSTTY_SUCCESS) return -1;

    GhosttyTerminalScreen active = GHOSTTY_TERMINAL_SCREEN_PRIMARY;
    if (ghostty_terminal_get(s->vt, GHOSTTY_TERMINAL_DATA_ACTIVE_SCREEN, &active) != GHOSTTY_SUCCESS) return -1;

    meta_out->dirty = (uint8_t)dirty;
    meta_out->active_screen = (uint8_t)active;
    meta_out->cursor_x = cur.viewport_x;
    meta_out->cursor_y = cur.viewport_y;
    meta_out->cursor_visible = (cur.visible && cur.viewport_has_value) ? 1 : 0;
    meta_out->cursor_style = (uint8_t)cur.visual_style;

    bool full = full_override || (dirty == GHOSTTY_RENDER_STATE_DIRTY_FULL);
    if (ghostty_render_state_get(s->render, GHOSTTY_RENDER_STATE_DATA_ROW_ITERATOR, &s->iter) != GHOSTTY_SUCCESS)
        return -1;

    if (full) {
        uint16_t y = 0;
        while (ghostty_render_state_row_iterator_next(s->iter)) {
            if (y >= s->rows) break;
            if (emit_row(s, y, cb, ctx) != 0) return -1;
            ++y;
        }
    } else if (dirty != GHOSTTY_RENDER_STATE_DIRTY_FALSE) {
        uint16_t y = 0;
        while (ghostty_render_state_row_iterator_next_dirty(s->iter, &y)) {
            if (y >= s->rows) continue;
            if (emit_row(s, y, cb, ctx) != 0) return -1;
        }
    }

    if (ghostty_render_state_clean(s->render) != GHOSTTY_SUCCESS) return -1;
    return 0;
}

typedef struct PasteSlice {
    const uint8_t *ptr;
    size_t len;
} PasteSlice;

static bool paste_reader(void *ud, GhosttyString mime, GhosttyWriter writer) {
    (void)mime;
    PasteSlice *ps = (PasteSlice *)ud;
    if (!ps || ps->len == 0) return true;
    return writer.write(writer.userdata, ps->ptr, ps->len);
}

int side2_vt_paste(Side2Vt *s, const uint8_t *utf8, size_t len) {
    if (!s || !utf8 || len == 0) return 0;
    GhosttyString mime = { (const uint8_t *)"text/plain", 10 };
    PasteSlice slice = { utf8, len };
    GhosttyPaste gp = GHOSTTY_INIT_SIZED(GhosttyPaste);
    gp.location = GHOSTTY_CLIPBOARD_LOCATION_STANDARD;
    gp.source = GHOSTTY_PASTE_SOURCE_TEXT;
    gp.mimes = &mime;
    gp.mimes_len = 1;
    gp.reader.read = paste_reader;
    gp.reader.userdata = &slice;
    gp.allow_unsafe = true;
    bool written = false;
    GhosttyResult r = ghostty_terminal_paste(s->vt, &gp, &written);
    return (r == GHOSTTY_SUCCESS) ? 0 : (int)r;
}

int side2_vt_encode_key(
    Side2Vt *s,
    uint32_t key,
    uint8_t action,
    uint16_t mods,
    const char *utf8,
    size_t utf8_len,
    uint8_t *out_buf,
    size_t out_cap,
    size_t *out_len)
{
    if (!s || !out_len) return -1;
    if (key > (uint32_t)GHOSTTY_KEY_PASTE || action > 2) return -2;

    uint32_t unshifted = 0;
    if (utf8 && utf8_len > 0) {
        unsigned char c0 = (unsigned char)utf8[0];
        if (c0 < 0x80) {
            unshifted = (c0 >= 'A' && c0 <= 'Z') ? (uint32_t)(c0 - 'A' + 'a') : (uint32_t)c0;
        } else if ((c0 & 0xE0) == 0xC0 && utf8_len >= 2) {
            unshifted = ((uint32_t)(c0 & 0x1F) << 6) | ((uint32_t)((unsigned char)utf8[1] & 0x3F));
        } else if ((c0 & 0xF0) == 0xE0 && utf8_len >= 3) {
            unshifted = ((uint32_t)(c0 & 0x0F) << 12)
                      | ((uint32_t)((unsigned char)utf8[1] & 0x3F) << 6)
                      | ((uint32_t)((unsigned char)utf8[2] & 0x3F));
        } else if ((c0 & 0xF8) == 0xF0 && utf8_len >= 4) {
            unshifted = ((uint32_t)(c0 & 0x07) << 18)
                      | ((uint32_t)((unsigned char)utf8[1] & 0x3F) << 12)
                      | ((uint32_t)((unsigned char)utf8[2] & 0x3F) << 6)
                      | ((uint32_t)((unsigned char)utf8[3] & 0x3F));
        }
    } else if (key >= (uint32_t)GHOSTTY_KEY_A && key <= (uint32_t)GHOSTTY_KEY_Z) {
        unshifted = (uint32_t)('a' + (key - (uint32_t)GHOSTTY_KEY_A));
    }

    bool suppress_text = (mods & (GHOSTTY_MODS_CTRL | GHOSTTY_MODS_SUPER)) != 0;

    ghostty_key_encoder_setopt_from_terminal(s->encoder, s->vt);
    ghostty_key_event_set_key(s->event, (GhosttyKey)key);
    ghostty_key_event_set_action(s->event, (GhosttyKeyAction)action);
    ghostty_key_event_set_mods(s->event, mods);
    ghostty_key_event_set_consumed_mods(s->event, 0);
    ghostty_key_event_set_unshifted_codepoint(s->event, unshifted);
    ghostty_key_event_set_utf8(s->event, (suppress_text || utf8_len == 0) ? NULL : utf8, suppress_text ? 0 : utf8_len);

    size_t written = 0;
    GhosttyResult r = ghostty_key_encoder_encode(s->encoder, s->event, (char *)out_buf, out_cap, &written);
    *out_len = written;
    if (r == GHOSTTY_SUCCESS) return 0;
    if (r == GHOSTTY_OUT_OF_SPACE) return 1;
    return -1;
}
