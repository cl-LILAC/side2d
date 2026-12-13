local d, api, ui = side2.draw, side2.state, side2.ui
local spaces = side2.spaces
local T = ui.load("toolkit.lua")
local templates = ui.load("templates.lua")
local nav = ui.load("navigation.lua")
local W = ui.load("pane_windows.lua")
local Z = ui.load("pane_zoom.lua")
local P = ui.load("pane_popout.lua")
local FX = ui.load("shader_fx.lua")
local I = ui.load("identity.lua")
local HV = ui.load("panes/harness_view.lua")
local CS = ui.load("config_sync.lua")

local default_split = 0.5

local function select_id(ids, preferred)
    for _, id in ipairs(ids) do
        if id == preferred then return id end
    end
    return ids[1]
end

local function persist_windows(s)
    local rows = {("side2/1 %s %d %d %.4f"):format(api.focus(), s.term or 1, s.buf or 1, s.split or default_split)}
    local function escape(v) return (v:gsub("[^%w ]", function(c) return ("%%%02x"):format(c:byte()) end)) end
    for _, id in ipairs(side2.window.list()) do
        local w = side2.window.describe(id)
        if not (w.role and w.role:match("^pane:")) then
            rows[#rows + 1] = ("%d %d %s|%s"):format(w.width, w.height, escape(w.role), escape(w.title))
        end
    end
    api.layout_set(table.concat(rows, "\n"))
end

local function active_space_and_tab()
    local ws = spaces.state()
    local sp, tab
    for _, x in ipairs(ws.spaces or {}) do
        if x.id == ws.active_space_id then sp = x; break end
    end
    if not sp and ws.spaces and #ws.spaces > 0 then sp = ws.spaces[1] end
    if sp then
        for _, t in ipairs(ws.tabs or {}) do
            if t.id == sp.active_tab_id then tab = t; break end
        end
        if not tab then
            for _, t in ipairs(ws.tabs or {}) do
                if t.space_id == sp.id then tab = t; break end
            end
        end
    end
    return ws, sp, tab
end

local function ensure_default_space(s)
    local ws = spaces.state()
    if #(ws.spaces or {}) > 0 then return end
    local cwd = ui.cwd and ui.cwd() or ""
    local name = cwd:match("[^/]+$") or "Workspace"
    local sid = spaces.create(name, "", {}, "")
    spaces.select(sid)
    local tid = spaces.tab_create(sid, {
        title = "Dev Split",
        pinned = false,
        nodes = {
            {is_split = true, vertical = true, ratio = s.split or default_split, first = 2, second = 3},
            {is_split = false, kind = "editor", buffer_id = s.buf or 1},
            {
                is_split = false,
                kind = "terminal",
                session_id = s.term or 1,
                keep = {enabled = true, template = "shell", cwd = "", argv = {}},
            },
        },
        labels = {template = "dev-split"},
        meta = "",
    })
    spaces.tab_select(sid, tid)
end

-- Pass E: spatial pane focus, layout, tab and agent/space QoL commands.
-- All are global (work from terminals) and use Alt / Ctrl+Shift / Ctrl+Alt /
-- Ctrl+digit / Ctrl+PageUp chords so plain Ctrl+A..Z stays with the terminal.
local function register_pass_e_commands(s, C)
    nav = ui.load("navigation.lua")
    local dirs = {
        {"left", "Left", "Alt+H"},
        {"down", "Down", "Alt+J"},
        {"up", "Up", "Alt+K"},
        {"right", "Right", "Alt+L"},
    }
    for _, d in ipairs(dirs) do
        C.register("pane.focus_" .. d[1], {
            title = "Focus Pane " .. d[2],
            category = "Panes",
            shortcut = d[3],
            chords = {"Ctrl+Alt+" .. d[2], "Space f " .. d[2], "Alt+Space f " .. d[2]},
            run = function() return nav.focus_dir(s, d[1]) end,
        })
    end
    C.register("pane.focus_previous", {
        title = "Focus Previous Pane (Ping-Pong)",
        category = "Panes",
        shortcut = "Alt+;",
        run = function() return nav.focus_previous_pane(s) end,
    })
    C.register("pane.cycle_next", {
        title = "Cycle to Next Pane",
        category = "Panes",
        shortcut = "Alt+]",
        run = function() return nav.cycle(1) end,
    })
    C.register("pane.cycle_prev", {
        title = "Cycle to Previous Pane",
        category = "Panes",
        shortcut = "Alt+[",
        run = function() return nav.cycle(-1) end,
    })
    local resize = {
        {"left", "Move Split Divider Left (-5%)", "Alt+Shift+H"},
        {"down", "Move Split Divider Down (+5%)", "Alt+Shift+J"},
        {"up", "Move Split Divider Up (-5%)", "Alt+Shift+K"},
        {"right", "Move Split Divider Right (+5%)", "Alt+Shift+L"},
    }
    for _, r in ipairs(resize) do
        C.register("pane.resize_" .. r[1], {
            title = r[2],
            category = "Panes",
            shortcut = r[3],
            run = function() return nav.resize(r[1], 0.05) end,
        })
    end
    C.register("pane.equalize", {
        title = "Equalize Split Sizes",
        category = "Panes",
        shortcut = "Alt+Shift+=",
        run = function() return nav.equalize() end,
    })
    C.register("pane.swap_sibling", {
        title = "Swap Pane With Sibling",
        category = "Panes",
        shortcut = "Alt+Shift+X",
        run = function() return nav.swap_sibling() end,
    })

    for i = 1, 9 do
        C.register("tab.jump_" .. i, {
            title = i == 9 and "Jump to Last Tab" or ("Jump to Tab " .. i),
            category = "Tabs",
            shortcut = "Ctrl+" .. i,
            run = function() return nav.jump_tab(i == 9 and "last" or i) end,
        })
    end
    C.register("tab.next", {
        title = "Next Tab",
        category = "Tabs",
        shortcut = "Ctrl+PageDown",
        run = function() return nav.step_tab(1) end,
    })
    C.register("tab.prev", {
        title = "Previous Tab",
        category = "Tabs",
        shortcut = "Ctrl+PageUp",
        run = function() return nav.step_tab(-1) end,
    })
    C.register("tab.move_right", {
        title = "Move Tab Right",
        category = "Tabs",
        shortcut = "Ctrl+Shift+PageDown",
        run = function() return nav.move_tab(1) end,
    })
    C.register("tab.move_left", {
        title = "Move Tab Left",
        category = "Tabs",
        shortcut = "Ctrl+Shift+PageUp",
        run = function() return nav.move_tab(-1) end,
    })
    C.register("tab.new_picker", {
        title = "New Tab from Template / Agent…",
        category = "Tabs",
        shortcut = "Alt+Shift+N",
        run = function()
            local pal = ui.state("palette")
            if pal then ui.load("panes/palette.lua").open_query(pal, s, "New Tab: ") end
        end,
    })

    C.register("agent.next_attention", {
        title = "Jump to Next Agent Needing Attention",
        category = "Agents",
        shortcut = "Alt+A",
        run = function() return nav.next_attention(s) end,
    })
    C.register("space.toggle_last", {
        title = "Toggle Last Active Space",
        category = "Spaces",
        shortcut = "Alt+0",
        run = function() return nav.toggle_last_space(s) end,
    })
end

local function register_shell_commands(s)
    local C = side2.commands
    if not C then return end
    C.register("view.sidebar_toggle", {
        title = "Toggle Spaces Sidebar",
        category = "View",
        shortcut = "Ctrl+Shift+B",
        chords = {{"Ctrl+B", when = "editor"}, "Space b s", "Space f Shift+B", "Alt+Space b s"},
        run = function() s.sidebar_open = not s.sidebar_open end,
    })
    C.register("view.explorer_toggle", {
        title = "Toggle Space File Explorer",
        category = "View",
        shortcut = "Ctrl+E",
        when = "editor",
        chords = {"Space f e", "Alt+Space f e"},
        run = function() s.explorer_open = not s.explorer_open end,
    })
    C.register("picker.files", {
        title = "Find Files in Space",
        category = "Navigation",
        shortcut = "Alt+P",
        chords = {"Space f f", "Alt+Space f f"},
        run = function()
            local pk = ui.state("picker")
            if pk then ui.load("panes/picker.lua").open(pk, "files") end
        end,
    })
    C.register("picker.grep", {
        title = "Grep in Space",
        category = "Navigation",
        shortcut = "Ctrl+Shift+F",
        chords = {"Space f g", "Alt+Space f g"},
        run = function()
            local pk = ui.state("picker")
            if pk then ui.load("panes/picker.lua").open(pk, "grep") end
        end,
    })
    C.register("editor.save", {
        title = "Save Active Buffer",
        category = "Edit",
        when = "editor",
        chords = {"Space f s", "Alt+Space f s"},
        run = function()
            pcall(side2.editor.save, "")
        end,
    })
    C.register("palette.open", {
        title = "Command Palette",
        category = "General",
        shortcut = "Ctrl+Shift+P",
        chords = {"Alt+Space p p"},
        run = function()
            local pal = ui.state("palette")
            if pal then
                local mod = ui.load("panes/palette.lua")
                mod.toggle(pal, s)
            end
        end,
    })
    C.register("settings.open", {
        title = "Open Settings (Fonts & Keybinds)",
        category = "General",
        shortcut = "Ctrl+,",
        chords = {"Alt+Space ,"},
        run = function()
            local st = ui.state("settings")
            if st then
                local mod = ui.load("panes/settings.lua")
                mod.toggle(st)
            end
        end,
    })
    C.register("settings.keybinds", {
        title = "Edit Keybindings…",
        category = "General",
        run = function()
            local st = ui.state("settings")
            if st then
                local mod = ui.load("panes/settings.lua")
                mod.toggle(st, "keybinds")
            end
        end,
    })
    C.register("view.overview_toggle", {
        title = "Toggle Mission Control Overview",
        category = "View",
        shortcut = "Alt+O",
        run = function()
            local ov = ui.state("overview")
            if ov then
                local mod = ui.load("panes/overview.lua")
                mod.toggle(ov)
            end
        end,
    })
    C.register("view.inbox_toggle", {
        title = "Toggle Cross-Host Attention Inbox",
        category = "Agents",
        shortcut = "Alt+I",
        chords = {"Alt+Space a i"},
        run = function()
            local ib = ui.state("inbox")
            if ib then
                local mod = ui.load("panes/inbox.lua")
                mod.toggle(ib)
            end
        end,
    })
    C.register("view.inspector_toggle", {
        title = "Toggle Live UI Inspector",
        category = "View",
        shortcut = "Ctrl+Shift+I",
        chords = {"Alt+Space u i"},
        run = function()
            local insp = ui.state("inspector")
            if insp then
                local mod = ui.load("panes/inspector.lua")
                mod.toggle(insp)
            end
        end,
    })
    C.register("view.results_toggle", {
        title = "Toggle Project Results Panel",
        category = "View",
        shortcut = "Alt+R",
        chords = {"Alt+Space r r"},
        run = function() s.results_open = not s.results_open end,
    })
    C.register("view.results_open", {
        title = "Open Project Results Panel",
        category = "View",
        run = function() s.results_open = true end,
    })
    C.register("results.next", {
        title = "Next Result / Diagnostic",
        category = "Navigation",
        shortcut = "F8",
        run = function()
            s.results_open = true
            local rs = ui.state("results")
            if rs then ui.load("panes/results.lua").step(rs, 1) end
        end,
    })
    C.register("results.prev", {
        title = "Previous Result / Diagnostic",
        category = "Navigation",
        shortcut = "Shift+F8",
        run = function()
            s.results_open = true
            local rs = ui.state("results")
            if rs then ui.load("panes/results.lua").step(rs, -1) end
        end,
    })
    C.register("view.task_review_toggle", {
        title = "Toggle Agent Task Review Workspace",
        category = "Agents",
        shortcut = "Alt+T",
        chords = {"Alt+Space a r"},
        run = function()
            local tr = ui.state("task_review")
            if tr then
                local mod = ui.load("panes/task_review.lua")
                mod.toggle(tr)
            end
        end,
    })
    side2.keys.bind("Ctrl+Shift+Space", "view.overview_toggle")
    C.register("space.new", {
        title = "New Space…",
        category = "Spaces",
        run = function()
            s.sidebar_open = true
            local sb = ui.state("sidebar")
            if sb then
                local mod = ui.load("panes/sidebar.lua")
                mod.open_new_space(sb)
            end
        end,
    })
    C.register("hosts.add", {
        title = "Add Remote SSH Host…",
        category = "Hosts",
        run = function()
            s.sidebar_open = true
            local sb = ui.state("sidebar")
            if sb then
                local mod = ui.load("panes/sidebar.lua")
                mod.open_add_host(sb)
            end
        end,
    })
    for i = 1, 9 do
        C.register("space.switch_" .. i, {
            title = "Switch to Space " .. i,
            category = "Spaces",
            shortcut = "Alt+" .. i,
            run = function()
                local ws = spaces.state()
                local sp = ws.spaces and ws.spaces[i]
                if sp then spaces.select(sp.id) end
            end,
        })
    end
    for _, tpl in ipairs(templates.list()) do
        C.register("tab.new_" .. tpl.id, {
            title = "New Tab: " .. tpl.title,
            category = "Tabs",
            -- Ctrl+Shift+T works everywhere (terminals too); plain Ctrl+T stays editor-only.
            shortcut = tpl.id == "shell" and "Ctrl+Shift+T" or nil,
            chords = tpl.id == "shell"
                and {{"Ctrl+T", when = "editor"}, "Alt+Space t n"} or nil,
            run = function()
                local _, sp = active_space_and_tab()
                templates.spawn_tab(tpl.id, sp)
            end,
        })
    end
    C.register("pane.split_right", {
        title = "Split Pane Right (Shell)",
        category = "Panes",
        shortcut = "Ctrl+\\",
        run = function()
            local _, sp, tab = active_space_and_tab()
            if sp and tab then templates.split_leaf(tab, nav.current_leaf(tab), true, "terminal", sp.cwd) end
        end,
    })
    C.register("pane.split_down", {
        title = "Split Pane Down (Shell)",
        category = "Panes",
        shortcut = "Ctrl+Shift+\\",
        chords = {"Alt+Shift+-"},
        run = function()
            local _, sp, tab = active_space_and_tab()
            if sp and tab then templates.split_leaf(tab, nav.current_leaf(tab), false, "terminal", sp.cwd) end
        end,
    })
    C.register("pane.split_editor", {
        title = "Split Pane Right (Editor)",
        category = "Panes",
        shortcut = "Alt+Shift+E",
        run = function()
            local _, sp, tab = active_space_and_tab()
            if sp and tab then templates.split_leaf(tab, nav.current_leaf(tab), true, "editor", sp.cwd) end
        end,
    })
    C.register("pane.zoom_toggle", {
        title = "Toggle Zoom Active Pane",
        category = "Panes",
        shortcut = "Ctrl+Shift+Z",
        run = function() s.zoomed = not s.zoomed end,
    })
    C.register("pane.close", {
        title = "Close Active Pane / Tab",
        category = "Panes",
        shortcut = "Ctrl+Shift+W",
        run = function()
            local _, _, tab = active_space_and_tab()
            if tab then templates.close_leaf(tab, nav.current_leaf(tab) or tab.active_leaf) end
        end,
    })
    register_pass_e_commands(s, C)
    pcall(function()
        local ps = ui.load("panes/pane_switcher.lua")
        if ps and ps.register then ps.register() end
    end)
    pcall(function()
        if nav and nav.register_actions then nav.register_actions(s) end
    end)
    pcall(function()
        local hints = ui.load("panes/hints.lua")
        if hints and hints.register then hints.register(s) end
    end)
    pcall(function()
        local aa = ui.load("panes/active_agents.lua")
        if aa and aa.register then aa.register() end
    end)
    pcall(function()
        local hm = ui.load("hosts.lua")
        if hm and hm.register_commands then hm.register_commands(s, C) end
    end)
    pcall(function()
        if CS and CS.register_commands then CS.register_commands(s, C) end
    end)
    pcall(function()
        if HV and HV.register then HV.register(s) end
    end)
    pcall(function()
        if FX and FX.register then FX.register(s) end
    end)
    pcall(function()
        local tl = ui.load("overlays/terminal_links.lua")
        if tl and tl.register then tl.register() end
    end)
    pcall(function()
        local h = ui.load("herdr.lua")
        if h and h.register_commands then h.register_commands(s, C) end
    end)
end

local function draw_recoverable_card(s, tab, leaf_idx, node, r)
    local th = T.theme
    local _, lh = d.measure_text("M")
    d.rect(r.x, r.y, r.w, r.h, th.terminal_bg)
    local cw = math.min(420, math.max(180, r.w - 32))
    local ch = lh * 5 + 56
    local cx = r.x + math.floor((r.w - cw) / 2)
    local cy = r.y + math.floor((r.h - ch) / 2)
    d.shadow(cx, cy, cw, ch, 10, 10, th.shadow)
    T.panel({x = cx, y = cy, w = cw, h = ch}, th.panel_bg, th.recoverable, 10)

    local keep = node.keep or {}
    local harness = keep.harness or ""
    local ext_id = keep.external_session_id or ""
    local short_id = #ext_id > 12 and (ext_id:sub(1, 12) .. "…") or ext_id
    local heading = (harness ~= "" and ext_id ~= "")
        and ("Recoverable " .. harness .. " Session")
        or "Recoverable Terminal"
    d.text(cx + 16, cy + 14, T.truncate(heading, cw - 32), th.ink)
    local detail = ext_id ~= "" and ("Session ID: " .. short_id)
        or ("Dir: " .. T.short_path(keep.cwd))
    local host = api.info().host or "local"
    local err = templates.resume_error(host, tab, leaf_idx)
    local st = (node.session_id or 0) > 0 and spaces.status(node.session_id) or {}
    if err then detail = "Resume failed: " .. err
    elseif st.exit_status and st.exit_status >= 0 then detail = detail .. " · Exit " .. st.exit_status end
    d.text(cx + 16, cy + lh + 22, T.truncate(detail, cw - 32), err and th.attention or th.muted)
    local argv = templates.resume_argv(keep)
    local cmd_preview = #argv > 0 and table.concat(argv, " ") or "$SHELL"
    d.text(cx + 16, cy + lh * 2 + 28, T.truncate("$ " .. cmd_preview, cw - 32), th.accent)

    local btn_label = (harness ~= "" and ext_id ~= "")
        and ("Resume " .. harness .. " (" .. short_id .. ")")
        or "Restart Session"
    local btn = T.button("resume_" .. tab.id .. "_" .. leaf_idx,
        {x = cx + 16, y = cy + ch - lh - 22, w = cw - 32, h = lh + 12},
        btn_label, {bg = th.accent_dim, fg = th.accent})
    if btn.clicked then
        templates.resume_leaf(host, tab, leaf_idx, true)
    end
end

local function draw_leaf_contents(s, ws, sp, tab, node_idx, r, summaries, mounted_editors, opts, view)
    local th = T.theme
    local node = tab.nodes and tab.nodes[node_idx]
    if not node then return end
    local outer = r
    local id_on = I and I.enabled and I.enabled()
    if I and I.pane_content_rect then
        r = I.pane_content_rect(d, outer, view)
    end
    local active_space_id = sp and sp.id
    local drew_tool = W.mount_tool(tab, node_idx, r, s)
    if not drew_tool then
        local pad = 8
        local info = api.info()
        if node.kind == "editor" then
            local bid = (node.buffer_id and node.buffer_id > 0) and node.buffer_id or (s.buf or 1)
            d.rect(r.x, r.y, r.w, r.h, th.editor_bg)
            if not id_on and info.focus == "editor" and info.buffer == bid then
                d.rect(r.x, r.y, r.w, 2, th.accent)
            end
            local inner = {x = r.x + pad, y = r.y + pad, w = math.max(1, r.w - pad * 2), h = math.max(1, r.h - pad * 2)}
            d.editor(bid, inner.x, inner.y, inner.w, inner.h)
            ui.mount("diff_gutter_" .. node_idx, inner, SIDE2_UI_DIR .. "/panes/diff_gutter.lua", bid, info.editor_top)
            if mounted_editors then mounted_editors[#mounted_editors + 1] = inner end
        else
            local sid = node.session_id or 0
            local alive = summaries[sid] and summaries[sid].alive
            local recoverable = (not alive) and node.keep and ((node.keep.external_session_id or "") ~= "" or node.keep.enabled)
            if recoverable then
                draw_recoverable_card(s, tab, node_idx, node, r)
            else
                if sid == 0 then sid = s.term or 1 end
                if HV and HV.is_active and HV.is_active(sid, node, summaries[sid]) then
                    HV.draw_leaf(s, d, r, sid, node, summaries[sid], info)
                else
                    d.rect(r.x, r.y, r.w, r.h, th.terminal_bg)
                    if not id_on and info.focus == "terminal" and info.session == sid then
                        d.rect(r.x, r.y, r.w, 2, th.accent)
                    end
                    local inner = {x = r.x + pad, y = r.y + pad, w = math.max(1, r.w - pad * 2), h = math.max(1, r.h - pad * 2)}
                    d.terminal(sid, inner.x, inner.y, inner.w, inner.h, W.drives_terminal_size(tab, node_idx, ws))
                    ui.mount("terminal_links_" .. node_idx, inner, SIDE2_UI_DIR .. "/overlays/terminal_links.lua", sid, summaries[sid], info)
                    if HV and HV.draw_leaf then
                        HV.draw_leaf(s, d, r, sid, node, summaries[sid], info)
                    end
                end
            end
        end
    end
    if I and I.draw_pane_identity then
        I.draw_pane_identity(d, outer, view)
    end
    W.draw_portal_badge(d, outer, node, active_space_id, ws)
    if opts and opts.apply_dim and nav.draw_dim_scrim then
        local auto_dim = side2._settings and side2._settings.auto_dim_unfocused == true
        nav.draw_dim_scrim(d, outer, tab, node_idx, node_idx == opts.focused_leaf, auto_dim)
    end
end

local function draw_leaf(s, ws, sp, tab, node_idx, r, summaries, mounted_editors, opts)
    local node = tab.nodes and tab.nodes[node_idx]
    if not node then return end
    local host = (api.info().host) or "local"
    local key = templates.entity_key(node)
    local focused = not (opts and opts.focused_leaf) or node_idx == opts.focused_leaf
    local view = {
        host_id = host,
        space = sp,
        focused = focused,
        is_terminal = node.kind == "terminal" and not templates.is_tool(node),
    }
    if focused and FX and FX.on_focus_change then FX.on_focus_change(s, key, host) end
    d.push_clip(r.x, r.y, r.w, r.h)
    local accent = (I and I.space_color and I.space_color(host, sp)) or T.theme.accent
    local pushed = FX and FX.push_pane_shader and FX.push_pane_shader(s, d, host, key, focused, accent) or false
    draw_leaf_contents(s, ws, sp, tab, node_idx, r, summaries, mounted_editors, opts, view)
    if FX and FX.pop_pane_shader then FX.pop_pane_shader(d, pushed) end
    d.pop_clip()
end

local function draw_split_tree(s, ws, sp, tab, node_idx, r, summaries, mounted_editors, focused_leaf)
    local th = T.theme
    local node = tab.nodes and tab.nodes[node_idx]
    if not node then return end

    if node.is_split then
        local ratio = math.max(0.15, math.min(0.85, node.ratio or 0.5))
        local div_id = "split_" .. tab.id .. "_" .. node_idx
        local r1, r2, div_r
        if node.vertical then
            local w1 = math.max(24, math.floor(r.w * ratio) - 2)
            r1 = {x = r.x, y = r.y, w = w1, h = r.h}
            div_r = {x = r.x + w1, y = r.y, w = 4, h = r.h}
            r2 = {x = r.x + w1 + 4, y = r.y, w = math.max(24, r.w - w1 - 4), h = r.h}
        else
            local h1 = math.max(24, math.floor(r.h * ratio) - 2)
            r1 = {x = r.x, y = r.y, w = r.w, h = h1}
            div_r = {x = r.x, y = r.y + h1, w = r.w, h = 4}
            r2 = {x = r.x, y = r.y + h1 + 4, w = r.w, h = math.max(24, r.h - h1 - 4)}
        end
        draw_split_tree(s, ws, sp, tab, node.first, r1, summaries, mounted_editors, focused_leaf)
        draw_split_tree(s, ws, sp, tab, node.second, r2, summaries, mounted_editors, focused_leaf)

        -- Draggable splitter divider
        local hit_r = node.vertical
            and {x = div_r.x - 2, y = div_r.y, w = 8, h = div_r.h}
            or {x = div_r.x, y = div_r.y - 2, w = div_r.w, h = 8}
        local hit = ui.hit(div_id, hit_r.x, hit_r.y, hit_r.w, hit_r.h)
        local dragging = s.drag_split and s.drag_split.id == div_id
        if (hit.hovered or dragging) and ui.set_cursor then
            ui.set_cursor(node.vertical and "ew-resize" or "ns-resize")
        end
        d.rect(div_r.x + (node.vertical and 1 or 0), div_r.y + (node.vertical and 0 or 1),
            node.vertical and 2 or div_r.w, node.vertical and div_r.h or 2,
            (hit.hovered or dragging) and th.accent or th.divider)
        if hit.pressed and not s.drag_split then
            s.drag_split = {
                id = div_id,
                tab = tab,
                node_idx = node_idx,
                vertical = node.vertical,
                rect = r,
            }
            ui.capture(div_id)
        end
        return
    end

    draw_leaf(s, ws, sp, tab, node_idx, r, summaries, mounted_editors, {
        apply_dim = true,
        focused_leaf = focused_leaf,
    })
end

return {
    init = function(s)
        local layout = api.layout_get()
        local focus, term, buf, split = layout:match("^[^\n]*"):match("^side2/1 (%a+) (%d+) (%d+) ?([%d.]*)$")
        s.split = math.max(0.1, math.min(0.9, tonumber(split) or default_split))
        s.default_split = default_split
        s.term = api.terminal(select_id(api.sessions(), tonumber(term)), false)
        s.buf = api.buffer(select_id(api.buffers(), tonumber(buf)))
        api.focus(focus == "terminal" and "terminal" or "editor")
        s.sidebar_open = true
        s.sidebar_w = (side2._settings and tonumber(side2._settings.sidebar_width)) or 220
        s.drag_sidebar = false
        s.explorer_open = false
        s.zoomed = false
        s.drag_split = nil
        s._persist = function() persist_windows(s) end
        side2._root_state = s

        local primary = side2.window.list()[1]
        local has_saved_windows = not os.getenv("SIDE2_NO_USER_CONFIG")
            and side2.system and side2.system.config_read
            and (side2.system.config_read("windows.lua") or "") ~= ""
        if primary then
            local function unescape(v) return (v:gsub("%%(%x%x)", function(c) return string.char(tonumber(c, 16)) end)) end
            for width, height, role, title in layout:gmatch("\n(%d+) (%d+) ([^|\n]*)|([^\n]*)") do
                local opts = {width = tonumber(width), height = tonumber(height), role = unescape(role), title = unescape(title)}
                if primary then
                    side2.window.configure(primary, opts.width, opts.height, opts.role)
                    side2.window.set_title(primary, opts.title)
                    primary = nil
                elseif not (has_saved_windows and opts.role:match("^pane:")) then
                    side2.window.open(opts)
                end
            end
        end
        if layout == "" then persist_windows(s) end
        ensure_default_space(s)
        register_shell_commands(s)
        pcall(function()
            local smod = ui.load("panes/settings.lua")
            if smod and smod.load_settings then smod.load_settings() end
        end)
        if side2.commands and side2.commands.load_user_keybinds then
            side2.commands.load_user_keybinds()
        end
        ui.load("hosts.lua").reload(s)
        if P and P.restore_saved then pcall(P.restore_saved, s) end
    end,

    on_new_window = function(s)
        side2.window.open({title = "SIDE2 · Workspace", role = "workspace"})
        persist_windows(s)
    end,
    on_windows = function(s)
        if P and P.on_windows then P.on_windows(s) end
        persist_windows(s)
    end,
    on_crt = function(s) s.crt = not s.crt end,
    on_reload = function(s)
        ui.load("hosts.lua").reload(s)
        T = ui.load("toolkit.lua")
        templates = ui.load("templates.lua")
        nav = ui.load("navigation.lua")
        W = ui.load("pane_windows.lua")
        Z = ui.load("pane_zoom.lua")
        P = ui.load("pane_popout.lua")
        FX = ui.load("shader_fx.lua")
        I = ui.load("identity.lua")
        HV = ui.load("panes/harness_view.lua")
        CS = ui.load("config_sync.lua")
        register_shell_commands(s)
        pcall(function()
            local smod = ui.load("panes/settings.lua")
            if smod and smod.load_settings then smod.load_settings() end
        end)
        if side2.commands and side2.commands.load_user_keybinds then
            side2.commands.load_user_keybinds()
        end
        if s.default_split ~= default_split then
            s.split = math.max(0.1, math.min(0.9, default_split))
            s.default_split = default_split
            persist_windows(s)
        end
    end,
    on_focus = function(s, name)
        if api.focus() ~= name then
            api.focus(name)
            persist_windows(s)
        end
    end,

    on_event = function(s, ev)
        if T.menu_event(ev) then return true end
        local sb = ui.state("sidebar")
        if sb and (sb.modal or sb.rename or sb.drag_tab) then
            local mod = ui.load("panes/sidebar.lua")
            if mod.on_event(sb, ev) then return true end
        end
        if s.drag_sidebar then
            if ev.kind == "move" then
                local max_w = math.min(420, math.max(220, math.floor((s._win_w or 1200) * 0.45)))
                s.sidebar_w = math.max(150, math.min(max_w, math.floor(ev.x + 0.5)))
                return true
            elseif ev.kind == "up" then
                s.drag_sidebar = false
                ui.release_capture()
                pcall(function()
                    local smod = ui.load("panes/settings.lua")
                    if smod and smod.set_behavior then smod.set_behavior("sidebar_width", s.sidebar_w) end
                end)
                return true
            end
        end
        if s.drag_split then
            local ds = s.drag_split
            if ev.kind == "move" then
                local r = ds.rect
                local raw = ds.vertical
                    and ((ev.x - r.x) / math.max(1, r.w))
                    or ((ev.y - r.y) / math.max(1, r.h))
                local ratio = math.max(0.15, math.min(0.85, raw))
                local nodes = templates.copy_nodes(ds.tab.nodes)
                if nodes[ds.node_idx] then
                    nodes[ds.node_idx].ratio = ratio
                    ds.tab.nodes[ds.node_idx].ratio = ratio
                    spaces.tab_update(ds.tab.id, {
                        title = ds.tab.title,
                        pinned = ds.tab.pinned,
                        active_leaf = ds.tab.active_leaf,
                        nodes = nodes,
                        labels = ds.tab.labels,
                        meta = ds.tab.meta,
                    })
                end
                return true
            elseif ev.kind == "up" then
                s.drag_split = nil
                ui.release_capture()
                return true
            end
        end
        if HV and HV.on_event and HV.on_event(s, ev) then return true end
        W.note_leaf_click(s, ev)
        nav.focus_follows_mouse_move(s, ev)
        return false
    end,

    draw = function(s, w, h, win_id)
        side2._root_state = s
        s._win_w = w
        local th = T.theme
        if s.crt then d.push_shader("shaders/effects/crt.frag") end
        if CS and CS.poll then pcall(CS.poll, s) end
        local summary_host = api.info().host
        local summaries = {}
        for _, sum in ipairs(api.summaries() or {}) do
            summaries[sum.id] = sum
        end
        local active_ws, active_sp, active_tab = active_space_and_tab()
        if win_id and P and P.draw_popout_window then
            local drew_popout = P.draw_popout_window(s, win_id, w, h, active_ws, summaries, function(t, i, lr, lsp, lsum)
                draw_leaf(s, active_ws, lsp, t, i, lr, lsum or summaries, nil, {apply_dim = false})
            end)
            if drew_popout then
                if s.crt then d.pop_shader() end
                return
            end
        end
        pcall(function()
            local H = ui.load("panes/hints.lua")
            if H and H.clear then H.clear(); side2._hints_add = H.add_target end
        end)
        local info = api.info()
        local lh = info.ui_line or info.line
        local footer_h = math.ceil(lh) + 12
        local max_sb_w = math.min(420, math.max(220, math.floor(w * 0.45)))
        local pref_sb_w = tonumber(s.sidebar_w) or (side2._settings and tonumber(side2._settings.sidebar_width)) or math.max(190, math.min(240, math.floor(w * 0.22)))
        local sidebar_w = s.sidebar_open and math.max(150, math.min(max_sb_w, math.floor(pref_sb_w))) or 0
        local explorer_w = s.explorer_open and math.max(180, math.min(230, math.floor(w * 0.20))) or 0

        d.rect(0, 0, w, h, th.terminal_bg)

        local body_h = math.max(1, h - footer_h)
        local main_x = sidebar_w + explorer_w
        local main_w = math.max(1, w - main_x)

        if s.sidebar_open and sidebar_w > 0 then
            local sb = ui.mount("sidebar", {x = 0, y = 0, w = sidebar_w, h = body_h})
            if sb then sb.explorer_open = s.explorer_open end
            local sb_div = ui.hit("sidebar_resize_div", sidebar_w - 3, 0, 6, body_h)
            if sb_div.hovered or s.drag_sidebar then
                if ui.set_cursor then ui.set_cursor("ew-resize") end
                d.rect(sidebar_w - 1, 0, 2, body_h, th.accent)
            end
            if sb_div.double_clicked then
                s.sidebar_w = 220
                pcall(function()
                    local smod = ui.load("panes/settings.lua")
                    if smod and smod.set_behavior then smod.set_behavior("sidebar_width", 220) end
                end)
            elseif sb_div.pressed and not s.drag_sidebar then
                s.drag_sidebar = true
                ui.capture("sidebar_resize_div")
            end
        end
        if s.explorer_open and explorer_w > 0 then
            local ex = ui.mount("explorer", {x = sidebar_w, y = 0, w = explorer_w, h = body_h})
            if ex then
                ex.on_open_file = function()
                    -- Ensure opened buffer is visible in an editor leaf of active tab
                    local _, sp, tab = active_space_and_tab()
                    local bid = api.info().buffer
                    s.buf = bid
                    if tab and tab.nodes then
                        local has_ed = false
                        local nodes = templates.copy_nodes(tab.nodes)
                        for i, n in ipairs(nodes) do
                            if not n.is_split and n.kind == "editor" then
                                n.buffer_id = bid
                                has_ed = true
                                spaces.tab_update(tab.id, {
                                    title = tab.title, pinned = tab.pinned, active_leaf = i,
                                    nodes = nodes, labels = tab.labels, meta = tab.meta,
                                })
                                break
                            end
                        end
                        if not has_ed and sp then
                            templates.split_leaf(tab, nav.current_leaf(tab), true, "editor", sp.cwd)
                            local _, _, updated = active_space_and_tab()
                            if updated then
                                local un = templates.copy_nodes(updated.nodes)
                                for i, n in ipairs(un) do
                                    if not n.is_split and n.kind == "editor" then
                                        n.buffer_id = bid
                                        spaces.tab_update(updated.id, {
                                            title = updated.title, pinned = updated.pinned, active_leaf = i,
                                            nodes = un, labels = updated.labels, meta = updated.meta,
                                        })
                                        break
                                    end
                                end
                            end
                        end
                    end
                end
            end
        end

        if Z and Z.sync then Z.sync(s, active_tab) end

        -- Active Space / Tab SplitTree Body (+ optional docked Project Results panel)
        local results_h = s.results_open and math.max(140, math.min(260, math.floor(body_h * 0.30))) or 0
        local content_r = {
            x = main_x,
            y = 0,
            w = main_w,
            h = math.max(1, body_h - results_h),
        }
        s.content_r = content_r
        active_ws, active_sp, active_tab = active_space_and_tab()
        info = api.info()
        if info.host ~= summary_host then
            summaries = {}
            for _, sum in ipairs(api.summaries() or {}) do summaries[sum.id] = sum end
        end
        local cur_bid = info.buffer
        if cur_bid and cur_bid > 0 and cur_bid ~= s.last_active_buf then
            s.last_active_buf = cur_bid
            s.buf = cur_bid
            if active_tab and active_tab.nodes then
                local target_idx = nil
                if active_tab.active_leaf and active_tab.nodes[active_tab.active_leaf]
                    and not active_tab.nodes[active_tab.active_leaf].is_split
                    and active_tab.nodes[active_tab.active_leaf].kind == "editor" then
                    target_idx = active_tab.active_leaf
                else
                    for i, n in ipairs(active_tab.nodes) do
                        if not n.is_split and n.kind == "editor" then target_idx = i; break end
                    end
                end
                if target_idx and active_tab.nodes[target_idx].buffer_id ~= cur_bid then
                    local nodes = templates.copy_nodes(active_tab.nodes)
                    nodes[target_idx].buffer_id = cur_bid
                    spaces.tab_update(active_tab.id, {
                        title = active_tab.title, pinned = active_tab.pinned,
                        active_leaf = target_idx, nodes = nodes,
                        labels = active_tab.labels, meta = active_tab.meta,
                    })
                    active_ws, active_sp, active_tab = active_space_and_tab()
                end
            end
        end
        local resumed = templates.visit_tab(info.host or "local", active_ws, active_sp, active_tab, summaries)
        if resumed then
            active_ws, active_sp, active_tab = active_space_and_tab()
            for _, sum in ipairs(api.summaries() or {}) do summaries[sum.id] = sum end
        end
        nav.track(s)

        local mounted_editors = {}
        if active_tab and active_tab.nodes and #active_tab.nodes > 0 then
            local focused_leaf = nav.current_leaf(active_tab)
            local zoomed = Z and Z.draw_zoom_overlay and Z.draw_zoom_overlay(
                s, active_ws, active_sp, active_tab, focused_leaf, content_r,
                function(t, i, lr, lsp)
                    draw_leaf(s, active_ws, lsp or active_sp, t, i, lr, summaries, mounted_editors, {apply_dim = false})
                end
            )
            if not zoomed then
                draw_split_tree(s, active_ws, active_sp, active_tab, 1, content_r, summaries, mounted_editors, focused_leaf)
            end
        else
            -- Empty Space state
            local bw, bh = 160, lh + 16
            local btn = T.button("empty_new_tab",
                {x = content_r.x + math.floor((content_r.w - bw) / 2),
                 y = content_r.y + math.floor((content_r.h - bh) / 2), w = bw, h = bh},
                "+ New Dev Split", {bg = th.accent_dim, fg = th.accent})
            if btn.clicked then
                templates.spawn_tab("dev-split", active_sp)
            end
        end

        -- Mount docked Project Results panel when open
        if s.results_open and results_h > 0 then
            local close_results = function() s.results_open = false end
            local prev_rs = ui.state("results")
            if prev_rs then prev_rs.on_close = close_results end
            local rs = ui.mount("results", {
                x = main_x,
                y = content_r.h,
                w = main_w,
                h = results_h,
            })
            if rs then rs.on_close = close_results end
        end

        -- Mount LSP popup over first visible editor pane
        if #mounted_editors > 0 then
            ui.mount("lsp", mounted_editors[1])
        end

        -- Footer Status Bar
        local fy = h - footer_h
        d.rect(0, fy, w, footer_h, th.footer_bg)
        local host_id_info = I.enabled() and I.host_info(info.host)
        local footer_accent = host_id_info and I.space_color(host_id_info.id, active_sp, host_id_info)
        d.rect(0, fy, w, host_id_info and 2 or 1, footer_accent or th.divider)

        local fx = 8
        if not s.sidebar_open then
            if T.button("show_sidebar_btn", {x = fx, y = fy + 2, w = 24, h = footer_h - 4}, "▸", {
                bg = th.chip_bg or 0x1c242dff, fg = th.accent, hover_bg = th.hover_bg,
            }).clicked and side2.commands and side2.commands.run then
                side2.commands.run("view.sidebar_toggle")
            end
            fx = fx + 28
        end
        local keymap = ui.mount("keymap", {x = fx, y = fy + 2, w = math.max(64, math.floor(w / 5)), h = footer_h - 4},
            SIDE2_UI_DIR .. "/keymap_modal.lua")
        fx = fx + (keymap.width or 70) + 8
        if host_id_info then
            local used = I.draw_host_pill(d, {x = fx, y = fy + 1, w = math.max(0, math.min(180, w - fx - 120)), h = footer_h - 2}, host_id_info)
            if used > 0 then fx = fx + used + 8 end
        end

        local host_label = (side2.hosts and side2.hosts.active_label and side2.hosts.active_label()) or "Local"
        local sp_label = active_sp and active_sp.name or "Workspace"
        local tab_label = active_tab and active_tab.title or ""
        local path = info.path ~= "" and T.short_path(info.path) or "Scratch"
        local sidebar = s.sidebar_open and ui.state("sidebar")
        local notice = s.pane_shader_notice or (sidebar and sidebar.host_error) or side2._user_config_error or info.notice
        local loc_prefix = host_id_info and sp_label or (host_label .. " · " .. sp_label)
        if tab_label ~= "" then loc_prefix = loc_prefix .. " › " .. tab_label end
        if s.zoomed then loc_prefix = loc_prefix .. " [ZOOM]" end
        local status = ("%s   /   %s   /   %s%s   /   UI %d")
            :format(loc_prefix, info.focus, info.dirty and "● " or "", path, info.reloads)
        local right_reserve = info.diagnostics > 0 and 120 or 16
        d.text(fx, fy + math.floor((footer_h - lh) / 2),
            T.truncate(notice ~= "" and notice or status, math.max(40, w - fx - right_reserve)),
            notice ~= "" and th.attention or th.muted)

        if info.diagnostics > 0 then
            local badge = tostring(info.diagnostics) .. " diag"
            local bw = d.measure_text(badge) + 14
            d.rect(w - bw - 10, fy + 2, bw, footer_h - 4, 0x503b3fff, 4)
            d.text(w - bw - 3, fy + math.floor((footer_h - lh) / 2), badge, th.ink)
        end

        -- Full-window floating overlays (in z-order)
        ui.mount("picker", {x = 0, y = 0, w = w, h = h})
        ui.mount("palette", {x = 0, y = 0, w = w, h = h})
        ui.mount("overview", {x = 0, y = 0, w = w, h = h})
        ui.mount("active_agents", {x = 0, y = 0, w = w, h = h})
        ui.mount("inbox", {x = 0, y = 0, w = w, h = h})
        ui.mount("task_review", {x = 0, y = 0, w = w, h = h})
        ui.mount("settings", {x = 0, y = 0, w = w, h = h})
        ui.mount("pane_switcher", {x = 0, y = 0, w = w, h = h})
        ui.mount("herdr_picker", {x = 0, y = 0, w = w, h = h})
        ui.mount("question", {x = 0, y = 0, w = w, h = h})
        ui.mount("inspector", {x = 0, y = 0, w = w, h = h})
        ui.mount("whichkey", {x = 0, y = 0, w = w, h = h})
        ui.mount("hints", {x = 0, y = 0, w = w, h = h}, nil, s)

        local sb = ui.state("sidebar")
        if sb and sb.modal then
            ui.load("panes/sidebar.lua").draw_modal(sb, d, w, h)
        end
        T.draw_menu(w, h)

        if s.crt then d.pop_shader() end
    end,
}
