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

local function load_optional(name)
    local ok, mod = pcall(ui.load, name)
    return ok and mod or nil
end

local function register_hint(rect, label, action)
    if side2._hints_add and rect then
        pcall(side2._hints_add, {rect = rect, kind = "space", label = label, action = action})
    end
end

return {
    space_status_from = space_status_from,
    init = function(s)
        s.scroll = 0
        s.content_h = 0
        s.modal = nil -- { mode = "new" | "rename" | "add_host", space_id, name_in, cwd_in, field = 1 }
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
        local footer_h = lh + 22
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
        local host_h = lh + 10
        local section_h = lh + 10
        local herdr_row_h = lh + 10

        -- Estimate total scrollable content height
        local total_h = 8
        for _, item in ipairs(active_hosts) do
            total_h = total_h + host_h + 2
            local sp_list = item.host.workspace and item.host.workspace.spaces or {}
            total_h = total_h + #sp_list * (row_h + 4)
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
                    for i, sp in ipairs(hws.spaces) do
                        local active = host.active and sp.id == hws.active_space_id
                        local box = {x = list_r.x + 8, y = y, w = list_r.w - 16, h = row_h}
                        local hit = ui.hit("space_" .. host.id .. "_" .. sp.id, box.x, box.y, box.w, box.h)
                        if hit.hovered and ui.set_cursor then ui.set_cursor("pointer") end
                        local custom = identities[host.id] and identity.space_accent(sp)
                        if active then
                            d.rect(box.x, box.y, box.w, box.h, th.active_bg, 6)
                            d.rect(box.x, box.y + 6, 3, box.h - 12, custom or (identities[host.id] or {}).color or th.accent, 2)
                        elseif hit.hovered then
                            d.rect(box.x, box.y, box.w, box.h, th.hover_bg, 6)
                        end
                        local counts = space_status_from(sp, htabs, hst)
                        local name_x = T.status_pips(box.x + 10, box.y + math.floor(lh / 2) + 5, counts)
                        local idx_str = (host.active and i <= 9) and tostring(i) or ""
                        if custom then
                            d.circle(name_x + 3, box.y + 5 + lh / 2, 3, custom)
                            name_x = name_x + 11
                        end
                        d.text(name_x, box.y + 5, T.truncate(sp.name, box.x + box.w - 26 - name_x), active and th.ink or (th.text or th.ink))
                        if counts.running > 0 then
                            local badge = tostring(counts.running)
                            local bw = d.measure_text(badge) + 10
                            d.rect(box.x + box.w - bw - 6, box.y + 4, bw, lh + 2, th.accent_dim, 4)
                            d.text(box.x + box.w - bw - 1, box.y + 5, badge, th.accent)
                        elseif idx_str ~= "" then
                            d.text(box.x + box.w - 16, box.y + 5, idx_str, th.dim)
                        end
                        local sub = T.short_path(sp.cwd)
                        d.text(box.x + 24, box.y + lh + 7, T.truncate(sub, box.w - 30), th.dim)

                        local function select_space()
                            if not host.active and side2.hosts and side2.hosts.select then
                                side2.hosts.select(host.id)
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
                            register_hint(box, entry.label .. "/" .. sp.name, select_space)
                        end
                        if hit.clicked then select_space() end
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

        -- Bottom rail controls: Files, Grid, Active Agents
        local fy = r.y + r.h - footer_h
        d.rect(r.x, fy, r.w - 1, footer_h, th.rail_bg)
        d.rect(r.x, fy, r.w - 1, 1, th.divider)
        local cols = T.row({x = r.x + 6, y = fy + 4, w = r.w - 13, h = footer_h - 8}, {{flex = 1}, {flex = 1}, {flex = 1}}, {gap = 4})
        local btn_bg = th.chip_bg or th.hover_bg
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
