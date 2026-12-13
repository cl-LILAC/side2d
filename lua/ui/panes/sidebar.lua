local ui = side2.ui
local T = ui.load("toolkit.lua")
local identity = ui.load("identity.lua")
local templates = ui.load("templates.lua")
local spaces = side2.spaces

local function space_status_from(sp, tabs_by_id, statuses_map)
    local counts = T.status_counts()
    local function status(sid) return statuses_map[sid] or {} end
    for _, tid in ipairs(sp.tab_order or {}) do
        if tabs_by_id[tid] then T.count_tab(tabs_by_id[tid], status, counts) end
    end
    return counts
end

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

local function is_space_expanded(s, host, hws, sp)
    s.space_expanded = s.space_expanded or {}
    local key = host.id .. ":" .. tostring(sp.id)
    if s.space_expanded[key] ~= nil then return s.space_expanded[key] end
    return host.active and sp.id == hws.active_space_id
end

local function load_optional(name)
    local ok, mod = pcall(ui.load, name)
    return ok and mod or nil
end

local function register_hint(rect, label, action, kind)
    if side2._hints_add and rect then
        pcall(side2._hints_add, {rect = rect, kind = kind or "space", label = label, action = action})
    end
end

return {
    space_status_from = space_status_from,
    tab_status = T.count_tab,
    init = function(s)
        s.scroll = 0
        s.content_h = 0
        s.modal = nil -- { mode = "new" | "rename" | "add_host", space_id, name_in, cwd_in, field = 1 }
        s.rename = nil -- { host_id, tab, input }
        s.drag_tab = nil -- { host_id, space_id, tab_id }
        s.tab_rects = {}
        s.space_expanded = {}
        s.herdr_collapsed = false
        s.offline_collapsed = true
        s.herdr_space_collapsed = {}
    end,

    open_new_space = function(s)
        local cwd = ui.cwd and ui.cwd() or ""
        local base = cwd:match("[^/]+$") or "workspace"
        s.modal = {
            mode = "new",
            name_in = T.input_init(base),
            cwd_in = T.input_init(cwd),
            field = 1,
        }
    end,

    open_add_host = function(s)
        s.modal = {
            mode = "add_host",
            name_in = T.input_init("chungus2"),
            cwd_in = T.input_init("swatson@chungus2"),
            field = 1,
        }
    end,

    on_event = function(s, ev)
        if s.rename then
            if T.input_event(s.rename.input, ev, {
                on_submit = function(text)
                    local title = text:gsub("^%s+", ""):gsub("%s+$", "")
                    if title ~= "" then
                        local rinfo = s.rename
                        if rinfo.host_id and side2.state.info().host ~= rinfo.host_id
                            and side2.hosts and side2.hosts.select then
                            side2.hosts.select(rinfo.host_id)
                        end
                        local t = rinfo.tab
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
        if s.drag_tab and ev.kind == "move" then
            local dt = s.drag_tab
            local key = dt.host_id .. ":" .. tostring(dt.space_id)
            local rects = s.tab_rects and s.tab_rects[key]
            if rects and #rects > 1 then
                local cur_idx
                for i, tr in ipairs(rects) do
                    if tr.tab_id == dt.tab_id then cur_idx = i; break end
                end
                if cur_idx then
                    for i, tr in ipairs(rects) do
                        if i ~= cur_idx and ev.y >= tr.y and ev.y < tr.y + tr.h then
                            if side2.state.info().host ~= dt.host_id
                                and side2.hosts and side2.hosts.select then
                                side2.hosts.select(dt.host_id)
                            end
                            local new_order = {}
                            for j, item in ipairs(rects) do new_order[j] = item.tab_id end
                            table.remove(new_order, cur_idx)
                            table.insert(new_order, i, dt.tab_id)
                            spaces.tab_reorder(dt.space_id, new_order)
                            break
                        end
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
        if s.modal then
            local m = s.modal
            if ev.kind == "key" and ev.key == "Tab" then
                if m.mode == "new" or m.mode == "add_host" then m.field = (m.field == 1) and 2 or 1 end
                return true
            end
            local active = (m.field == 1) and m.name_in or m.cwd_in
            local submit = function()
                local name = (m.name_in.text or ""):gsub("^%s+", ""):gsub("%s+$", "")
                if name == "" then name = m.mode == "add_host" and "remote" or "Space" end
                if m.mode == "add_host" then
                    local ssh = (m.cwd_in.text or ""):gsub("^%s+", ""):gsub("%s+$", "")
                    if side2.hosts and ssh ~= "" then
                        ui.load("hosts.lua").edit(name, {id = name, label = name, ssh = ssh, auto_connect = true})
                    end
                elseif m.mode == "new" then
                    local cwd = (m.cwd_in.text or ""):gsub("^%s+", ""):gsub("%s+$", "")
                    local sid = spaces.create(name, cwd, {}, "")
                    spaces.select(sid)
                    local st = spaces.state()
                    for _, sp in ipairs(st.spaces or {}) do
                        if sp.id == sid then templates.spawn_tab("dev-split", sp); break end
                    end
                elseif m.mode == "rename" and m.space then
                    spaces.update(m.space.id, {
                        name = name,
                        cwd = m.space.cwd,
                        active_tab_id = m.space.active_tab_id,
                        labels = m.space.labels,
                        meta = m.space.meta,
                    })
                end
                s.modal = nil
            end
            if T.input_event(active, ev, {
                on_submit = submit,
                on_cancel = function() s.modal = nil end,
            }) then
                return true
            end
            return ev.kind == "key" or ev.kind == "text"
        end
        if s.list_rect and T.scroll_wheel(s, s.list_rect, s.content_h, ev) then
            return true
        end
        return false
    end,

    draw = function(s, d, r)
        local th = T.theme
        local _, lh = d.measure_text("M")
        d.rect(r.x, r.y, r.w, r.h, th.sidebar_bg)
        d.rect(r.x + r.w - 1, r.y, 1, r.h, th.divider)

        local hosts_mod = load_optional("hosts.lua")
        local herdr_mod = load_optional("herdr.lua")
        local ws_state = spaces.state()

        local header_h = lh + 18
        local footer_row_h = lh + 12
        local footer_h = footer_row_h * 2 + 12
        local pad = 10

        -- Header
        d.rect(r.x, r.y, r.w - 1, header_h, th.rail_bg)
        d.rect(r.x, r.y + header_h - 1, r.w - 1, 1, th.divider)
        d.text(r.x + pad, r.y + math.floor((header_h - lh) / 2), "SPACES", th.muted)
        local hide_btn = T.button("hide_sidebar_top", {x = r.x + r.w - 58, y = r.y + 5, w = 22, h = header_h - 10}, "◂", {
            fg = th.muted, hover_bg = th.hover_bg,
        })
        if hide_btn.clicked and side2.commands and side2.commands.run then
            side2.commands.run("view.sidebar_toggle")
        end
        local add_btn = T.button("new_space_top", {x = r.x + r.w - 32, y = r.y + 5, w = 24, h = header_h - 10}, "+", {
            fg = th.accent, hover_bg = th.hover_bg,
        })
        if add_btn.clicked then
            local cwd = ui.cwd and ui.cwd() or ""
            s.modal = {
                mode = "new",
                name_in = T.input_init("space-" .. tostring(#(ws_state.spaces or {}) + 1)),
                cwd_in = T.input_init(cwd),
                field = 1,
            }
        end

        local list_r = {x = r.x, y = r.y + header_h, w = r.w - 1, h = math.max(1, r.h - header_h - footer_h)}
        s.list_rect = list_r

        -- Combined multi-host Spaces across ALL connected hosts (consistent hostname order).
        s.host_error = nil
        local raw_hosts = (side2.hosts and side2.hosts.all_spaces and side2.hosts.all_spaces()) or {
            {id = "local", label = hosts_mod and hosts_mod.local_label() or "Local", status = "connected", active = true, workspace = ws_state, statuses = {}},
        }
        local identities = identity.enabled() and identity.host_infos(raw_hosts) or {}
        local active_hosts, offline_hosts = {}, {}
        for _, h in ipairs(raw_hosts) do
            local label = hosts_mod and hosts_mod.display_label(h) or (h.label or h.id)
            local entry = {host = h, label = label}
            local meta = hosts_mod and hosts_mod.meta_for and hosts_mod.meta_for(h.id)
            local is_unconfigured_sy = (h.id ~= "local" and h.status ~= "connected" and h.status ~= "reconnecting"
                and meta and meta.source == "switchyard" and not meta.auto_connect)
            if is_unconfigured_sy then
                offline_hosts[#offline_hosts + 1] = entry
            else
                active_hosts[#active_hosts + 1] = entry
            end
        end
        local by_label = function(a, b) return a.label:lower() < b.label:lower() end
        table.sort(active_hosts, by_label)
        table.sort(offline_hosts, by_label)

        -- Optional Herdr migration bridge section (auto-hidden when disabled, hc unavailable, or daemon not running).
        local show_herdr = (not side2._settings or side2._settings.show_herdr_sidebar ~= false)
            and (not os.getenv("SIDE2_NO_USER_CONFIG"))
            and herdr_mod and herdr_mod.find_hc and herdr_mod.find_hc() ~= nil
            and (not herdr_mod.is_daemon_running or herdr_mod.is_daemon_running())
        local herdr_tree, herdr_snap = {}, nil
        local herdr_total = 0
        if show_herdr then
            herdr_tree, herdr_snap = herdr_mod.grouped_tree()
            for _, m in ipairs(herdr_tree) do herdr_total = herdr_total + m.count end
        end

        local row_h = lh * 2 + 12
        local tab_row_h = lh + 10
        local host_h = lh + 10
        local section_h = lh + 10
        local herdr_row_h = lh + 10

        -- Estimate total scrollable content height
        local total_h = 8
        for _, item in ipairs(active_hosts) do
            total_h = total_h + host_h + 2
            local hws = item.host.workspace
            local sp_list = hws and hws.spaces or {}
            for _, sp in ipairs(sp_list) do
                total_h = total_h + row_h + 4
                if is_space_expanded(s, item.host, hws, sp) then
                    local n_tabs = #(sp.tab_order or {})
                    if n_tabs > 0 then
                        total_h = total_h + n_tabs * (tab_row_h + 2) + 4
                    end
                end
            end
        end
        if #offline_hosts > 0 then
            total_h = total_h + section_h + 6
            if not s.offline_collapsed then
                total_h = total_h + #offline_hosts * (host_h + 2)
            end
        end
        if show_herdr then
            total_h = total_h + section_h + 10
            if not s.herdr_collapsed then
                if #herdr_tree == 0 then
                    total_h = total_h + herdr_row_h + 4
                else
                    for _, m in ipairs(herdr_tree) do
                        for _, sp in ipairs(m.spaces) do
                            total_h = total_h + host_h + 2
                            local key = m.machine .. "/" .. sp.name
                            if not (s.herdr_space_collapsed and s.herdr_space_collapsed[key]) then
                                total_h = total_h + #sp.items * (herdr_row_h + 2)
                            end
                        end
                    end
                end
            end
        end
        total_h = total_h + 12
        s.content_h = total_h

        local function draw_host_header(entry, y)
            local host = entry.host
            local hhit = ui.hit("host_" .. host.id, list_r.x + 6, y, list_r.w - 12, host_h)
            if hhit.hovered and ui.set_cursor then ui.set_cursor("pointer") end
            if host.active then
                d.rect(list_r.x + 6, y, list_r.w - 12, host_h, th.active_bg, 5)
            elseif hhit.hovered then
                d.rect(list_r.x + 6, y, list_r.w - 12, host_h, th.hover_bg, 5)
            end
            local dot_st = host.status == "connected" and "running"
                or (host.status == "reconnecting" and "attention" or "exited")
            T.status_dot(list_r.x + 16, y + math.floor(host_h / 2), 4, dot_st)
            local hlabel = entry.label
            if host.status ~= "connected" then hlabel = hlabel .. " (" .. tostring(host.status) .. ")" end
            local info = identities[host.id]
            local tag = host.id == "local" and "local" or ""
            if info then
                d.rect(list_r.x + 6, y + 3, 3, host_h - 6, info.color, 1)
                tag = info.is_remote and "REMOTE" or "LOCAL"
                local route = identity.transport_tag(info)
                if route and info.is_remote then tag = tag .. " · " .. route end
                if info.is_remote and host.status == "connected" and host.rtt_ms and host.rtt_ms > 0 then
                    tag = tag .. " · " .. tostring(math.floor(host.rtt_ms)) .. "ms"
                end
            elseif host.id ~= "local" and host.status == "connected" and host.rtt_ms and host.rtt_ms > 0 then
                tag = tostring(math.floor(host.rtt_ms)) .. "ms"
            end
            local tw = tag ~= "" and d.measure_text(tag) + 8 or 0
            d.text(list_r.x + 26, y + 5, T.truncate(hlabel, list_r.w - 40 - tw), host.active and th.ink or th.muted)
            if tw > 0 then
                d.rect(list_r.x + list_r.w - tw - 8, y + 4, tw, lh + 2, info and info.color_dim or th.chip_bg, 4)
                d.text(list_r.x + list_r.w - tw - 4, y + 5, tag, th.muted)
            end
            if hhit.hovered and host.error and host.error ~= "" then
                s.host_error = host.error
            end
            if hhit.clicked and side2.hosts then
                if host.status ~= "connected" and side2.hosts.reconnect then
                    side2.hosts.reconnect(host.id)
                end
                if side2.hosts.select then side2.hosts.select(host.id) end
            end
            if hhit.right_clicked and side2.hosts then
                local mx, my = ui.mouse()
                local items = {}
                if host.id ~= "local" then
                    items[#items + 1] = {label = "Reconnect " .. entry.label, action = function() side2.hosts.reconnect(host.id) end}
                    local meta = hosts_mod and hosts_mod.meta_for and hosts_mod.meta_for(host.id)
                    if meta and hosts_mod.save_to_fleet then
                        items[#items + 1] = {label = "Save to Fleet (Auto-Connect)", action = function()
                            local copy = {}
                            for k, v in pairs(meta) do copy[k] = v end
                            copy.auto_connect = true
                            hosts_mod.save_to_fleet(copy)
                            if side2.hosts.reconnect then side2.hosts.reconnect(host.id) end
                        end}
                    end
                    items[#items + 1] = {sep = true}
                end
                items[#items + 1] = {label = "Refresh Switchyard Hosts", action = function()
                    if hosts_mod and hosts_mod.reload then hosts_mod.reload(nil, {force_switchyard = true}) end
                end}
                items[#items + 1] = {label = "Add Remote Host…", action = function()
                    s.modal = {mode = "add_host", name_in = T.input_init(""), cwd_in = T.input_init("swatson@"), field = 1}
                end}
                if host.id ~= "local" then
                    items[#items + 1] = {sep = true}
                    items[#items + 1] = {label = "Remove Host", danger = true, action = function()
                        if hosts_mod then hosts_mod.edit(host.id) end
                    end}
                end
                T.open_menu(mx, my, items)
            end
            return y + host_h + 2
        end

        s.tab_rects = {}
        T.scroll_area("spaces_scroll", s, list_r, total_h, function(scroll)
            local y = list_r.y + 6 - scroll
            for _, entry in ipairs(active_hosts) do
                local host = entry.host
                y = draw_host_header(entry, y)

                local hws = host.workspace
                if hws and hws.spaces then
                    local htabs = {}
                    for _, t in ipairs(hws.tabs or {}) do htabs[t.id] = t end
                    local hst = host.statuses or {}
                    local function hstatus(sid) return hst[sid] or {} end
                    for i, sp in ipairs(hws.spaces) do
                        local active = host.active and sp.id == hws.active_space_id
                        local sp_key = host.id .. ":" .. tostring(sp.id)
                        local expanded = is_space_expanded(s, host, hws, sp)
                        local order = sp.tab_order or {}
                        local box = {x = list_r.x + 8, y = y, w = list_r.w - 16, h = row_h}
                        local sp_accent = (identities[host.id] and identity.space_color(host.id, sp, identities[host.id]))
                            or (identities[host.id] and identities[host.id].color) or th.accent
                        local chev_r = {x = box.x + 4, y = box.y, w = 16, h = row_h}
                        local plus_w = 20
                        local plus_r = {x = box.x + box.w - plus_w - 4, y = box.y + 4, w = plus_w, h = lh + 4}
                        local body_x = box.x + 20
                        local body_w = math.max(24, box.w - 20 - plus_w - 6)
                        local hit = ui.hit("space_" .. host.id .. "_" .. sp.id, body_x, box.y, body_w, box.h)
                        local chev_hit = ui.hit("space_exp_" .. host.id .. "_" .. sp.id, chev_r.x, chev_r.y, chev_r.w, chev_r.h)
                        local row_hovered = hit.hovered or chev_hit.hovered
                        if (row_hovered) and ui.set_cursor then ui.set_cursor("pointer") end

                        local custom = identities[host.id] and identity.space_accent(sp)
                        if active then
                            d.rect(box.x, box.y, box.w, box.h, th.active_bg, 6)
                            d.rect(box.x, box.y + 6, 3, box.h - 12, custom or sp_accent, 2)
                        elseif row_hovered then
                            d.rect(box.x, box.y, box.w, box.h, th.hover_bg, 6)
                        end

                        -- Expand/collapse chevron for nested tabs
                        if #order > 0 then
                            d.text(chev_r.x + 4, box.y + 5, expanded and "▾" or "▸",
                                chev_hit.hovered and th.ink or th.dim)
                        end

                        local counts = space_status_from(sp, htabs, hst)
                        local name_x = T.status_pips(body_x + 2, box.y + math.floor(lh / 2) + 5, counts)
                        local idx_str = (host.active and i <= 9) and tostring(i) or ""
                        if custom then
                            d.circle(name_x + 3, box.y + 5 + lh / 2, 3, custom)
                            name_x = name_x + 11
                        end

                        local right_reserve = plus_w + 8
                        local badge_w = 0
                        if counts.running > 0 then
                            local badge = tostring(counts.running)
                            badge_w = d.measure_text(badge) + 10
                            local bx = box.x + box.w - right_reserve - badge_w - 2
                            d.rect(bx, box.y + 4, badge_w, lh + 2, th.accent_dim, 4)
                            d.text(bx + 5, box.y + 5, badge, th.accent)
                            right_reserve = right_reserve + badge_w + 4
                        elseif idx_str ~= "" then
                            local iw = d.measure_text(idx_str) + 4
                            d.text(box.x + box.w - right_reserve - iw, box.y + 5, idx_str, th.dim)
                            right_reserve = right_reserve + iw + 4
                        end

                        d.text(name_x, box.y + 5, T.truncate(sp.name, math.max(12, box.x + box.w - right_reserve - name_x)),
                            active and th.ink or (th.text or th.ink))
                        local sub = T.short_path(sp.cwd)
                        if not expanded and #order > 0 then
                            sub = tostring(#order) .. ( #order == 1 and " tab · " or " tabs · ") .. sub
                        end
                        d.text(body_x + 4, box.y + lh + 7, T.truncate(sub, math.max(12, box.w - 26)), th.dim)

                        -- Per-space "+" New Tab template menu button
                        local plus_id = active and "new_tab_btn" or ("new_tab_" .. host.id .. "_" .. sp.id)
                        local plus_btn = T.button(plus_id, plus_r, "+", {
                            bg = active and (th.chip_bg or th.hover_bg) or 0x00000000,
                            fg = (active or row_hovered) and th.accent or th.dim,
                            hover_bg = th.hover_bg,
                        })
                        if plus_btn.clicked then
                            local items = {}
                            for _, tpl in ipairs(templates.list()) do
                                items[#items + 1] = {
                                    label = tpl.icon .. "  " .. tpl.title,
                                    action = function()
                                        if not host.active and side2.hosts and side2.hosts.select then
                                            side2.hosts.select(host.id)
                                        end
                                        s.space_expanded[sp_key] = nil
                                        templates.spawn_tab(tpl.id, sp)
                                    end,
                                }
                            end
                            T.open_menu(plus_r.x, plus_r.y + plus_r.h + 4, items)
                        end

                        local function select_space()
                            if not host.active and side2.hosts and side2.hosts.select then
                                side2.hosts.select(host.id)
                            end
                            if s.space_expanded[sp_key] == false then
                                s.space_expanded[sp_key] = nil
                            end
                            spaces.select(sp.id)
                            local active_tab = htabs[sp.active_tab_id]
                            if active_tab then
                                for _, n in ipairs(active_tab.nodes or {}) do
                                    if not n.is_split and n.kind == "terminal" and n.session_id > 0 then
                                        spaces.clear_flags(n.session_id)
                                    end
                                end
                            end
                        end
                        if y + row_h >= list_r.y and y <= list_r.y + list_r.h then
                            register_hint(box, entry.label .. "/" .. sp.name, select_space, "space")
                        end
                        if chev_hit.clicked and #order > 0 then
                            s.space_expanded[sp_key] = not expanded
                        elseif hit.clicked then
                            select_space()
                        end
                        if hit.right_clicked then
                            local mx, my = ui.mouse()
                            T.open_menu(mx, my, {
                                {label = "New Shell Tab", action = function()
                                    if not host.active and side2.hosts then side2.hosts.select(host.id) end
                                    templates.spawn_tab("shell", sp)
                                end},
                                {label = "New Claude Tab", action = function()
                                    if not host.active and side2.hosts then side2.hosts.select(host.id) end
                                    templates.spawn_tab("claude", sp)
                                end},
                                {label = "New Dev Split", action = function()
                                    if not host.active and side2.hosts then side2.hosts.select(host.id) end
                                    templates.spawn_tab("dev-split", sp)
                                end},
                                {sep = true},
                                {label = "Cycle Accent Color", action = function()
                                    if side2.state.info().host ~= host.id and
                                        not (side2.hosts and side2.hosts.select(host.id)) then return end
                                    -- IDs are scoped to a daemon. Read the current labels on that host.
                                    for _, current in ipairs(spaces.state().spaces or {}) do
                                        if current.id == sp.id then identity.cycle_space_color(current); break end
                                    end
                                end},
                                {label = "Rename Space", action = function()
                                    if not host.active and side2.hosts then side2.hosts.select(host.id) end
                                    s.modal = {
                                        mode = "rename",
                                        space = sp,
                                        name_in = T.input_init(sp.name),
                                        cwd_in = T.input_init(sp.cwd),
                                        field = 1,
                                    }
                                end},
                                {label = "Copy Directory", action = function()
                                    if side2.clipboard then side2.clipboard.set(sp.cwd or "") end
                                end},
                                {sep = true},
                                {label = "Delete Space", danger = true, action = function()
                                    if not host.active and side2.hosts then side2.hosts.select(host.id) end
                                    if #(hws.spaces or {}) > 1 then spaces.delete(sp.id) end
                                end},
                            })
                        end
                        y = y + row_h + 4

                        -- Nested tabs underneath this Space
                        if expanded and #order > 0 then
                            local rail_top = y
                            local tab_list_rects = {}
                            s.tab_rects[sp_key] = tab_list_rects
                            for _, tid in ipairs(order) do
                                local tab = htabs[tid]
                                if tab then
                                    local tab_active = active and tab.id == sp.active_tab_id
                                    local tr = {x = list_r.x + 22, y = y, w = list_r.w - 30, h = tab_row_h}
                                    tab_list_rects[#tab_list_rects + 1] = {tab_id = tab.id, y = tr.y, h = tr.h + 2}

                                    local close_r = {x = tr.x + tr.w - 20, y = tr.y + 2, w = 18, h = tr.h - 4}
                                    local thit = ui.hit("tab_" .. host.id .. "_" .. sp.id .. "_" .. tab.id,
                                        tr.x, tr.y, tr.w - (tab.pinned and 0 or 20), tr.h)
                                    local close_hit = not tab.pinned
                                        and ui.hit("tab_x_" .. host.id .. "_" .. tab.id, close_r.x, close_r.y, close_r.w, close_r.h) or nil

                                    if (thit.hovered or (close_hit and close_hit.hovered)) and ui.set_cursor then
                                        ui.set_cursor("pointer")
                                    end
                                    if tab_active then
                                        d.rect(tr.x, tr.y, tr.w, tr.h, th.active_bg, 5)
                                        d.rect(tr.x, tr.y + 4, 2, tr.h - 8, sp_accent, 1)
                                    elseif thit.hovered or (close_hit and close_hit.hovered) then
                                        d.rect(tr.x, tr.y, tr.w, tr.h, th.hover_bg, 5)
                                    end

                                    local icon = tab_icon(tab)
                                    local tcounts = T.count_tab(tab, hstatus)
                                    local ty = tr.y + math.floor((tr.h - lh) / 2)
                                    local lx = T.status_pips(tr.x + 7, tr.y + math.floor(tr.h / 2), tcounts)
                                    d.text(lx, ty, icon, tab_active and sp_accent or th.dim)
                                    lx = lx + d.measure_text(icon) + 5

                                    if s.rename and s.rename.host_id == host.id and s.rename.tab.id == tab.id then
                                        T.input_draw("tab_rename", s.rename.input, {
                                            x = lx, y = tr.y + 1,
                                            w = math.max(30, tr.w - (lx - tr.x) - 6), h = tr.h - 2,
                                        }, {focused = true})
                                    else
                                        local max_tw = math.max(12, tr.x + tr.w - lx - (tab.pinned and 8 or 22))
                                        d.text(lx, ty, T.truncate(tab.title, max_tw), tab_active and th.ink or th.muted)
                                    end

                                    if close_hit and (tab_active or thit.hovered or close_hit.hovered) then
                                        if close_hit.hovered then
                                            d.rect(close_r.x, close_r.y, close_r.w, close_r.h, 0x3b2b34ff, 4)
                                        end
                                        d.text(close_r.x + 5, ty, "×", close_hit.hovered and th.exited or th.dim)
                                    end
                                    if close_hit and close_hit.clicked then
                                        if not host.active and side2.hosts and side2.hosts.select then
                                            side2.hosts.select(host.id)
                                        end
                                        spaces.tab_close(tab.id)
                                    end

                                    local function select_tab()
                                        if not host.active and side2.hosts and side2.hosts.select then
                                            side2.hosts.select(host.id)
                                        end
                                        if not active then spaces.select(sp.id) end
                                        spaces.tab_select(sp.id, tab.id)
                                        for _, n in ipairs(tab.nodes or {}) do
                                            if not n.is_split and n.kind == "terminal" and n.session_id > 0 then
                                                spaces.clear_flags(n.session_id)
                                            end
                                        end
                                    end
                                    if y + tab_row_h >= list_r.y and y <= list_r.y + list_r.h then
                                        register_hint(tr, sp.name .. "/" .. tab.title, select_tab, "tab")
                                    end
                                    if thit.pressed and not s.drag_tab and #order > 1 then
                                        s.drag_tab = {host_id = host.id, space_id = sp.id, tab_id = tab.id}
                                        ui.capture("tab_drag_" .. host.id .. "_" .. tab.id)
                                    end
                                    if thit.clicked then select_tab() end
                                    if thit.double_clicked then
                                        s.rename = {host_id = host.id, tab = tab, input = T.input_init(tab.title)}
                                    end
                                    if thit.right_clicked then
                                        local mx, my = ui.mouse()
                                        local function ensure_host()
                                            if not host.active and side2.hosts and side2.hosts.select then
                                                side2.hosts.select(host.id)
                                            end
                                        end
                                        T.open_menu(mx, my, {
                                            {label = "Rename Tab", action = function()
                                                s.rename = {host_id = host.id, tab = tab, input = T.input_init(tab.title)}
                                            end},
                                            {label = tab.pinned and "Unpin Tab" or "Pin Tab", action = function()
                                                ensure_host()
                                                spaces.tab_update(tab.id, {
                                                    title = tab.title, pinned = not tab.pinned, active_leaf = tab.active_leaf,
                                                    nodes = templates.copy_nodes(tab.nodes), labels = tab.labels, meta = tab.meta,
                                                })
                                            end},
                                            {sep = true},
                                            {label = "Split Right (Shell)", action = function()
                                                ensure_host()
                                                templates.split_leaf(tab, tab.active_leaf, true, "terminal", sp.cwd)
                                            end},
                                            {label = "Split Down (Shell)", action = function()
                                                ensure_host()
                                                templates.split_leaf(tab, tab.active_leaf, false, "terminal", sp.cwd)
                                            end},
                                            {label = "Split Right (Editor)", action = function()
                                                ensure_host()
                                                templates.split_leaf(tab, tab.active_leaf, true, "editor", sp.cwd)
                                            end},
                                            {sep = true},
                                            {label = "Close Tab", danger = true, action = function()
                                                ensure_host()
                                                spaces.tab_close(tab.id)
                                            end},
                                        })
                                    end
                                    y = y + tab_row_h + 2
                                end
                            end
                            local rail_h = math.max(0, y - rail_top - 4)
                            if rail_h > 0 then
                                d.rect(list_r.x + 15, rail_top + 1, 1, rail_h, active and sp_accent or th.divider)
                            end
                            y = y + 4
                        end
                    end
                end
            end

            -- Switchyard-discovered hosts (collapsed by default so offline hosts stay tidy)
            if #offline_hosts > 0 then
                y = y + 4
                d.rect(list_r.x + 8, y, list_r.w - 16, 1, th.divider)
                y = y + 4
                local ohit = ui.hit("offline_hosts_hdr", list_r.x + 6, y, list_r.w - 12, section_h)
                if ohit.hovered and ui.set_cursor then ui.set_cursor("pointer") end
                local arrow = s.offline_collapsed and "▸ " or "▾ "
                d.text(list_r.x + 10, y + 4, arrow .. "FLEET (" .. tostring(#offline_hosts) .. ")", th.muted)
                if ohit.clicked then s.offline_collapsed = not s.offline_collapsed end
                y = y + section_h
                if not s.offline_collapsed then
                    for _, entry in ipairs(offline_hosts) do
                        y = draw_host_header(entry, y)
                    end
                end
            end

            -- Collapsible Herdr live migration bridge section
            if show_herdr then
                y = y + 6
                d.rect(list_r.x + 8, y, list_r.w - 16, 1, th.divider)
                y = y + 4
                local hdr_hit = ui.hit("herdr_sec_hdr", list_r.x + 6, y, list_r.w - 56, section_h)
                if hdr_hit.hovered and ui.set_cursor then ui.set_cursor("pointer") end
                local arrow = s.herdr_collapsed and "▸ " or "▾ "
                d.text(list_r.x + 10, y + 4, arrow .. "HERDR (" .. tostring(herdr_total) .. ")", th.muted)
                if hdr_hit.clicked then s.herdr_collapsed = not s.herdr_collapsed end

                local ref_btn = T.button("herdr_refresh_btn",
                    {x = list_r.x + list_r.w - 48, y = y + 2, w = 20, h = section_h - 4}, "↻",
                    {fg = th.muted, hover_bg = th.hover_bg})
                if ref_btn.clicked then
                    herdr_mod.invalidate_cache()
                    herdr_mod.cached_list(0)
                end
                local pick_btn = T.button("herdr_picker_btn",
                    {x = list_r.x + list_r.w - 26, y = y + 2, w = 20, h = section_h - 4}, "+",
                    {fg = th.accent, hover_bg = th.hover_bg})
                if pick_btn.clicked and side2.commands then
                    side2.commands.run("herdr.picker")
                end
                y = y + section_h

                if not s.herdr_collapsed then
                    if #herdr_tree == 0 then
                        local msg = (herdr_snap and herdr_snap.error) or "No live herdr sessions"
                        d.text(list_r.x + 14, y + 3, T.truncate(msg, list_r.w - 24), th.dim)
                        y = y + herdr_row_h + 2
                    else
                        s.herdr_space_collapsed = s.herdr_space_collapsed or {}
                        for _, m in ipairs(herdr_tree) do
                            for _, sp in ipairs(m.spaces) do
                                local skey = m.machine .. "/" .. sp.name
                                local collapsed = s.herdr_space_collapsed[skey] == true
                                local sh = ui.hit("herdr_sp_" .. skey, list_r.x + 6, y, list_r.w - 12, host_h)
                                if sh.hovered then
                                    if ui.set_cursor then ui.set_cursor("pointer") end
                                    d.rect(list_r.x + 6, y, list_r.w - 12, host_h, th.hover_bg, 4)
                                end
                                T.status_dot(list_r.x + 15, y + math.floor(host_h / 2), 3.5, sp.dot)
                                local prefix = collapsed and "▸ " or "▾ "
                                local glabel = prefix .. m.machine .. " / " .. sp.name
                                d.text(list_r.x + 24, y + 5, T.truncate(glabel, list_r.w - 50), th.muted)
                                local cnt = tostring(#sp.items)
                                d.text(list_r.x + list_r.w - d.measure_text(cnt) - 12, y + 5, cnt, th.dim)
                                if sh.clicked then s.herdr_space_collapsed[skey] = not collapsed end
                                y = y + host_h + 2

                                if not collapsed then
                                    for _, item in ipairs(sp.items) do
                                        local box = {x = list_r.x + 12, y = y, w = list_r.w - 20, h = herdr_row_h}
                                        local ihit = ui.hit("herdr_it_" .. item.address, box.x, box.y, box.w, box.h)
                                        local attached_tab = herdr_mod.find_attached_tab(item.address, ws_state)
                                        if ihit.hovered then
                                            if ui.set_cursor then ui.set_cursor("pointer") end
                                            d.rect(box.x, box.y, box.w, box.h, th.hover_bg, 4)
                                        elseif attached_tab then
                                            d.rect(box.x, box.y, box.w, box.h, th.row_alt or th.chip_bg or th.hover_bg, 4)
                                        end
                                        T.status_dot(box.x + 10, box.y + math.floor(herdr_row_h / 2), 3, herdr_mod.status_dot(item))
                                        local label = (item.tab_name ~= "" and item.tab_name)
                                            or (item.name ~= "" and item.name)
                                            or item.short_id
                                        local badge = (item.agent ~= "" and item.agent ~= "shell") and item.agent or ""
                                        if attached_tab then badge = badge ~= "" and (badge .. " · open") or "open" end
                                        local bw = badge ~= "" and (d.measure_text(badge) + 8) or 0
                                        d.text(box.x + 20, box.y + 4, T.truncate(label, box.w - 24 - bw), attached_tab and th.ink or (th.text or th.ink))
                                        if badge ~= "" then
                                            d.text(box.x + box.w - bw + 2, box.y + 4, badge, attached_tab and th.accent or th.dim)
                                        end
                                        local function open_herdr()
                                            herdr_mod.attach_or_focus(item)
                                        end
                                        if y + herdr_row_h >= list_r.y and y <= list_r.y + list_r.h then
                                            register_hint(box, "hc:" .. label, open_herdr)
                                        end
                                        if ihit.clicked then open_herdr() end
                                        if ihit.right_clicked then
                                            local mx, my = ui.mouse()
                                            T.open_menu(mx, my, {
                                                {label = attached_tab and "Focus Attached Tab" or "Attach Live Tab", action = function()
                                                    herdr_mod.attach_or_focus(item)
                                                end},
                                                {label = "Attach in Split", action = function()
                                                    local ws = spaces.state()
                                                    local active_tab
                                                    for _, sp_cur in ipairs(ws.spaces or {}) do
                                                        if sp_cur.id == ws.active_space_id then
                                                            for _, tb in ipairs(ws.tabs or {}) do
                                                                if tb.id == sp_cur.active_tab_id then active_tab = tb; break end
                                                            end
                                                            break
                                                        end
                                                    end
                                                    herdr_mod.attach_split(item, active_tab)
                                                end},
                                                {sep = true},
                                                {label = "Graduate to Native SIDE2", action = function()
                                                    herdr_mod.graduate_to_native(item)
                                                end},
                                            })
                                        end
                                        y = y + herdr_row_h + 2
                                    end
                                end
                            end
                        end
                    end
                end
            end
        end)

        -- Bottom rail controls: Inbox/Cmd/Prefs layered over Files/Grid/Active
        local fy = r.y + r.h - footer_h
        d.rect(r.x, fy, r.w - 1, footer_h, th.rail_bg)
        d.rect(r.x, fy, r.w - 1, 1, th.divider)
        local btn_bg = th.chip_bg or th.hover_bg

        local attn_items = (side2.hosts and side2.hosts.attention_items and side2.hosts.attention_items()) or {}
        local attn_count = #attn_items
        local top_cols = T.row({x = r.x + 6, y = fy + 4, w = r.w - 13, h = footer_row_h},
            {{flex = 1}, {flex = 1}, {flex = 1}}, {gap = 4})
        local inbox_lbl = attn_count > 0 and ("● " .. tostring(attn_count)) or "Inbox"
        if T.button("act_inbox", top_cols[1], inbox_lbl, {
            bg = attn_count > 0 and 0x3a241cff or btn_bg,
            fg = attn_count > 0 and 0xf2a65aff or th.muted,
        }).clicked then
            side2.commands.run("view.inbox_toggle")
        end
        if T.button("act_palette", top_cols[2], "Cmd", {
            bg = btn_bg,
            fg = th.accent,
        }).clicked then
            side2.commands.run("palette.open")
        end
        if T.button("act_settings", top_cols[3], "Prefs", {
            bg = btn_bg,
            fg = th.muted,
        }).clicked then
            side2.commands.run("settings.open")
        end

        local cols = T.row({x = r.x + 6, y = fy + 4 + footer_row_h + 4, w = r.w - 13, h = footer_row_h},
            {{flex = 1}, {flex = 1}, {flex = 1}}, {gap = 4})
        local files_btn = T.button("toggle_explorer", cols[1], "Files", {
            active = s.explorer_open,
            bg = btn_bg,
            fg = s.explorer_open and th.accent or th.muted,
        })
        if files_btn.clicked then
            side2.commands.run("view.explorer_toggle")
        end
        local ov_btn = T.button("open_overview", cols[2], "Grid", {
            bg = btn_bg,
            fg = th.muted,
        })
        if ov_btn.clicked then
            side2.commands.run("view.overview_toggle")
        end
        local act_btn = T.button("open_active_agents", cols[3], "Active", {
            bg = btn_bg,
            fg = th.muted,
        })
        if act_btn.clicked and side2.commands then
            if side2.commands.get and side2.commands.get("view.active_agents_toggle") then
                side2.commands.run("view.active_agents_toggle")
            else
                side2.commands.run("view.inbox_toggle")
            end
        end
    end,

    -- Drawn at root z-layer when modal is open so it spans the full window cleanly
    draw_modal = function(s, d, w, h)
        if not s.modal then return end
        local th = T.theme
        local _, lh = d.measure_text("M")
        d.rect(0, 0, w, h, th.overlay or 0x060a0ecc)
        local mw = math.min(440, w - 40)
        local two_fields = s.modal.mode == "new" or s.modal.mode == "add_host"
        local mh = two_fields and (lh * 6 + 76) or (lh * 4 + 54)
        local mx = math.floor((w - mw) / 2)
        local my = math.floor((h - mh) / 3)
        d.shadow(mx, my, mw, mh, 10, 12, th.shadow)
        T.panel({x = mx, y = my, w = mw, h = mh}, th.panel_bg, th.panel_border, 10)
        local title = s.modal.mode == "add_host" and "Add Remote SSH Host"
            or (s.modal.mode == "new" and "New Space" or "Rename Space")
        d.text(mx + 16, my + 14, title, th.ink)
        local y = my + lh + 26
        d.text(mx + 16, y, s.modal.mode == "add_host" and "Host ID / Label" or "Name", th.muted)
        y = y + lh + 4
        local h1 = T.input_draw("modal_name", s.modal.name_in, {x = mx + 16, y = y, w = mw - 32, h = lh + 12}, {
            focused = s.modal.field == 1,
            placeholder = s.modal.mode == "add_host" and "chungus2" or "Space name",
        })
        if h1.clicked then s.modal.field = 1 end
        y = y + lh + 20
        if two_fields then
            d.text(mx + 16, y, s.modal.mode == "add_host"
                and "SSH Target (Tab to switch field)"
                or "Working Directory (Tab to switch field)", th.muted)
            y = y + lh + 4
            local h2 = T.input_draw("modal_cwd", s.modal.cwd_in, {x = mx + 16, y = y, w = mw - 32, h = lh + 12}, {
                focused = s.modal.field == 2,
                placeholder = s.modal.mode == "add_host" and "user@host" or "/path/to/project",
            })
            if h2.clicked then s.modal.field = 2 end
            y = y + lh + 22
        end
        local cancel_b = T.button("modal_cancel", {x = mx + mw - 176, y = my + mh - lh - 22, w = 74, h = lh + 10}, "Cancel", {
            bg = th.hover_bg,
        })
        local ok_lbl = s.modal.mode == "add_host" and "Connect"
            or (s.modal.mode == "new" and "Create" or "Save")
        local ok_b = T.button("modal_ok", {x = mx + mw - 94, y = my + mh - lh - 22, w = 78, h = lh + 10},
            ok_lbl, {
                bg = th.accent_dim, fg = th.accent,
            })
        if cancel_b.clicked then s.modal = nil end
        if ok_b.clicked then
            local m = s.modal
            local name = (m.name_in.text or ""):gsub("^%s+", ""):gsub("%s+$", "")
            if name == "" then name = m.mode == "add_host" and "remote" or "Space" end
            if m.mode == "add_host" then
                local ssh = (m.cwd_in.text or ""):gsub("^%s+", ""):gsub("%s+$", "")
                if side2.hosts and ssh ~= "" then
                    ui.load("hosts.lua").edit(name, {id = name, label = name, ssh = ssh, auto_connect = true})
                end
            elseif m.mode == "new" then
                local cwd = (m.cwd_in.text or ""):gsub("^%s+", ""):gsub("%s+$", "")
                local sid = spaces.create(name, cwd, {}, "")
                spaces.select(sid)
                local st = spaces.state()
                for _, sp in ipairs(st.spaces or {}) do
                    if sp.id == sid then templates.spawn_tab("dev-split", sp); break end
                end
            elseif m.mode == "rename" and m.space then
                spaces.update(m.space.id, {
                    name = name,
                    cwd = m.space.cwd,
                    active_tab_id = m.space.active_tab_id,
                    labels = m.space.labels,
                    meta = m.space.meta,
                })
            end
            s.modal = nil
        end
    end,
}
