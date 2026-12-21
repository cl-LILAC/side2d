#include <ghostty/vt.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

typedef struct Side2Vt {
    GhosttyTerminal vt;
    GhosttyRenderState render;
    GhosttyRenderStateRowIterator iter;
    GhosttyRenderStateRowCells row_cells;
    GhosttyKeyEncoder encoder;
    GhosttyKeyEvent event;
    uint16_t cols;
    uint16_t rows;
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

void side2_vt_free(Side2Vt *s) {
    if (!s) return;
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

int side2_vt_encode_key(
    Side2Vt *s,
    uint32_t key,
    uint8_t action,
    uint16_t mods,
    uint32_t unshifted_cp,
    const char *utf8,
    size_t utf8_len,
    uint8_t *out_buf,
    size_t out_cap,
    size_t *out_len)
{
    if (!s || !out_len) return -1;
    ghostty_key_encoder_setopt_from_terminal(s->encoder, s->vt);
    ghostty_key_event_set_key(s->event, (GhosttyKey)key);
    ghostty_key_event_set_action(s->event, (GhosttyKeyAction)action);
    ghostty_key_event_set_mods(s->event, mods);
    ghostty_key_event_set_consumed_mods(s->event, 0);
    ghostty_key_event_set_unshifted_codepoint(s->event, unshifted_cp);
    ghostty_key_event_set_utf8(s->event, utf8_len ? utf8 : NULL, utf8_len);
    size_t written = 0;
    GhosttyResult r = ghostty_key_encoder_encode(s->encoder, s->event, (char *)out_buf, out_cap, &written);
    *out_len = written;
    if (r == GHOSTTY_SUCCESS) return 0;
    if (r == GHOSTTY_OUT_OF_SPACE) return 1;
    return -1;
}
