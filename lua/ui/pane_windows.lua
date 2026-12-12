-- Resource IDs and tabs belong to one daemon. A window changes a reference in
-- that daemon's workspace, never the lifetime of the buffer or PTY.
local api, spaces, ui = side2.state, side2.spaces, side2.ui
local templates = ui.load("templates.lua")
local nav = ui.load("navigation.lua")
local T = ui.load("toolkit.lua")
local M = {}
local tool_titles = {explorer = "Explorer", results = "Results", inbox = "Inbox",
    task_review = "Task Review", timeline = "Timeline"}
local key_of = templates.entity_key

local function host()
    return api.info().host or "local"
end

local function memory()
    local id = host()
    side2._pane_windows = side2._pane_windows or {}
    local states = side2._pane_windows
    states[id] = states[id] or {history = {}, homes = {}}
    return states[id]
end

-- Called after a successful split/close, including ordinary shell commands.
function M.reindex(tab, map, restored)
    local histories = memory().history
    local moved, removed = {}, {}
    for before, slot in pairs(histories[tab.id] or {}) do
        if map[before] then moved[map[before]] = slot else removed[before] = slot end
    end
    for i, slot in pairs(restored or {}) do moved[i] = slot end
    histories[tab.id] = next(moved) and moved or nil
    if not next(map) then nav.forget_unchomp(tab.id) end
    return removed
end

-- Window history and manual dimming follow the same physical slot through
-- compaction. Mirrored entities may therefore be dimmed independently.
function M.slot(tab, i, create)
    local history = memory().history
    if create then
        history[tab.id] = history[tab.id] or {}
        history[tab.id][i] = history[tab.id][i] or {}
    end
    return history[tab.id] and history[tab.id][i]
end

