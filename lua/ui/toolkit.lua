local d = side2.draw
local ui = side2.ui

local T = {}

local DEFAULT_THEME = {
    rail_bg      = 0x0d1116ff,
    sidebar_bg   = 0x11161cff,
    header_bg    = 0x141a21ff,
    editor_bg    = 0x171c22ff,
    terminal_bg  = 0x0f1419ff,
    panel_bg     = 0x1c232bff,
    panel_border = 0x32404aff,
    border_hi    = 0x3b4d5aff,
    hover_bg     = 0x222c35ff,
    active_bg    = 0x263440ff,
    input_bg     = 0x10151bff,
    footer_bg    = 0x161d24ff,
    divider      = 0x29333cff,
    accent       = 0x94dec3ff,
    accent_dim   = 0x2c4b44ff,
    attention    = 0xf2a65aff,
    unread       = 0x6ab7ffff,
    running      = 0x77d69aff,
    exited       = 0xd87676ff,
    recoverable  = 0xc39bfaff,
    ink          = 0xe5ecf0ff,
    text         = 0xe5ecf0ff,
    muted        = 0x8c9ca8ff,
    dim          = 0x5d6d7aff,
    shadow       = 0x00000088,
    overlay      = 0x060a0ecc, -- modal backdrop
    row_alt      = 0x131921ff, -- zebra rows
    selection    = 0x39546bff, -- text-box / list selection
    scrollbar    = 0x62738288,
    chip_bg      = 0x1a222cff, -- shortcut / key chips
}
T.default_theme = DEFAULT_THEME

-- One theme table for the whole UI VM: kept on the side2 global so its identity
-- (and the active theme's colors) survive Ctrl+Shift+R module reloads. Panes
-- that cached `T.theme` repaint live when lua/ui/themes.lua rewrites it in place.
T.theme = side2._ui_theme or {}
side2._ui_theme = T.theme
for k, v in pairs(DEFAULT_THEME) do
    if T.theme[k] == nil then T.theme[k] = v end
end

-- Overwrite T.theme in place from a theme's `ui` table (missing keys fall back
-- to the default palette). Used by lua/ui/themes.lua.
function T.set_theme_colors(ui_colors)
    for k, v in pairs(DEFAULT_THEME) do
        T.theme[k] = (ui_colors and ui_colors[k]) or v
    end
    for k, v in pairs(ui_colors or {}) do
        if type(v) == "number" then T.theme[k] = v end
    end
    T.theme.text = T.theme.ink
end

