-- Pass E: spatial pane focus, split layout edits, tab/space jumps and agent attention cycling.
-- Pure helpers over the active Space/Tab split tree; init.lua registers them as commands.
local api = side2.state
local spaces = side2.spaces

local M = {}

local MIN_RATIO, MAX_RATIO = 0.15, 0.85

-- Focus history lives on the side2 global so it survives module reloads and
-- sees focus changes made by commands within a single frame.
local function H()
    side2._nav_state = side2._nav_state or {}
    return side2._nav_state
end

local function record_pane(tab, idx, space_id)
    local h = H()
    local key = tab.id .. ":" .. idx
    if h.pane and h.pane.key == key then return end
    if h.pane then h.prev_pane = h.pane end
    h.pane = {key = key, space_id = space_id or tab.space_id, tab_id = tab.id, leaf = idx}
end

local function record_space(id)
    local h = H()
    if h.space == id then return end
    if h.space then h.prev_space = h.space end
    h.space = id
end

local function clamp_ratio(r)
    return math.max(MIN_RATIO, math.min(MAX_RATIO, r))
end

local function copy_nodes(nodes)
    return side2.ui.load("templates.lua").copy_nodes(nodes)
end

function M.active()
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

local function find_tab(ws, tid)
    for _, t in ipairs(ws.tabs or {}) do
        if t.id == tid then return t end
    end
end