-- Share the index between badges in one frame. No resource-list RPCs on draw.
local function layout_index(ws)
    if ws._window_index then return ws._window_index end
    local index = {spaces = {}, tabs = {}, views = {}, stored = {}}
    for _, sp in ipairs(ws.spaces or {}) do index.spaces[sp.id] = sp end
    for _, tab in ipairs(ws.tabs or {}) do
        index.tabs[tab.id] = tab
        for _, i in ipairs(nav.leaves(tab)) do
            local n = tab.nodes[i]
            local key = key_of(n)
            if key then
                local views = index.views[key] or {}
                views[#views + 1] = {tab = tab, leaf = i, node = n}
                index.views[key] = views
                local home, tid = templates.home(tab, n)
                if index.spaces[home] then index.stored[key] = {space = home, tab = tid} end
            end
        end
    end
    ws._window_index = index
    return index
end

local function project_space(ws, path)
    if not path or path == "" then return end
    local best, length = nil, -1
    for _, sp in ipairs(ws.spaces) do
        if sp.cwd and sp.cwd ~= "" then
            local prefix = sp.cwd:gsub("/+$", "") .. "/"
            if path:sub(1, #prefix) == prefix and #prefix > length then
                best, length = sp.id, #prefix
            end
        end
    end
    return best
end

local function locate(ws, index, homes, key, path)
    local views = index.views[key] or {}
    local remembered = homes[key]
    -- An actual first tab supersedes the cwd/active-Space guess for an
    -- unmounted entity. A pulled window carries its explicit origin.
    local stored = index.stored[key] or
        (remembered and (#views == 0 or remembered.seen) and remembered) or {}
    local home = index.spaces[stored.space]
    local id = home and home.id or (views[1] and views[1].tab.space_id)
        or project_space(ws, path) or ws.active_space_id
    local first
    for _, view in ipairs(views) do
        if view.tab.space_id == id then
            first = first or view
            if view.tab.id == stored.tab then first = view; break end
        end
    end
    return id, first, #views
end

-- buffers() in older clients returns bare IDs. Inspect these only when opening
-- the catalog, restoring the attached buffer even if a buffer vanished mid-read.
local function buffer_list()
    local original = api.info()
    local result, switched = {}, false
    local ok, err = pcall(function()
        for _, value in ipairs(api.buffers(true) or {}) do
            if type(value) == "table" then
                result[#result + 1] = value
            elseif value == original.buffer then
                result[#result + 1] = original
            else
                switched = true
                if pcall(api.buffer, value) then
                    local b = api.info()
                    if b.buffer == value then result[#result + 1] = b end
                end
            end
        end
    end)
    if switched and original.buffer > 0 then api.buffer(original.buffer) end
    if not ok then error(err) end
    return result
end

function M.catalog(ws)
    ws = ws or spaces.state()
    local index, state = layout_index(ws), memory()
    local entities, by_key = {}, {}
    local host_id = host()
    local function add(e)
        e.key = key_of(e)
        local home, view, count = locate(ws, index, state.homes, e.key, e.path)
        e.home_space_id, e.active_view_count = home, count
        e.home_space_name = index.spaces[home] and index.spaces[home].name or ""
        e.home_tab_id, e.home_leaf = view and view.tab.id, view and view.leaf
        e.host = host_id
        local remembered = state.homes[e.key]
        state.homes[e.key] = {space = home, tab = e.home_tab_id,
            seen = count > 0 or (remembered and remembered.seen)}
        entities[#entities + 1], by_key[e.key] = e, e
        return view or (index.views[e.key] or {})[1]
    end
    for _, b in ipairs(buffer_list()) do
        local id = b.buffer_id or b.buffer or b.id
        local path = b.path or ""
        local basename = path:match("[^/]+$") or ("Scratch " .. id)
        add({kind = "editor", buffer_id = id, path = path, basename = basename,
            title = basename, dirty = b.dirty == true})
    end
    local function terminal(id, alive)
        local st = spaces.status(id)
        local e = {kind = "terminal", session_id = id, alive = alive,
            agent_state = st.agent_state or "unknown", attention = st.attention, unread = st.unread}
        local view = add(e)
        e.keep = view and view.node.keep
        e.harness = st.agent_harness
        if not e.harness or e.harness == "" then e.harness = e.keep and e.keep.harness or "" end
        e.is_agent = e.harness ~= "" or (e.agent_state ~= "unknown" and e.agent_state ~= "exited")
        e.tab_title = view and view.tab.title
        e.title = e.tab_title or ("Terminal " .. id)
    end
    for _, s in ipairs(api.summaries()) do terminal(s.id, s.alive) end
    for key, views in pairs(index.views) do
        local n = views[1].node
        if n.kind == "terminal" and not by_key[key] and (n.session_id or 0) > 0 then
            terminal(n.session_id, false) -- exited or recoverable leaf
        end
    end
    for _, name in ipairs(templates.tool_names) do
        add({kind = "pane", pane_name = name, title = tool_titles[name]})
    end
    for id in pairs(state.history) do
        if not index.tabs[id] then state.history[id] = nil end
    end
    for key in pairs(state.homes) do
        if not by_key[key] then state.homes[key] = nil end
    end
    return entities, by_key
end

function M.current_leaf(tab)
    if tab and templates.is_tool(tab.nodes[tab.active_leaf]) then return tab.active_leaf end
    return nav.current_leaf(tab)
end

local function focus(tab, i)
    if not tab or not tab.nodes[i] or tab.nodes[i].is_split then return false end
    if not templates.is_tool(tab.nodes[i]) then return nav.focus_leaf(tab, i) end
    api.focus("terminal") -- lets the mounted tool handle keys before native input
    if tab.active_leaf ~= i then
        spaces.tab_update(tab.id, templates.layout(tab, tab.nodes, i))
        tab.active_leaf = i
    end
    return true
end

M.focus_leaf = focus

-- Call from root.on_event for an unhandled content click, before the native
-- pointer handler. Two mounted leaves can have identical buffer/session IDs.
-- Record the physical slot and leave selection/dragging to the native pane.
function M.note_leaf_click(s, ev)
    if ev.kind ~= "down" or ev.button ~= 1 or not T.inside(s.content_r, ev.x, ev.y) then return end
    local _, _, tab = nav.active()
    if not tab or s.zoomed then return end
    for i, r in pairs(nav.leaf_rects(tab, s.content_r)) do
        if T.inside(r, ev.x, ev.y) then
            if tab.active_leaf ~= i then
                spaces.tab_update(tab.id, templates.layout(tab, tab.nodes, i))
            end
            return i
        end
    end
end

local function snapshot(ws, tab, i)
    local n = templates.copy_nodes({tab.nodes[i]})[1]
    local home, view = locate(ws, layout_index(ws), memory().homes, key_of(n))
    n.home_space_id, n.home_tab_id = home, view and view.tab.id
    local info = api.info()
    local filename = n.kind == "editor" and n.buffer_id == info.buffer and info.path:match("[^/]+$")
    n.title = tool_titles[n.pane_name] or filename or (view and view.tab.title) or tab.title
    return n
end

function M.leaf_title(tab, i)
    local node = tab.nodes[i]
    if templates.is_tool(node) then return tool_titles[node.pane_name] end
    local info = api.info()
    if node.kind == "editor" then
        local path = node.buffer_id == info.buffer and info.path
        return (path and path:match("[^/]+$")) or ("Buffer " .. node.buffer_id)
    end
    local harness = node.keep and node.keep.harness
    return ((harness and harness ~= "") and harness or tab.title or "Terminal") .. " #" .. node.session_id
end

function M.remember_home(ws, tab, i)
    local key = key_of(tab.nodes[i])
    if not key then return end
    local state = memory()
    local space, view = locate(ws, layout_index(ws), state.homes, key)
    state.homes[key] = {space = space, tab = view and view.tab.id, seen = true}
end

-- Capture the source when opening the picker. Refuse stale confirmations after
-- a host switch, another client's tab edit, or a change of focused target.
function M.source()
    local _, _, tab = nav.active()
    local i = tab and M.current_leaf(tab)
    if not i then return end
    return {host = host(), tab_id = tab.id, leaf = i, key = key_of(tab.nodes[i])}
end

local function context(source)
    local ws, sp, tab = nav.active()
    local i = tab and M.current_leaf(tab)
    if not sp or not i then return end
    if source and (source.host ~= host() or source.tab_id ~= tab.id or source.leaf ~= i
        or source.key ~= key_of(tab.nodes[i])) then return end
    return ws, sp, tab, i
end

local function available(e, ws)
    if e.host and e.host ~= host() then return false end
    if templates.is_tool(e) then return true end
    if e.kind == "editor" then
        for _, id in ipairs(api.buffers()) do
            if id == e.buffer_id then return true end
        end
    elseif e.kind == "terminal" then
        for _, s in ipairs(api.summaries()) do
            if s.id == e.session_id then return true end
        end
        return layout_index(ws).views[key_of(e)] ~= nil or (e.keep and e.keep.enabled)
    end
    return false
end

local function replace(tab, i, n)
    local nodes = templates.copy_nodes(tab.nodes)
    nodes[i] = n
    spaces.tab_update(tab.id, templates.layout(tab, nodes, i))
    tab.nodes, tab.active_leaf = nodes, i
end

local function create_tab(space_id, e)
    local title = e.title or tool_titles[e.pane_name] or e.kind
    -- Tab titles have a 256-byte UTF-8 limit. Keep long filenames valid.
    if #title > 256 then title = title:sub(1, 253):gsub("[\192-\255][\128-\191]*$", "") .. "…" end
    return spaces.tab_create(space_id, templates.layout({title = title}, {e}, 1))
end

-- Reuse a workspace view when docking. If the source was closed while the
-- popout was open, create a dedicated tab for the same surviving resource.
function M.dock_entity(key)
    local ws = spaces.state()
    local index = layout_index(ws)
    local home, view = locate(ws, index, memory().homes, key)
    view = view or (index.views[key] or {})[1]
    if view then
        spaces.tab_select(view.tab.space_id, view.tab.id)
        return focus(view.tab, view.leaf)
    end
    local _, entities = M.catalog(ws)
    local e = entities[key]
    if not e then return true end -- the underlying entity has already gone
    home = e.home_space_id or home
    if not index.spaces[home] then return false end
    local tid = create_tab(home, e)
    return tid and focus(layout_index(spaces.state()).tabs[tid], 1)
end

function M.show(e, action, source)
    local ws, _, tab, i = context(source)
    if not ws or not available(e, ws) then return false, "Pane or entity is no longer available" end
    if action == "home" then
        local index = layout_index(ws)
        local home, view = locate(ws, index, memory().homes, key_of(e), e.path)
        if not index.spaces[home] then return false, "Home Space is unavailable" end
        if view then
            spaces.tab_select(home, view.tab.id)
            return focus(view.tab, view.leaf)
        end
        -- Its last home window was closed. Reopen a view at home.
        local id = create_tab(home, e)
        local fresh = layout_index(spaces.state()).tabs[id]
        return fresh and focus(fresh, 1)
    elseif action == "split" then
        local ok, idx = templates.split_leaf(tab, i, true, e)
        if not ok then return false, "Tab has no room for another split" end
        return focus(layout_index(spaces.state()).tabs[tab.id], idx)
    elseif action == "pull" then
        if key_of(tab.nodes[i]) == key_of(e) then return focus(tab, i) end
        local old = snapshot(ws, tab, i)
        replace(tab, i, templates.copy_nodes({e})[1])
        local histories = memory().history
        histories[tab.id] = histories[tab.id] or {}
        local stack = histories[tab.id][i]
        if not stack or stack.target ~= key_of(old) then stack = {dimmed = stack and stack.dimmed} end
        histories[tab.id][i], stack.target = stack, key_of(e)
        stack[#stack + 1] = old
        return focus(tab, i)
    end
    return false, "Unknown window action"
end

local function restore(ws, tab, i)
    local history = memory().history[tab.id]
    local stack = history and history[i]
    if not stack or stack.target ~= key_of(tab.nodes[i]) then return false end
    while #stack > 0 do
        local n = stack[#stack]
        if available(n, ws) then
            replace(tab, i, n)
            table.remove(stack)
            stack.target = key_of(n)
            return true
        end
        table.remove(stack)
    end
    return false
end

function M.window_back()
    local ws, _, tab, i = context()
    if ws and restore(ws, tab, i) then return focus(tab, i) end
    return false
end

function M.close(kill)
    local ws, _, tab, i = context()
    if not ws then return false end
    local n = tab.nodes[i]
    M.remember_home(ws, tab, i)
    if kill and n.kind == "terminal" and (n.session_id or 0) > 0 and api.terminal_kill then
        local ok, result = pcall(api.terminal_kill, n.session_id)
        if not ok or result == false then return false end
    end
    if not templates.close_leaf(tab, i) then return false end
    local _, _, active = nav.active()
    if active then focus(active, active.active_leaf) end
    return true
end

function M.register_actions()
    side2.commands.register("pane.close", {
        title = "Close Pane", category = "Panes", shortcut = "Ctrl+Shift+W",
        run = function() return M.close(false) end,
    })
    side2.commands.register("pane.kill", {
        title = "Kill Pane", category = "Panes", shortcut = "Ctrl+Shift+K",
        chords = {"Alt+Space k k", "Space f Shift+K"}, run = function() return M.close(true) end,
    })
end

function M.push(space_id, move, source)
    local ws, sp, tab, i = context(source)
    if not ws or sp.id == space_id or not layout_index(ws).spaces[space_id] then
        return false, "Choose another Space for the focused pane"
    end
    local n = snapshot(ws, tab, i)
    if not key_of(n) then return false, "Pane has no entity" end
    local tid = create_tab(space_id, n)
    if not tid then return false, "Could not create the destination tab" end
    local fresh = spaces.state()
    local src = layout_index(fresh).tabs[tab.id]
    if not src or key_of(src.nodes[i]) ~= key_of(n) then
        return false, "Opened destination tab " .. tid .. "; source changed"
    end
    if not move then
        spaces.tab_select(sp.id, tab.id)
        return focus(src, i)
    end
    -- TabCreate selects its destination. Only detach after creation succeeds.
    -- On a rejected source update, undo the new mirror if both slots still
    -- match; another client's changes take precedence over rollback.
    local ok, detached = pcall(function()
        return restore(fresh, src, i) or templates.close_leaf(src, i)
    end)
    if not ok or not detached then
        local index = layout_index(spaces.state())
        local origin, dest = index.tabs[tab.id], index.tabs[tid]
        if origin and key_of(origin.nodes[i]) == key_of(n) and dest
            and #dest.nodes == 1 and key_of(dest.nodes[1]) == key_of(n) then
            spaces.tab_close(tid)
            spaces.tab_select(sp.id, tab.id)
            focus(origin, i)
            return false, "Could not detach the source pane"
        end
        return false, "Check destination tab " .. tid .. "; source changed during move"
    end
    return focus(layout_index(spaces.state()).tabs[tid], 1)
end

function M.promote_to_tab()
    local ws, sp, tab, i = context()
    if not ws then return false end
    local n = snapshot(ws, tab, i)
    if not key_of(n) then return false end
    local tid = create_tab(sp.id, n)
    return tid and focus(layout_index(spaces.state()).tabs[tid], 1)
end

local function draw_index(ws)
    local state = memory()
    if not ws.rev or state.draw_rev ~= ws.rev then
        state.draw_index, state.draw_rev = layout_index(ws), ws.rev
    end
    return state.draw_index, state
end

-- The native renderer also checks whether this OS window drives PTY sizes.
function M.drives_terminal_size(tab, i, ws)
    local node = tab.nodes[i]
    if not node or node.is_split or node.kind ~= "terminal" or templates.is_tool(node) then return false end
    if tab.popout then return true end -- native drives_size still gates on OS focus
    local index = draw_index(ws)
    local views = index.views[key_of(node)]
    if not views or #views < 2 then return true end
    local sp = index.spaces[ws.active_space_id]
    local info = api.info()
    return sp and sp.active_tab_id == tab.id and info.focus == "terminal"
        and info.session == node.session_id and M.current_leaf(tab) == i
end

function M.draw_portal_badge(d, r, node, active_space_id, ws)
    local key = key_of(node)
    if not key then return end
    local index, state = draw_index(ws)
    local home, _, count = locate(ws, index, state.homes, key)
    local parts = {}
    if home ~= active_space_id and index.spaces[home] then
        parts[1] = index.spaces[home].name .. " ↗"
    end
    if count > 1 then parts[#parts + 1] = count .. " views" end
    if #parts == 0 then return end
    local label = T.truncate(table.concat(parts, " · "), r.w - 18)
    local w, h = d.measure_text(label)
    if label == "" or h + 8 > r.h then return end
    local x, y = r.x + r.w - w - 14, r.y + 4
    d.rect(x, y, w + 10, h + 2, T.theme.panel_bg, 3)
    d.text(x + 5, y + 1, label, T.theme.muted)
end

-- Mount an ordinary tool as a split-tree leaf. Each view owns its scroll,
-- selection and hit rectangles; the dock remains the source of saved searches.
function M.mount_tool(tab, i, r, root_state)
    local n = tab.nodes[i]
    if not templates.is_tool(n) then return false end
    local name = table.concat({"tool", host(), tab.id, i, n.pane_name}, "/")
    ui.mount(name, r, SIDE2_UI_DIR .. "/pane_windows.lua", tab, i, root_state)
    return true
end

local function dismiss_tool(s)
    if s.inner.open ~= false or s.host ~= host() then return end
    if s.tab.popout then
        ui.load("pane_popout.lua").dock_back(s.tab.popout)
        return
    end
    local ws = spaces.state()
    local index = layout_index(ws)
    local sp = index.spaces[ws.active_space_id]
    if not sp or sp.active_tab_id ~= s.tab.id then return end
    local tab = index.tabs[s.tab.id]
    if not tab or key_of(tab.nodes[s.leaf]) ~= s.key then return end
    if not restore(ws, tab, s.leaf) then templates.close_leaf(tab, s.leaf) end
    local _, _, active = nav.active()
    if active then focus(active, active.active_leaf) end
end

function M.draw(s, d, r, tab, i, root_state)
    local name = tab.nodes[i].pane_name
    local mod = ui.load("panes/" .. name .. ".lua")
    if not s.inner then
        s.inner = {}
        if mod.init then mod.init(s.inner) end
    end
    s.name, s.key, s.host = name, key_of(tab.nodes[i]), host()
    s.tab, s.leaf, s.root_state = tab, i, root_state
    if name == "inbox" or name == "task_review" then s.inner.open = true end
    if name == "results" then
        s.inner.open = true
        if ui.state("results") then
            local dock = ui.state("results")
            s.inner.search_items, s.inner.query = dock.search_items, dock.query
        end
        s.inner.on_close = function() s.inner.open = false end
    end
    if name == "timeline" then
        local _, line = d.measure_text("M")
        d.rect(r.x, r.y, r.w, r.h, T.theme.panel_bg)
        r = {x = r.x, y = r.y, w = r.w, h = math.min(r.h, line + 18)}
    end
    mod.draw(s.inner, d, r)
    dismiss_tool(s)
end

function M.on_event(s, ev)
    if not s.tab then return false end
    local typing = ev.kind == "key" or ev.kind == "text"
    if typing and s.tab.active_leaf ~= s.leaf then return false end
    if s.tab.popout then
        if s.tab.popout ~= ev.window or s.host ~= host() then return true end
    elseif typing or ev.kind == "down" then
        local _, _, tab = nav.active()
        if s.host ~= host() or not tab or tab.id ~= s.tab.id or key_of(tab.nodes[s.leaf]) ~= s.key then
            return false
        end
        if typing and tab.active_leaf ~= s.leaf then return false end
        if ev.kind == "down" then focus(tab, s.leaf) end
    end
    if not s.tab.popout and ev.kind == "key" and side2.keys.dispatch(ev, s.root_state) then return true end
    local mod = ui.load("panes/" .. s.name .. ".lua")
    if mod.on_event and mod.on_event(s.inner, ev) then
        dismiss_tool(s)
        return true
    end
    return typing or ev.kind == "down" or ev.kind == "wheel"
end

return M
