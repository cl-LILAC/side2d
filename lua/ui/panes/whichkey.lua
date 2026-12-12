local ui = side2.ui
local T = ui.load("toolkit.lua")

return {
    draw = function(s, d, r)
        local info = side2.keys and side2.keys.pending_info and side2.keys.pending_info()
        if not info then return end
        local th = T.theme
        local _, lh = d.measure_text("M")
        local items = info.items or {}
        local cols = math.max(1, math.min(4, math.floor((r.w - 64) / 220)))
        local rows = math.max(1, math.ceil(#items / cols))
        local row_h = lh + 8
        local w = math.min(r.w - 32, math.max(420, cols * 228 + 24))
        local h = lh + 24 + rows * row_h + 12
        local x = math.floor(r.x + (r.w - w) / 2)
        local y = math.max(r.y + 8, r.y + r.h - h - (lh + 22))

        d.shadow(x, y, w, h, 8, 16, th.shadow or 0x000000bb)
        T.panel({x = x, y = y, w = w, h = h}, th.panel_bg or 0x131b23f5, info.filtered and th.attention or th.accent, 8)

        local hdr_prefix = "Chord: " .. (info.display_prefix or info.prefix or "")
        local hx = x + 14
        d.text(hx, y + 8, hdr_prefix, th.accent, true)
        hx = hx + d.measure_text(hdr_prefix) + 8
        if info.filtered and info.held_prefix ~= "" then
            local badge = info.held_prefix .. "…"
            local bw = d.measure_text(badge) + 12
            d.rect(hx, y + 6, bw, lh + 4, th.active_bg or 0x202d3aff, 4)
            d.text(hx + 6, y + 8, badge, th.attention, true)
            hx = hx + bw + 8
            local cnt = ("%d/%d"):format(#items, info.total_count or #items)
            d.text(hx, y + 8, cnt, th.muted)
        else
            d.text(hx, y + 8, "…", th.muted)
        end

        local hint = "Esc / Ctrl+G to cancel"
        d.text(x + w - d.measure_text(hint) - 14, y + 8, hint, th.muted)
        d.rect(x + 1, y + lh + 16, w - 2, 1, th.divider)

        if #items == 0 then
            local empty = info.filtered
                and ("No completions for %s — release modifier to see all %d bindings"):format(info.held_prefix, info.total_count or 0)
                or "No completions"
            d.text(x + 14, y + lh + 24, T.truncate(empty, w - 28), th.muted)
            return
        end

        local col_w = math.floor((w - 24) / cols)
        for i, it in ipairs(items) do
            local ci = (i - 1) % cols
            local ri = math.floor((i - 1) / cols)
            local ix = x + 12 + ci * col_w
            local iy = y + lh + 22 + ri * row_h
            local klabel = it.display_key or it.key
            local kw = math.max(36, d.measure_text(klabel) + 12)
            d.rect(ix, iy, kw, lh + 4, th.chip_bg or 0x202d3aff, 4)
            d.text(ix + 6, iy + 2, klabel, it.is_group and th.attention or th.accent, info.filtered)
            d.text(ix + kw + 8, iy + 2, T.truncate(it.title, col_w - kw - 16), it.is_group and th.attention or th.ink)
        end
    end,
}
