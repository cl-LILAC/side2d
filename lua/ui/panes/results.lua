local ui = side2.ui
local T = ui.load("toolkit.lua")

local function collect_items(s)
    if s.tab == "diagnostics" then
        local diags = (side2.state.diagnostics and side2.state.diagnostics()) or {}
        local out = {}
        for _, d in ipairs(diags) do
            out[#out + 1] = {
                path = d.path or "",
                line = d.line or 1,
                col = d.col or 1,
                label = ("%s:%d:%d"):format(T.short_path(d.path or "buffer"), d.line or 1, d.col or 1),
                detail = d.message or "",
                severity = d.severity or 1,
            }
        end
        return out
    elseif s.tab == "proposals" then
        local hunks = (side2.editor.proposals and side2.editor.proposals()) or {}
        local path = (side2.state.info() or {}).path or ""
        local out = {}
        for _, h in ipairs(hunks) do
            out[#out + 1] = {
                path = path,
                byte_offset = h.start,
                label = ("Hunk #%d  [%s]"):format(h.index or 1, h.label or "agent"),
                detail = (h.text or h.replacement or ""):gsub("\n", " ↵ "),
                hunk = h,
            }
        end
        return out
    else
        return s.search_items or {}
    end
end

local function jump_item(item)
    if not item then return end
    if item.byte_offset then
        if side2.editor.set_cursor then
            pcall(side2.editor.set_cursor, item.byte_offset)
        end
        pcall(side2.state.focus, "editor")
        return
    end
    if item.path and item.path ~= "" then
        pcall(side2.editor.jump, item.path, item.line or 1, item.col or 1)
    end
end

return {
    init = function(s)
        s.tab = "search"
        s.query = ""
        s.search_items = {}
        s.index = 1
        s.scroll = 0
        s.content_h = 0
    end,

    set_search = function(s, query, items)
        s.tab = "search"
        s.query = query or ""
        s.search_items = items or {}
        s.index = 1
        s.scroll = 0
    end,

    step = function(s, delta)
        local items = collect_items(s)
        if #items == 0 then return end
        s.index = ((s.index - 1 + delta) % #items) + 1
        jump_item(items[s.index])
    end,

    on_event = function(s, ev)
        if s.list_rect and T.scroll_wheel(s, s.list_rect, s.content_h, ev) then
            return true
        end
        if (ev.kind == "down" or ev.kind == "up") and s.rect and T.inside(s.rect, ev.x, ev.y) then
            return true
        end
        return false
    end,

    draw = function(s, d, r)
        s.rect = r
        local th = T.theme
        local _, lh = d.measure_text("M")
        d.rect(r.x, r.y, r.w, r.h, 0x11171dff)
        d.rect(r.x, r.y, r.w, 1, th.border_hi)

        local hdr_h = lh + 14
        d.rect(r.x, r.y + 1, r.w, hdr_h - 1, th.header_bg)
        d.rect(r.x, r.y + hdr_h, r.w, 1, th.divider)

        local diags = (side2.state.diagnostics and side2.state.diagnostics()) or {}
        local props = (side2.editor.proposals and side2.editor.proposals()) or {}
        local tabs = {
            {id = "search", label = ("Search (%d)"):format(#(s.search_items or {}))},
            {id = "diagnostics", label = ("Diagnostics (%d)"):format(#diags)},
            {id = "proposals", label = ("Proposals (%d)"):format(#props)},
        }
        local tx = r.x + 8
        for _, tb in ipairs(tabs) do
            local tw = d.measure_text(tb.label) + 18
            local active = (s.tab == tb.id)
            local b = T.button("res_tab_" .. tb.id, {x = tx, y = r.y + 3, w = tw, h = hdr_h - 6}, tb.label, {
                active = active,
                bg = active and 0x22303dff or 0x171f27ff,
                fg = active and th.accent or th.muted,
            })
            if b.clicked then
                s.tab = tb.id
                s.index = 1
                s.scroll = 0
            end
            tx = tx + tw + 4
        end

        if s.tab == "search" and s.query and s.query ~= "" then
            d.text(tx + 8, r.y + math.floor((hdr_h - lh) / 2), "Query: " .. T.truncate(s.query, 180), th.muted)
        end

        local rx = r.x + r.w - 130
        if T.button("res_prev", {x = rx, y = r.y + 3, w = 36, h = hdr_h - 6}, "Prev", {fg = th.muted}).clicked then
            local items = collect_items(s)
            if #items > 0 then s.index = ((s.index - 2) % #items) + 1; jump_item(items[s.index]) end
        end
        if T.button("res_next", {x = rx + 40, y = r.y + 3, w = 36, h = hdr_h - 6}, "Next", {fg = th.muted}).clicked then
            local items = collect_items(s)
            if #items > 0 then s.index = (s.index % #items) + 1; jump_item(items[s.index]) end
        end
        if T.button("res_close", {x = r.x + r.w - 30, y = r.y + 2, w = 26, h = hdr_h - 4}, "✕", {
            fg = th.muted, hover_bg = th.hover_bg,
        }).clicked then
            if s.on_close then
                s.on_close()
            elseif side2.commands and side2.commands.run then
                side2.commands.run("view.results_toggle")
            end
            return
        end

        local items = collect_items(s)
        local list_r = {x = r.x + 6, y = r.y + hdr_h + 4, w = r.w - 12, h = math.max(1, r.h - hdr_h - 8)}
        s.list_rect = list_r
        d.push_clip(list_r.x, list_r.y, list_r.w, list_r.h)

        if #items == 0 then
            local hint = s.tab == "search"
                and "No saved search results. Press Ctrl+Shift+F and Ctrl+Enter to send grep matches here."
                or (s.tab == "diagnostics" and "No active LSP diagnostics." or "No pending diff proposals.")
            d.text(list_r.x + 10, list_r.y + 10, hint, th.muted)
            s.content_h = 0
            d.pop_clip()
            return
        end

        local row_h = lh + 8
        local cy = list_r.y - (s.scroll or 0)
        for i, item in ipairs(items) do
            if cy + row_h >= list_r.y and cy <= list_r.y + list_r.h then
                local sel = (i == s.index)
                local hst = ui.hit("res_row_" .. i, list_r.x, cy, list_r.w, row_h)
                if sel then
                    d.rect(list_r.x, cy, list_r.w, row_h, 0x22323fff, 4)
                elseif hst.hovered then
                    d.rect(list_r.x, cy, list_r.w, row_h, 0x19232cff, 4)
                end
                local lbl = item.label or T.short_path(item.path or "")
                local lbl_w = math.min(260, d.measure_text(lbl) + 12)
                d.text(list_r.x + 8, cy + 4, T.truncate(lbl, 250),
                    item.severity == 1 and 0xf27d72ff or th.accent)
                d.text(list_r.x + 12 + lbl_w, cy + 4,
                    T.truncate(item.detail or "", math.max(40, list_r.w - lbl_w - 20)), th.text)
                if hst.clicked then
                    s.index = i
                    jump_item(item)
                end
            end
            cy = cy + row_h
        end
        s.content_h = #items * row_h + 8
        d.pop_clip()
    end,
}
