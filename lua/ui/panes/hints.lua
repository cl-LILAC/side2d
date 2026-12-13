local ui = side2.ui
local nav = ui.load("navigation.lua")
local windows = ui.load("pane_windows.lua")
local alphabet = "asdfjklghqweruiop"
local M = {}

-- The chrome calls clear once at the start of a window's draw, then supplies
-- the visible (clipped) hit rectangles and the same actions used for clicks.
local function registry()
    return ui.state("hints") or ui
end

function M.clear()
    registry().hint_targets = {}
end

function M.add_target(spec)
    local r = spec.rect
    if not r or r.w <= 0 or r.h <= 0 then return end
    local owner = registry()
    owner.hint_targets = owner.hint_targets or {}
    table.insert(owner.hint_targets, spec)
end

function M.init(st)
    st.open = false
    st.hint_targets, ui.hint_targets = ui.hint_targets or {}, nil
end

-- Keep the earliest keys short. Expand only as many final prefixes as
-- necessary to fit the remaining targets at the next depth.
local function tags(n)
    local base, capacity, depth = #alphabet, #alphabet, 1
    while capacity * base <= n do capacity, depth = capacity * base, depth + 1 end
    local singles = capacity - math.max(0, math.ceil((n - capacity) / (base - 1)))
    local result = {}
    for i = 0, math.min(n, capacity) - 1 do
        local prefix, v = "", i
        for _ = 1, depth do
            local digit = v % base + 1
            prefix, v = alphabet:sub(digit, digit) .. prefix, math.floor(v / base)
        end
        if i < singles then result[#result + 1] = prefix
        else
            for j = 1, math.min(base, n - #result) do
                result[#result + 1] = prefix .. alphabet:sub(j, j)
            end
        end
    end
    return result
end

local function same_leaf(a, b)
    return a and b and not b.is_split and a.kind == b.kind and a.session_id == b.session_id
        and a.buffer_id == b.buffer_id and a.pane_name == b.pane_name
end

-- The runtime already clips its hit list to scroll areas and the tab strip.
-- A root can provide that list in hint_hits instead of instrumenting either
-- pane. Ignore close buttons, clipped-out rows and other overlay hit zones.
local function collect_chrome(hits, add)
    for _, hit in ipairs(hits) do
        local key = hit.key or ""
        if hit.w > 0 and hit.h > 0 then
            local host, sid = key:match("^sidebar/space_(.+)_(%d+)$")
            local tab_host, tab_sid, tab_tid = key:match("^sidebar/tab_(.+)_(%d+)_(%d+)$")
            local tid = tonumber(key:match("^tabbar/tab_(%d+)$"))
            if sid then
                local space_id = tonumber(sid)
                add({kind = "space", rect = hit, action = function()
                    if side2.state.info().host ~= host and
                        not (side2.hosts and side2.hosts.select and side2.hosts.select(host)) then return end
                    for _, sp in ipairs(side2.spaces.state().spaces or {}) do
                        if sp.id == space_id then
                            side2.spaces.select(space_id)
                            local _, _, active = nav.active()
                            if active then windows.focus_leaf(active, active.active_leaf) end
                            return
                        end
                    end
                end})
            elseif tab_tid then
                local space_id, target_tid = tonumber(tab_sid), tonumber(tab_tid)
                add({kind = "tab", rect = hit, action = function()
                    if side2.state.info().host ~= tab_host and
                        not (side2.hosts and side2.hosts.select and side2.hosts.select(tab_host)) then return end
                    local ws = side2.spaces.state()
                    local target_sp, target_tab
                    for _, sp in ipairs(ws.spaces or {}) do
                        if sp.id == space_id then target_sp = sp; break end
                    end
                    for _, tab in ipairs(ws.tabs or {}) do
                        if tab.id == target_tid and tab.space_id == space_id then target_tab = tab; break end
                    end
                    if target_sp and target_tab then
                        if ws.active_space_id ~= space_id then side2.spaces.select(space_id) end
                        return nav.select_tab(target_sp, target_tab)
                    end
                end})
            elseif tid then
                add({kind = "tab", rect = hit, action = function()
                    local ws, sp = nav.active()
                    for _, tab in ipairs(ws.tabs or {}) do
                        if sp and tab.id == tid and tab.space_id == sp.id then return nav.select_tab(sp, tab) end
                    end
                end})
            end
        end
    end
end

function M.open(st, mode, root_state)
    local _, _, tab = nav.active()
    local host = side2.state.info().host
    local root = root_state or st.root or {}
    local targets, panes = {}, {}
    local source = tab and windows.current_leaf(tab)
    local function add(spec)
        local i = spec.leaf_idx
        if spec.kind == "pane" then
            if not tab or not i or not tab.nodes[i] or tab.nodes[i].is_split or panes[i] then return end
            if root.zoomed and i ~= tab.active_leaf then return end
            if (mode == "swap" or mode == "chomp") and i == source then return end
            panes[i] = true
        elseif mode ~= "jump" then return end
        targets[#targets + 1] = {rect = spec.rect, label = spec.label, kind = spec.kind,
            leaf_idx = i, action = spec.action}
    end
    for _, target in ipairs(st.hint_targets or registry().hint_targets or {}) do add(target) end
    if mode == "jump" and root.hint_hits then collect_chrome(root.hint_hits, add) end
    if tab and root.content_r then
        local rects = nav.leaf_rects(tab, root.content_r)
        local content = root.content_r
        for _, i in ipairs(nav.leaves(tab)) do
            local r = root.zoomed and content or rects[i]
            if r.x < content.x + content.w and r.y < content.y + content.h then
                add({kind = "pane", leaf_idx = i, rect = r})
            end
        end
    end
    local keys = tags(#targets)
    for i, target in ipairs(targets) do target.tag = keys[i] end
    st.open, st.mode, st.prefix, st.targets = true, mode, "", targets
    st.tab, st.source, st.host, st.root = tab, source, host, root
    st.notice = #targets == 0 and "No visible targets"
        or mode == "kill" and not windows.kill_leaf and "Hint: Close pane (keep session)" or nil
    return true
end

local function close(st)
    st.open, st.mode, st.targets, st.tab = false, nil, {}, nil
end

local function activate(st, target)
    local mode, original, source = st.mode, st.tab, st.source
    if st.host ~= side2.state.info().host then close(st); return end
    if target.kind ~= "pane" then
        close(st)
        if target.action then target.action() end
        return
    end
    local _, _, tab = nav.active()
    local i = target.leaf_idx
    if not tab or tab.id ~= original.id or not same_leaf(original.nodes[i], tab.nodes[i]) then
        close(st)
        return
    end
    if mode == "jump" then
        close(st)
        if target.action then target.action() else windows.focus_leaf(tab, i) end
        return
    end
    local fn = mode == "swap" and nav.swap_leaves or mode == "chomp" and nav.chomp_leaf
        or mode == "kill" and (windows.kill_leaf or ui.load("templates.lua").close_leaf)
    if not fn then
        st.prefix, st.notice = "", "Pane action unavailable"
        return
    end
    if mode ~= "kill" and (windows.current_leaf(tab) ~= source or
        not same_leaf(original.nodes[source], tab.nodes[source])) then close(st); return end
    close(st)
    if mode == "kill" then fn(tab, i) else fn(tab, source, i, st.root.content_r) end
end

function M.on_event(st, ev)
    local key = (ev.key or ""):lower()
    -- SDL may send text after a handled key, even after it closed the overlay.
    if ev.kind == "text" and st.companion == key then st.companion = nil; return true end
    if ev.kind == "key" then st.companion = nil end
    if not st.open then return false end
    if ev.kind == "key" then
        if key == "escape" then close(st); return true end
        if key == "backspace" then st.prefix = st.prefix:sub(1, -2); return true end
        if ev.ctrl or ev.alt or ev.super then return true end
        st.companion = key
    elseif ev.kind ~= "text" then return true end
    if #key == 1 and alphabet:find(key, 1, true) then
        local prefix = st.prefix .. key
        st.prefix = prefix
        for _, target in ipairs(st.targets) do
            if target.tag == prefix then activate(st, target); return true end
        end
    end
    return true
end

function M.draw(st, d, r, root_state)
    st.root = root_state or st.root
    if not st.open then return end
    ui.hit("backdrop", r.x, r.y, r.w, r.h)
    d.rect(r.x, r.y, r.w, r.h, 0x080d192e)
    for _, target in ipairs(st.targets) do
        local tag, prefix = target.tag, st.prefix
        local match = tag:sub(1, #prefix) == prefix
        local x, y = math.floor(target.rect.x + 2), math.floor(target.rect.y + 2)
        local w, lh = d.measure_text(tag:upper())
        d.border(x, y, w + 12, lh + 4, match and 0xffdf79ff or 0x273036dd,
            3, 1, match and 0x241d0eff or 0x545f66ff)
        if match and #prefix > 0 then
            d.text(x + 6, y + 2, prefix:upper(), 0x955620ff)
            x = x + d.measure_text(prefix:upper())
            tag = tag:sub(#prefix + 1)
        end
        d.text(x + 6, y + 2, tag:upper(), match and 0x181711ff or 0x9aa4aaff)
    end
    local label = st.notice or ("Hint: " .. st.mode)
    local w, h = d.measure_text(label)
    d.rect(r.x + r.w - w - 16, r.y + r.h - h - 8, w + 16, h + 8, 0x15202aff, 3)
    d.text(r.x + r.w - w - 8, r.y + r.h - h - 4, label, 0xffdf79ff)
end

function M.register(root_state)
    for _, spec in ipairs({
        {"jump", "Hint: Jump…", "Alt+G", {"Space f ;", "Alt+Space ;"}},
        {"swap", "Hint: Swap With Pane…", nil, {"Alt+Space s ;"}},
        {"chomp", "Hint: Chomp Pane…", nil, {"Alt+Space c ;"}},
        {"kill", "Hint: Kill/Close Pane…", nil, {"Alt+Space k ;"}},
    }) do
        local mode = spec[1]
        side2.commands.register("hints." .. mode, {title = spec[2], category = "Panes",
            shortcut = spec[3], chords = spec[4], run = function(ctx)
                local st = ui.state("hints")
                if st then return M.open(st, mode, (ctx and ctx.content_r and ctx) or st.root or root_state) end
            end})
    end
end

return M