-- Layout helpers: items = { {size=px} or {flex=weight}, ... }
function T.row(r, items, opts)
    opts = opts or {}
    local gap = opts.gap or 0
    local pad = opts.pad or 0
    local x = r.x + pad
    local y = r.y + pad
    local w = math.max(0, r.w - pad * 2)
    local h = math.max(0, r.h - pad * 2)
    local fixed, flex_sum = 0, 0
    for _, it in ipairs(items) do
        if it.size then fixed = fixed + it.size
        else flex_sum = flex_sum + (it.flex or 1) end
    end
    local avail = math.max(0, w - fixed - gap * math.max(0, #items - 1))
    local out = {}
    for i, it in ipairs(items) do
        local iw = it.size or (flex_sum > 0 and math.floor(avail * (it.flex or 1) / flex_sum) or 0)
        if i == #items and not it.size then
            iw = math.max(0, (r.x + pad + w) - x)
        end
        out[i] = {x = x, y = y, w = math.max(0, iw), h = h}
        x = x + iw + gap
    end
    return out
end

function T.col(r, items, opts)
    opts = opts or {}
    local gap = opts.gap or 0
    local pad = opts.pad or 0
    local x = r.x + pad
    local y = r.y + pad
    local w = math.max(0, r.w - pad * 2)
    local h = math.max(0, r.h - pad * 2)
    local fixed, flex_sum = 0, 0
    for _, it in ipairs(items) do
        if it.size then fixed = fixed + it.size
        else flex_sum = flex_sum + (it.flex or 1) end
    end
    local avail = math.max(0, h - fixed - gap * math.max(0, #items - 1))
    local out = {}
    for i, it in ipairs(items) do
        local ih = it.size or (flex_sum > 0 and math.floor(avail * (it.flex or 1) / flex_sum) or 0)
        if i == #items and not it.size then
            ih = math.max(0, (r.y + pad + h) - y)
        end
        out[i] = {x = x, y = y, w = w, h = math.max(0, ih)}
        y = y + ih + gap
    end
    return out
end

function T.inside(r, x, y)
    return r and x >= r.x and x < r.x + r.w and y >= r.y and y < r.y + r.h
end

function T.truncate(text, max_w)
    if not text or max_w <= 8 then return "" end
    if d.measure_text(text) <= max_w then return text end
    local lo, hi = 0, #text
    local ell = "…"
    local ew = d.measure_text(ell)
    while lo < hi do
        local mid = math.floor((lo + hi + 1) / 2)
        if d.measure_text(text:sub(1, mid)) + ew <= max_w then
            lo = mid
        else
            hi = mid - 1
        end
    end
    return text:sub(1, lo) .. ell
end

function T.short_path(path)
    if not path or path == "" then return "~" end
    local home = os.getenv("HOME") or ""
    if home ~= "" and path:sub(1, #home) == home then
        path = "~" .. path:sub(#home + 1)
    end
    local parts = {}
    for p in path:gmatch("[^/]+") do parts[#parts + 1] = p end
    if #parts <= 2 then return path end
    return "…/" .. parts[#parts - 1] .. "/" .. parts[#parts]
end

function T.panel(r, bg, border, radius)
    if type(bg) == "table" then
        local o = bg
        bg, border, radius = o.bg, o.border, o.radius
    end
    d.border(r.x, r.y, r.w, r.h, bg or T.theme.panel_bg, radius or 8, 1, border or T.theme.panel_border)
end

function T.button(id, r, label, opts)
    opts = opts or {}
    local h = ui.hit(id, r.x, r.y, r.w, r.h)
    if h.hovered and ui.set_cursor then ui.set_cursor("pointer") end
    local bg = opts.bg
    if opts.active then bg = opts.active_bg or T.theme.active_bg
    elseif h.hovered then bg = opts.hover_bg or T.theme.hover_bg end
    if opts.border then
        d.border(r.x, r.y, r.w, r.h, bg or 0, opts.radius or 5, 1, opts.border)
    elseif bg then
        d.rect(r.x, r.y, r.w, r.h, bg, opts.radius or 5)
    end
    local tw, lh = d.measure_text(label)
    local tx = opts.align == "left" and (r.x + (opts.pad_x or 8)) or (r.x + math.floor((r.w - tw) / 2))
    local ty = r.y + math.floor((r.h - lh) / 2)
    d.push_clip(r.x, r.y, r.w, r.h)
    d.text(tx, ty, label, opts.fg or (opts.active and T.theme.ink or T.theme.muted))
    d.pop_clip()
    return h
end

function T.status_dot(x, y, radius, status)
    local col = T.theme.dim
    if status == "attention" then col = T.theme.attention
    elseif status == "unread" then col = T.theme.unread
    elseif status == "running" then col = T.theme.running
    elseif status == "exited" then col = T.theme.exited
    elseif status == "recoverable" then col = T.theme.recoverable end
    d.circle(x, y, radius, col)
end

-- Count unique sessions so a terminal shown through two panes counts once.
function T.status_counts()
    return {blocked = 0, working = 0, unread = 0, running = 0, seen = {}}
end

function T.count_tab(tab, status, counts)
    counts = counts or T.status_counts()
    for _, node in ipairs(tab.nodes or {}) do
        if not node.is_split and node.kind == "terminal" then
            local sid = node.session_id or 0
            if sid == 0 or not counts.seen[sid] then
                counts.seen[sid] = true
                local st = sid > 0 and status(sid) or {}
                if st.attention or st.pending_prompt or st.agent_state == "blocked" then
                    counts.blocked = counts.blocked + 1
                end
                if st.alive and st.agent_state == "working" then counts.working = counts.working + 1 end
                if st.unread then counts.unread = counts.unread + 1 end
                if st.alive then counts.running = counts.running + 1
                elseif node.keep and (node.keep.enabled or (node.keep.external_session_id or "") ~= "") then
                    counts.recoverable = true
                elseif sid > 0 then counts.exited = true end
            end
        end
    end
    return counts
end

-- Distinct silhouettes also work when theme colors are close together.
function T.status_pips(x, y, counts)
    if counts.blocked > 0 then
        d.rect(x, y - 4, 7, 8, T.theme.attention, 1)
        x = x + 11
    end
    if counts.working > 0 then
        d.rect(x, y - 2, 8, 4, T.theme.running, 2)
        x = x + 12
    end
    if counts.unread > 0 then
        T.status_dot(x + 4, y, 4, "unread")
        x = x + 12
    end
    if counts.blocked + counts.working + counts.unread == 0 then
        local status = counts.running > 0 and "idle" or counts.recoverable and "recoverable"
            or counts.exited and "exited"
        if status then
            T.status_dot(x + 3, y, 2.5, status)
            x = x + 10
        end
    end
    return x
end

-- Reusable single-line text input (shared by Palette, New Space, Rename, etc.)
function T.input_init(initial)
    local text = initial or ""
    return {text = text, cursor = #text}
end

function T.input_draw(id, st, r, opts)
    opts = opts or {}
    local h = ui.hit(id, r.x, r.y, r.w, r.h)
    if h.hovered and ui.set_cursor then ui.set_cursor("text") end
    d.border(r.x, r.y, r.w, r.h, T.theme.input_bg, 6, 1,
        opts.focused and T.theme.accent or T.theme.panel_border)
    local _, lh = d.measure_text("M")
    local ty = r.y + math.floor((r.h - lh) / 2)
    local pad = 8
    d.push_clip(r.x + pad, r.y, math.max(1, r.w - pad * 2), r.h)
    local text = st.text or ""
    if text == "" and opts.placeholder then
        d.text(r.x + pad, ty, opts.placeholder, T.theme.dim)
    else
        if opts.focused and st.anchor and st.anchor ~= st.cursor then
            local a = math.max(0, math.min(#text, math.min(st.anchor, st.cursor or #text)))
            local b = math.max(0, math.min(#text, math.max(st.anchor, st.cursor or #text)))
            local sx = r.x + pad + d.measure_text(text:sub(1, a))
            local sw = d.measure_text(text:sub(a + 1, b))
            d.rect(sx, ty, math.max(2, sw), lh, T.theme.selection, 2)
        end
        d.text(r.x + pad, ty, text, T.theme.ink)
    end
    if opts.focused then
        local c = math.max(0, math.min(#text, st.cursor or #text))
        local cx = r.x + pad + d.measure_text(text:sub(1, c))
        d.rect(cx, ty, 2, lh, T.theme.accent, 1)
    end
    d.pop_clip()
    return h
end

local function utf8_prev(s, idx)
    if idx <= 0 then return 0 end
    idx = idx - 1
    while idx > 0 and s:byte(idx + 1) >= 128 and s:byte(idx + 1) < 192 do idx = idx - 1 end
    return idx
end

local function utf8_next(s, idx)
    if idx >= #s then return #s end
    idx = idx + 1
    while idx < #s and s:byte(idx + 1) >= 128 and s:byte(idx + 1) < 192 do idx = idx + 1 end
    return idx
end

-- Selection model: `st.anchor` (byte offset) marks the other end of a selection
-- when it differs from `st.cursor`; nil means no selection.
local function input_selection(st)
    if st.anchor and st.anchor ~= st.cursor then
        local a = math.max(0, math.min(#st.text, st.anchor))
        return math.min(a, st.cursor), math.max(a, st.cursor)
    end
end
T.input_selection = input_selection

local function input_replace(st, a, b, ins, opts)
    st.text = st.text:sub(1, a) .. (ins or "") .. st.text:sub(b + 1)
    st.cursor = a + #(ins or "")
    st.anchor = nil
    if opts.on_change then opts.on_change(st.text) end
end

local function is_space(c) return c == " " or c == "\t" end

-- Start of the whitespace-delimited word before `p` (readline unix-word-rubout).
local function word_back(s, p)
    while p > 0 and is_space(s:sub(p, p)) do p = p - 1 end
    while p > 0 and not is_space(s:sub(p, p)) do p = p - 1 end
    return p
end

local function word_forward(s, p)
    while p < #s and is_space(s:sub(p + 1, p + 1)) do p = p + 1 end
    while p < #s and not is_space(s:sub(p + 1, p + 1)) do p = p + 1 end
    return p
end

local function clip_get()
    if not side2.clipboard then return "" end
    local ok, v = pcall(side2.clipboard.get)
    return ok and v or ""
end

local function clip_set(text)
    if side2.clipboard and text ~= "" then pcall(side2.clipboard.set, text) end
end

-- Single-line editing with readline-style chords:
--   Ctrl+A select all (again: jump to start)   Ctrl+E end
--   Ctrl+W delete word back   Ctrl+U kill to start   Ctrl+K kill to end
--   Ctrl+C copy (selection, else whole line)   Ctrl+X cut   Ctrl+V paste
--   Shift+Left/Right/Home/End extend selection, Ctrl+Left/Right move by word.
function T.input_event(st, ev, opts)
    opts = opts or {}
    st.text = st.text or ""
    st.cursor = math.max(0, math.min(#st.text, st.cursor or #st.text))
    if ev.kind == "text" then
        local ins = ev.key or ""
        local a, b = input_selection(st)
        if a then input_replace(st, a, b, ins, opts)
        else input_replace(st, st.cursor, st.cursor, ins, opts) end
        return true
    end
    if ev.kind ~= "key" then return false end
    local k = ev.key
    local ctrl = ev.ctrl and not ev.alt and not ev.super
    local sel_a, sel_b = input_selection(st)

    -- Cursor movement; Shift extends the selection.
    local function move_to(pos)
        if ev.shift then
            st.anchor = st.anchor or st.cursor
        else
            st.anchor = nil
        end
        st.cursor = math.max(0, math.min(#st.text, pos))
        if st.anchor == st.cursor then st.anchor = nil end
        return true
    end

    if k == "Escape" then
        if opts.on_cancel then opts.on_cancel() end
        return true
    elseif k == "Return" or k == "Keypad Enter" then
        if opts.on_submit then opts.on_submit(st.text) end
        return true
    elseif k == "Backspace" or (ctrl and k == "H") then
        if sel_a then input_replace(st, sel_a, sel_b, "", opts)
        elseif st.cursor > 0 then
            local prev = utf8_prev(st.text, st.cursor)
            input_replace(st, prev, st.cursor, "", opts)
        end
        return true
    elseif k == "Delete" then
        if sel_a then input_replace(st, sel_a, sel_b, "", opts)
        elseif st.cursor < #st.text then
            input_replace(st, st.cursor, utf8_next(st.text, st.cursor), "", opts)
        end
        return true
    elseif k == "Left" then
        if not ev.shift and sel_a and not ev.ctrl then return move_to(sel_a) end
        return move_to(ev.ctrl and word_back(st.text, st.cursor) or utf8_prev(st.text, st.cursor))
    elseif k == "Right" then
        if not ev.shift and sel_a and not ev.ctrl then return move_to(sel_b) end
        return move_to(ev.ctrl and word_forward(st.text, st.cursor) or utf8_next(st.text, st.cursor))
    elseif k == "Home" then
        return move_to(0)
    elseif k == "End" or (ctrl and k == "E") then
        return move_to(#st.text)
    elseif ctrl and k == "A" then
        if sel_a == 0 and sel_b == #st.text then
            st.anchor = nil
            st.cursor = 0
        elseif #st.text > 0 then
            st.anchor = 0
            st.cursor = #st.text
        end
        return true
    elseif ctrl and k == "W" then
        if sel_a then input_replace(st, sel_a, sel_b, "", opts)
        else input_replace(st, word_back(st.text, st.cursor), st.cursor, "", opts) end
        return true
    elseif ctrl and k == "U" then
        input_replace(st, 0, st.cursor, "", opts)
        return true
    elseif ctrl and k == "K" then
        input_replace(st, st.cursor, #st.text, "", opts)
        return true
    elseif ctrl and k == "C" then
        clip_set(sel_a and st.text:sub(sel_a + 1, sel_b) or st.text)
        return true
    elseif ctrl and k == "X" then
        if sel_a then
            clip_set(st.text:sub(sel_a + 1, sel_b))
            input_replace(st, sel_a, sel_b, "", opts)
        else
            clip_set(st.text)
            input_replace(st, 0, #st.text, "", opts)
        end
        return true
    elseif ctrl and k == "V" then
        local clip = clip_get():gsub("[\r\n].*$", "")
        if clip ~= "" then
            if sel_a then input_replace(st, sel_a, sel_b, clip, opts)
            else input_replace(st, st.cursor, st.cursor, clip, opts) end
        end
        return true
    end
    return false
end

-- Scroll area helper
function T.scroll_clamp(st, view_h, content_h)
    local max_scroll = math.max(0, content_h - view_h)
    st.scroll = math.max(0, math.min(max_scroll, st.scroll or 0))
    return st.scroll, max_scroll
end

function T.scroll_area(id, st, r, content_h, draw_fn)
    local scroll, max_scroll = T.scroll_clamp(st, r.h, content_h)
    d.push_clip(r.x, r.y, r.w, r.h)
    draw_fn(scroll)
    if max_scroll > 0 then
        local bar_w = 4
        local thumb_h = math.max(18, math.floor(r.h * r.h / math.max(1, content_h)))
        local ty = r.y + math.floor((r.h - thumb_h) * scroll / max_scroll)
        d.rect(r.x + r.w - bar_w - 2, ty, bar_w, thumb_h, T.theme.scrollbar, 2)
    end
    d.pop_clip()
end

function T.scroll_wheel(st, r, content_h, ev)
    if ev.kind ~= "wheel" or not T.inside(r, ev.x, ev.y) then return false end
    local max_scroll = math.max(0, content_h - r.h)
    if max_scroll <= 0 then return false end
    st.scroll = math.max(0, math.min(max_scroll, (st.scroll or 0) - math.floor((ev.delta or 0) * 32)))
    return true
end

-- Global popup context menu (one active at a time)
local active_menu = nil

function T.open_menu(x, y, items)
    active_menu = {x = x, y = y, items = items or {}, rect = nil}
end

function T.close_menu()
    active_menu = nil
end

function T.menu_open()
    return active_menu ~= nil
end

function T.draw_menu(w, h)
    if not active_menu then return end
    local items = active_menu.items
    local _, lh = d.measure_text("M")
    local row_h = lh + 10
    local mw = 170
    for _, it in ipairs(items) do
        if it.label then mw = math.max(mw, d.measure_text(it.label) + 32) end
    end
    local mh = 8
    for _, it in ipairs(items) do mh = mh + (it.sep and 9 or row_h) end
    local mx = math.max(4, math.min(w - mw - 4, active_menu.x))
    local my = math.max(4, math.min(h - mh - 4, active_menu.y))
    active_menu.rect = {x = mx, y = my, w = mw, h = mh}
    d.shadow(mx, my, mw, mh, 8, 8, T.theme.shadow)
    T.panel({x = mx, y = my, w = mw, h = mh}, T.theme.panel_bg, T.theme.panel_border, 8)
    local y = my + 4
    for i, it in ipairs(items) do
        if it.sep then
            d.rect(mx + 8, y + 4, mw - 16, 1, T.theme.divider)
            y = y + 9
        else
            local hit = ui.hit("ctx_menu_" .. i, mx + 4, y, mw - 8, row_h)
            if hit.hovered then
                if ui.set_cursor then ui.set_cursor("pointer") end
                d.rect(mx + 4, y, mw - 8, row_h, T.theme.hover_bg, 5)
            end
            d.text(mx + 12, y + 5, it.label, it.danger and T.theme.exited or T.theme.ink)
            if hit.clicked then
                local fn = it.action
                active_menu = nil
                if fn then fn() end
                return
            end
            y = y + row_h
        end
    end
end

function T.menu_event(ev)
    if not active_menu then return false end
    if ev.kind == "key" and ev.key == "Escape" then
        active_menu = nil
        return true
    end
    if ev.kind == "down" and active_menu.rect and not T.inside(active_menu.rect, ev.x, ev.y) then
        active_menu = nil
        return true
    end
    if ev.kind == "up" and active_menu.rect and T.inside(active_menu.rect, ev.x, ev.y) then
        return false
    end
    return ev.kind == "down"
end

-- Fuzzy subsequence score (higher = better, nil = no match)
function T.fuzzy_score(haystack, query)
    if not query or query == "" then return 1 end
    local h = haystack:lower()
    local q = query:lower()
    local pos = h:find(q, 1, true)
    if pos then
        return 1000 - pos * 2 - (#h - #q)
    end
    local score, idx = 0, 1
    for i = 1, #q do
        local ch = q:sub(i, i)
        local found = h:find(ch, idx, true)
        if not found then return nil end
        if found == idx then score = score + 12 else score = score + 4 end
        if found == 1 or h:sub(found - 1, found - 1):match("[%s%._%-/]") then
            score = score + 10
        end
        idx = found + 1
    end
    return score - math.floor(#h / 4)
end

return T