-- Ordered tab list of a space (tab_order first, then any stragglers).
function M.space_tabs(ws, sp)
    local out, seen = {}, {}
    for _, tid in ipairs(sp.tab_order or {}) do
        local t = find_tab(ws, tid)
        if t and t.space_id == sp.id and not seen[tid] then out[#out + 1] = t; seen[tid] = true end
    end
    for _, t in ipairs(ws.tabs or {}) do
        if t.space_id == sp.id and not seen[t.id] then out[#out + 1] = t; seen[t.id] = true end
    end
    return out
end

local function is_leaf(tab, idx)
    local n = tab and tab.nodes and tab.nodes[idx]
    return n and not n.is_split
end

-- Leaves in tree (reading) order starting at the root node 1.
function M.leaves(tab)
    local out = {}
    local function walk(i, depth)
        local n = tab.nodes[i]
        if not n or depth > 64 then return end
        if n.is_split then
            walk(n.first, depth + 1)
            walk(n.second, depth + 1)
        else
            out[#out + 1] = i
        end
    end
    if tab and tab.nodes and #tab.nodes > 0 then walk(1, 0) end
    return out
end

-- Leaf rectangles using the same geometry as init.lua's draw_split_tree.
function M.leaf_rects(tab, r)
    local out = {}
    r = r or {x = 0, y = 0, w = 1000, h = 1000}
    local function walk(i, rr, depth)
        local n = tab.nodes[i]
        if not n or depth > 64 then return end
        if n.is_split then
            local ratio = clamp_ratio(n.ratio or 0.5)
            if n.vertical then
                local w1 = math.max(24, math.floor(rr.w * ratio) - 2)
                walk(n.first, {x = rr.x, y = rr.y, w = w1, h = rr.h}, depth + 1)
                walk(n.second, {x = rr.x + w1 + 4, y = rr.y, w = math.max(24, rr.w - w1 - 4), h = rr.h}, depth + 1)
            else
                local h1 = math.max(24, math.floor(rr.h * ratio) - 2)
                walk(n.first, {x = rr.x, y = rr.y, w = rr.w, h = h1}, depth + 1)
                walk(n.second, {x = rr.x, y = rr.y + h1 + 4, w = rr.w, h = math.max(24, rr.h - h1 - 4)}, depth + 1)
            end
        else
            out[i] = rr
        end
    end
    if tab and tab.nodes and #tab.nodes > 0 then walk(1, r, 0) end
    return out
end

local function parent_of(tab, idx)
    for i, n in ipairs(tab.nodes or {}) do
        if n.is_split and (n.first == idx or n.second == idx) then return i, n end
    end
end

-- The leaf that currently owns keyboard focus: match focus kind + attached
-- session/buffer, preferring the tab's recorded active_leaf.
function M.current_leaf(tab)
    if not tab or not tab.nodes or #tab.nodes == 0 then return nil end
    local active = tab.nodes[tab.active_leaf]
    if side2.ui.load("templates.lua").is_tool(active) then return tab.active_leaf end
    local info = api.info()
    local focus = info.focus
    local function matches(i)
        local n = tab.nodes[i]
        if not n or n.is_split then return false end
        if focus == "terminal" then
            return n.kind ~= "editor" and n.session_id and n.session_id > 0 and n.session_id == info.session
        end
        return n.kind == "editor" and (n.buffer_id or 0) == info.buffer
    end
    if tab.active_leaf and matches(tab.active_leaf) then return tab.active_leaf end
    for _, i in ipairs(M.leaves(tab)) do
        if matches(i) then return i end
    end
    if is_leaf(tab, tab.active_leaf) then return tab.active_leaf end
    return M.leaves(tab)[1]
end

local function update_tab(tab, nodes, active_leaf)
    spaces.tab_update(tab.id, {
        title = tab.title,
        pinned = tab.pinned,
        active_leaf = active_leaf or tab.active_leaf or 1,
        nodes = nodes or copy_nodes(tab.nodes),
        labels = tab.labels,
        meta = tab.meta,
    })
end

-- Make `idx` the active leaf of `tab` and route keyboard focus into it.
function M.focus_leaf(tab, idx)
    if not is_leaf(tab, idx) then return false end
    local n = tab.nodes[idx]
    if tab.active_leaf ~= idx then
        update_tab(tab, nil, idx)
        tab.active_leaf = idx
    end
    if n.kind == "editor" then
        if n.buffer_id and n.buffer_id > 0 then pcall(api.buffer, n.buffer_id) end
        api.focus("editor")
    else
        if n.session_id and n.session_id > 0 then
            pcall(api.terminal, n.session_id)
            if spaces.clear_flags then pcall(spaces.clear_flags, n.session_id) end
        end
        api.focus("terminal")
    end
    record_pane(tab, idx)
    return true
end

-- Route focus into a tab's active leaf after a tab/space switch.
function M.focus_tab(tab)
    if not tab then return false end
    local idx = is_leaf(tab, tab.active_leaf) and tab.active_leaf or M.leaves(tab)[1]
    if idx then return M.focus_leaf(tab, idx) end
    return false
end

local DIRS = {
    left = {axis = "x", sign = -1},
    right = {axis = "x", sign = 1},
    up = {axis = "y", sign = -1},
    down = {axis = "y", sign = 1},
}

-- Best leaf in a direction: it must lie beyond the current edge. Prefer
-- panes overlapping on the perpendicular axis, then the nearest edge. On a tie
-- (e.g. two stacked panes beside the current one) prefer `prefer` (the pane we
-- came from), then the smallest center offset, then the top/left-most.
function M.neighbor(tab, idx, dir, rect, prefer, adjacent_only)
    local d = DIRS[dir]
    if not d then return nil end
    local rects = M.leaf_rects(tab, rect)
    local cur = rects[idx]
    if not cur then return nil end
    local cands = {}
    for i, r in pairs(rects) do
        if i ~= idx then
            local gap, overlap, center_off, pos
            if d.axis == "x" then
                gap = d.sign > 0 and (r.x - (cur.x + cur.w)) or (cur.x - (r.x + r.w))
                overlap = math.min(cur.y + cur.h, r.y + r.h) - math.max(cur.y, r.y)
                center_off = math.abs((r.y + r.h / 2) - (cur.y + cur.h / 2))
                pos = r.y
            else
                gap = d.sign > 0 and (r.y - (cur.y + cur.h)) or (cur.y - (r.y + r.h))
                overlap = math.min(cur.x + cur.w, r.x + r.w) - math.max(cur.x, r.x)
                center_off = math.abs((r.x + r.w / 2) - (cur.x + cur.w / 2))
                pos = r.x
            end
            if gap >= -2 and (not adjacent_only or (gap <= 4 and overlap > 0)) then
                cands[#cands + 1] = {
                    i = i,
                    rank = (overlap > 0 and 0 or 1) * 1e9 + math.max(0, gap),
                    center_off = center_off,
                    pos = pos,
                }
            end
        end
    end
    if #cands == 0 then return nil end
    table.sort(cands, function(a, b)
        if a.rank ~= b.rank then return a.rank < b.rank end
        if (a.i == prefer) ~= (b.i == prefer) then return a.i == prefer end
        if a.center_off ~= b.center_off then return a.center_off < b.center_off end
        if a.pos ~= b.pos then return a.pos < b.pos end
        return a.i < b.i
    end)
    return cands[1].i
end

function M.focus_dir(s, dir)
    local _, _, tab = M.active()
    if not tab then return false end
    local idx = M.current_leaf(tab)
    if not idx then return false end
    local prev = H().prev_pane
    local prefer = (prev and prev.tab_id == tab.id) and prev.leaf or nil
    local target = M.neighbor(tab, idx, dir, s and s.content_r, prefer)
    if not target then return true end -- edge of layout: consume, no-op
    return M.focus_leaf(tab, target)
end

function M.cycle(step)
    local _, _, tab = M.active()
    if not tab then return false end
    local leaves = M.leaves(tab)
    if #leaves <= 1 then return true end
    local idx = M.current_leaf(tab)
    local pos = 1
    for i, l in ipairs(leaves) do if l == idx then pos = i; break end end
    local nxt = leaves[((pos - 1 + step) % #leaves) + 1]
    return M.focus_leaf(tab, nxt)
end

-- Called every frame: notice focus changes made by mouse clicks or other
-- modules so Alt+; (previous pane) and Alt+0 (previous space) stay accurate.
function M.track(s)
    local ws, sp, tab = M.active()
    if sp then record_space(sp.id) end
    if tab then
        local idx = M.current_leaf(tab)
        if idx then record_pane(tab, idx, sp and sp.id) end
    end
    return ws
end

function M.focus_previous_pane(s)
    local h = H()
    local p = h.prev_pane
    if not p then return true end
    local ws = spaces.state()
    local tab = find_tab(ws, p.tab_id)
    if not tab or not is_leaf(tab, p.leaf) then h.prev_pane = nil; return true end
    if tab.space_id ~= ws.active_space_id then
        spaces.select(tab.space_id)
        record_space(tab.space_id)
    end
    spaces.tab_select(tab.space_id, tab.id)
    tab = find_tab(spaces.state(), p.tab_id) or tab
    return M.focus_leaf(tab, p.leaf)
end

function M.toggle_last_space(s)
    local h = H()
    local target = h.prev_space
    if not target then return true end
    local ws = spaces.state()
    local exists = false
    for _, x in ipairs(ws.spaces or {}) do if x.id == target then exists = true; break end end
    if not exists then h.prev_space = nil; return true end
    spaces.select(target)
    record_space(target)
    local _, _, tab = M.active()
    M.focus_tab(tab)
    return true
end

-- ---------------------------------------------------------------- layout edits

-- Nearest ancestor split of the current leaf with the given orientation.
local function ancestor_split(tab, idx, vertical)
    local child = idx
    for _ = 1, 64 do
        local pi, pn = parent_of(tab, child)
        if not pi then return nil end
        if (pn.vertical and true or false) == vertical then return pi, child end
        child = pi
    end
end

-- dir: "left"/"right" move the nearest vertical divider, "up"/"down" the nearest horizontal one.
function M.resize(dir, amount)
    local _, _, tab = M.active()
    if not tab then return false end
    local idx = M.current_leaf(tab)
    if not idx then return false end
    local vertical = (dir == "left" or dir == "right")
    local split_idx = ancestor_split(tab, idx, vertical)
    if not split_idx then return true end
    local delta = (dir == "right" or dir == "down") and amount or -amount
    local nodes = copy_nodes(tab.nodes)
    nodes[split_idx].ratio = clamp_ratio((nodes[split_idx].ratio or 0.5) + delta)
    update_tab(tab, nodes, idx)
    return true
end

-- Ratios proportional to the number of panes along each split's axis, so
-- chains like A | (B | C) end up as three equal columns.
function M.equalize()
    local _, _, tab = M.active()
    if not tab or not tab.nodes then return false end
    local nodes = copy_nodes(tab.nodes)
    local function weight(i, vertical, depth)
        local n = nodes[i]
        if not n or depth > 64 then return 1 end
        if n.is_split and (n.vertical and true or false) == vertical then
            return weight(n.first, vertical, depth + 1) + weight(n.second, vertical, depth + 1)
        end
        return 1
    end
    for _, n in ipairs(nodes) do
        if n.is_split then
            local v = n.vertical and true or false
            local a, b = weight(n.first, v, 0), weight(n.second, v, 0)
            n.ratio = clamp_ratio(a / (a + b))
        end
    end
    update_tab(tab, nodes, tab.active_leaf)
    return true
end

-- Swap the current pane with its sibling subtree (the parent split's children).
function M.swap_sibling()
    local _, _, tab = M.active()
    if not tab then return false end
    local idx = M.current_leaf(tab)
    local pi = idx and parent_of(tab, idx)
    if not pi then return true end
    local nodes = copy_nodes(tab.nodes)
    local p = nodes[pi]
    p.first, p.second = p.second, p.first
    p.ratio = clamp_ratio(1 - (p.ratio or 0.5))
    update_tab(tab, nodes, idx)
    return true
end

-- ---------------------------------------------------------------- tabs

function M.select_tab(sp, tab)
    if not sp or not tab then return false end
    spaces.tab_select(sp.id, tab.id)
    local fresh = find_tab(spaces.state(), tab.id) or tab
    M.focus_tab(fresh)
    return true
end

-- n = 1..8 jumps to that tab; n = 9 (or "last") jumps to the last tab.
function M.jump_tab(n)
    local ws, sp = M.active()
    if not sp then return false end
    local tabs = M.space_tabs(ws, sp)
    if #tabs == 0 then return true end
    local t = (n == "last" or n >= 9) and tabs[#tabs] or tabs[n]
    if not t then return true end
    return M.select_tab(sp, t)
end

function M.step_tab(step)
    local ws, sp, tab = M.active()
    if not sp then return false end
    local tabs = M.space_tabs(ws, sp)
    if #tabs <= 1 then return true end
    local pos = 1
    for i, t in ipairs(tabs) do if tab and t.id == tab.id then pos = i; break end end
    return M.select_tab(sp, tabs[((pos - 1 + step) % #tabs) + 1])
end

function M.move_tab(step)
    local ws, sp, tab = M.active()
    if not sp or not tab then return false end
    local tabs = M.space_tabs(ws, sp)
    local order, pos = {}, nil
    for i, t in ipairs(tabs) do
        order[i] = t.id
        if t.id == tab.id then pos = i end
    end
    if not pos then return true end
    local to = pos + step
    if to < 1 or to > #order then return true end
    order[pos], order[to] = order[to], order[pos]
    spaces.tab_reorder(sp.id, order)
    return true
end

-- ---------------------------------------------------------------- agents

-- Priority: 1 blocked/attention, 2 unread output, 3 idle agent waiting for input.
local function agent_bucket(st)
    if not st then return nil end
    if st.alive == false then return nil end
    if st.agent_state == "blocked" or st.attention then return 1 end
    if st.unread then return 2 end
    if st.agent_state == "idle" and (st.agent_harness or "") ~= "" then return 3 end
    return nil
end

-- Candidates across every connected host, space and tab, ordered by priority
-- bucket, then host/space/tab/pane order.
function M.attention_candidates()
    local out = {}
    local hosts = (side2.hosts and side2.hosts.all_spaces and side2.hosts.all_spaces()) or {}
    if #hosts == 0 then
        hosts = {{id = "local", active = true, workspace = spaces.state(), statuses = {}}}
        for _, t in ipairs(hosts[1].workspace.tabs or {}) do
            for _, n in ipairs(t.nodes or {}) do
                if not n.is_split and n.kind ~= "editor" and (n.session_id or 0) > 0 then
                    hosts[1].statuses[n.session_id] = spaces.status(n.session_id)
                end
            end
        end
    end
    local order = 0
    for _, h in ipairs(hosts) do
        local ws = h.workspace or {}
        local statuses = h.statuses or {}
        for _, sp in ipairs(ws.spaces or {}) do
            for _, t in ipairs(M.space_tabs(ws, sp)) do
                for _, leaf in ipairs(M.leaves(t)) do
                    local n = t.nodes[leaf]
                    local sid = n.session_id or 0
                    if n.kind ~= "editor" and sid > 0 then
                        local b = agent_bucket(statuses[sid])
                        if b then
                            order = order + 1
                            out[#out + 1] = {
                                bucket = b, order = order,
                                host_id = h.id, host_active = h.active,
                                space_id = sp.id, tab_id = t.id, leaf = leaf, session_id = sid,
                                key = tostring(h.id) .. ":" .. sid,
                            }
                        end
                    end
                end
            end
        end
    end
    table.sort(out, function(a, b)
        if a.bucket ~= b.bucket then return a.bucket < b.bucket end
        return a.order < b.order
    end)
    return out
end

function M.jump_to_candidate(c)
    if not c.host_active and side2.hosts and side2.hosts.select then
        pcall(side2.hosts.select, c.host_id)
    end
    spaces.select(c.space_id)
    spaces.tab_select(c.space_id, c.tab_id)
    local tab = find_tab(spaces.state(), c.tab_id)
    if tab and is_leaf(tab, c.leaf) then return M.focus_leaf(tab, c.leaf) end
    pcall(api.terminal, c.session_id)
    api.focus("terminal")
    return true
end

-- Alt+A: next agent needing attention; repeated presses cycle through the list.
function M.next_attention(s)
    local list = M.attention_candidates()
    local info = api.info()
    local current_key
    for _, h in ipairs((side2.hosts and side2.hosts.all_spaces and side2.hosts.all_spaces()) or {}) do
        if h.active then current_key = tostring(h.id) .. ":" .. tostring(info.session) end
    end
    current_key = current_key or ("local:" .. tostring(info.session))
    local function is_current(c) return info.focus == "terminal" and c.key == current_key end
    -- Continue after the last jump target (or the focused pane) so repeated
    -- presses walk the whole list instead of ping-ponging between two entries.
    local anchor = s._nav_attn_last or current_key
    local start = 0
    for i, c in ipairs(list) do
        if c.key == anchor then start = i; break end
    end
    local pick
    for k = 1, #list do
        local c = list[((start + k - 1) % #list) + 1]
        if not is_current(c) then pick = c; break end
    end
    if not pick then
        s._nav_attn_last = nil
        return true
    end
    s._nav_attn_last = pick.key
    return M.jump_to_candidate(pick)
end

local ui = side2.ui
local templates = ui.load("templates.lua")
local T = ui.load("toolkit.lua")
local function windows() return ui.load("pane_windows.lua") end

-- Match the split tree, allowing only daemon rounding (ratios are thousandths).
-- Ignore selection and tab metadata: either may change independently of layout.
local function same_layout(a, b)
    if #a ~= #b then return false end
    for i, n in ipairs(a) do
        local m = b[i]
        if n.is_split ~= m.is_split then return false end
        if n.is_split then
            if n.first ~= m.first or n.second ~= m.second or n.vertical ~= m.vertical
                or math.abs(n.ratio - m.ratio) > 0.00051 then return false end
        elseif templates.entity_key(n) ~= templates.entity_key(m) or n.pane_name ~= m.pane_name then
            return false
        end
    end
    return true
end

local function current_layout(tab)
    local ws, _, fresh = M.active()
    if tab and fresh and fresh.id == tab.id and same_layout(tab.nodes, fresh.nodes) then return ws, fresh end
end

local function commit_tree(tab, nodes, focused)
    spaces.tab_update(tab.id, templates.layout(tab, nodes, focused))
    tab.nodes, tab.active_leaf = nodes, focused
end

function M.swap_leaves(tab, idx_a, idx_b)
    local _, fresh = current_layout(tab)
    if idx_a == idx_b or not is_leaf(fresh, idx_a) or not is_leaf(fresh, idx_b) then return false end
    local nodes = copy_nodes(fresh.nodes)
    nodes[idx_a], nodes[idx_b] = nodes[idx_b], nodes[idx_a]
    local map = {}
    for i = 1, #nodes do map[i] = i end
    map[idx_a], map[idx_b] = idx_b, idx_a
    commit_tree(fresh, nodes, idx_b)
    windows().reindex(fresh, map)
    return M.focus_leaf(fresh, idx_b)
end

-- Tree leaves are old node indices. Flatten once at commit to get the exact
-- remapping, even when several windows refer to the same buffer or PTY.
local function prune(nodes, i, victim)
    if i == victim then return nil end
    local n = nodes[i]
    if not n.is_split then return i end
    local a, b = prune(nodes, n.first, victim), prune(nodes, n.second, victim)
    if not a or not b then return a or b end
    return {a, b, vertical = n.vertical, ratio = n.ratio}
end

local function flatten(tree, original, out, map)
    local i = #out + 1
    if type(tree) == "number" then
        out[i], map[tree] = original[tree], i
    else
        local n = {is_split = true, vertical = tree.vertical, ratio = tree.ratio}
        out[i] = n
        n.first = flatten(tree[1], original, out, map)
        n.second = flatten(tree[2], original, out, map)
    end
    return i
end

-- When two non-siblings share a whole side, their union is a rectangle.
-- Repartition the remaining rectangles at existing full-length dividers so
-- the focused leaf gains the vacated area without shifting unrelated leaves.
local function partition(ids, rects)
    if #ids == 1 then return ids[1] end
    for _, axis in ipairs({{"x", "w"}, {"y", "h"}}) do
        local pos, size = axis[1], axis[2]
        table.sort(ids, function(i, j) return rects[i][pos] < rects[j][pos] end)
        local lo, hi = rects[ids[1]][pos], 0
        for _, id in ipairs(ids) do hi = math.max(hi, rects[id][pos] + rects[id][size]) end
        local edge = lo
        for k = 1, #ids - 1 do
            local r = rects[ids[k]]
            edge = math.max(edge, r[pos] + r[size])
            if rects[ids[k + 1]][pos] == edge + 4 then
                local ratio = (edge - lo + 2.25) / (hi - lo)
                if ratio >= MIN_RATIO and ratio <= MAX_RATIO then
                    local first, second = {}, {}
                    for j, id in ipairs(ids) do
                        local group = j <= k and first or second
                        group[#group + 1] = id
                    end
                    local a, b = partition(first, rects), partition(second, rects)
                    if a and b then return {a, b, vertical = pos == "x", ratio = ratio} end
                    return -- bounded work for an unsliceable or constrained layout
                end
            end
        end
    end
end

local function merged_tree(tab, idx, victim, content)
    if parent_of(tab, idx) == parent_of(tab, victim) then return end
    local rects = M.leaf_rects(tab, content)
    local a, b = rects[idx], rects[victim]
    if a.y == b.y and a.h == b.h and (a.x + a.w + 4 == b.x or b.x + b.w + 4 == a.x) then
        a.x, a.w = math.min(a.x, b.x), a.w + b.w + 4
    elseif a.x == b.x and a.w == b.w and (a.y + a.h + 4 == b.y or b.y + b.h + 4 == a.y) then
        a.y, a.h = math.min(a.y, b.y), a.h + b.h + 4
    else
        return -- partial side at a T junction: collapse the victim's parent
    end
    local ids = {}
    for i in pairs(rects) do if i ~= victim then ids[#ids + 1] = i end end
    return partition(ids, rects)
end

local function undo_stacks()
    local h = H()
    local host = api.info().host or "local"
    h.chomp = h.chomp or {}
    h.chomp[host] = h.chomp[host] or {}
    return h.chomp[host]
end

function M.forget_unchomp(tab_id)
    undo_stacks()[tab_id] = nil
end

-- Hints can supply (tab, target) or (tab, focused, target).
function M.chomp_leaf(tab, idx, victim, content)
    local ws, fresh = current_layout(tab)
    if not fresh then return false end
    if not victim then idx, victim = M.current_leaf(fresh), idx end
    if idx == victim or not is_leaf(fresh, idx) or not is_leaf(fresh, victim) then return false end
    local before = copy_nodes(fresh.nodes)
    local n = before[victim]
    n.home_space_id, n.home_tab_id = templates.home(fresh, n)
    windows().remember_home(ws, fresh, victim)
    local tree = merged_tree(fresh, idx, victim, content) or prune(before, 1, victim)
    local nodes, map = {}, {}
    flatten(tree, before, nodes, map)
    commit_tree(fresh, nodes, map[idx])
    local removed = windows().reindex(fresh, map)
    local stacks = undo_stacks()
    local stack = stacks[tab.id]
    if not stack or not same_layout(stack[#stack].after, before) then stack = {} end
    stacks[tab.id] = stack
    stack[#stack + 1] = {before = before, after = nodes, source = idx, map = map, removed = removed}
    return M.focus_leaf(fresh, map[idx])
end

function M.unchomp()
    local _, _, tab = M.active()
    local stacks = undo_stacks()
    local stack = tab and stacks[tab.id]
    local entry = stack and stack[#stack]
    if not entry or not same_layout(tab.nodes, entry.after) then return false end
    local nodes, inverse = copy_nodes(entry.before), {}
    for old, current in pairs(entry.map) do
        nodes[old], inverse[current] = tab.nodes[current], old
    end
    commit_tree(tab, nodes, entry.source)
    windows().reindex(tab, inverse, entry.removed)
    table.remove(stack)
    if #stack == 0 then stacks[tab.id] = nil end
    return M.focus_leaf(tab, entry.source)
end

local function directional(s, dir, action)
    local _, _, tab = M.active()
    local i = M.current_leaf(tab)
    local target = i and M.neighbor(tab, i, dir, s.content_r, nil, true)
    if target then return action(tab, i, target, s.content_r) end
    return true
end

function M.toggle_dim()
    local _, _, tab = M.active()
    local i = M.current_leaf(tab)
    local key = i and templates.entity_key(tab.nodes[i])
    if not key then return false end
    local slot = windows().slot(tab, i, true)
    slot.dimmed = slot.dimmed or {}
    slot.dimmed[key] = not slot.dimmed[key] or nil
    return true
end

function M.draw_dim_scrim(d, r, tab, i, is_focused, auto_dim_unfocused)
    if not is_leaf(tab, i) then return end
    local slot = windows().slot(tab, i)
    local manual = slot and slot.dimmed and slot.dimmed[templates.entity_key(tab.nodes[i])]
    if manual or (auto_dim_unfocused and not is_focused) then
        local rgb = T.theme.overlay - T.theme.overlay % 256
        d.rect(r.x, r.y, r.w, r.h, rgb + (manual and 120 or 54))
    end
end

function M.modal_open()
    if T.menu_open() then return true end
    for _, name in ipairs({"settings", "picker", "palette", "overview", "inbox", "task_review",
        "pane_switcher", "herdr_picker", "hints", "inspector"}) do
        local state = ui.state(name)
        if state and (state.open or state.mode or state.active) then return true end
    end
    local km = ui.state("keymap")
    if km and (km.hover or km.completions or km.mode == "COMMAND") then return true end
    local sb, tb, q = ui.state("sidebar"), ui.state("tabbar"), ui.state("question")
    return (sb and (sb.modal or sb.rename)) or (tb and tb.rename) or (q and q.prompt) or api.info().save_prompt
end

function M.focus_follows_mouse_move(s, ev)
    if ev.kind ~= "move" or not (side2._settings and side2._settings.focus_follows_mouse) then return false end
    if s.zoomed or s.drag_split or (ev.button or 0) ~= 0 or ui.captured() or M.modal_open()
        or not T.inside(s.content_r, ev.x, ev.y) then
        s.pane_hover = nil
        return false
    end
    local _, _, tab = M.active()
    if not tab then return false end
    for i, r in pairs(M.leaf_rects(tab, s.content_r)) do
        if T.inside(r, ev.x, ev.y) then
            local key = table.concat({ev.window or 0, api.info().host or "local", tab.id, i,
                templates.entity_key(tab.nodes[i]) or ""}, "/")
            if key == s.pane_hover then return false end
            s.pane_hover = key
            if M.current_leaf(tab) ~= i then return M.focus_leaf(tab, i) end
            return false
        end
    end
    s.pane_hover = nil
    return false
end

function M.register_actions(s)
    local C = side2.commands
    for _, d in ipairs({{"left", "Left", "h"}, {"down", "Down", "j"},
        {"up", "Up", "k"}, {"right", "Right", "l"}}) do
        C.register("pane.chomp_" .. d[1], {
            title = "Chomp Pane " .. d[2], category = "Panes",
            shortcut = "Space f c " .. d[2], chords = {"Alt+Space c " .. d[3]},
            run = function() return directional(s, d[1], M.chomp_leaf) end,
        })
        C.register("pane.swap_" .. d[1], {
            title = "Swap Pane " .. d[2], category = "Panes",
            shortcut = "Alt+Shift+" .. d[2], chords = {"Alt+Space s " .. d[3]},
            run = function() return directional(s, d[1], M.swap_leaves) end,
        })
    end
    C.register("pane.unchomp", {title = "Restore Chomped Pane", category = "Panes",
        shortcut = "Alt+Space c u", chords = {"Space f u"}, run = M.unchomp})
    C.register("pane.toggle_dim", {title = "Toggle Pane Dimming", category = "Panes",
        shortcut = "Alt+Space d", chords = {"Space f d"}, run = M.toggle_dim})
    windows().register_actions()
    ui.load("pane_zoom.lua").register(s)
    ui.load("pane_popout.lua").register(s)
end

return M
