local ui = side2.ui
local T = ui.load("toolkit.lua")
local identity = ui.load("identity.lua")
local templates = ui.load("templates.lua")
local spaces = side2.spaces

local function tab_icon(tab)
    local tpl = tab.labels and tab.labels.template
    if tpl == "claude" then return "CL"
    elseif tpl == "codex" then return "CX"
    elseif tpl == "agy" then return "AG"
    elseif tpl == "dev-split" then return "||"
    elseif tpl == "editor" then return "<>" end
    if #(tab.nodes or {}) > 1 then return "||" end
    local n = tab.nodes and tab.nodes[1]
    if n and n.kind == "editor" then return "<>" end
    return ">_"
end

return {
    tab_status = T.count_tab,
    init = function(s)
        s.drag_tab = nil
        s.tab_rects = {}
        s.rename = nil -- { tab, input }
    end,

    on_event = function(s, ev)
        if s.rename then
            if T.input_event(s.rename.input, ev, {
                on_submit = function(text)
                    local title = text:gsub("^%s+", ""):gsub("%s+$", "")
                    if title ~= "" then
                        local t = s.rename.tab
                        spaces.tab_update(t.id, {
                            title = title,
                            pinned = t.pinned,
                            active_leaf = t.active_leaf,
                            nodes = templates.copy_nodes(t.nodes),
                            labels = t.labels,
                            meta = t.meta,
                        })
                    end
                    s.rename = nil
                end,
                on_cancel = function() s.rename = nil end,
            }) then
                return true
            end
            return ev.kind == "key" or ev.kind == "text"
        end
        if s.drag_tab and ev.kind == "move" and s.space then
            -- Reorder tab if dragged past neighbor midpoint
            local order = s.space.tab_order or {}
            local cur_idx
            for i, tid in ipairs(order) do
                if tid == s.drag_tab then cur_idx = i; break end
            end
            if cur_idx then
                for i, tr in ipairs(s.tab_rects) do
                    if i ~= cur_idx and ev.x >= tr.x and ev.x < tr.x + tr.w then
                        local new_order = {}
                        for j, tid in ipairs(order) do new_order[j] = tid end
                        table.remove(new_order, cur_idx)
                        table.insert(new_order, i, s.drag_tab)
                        spaces.tab_reorder(s.space.id, new_order)
                        break
                    end
                end
            end
            return true
        end
        if s.drag_tab and ev.kind == "up" then
            s.drag_tab = nil
            ui.release_capture()
            return false
        end
        return false
    end,

    draw = function(s, d, r)
        local th = T.theme
        local _, lh = d.measure_text("M")
        d.rect(r.x, r.y, r.w, r.h, th.header_bg)
        d.rect(r.x, r.y + r.h - 1, r.w, 1, th.divider)

        local ws = spaces.state()
        local active_space
        for _, sp in ipairs(ws.spaces or {}) do
            if sp.id == ws.active_space_id then active_space = sp; break end
        end
        s.space = active_space
        local host = identity.enabled() and identity.host_info(side2.state.info().host)
        local accent = host and identity.space_color(host.id, active_space, host) or th.accent
        if host then d.rect(r.x, r.y + r.h - 2, r.w, 2, accent) end

        local btn_h = r.h - 8
        local actions_w = 274
        local ax = r.x + r.w - actions_w - 8
        local x = r.x + 6
        if s.sidebar_open == false then
            if T.button("show_sidebar_btn", {x = x, y = r.y + 4, w = 24, h = btn_h}, "▸", {
                bg = th.chip_bg or 0x1c242dff, fg = th.accent, hover_bg = th.hover_bg,
            }).clicked and side2.commands and side2.commands.run then
                side2.commands.run("view.sidebar_toggle")
            end
            x = x + 30
        end
        if host then
            local used = identity.draw_host_pill(d, {x = x, y = r.y, w = math.max(0, math.min(170, ax - x - 42)), h = r.h}, host)
            if used > 0 then x = x + used + 6 end
        end
        if not active_space then return end

        local tabs_by_id = {}
        for _, t in ipairs(ws.tabs or {}) do tabs_by_id[t.id] = t end
        -- Right-hand action buttons (Inbox, Split V, Split H, Zoom, Palette, Settings)
        local attn_items = (side2.hosts and side2.hosts.attention_items and side2.hosts.attention_items()) or {}
        local attn_count = #attn_items
        local ay = r.y + 4
        local btns = T.row({x = ax, y = ay, w = actions_w, h = btn_h},
            {{size = 64}, {size = 28}, {size = 28}, {size = 28}, {size = 48}, {flex = 1}}, {gap = 4})
        local inbox_lbl = attn_count > 0 and ("● " .. tostring(attn_count)) or "Inbox"
        if T.button("act_inbox", btns[1], inbox_lbl, {
            bg = attn_count > 0 and 0x3a241cff or 0x1c242dff,
            fg = attn_count > 0 and 0xf2a65aff or th.muted,
        }).clicked then
            side2.commands.run("view.inbox_toggle")
        end
        if T.button("act_split_v", btns[2], "|", {bg = 0x1c242dff, fg = th.muted}).clicked then
            side2.commands.run("pane.split_right")
        end
        if T.button("act_split_h", btns[3], "—", {bg = 0x1c242dff, fg = th.muted}).clicked then
            side2.commands.run("pane.split_down")
        end
        if T.button("act_zoom", btns[4], "Z", {
            active = s.zoomed,
            bg = 0x1c242dff,
            fg = s.zoomed and th.accent or th.muted,
        }).clicked then
            side2.commands.run("pane.zoom_toggle")
        end
        if T.button("act_palette", btns[5], "Cmd", {bg = 0x1c242dff, fg = th.accent}).clicked then
            side2.commands.run("palette.open")
        end
        if T.button("act_settings", btns[6], "Prefs", {bg = 0x1c242dff, fg = th.muted}).clicked then
            side2.commands.run("settings.open")
        end

        -- Tabs strip
        local strip_w = math.max(0, ax - x - 36)
        local order = active_space.tab_order or {}
        local count = math.max(1, #order)
        local tab_w = math.max(96, math.min(184, math.floor((strip_w - count * 4) / count)))
        s.tab_rects = {}

        d.push_clip(x, r.y, math.max(0, ax - x), r.h)
        for i, tid in ipairs(order) do
            local tab = tabs_by_id[tid]
            if tab then
                local active = tab.id == active_space.active_tab_id
                local tr = {x = x, y = r.y + 4, w = tab_w, h = r.h - 8}
                s.tab_rects[i] = tr

                local close_r = {x = tr.x + tr.w - 22, y = tr.y + 3, w = 18, h = tr.h - 6}
                local hit = ui.hit("tab_" .. tab.id, tr.x, tr.y, tr.w - (tab.pinned and 0 or 22), tr.h)
                local close_hit = not tab.pinned and ui.hit("tab_x_" .. tab.id, close_r.x, close_r.y, close_r.w, close_r.h) or nil

                if (hit.hovered or (close_hit and close_hit.hovered)) and ui.set_cursor then
                    ui.set_cursor("pointer")
                end
                local bg = active and th.active_bg or (hit.hovered and th.hover_bg or 0x182028ff)
                d.rect(tr.x, tr.y, tr.w, tr.h, bg, 6)
                if active then
                    d.rect(tr.x + 8, tr.y + tr.h - 2, tr.w - 16, 2, accent, 1)
                end

                local icon = tab_icon(tab)
                local counts = T.count_tab(tab, spaces.status)
                local ty = tr.y + math.floor((tr.h - lh) / 2)
                local lx = T.status_pips(tr.x + 8, tr.y + math.floor(tr.h / 2), counts)
                d.text(lx, ty, icon, active and th.accent or th.dim)
                lx = lx + d.measure_text(icon) + 6
                if s.rename and s.rename.tab.id == tab.id then
                    T.input_draw("tab_rename", s.rename.input, {x = lx, y = tr.y + 1, w = math.max(30, tr.w - (lx - tr.x) - 6), h = tr.h - 2}, {focused = true})
                else
                    local max_tw = math.max(12, tr.x + tr.w - lx - (tab.pinned and 8 or 24))
                    d.text(lx, ty, T.truncate(tab.title, max_tw), active and th.ink or th.muted)
                end

                if close_hit then
                    if close_hit.hovered then
                        d.rect(close_r.x, close_r.y, close_r.w, close_r.h, 0x3b2b34ff, 4)
                    end
                    d.text(close_r.x + 5, ty, "×", close_hit.hovered and th.exited or th.dim)
                    if close_hit.clicked then
                        spaces.tab_close(tab.id)
                    end
                end

                if hit.pressed and not s.drag_tab and #order > 1 then
                    s.drag_tab = tab.id
                    ui.capture("tab_drag_" .. tab.id)
                end
                if hit.clicked then
                    spaces.tab_select(active_space.id, tab.id)
                    for _, n in ipairs(tab.nodes or {}) do
                        if not n.is_split and n.kind == "terminal" and n.session_id > 0 then
                            spaces.clear_flags(n.session_id)
                        end
                    end
                end
                if hit.double_clicked then
                    s.rename = {tab = tab, input = T.input_init(tab.title)}
                end
                if hit.right_clicked then
                    local mx, my = ui.mouse()
                    T.open_menu(mx, my, {
                        {label = "Rename Tab", action = function() s.rename = {tab = tab, input = T.input_init(tab.title)} end},
                        {label = tab.pinned and "Unpin Tab" or "Pin Tab", action = function()
                            spaces.tab_update(tab.id, {
                                title = tab.title, pinned = not tab.pinned, active_leaf = tab.active_leaf,
                                nodes = templates.copy_nodes(tab.nodes), labels = tab.labels, meta = tab.meta,
                            })
                        end},
                        {sep = true},
                        {label = "Split Right (Shell)", action = function()
                            templates.split_leaf(tab, tab.active_leaf, true, "terminal", active_space.cwd)
                        end},
                        {label = "Split Down (Shell)", action = function()
                            templates.split_leaf(tab, tab.active_leaf, false, "terminal", active_space.cwd)
                        end},
                        {label = "Split Right (Editor)", action = function()
                            templates.split_leaf(tab, tab.active_leaf, true, "editor", active_space.cwd)
                        end},
                        {sep = true},
                        {label = "Close Tab", danger = true, action = function() spaces.tab_close(tab.id) end},
                    })
                end
                x = x + tab_w + 4
            end
        end

        -- "+" New Tab template menu button
        local plus_r = {x = x + 2, y = r.y + 4, w = 28, h = r.h - 8}
        local plus = T.button("new_tab_btn", plus_r, "+", {bg = 0x1c242dff, fg = th.accent})
        if plus.clicked then
            local items = {}
            for _, tpl in ipairs(templates.list()) do
                items[#items + 1] = {
                    label = tpl.icon .. "  " .. tpl.title,
                    action = function() templates.spawn_tab(tpl.id, active_space) end,
                }
            end
            T.open_menu(plus_r.x, plus_r.y + plus_r.h + 4, items)
        end
        d.pop_clip()
    end,
}
