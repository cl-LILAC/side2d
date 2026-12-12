local api = side2.state
local spaces = side2.spaces

local M = {}

M.tool_names = {"explorer", "results", "inbox", "task_review", "timeline"}
local tools = {}
for _, name in ipairs(M.tool_names) do tools[name] = true end

function M.is_tool(n)
    -- Older Lua callers pass copy_nodes directly to tab_update. The bridge
    -- preserves pane_name even when it defaults an unfamiliar kind to terminal.
    return n and not n.is_split and tools[n.pane_name] and
        (n.kind == "pane" or n.kind == "custom" or
         (n.kind == "terminal" and (n.session_id or 0) == 0))
end

function M.entity_key(n)
    if not n or n.is_split then return end
    if M.is_tool(n) then return "pane." .. n.pane_name end
    if n.kind == "editor" and (n.buffer_id or 0) > 0 then return "editor." .. n.buffer_id end
    if n.kind == "terminal" and (n.session_id or 0) > 0 then return "terminal." .. n.session_id end
end

local home_prefix = "pane.home."

function M.home(tab, node)
    local key = M.entity_key(node)
    local label = key and tab.labels and tab.labels[home_prefix .. key]
    local space_id, tab_id
    if label then space_id, tab_id = label:match("^(%d+):?(%d*)$") end
    return node.home_space_id or tonumber(space_id), node.home_tab_id or tonumber(tab_id)
end

local function deep_copy_nodes(nodes)
    local out = {}
    for i, n in ipairs(nodes or {}) do
        local keep = {}
        if n.keep then
            keep = {
                enabled = n.keep.enabled and true or false,
                template = n.keep.template or "",
                cwd = n.keep.cwd or "",
                harness = n.keep.harness or "",
                external_session_id = n.keep.external_session_id or "",
                argv = {},
            }
            for j, a in ipairs(n.keep.argv or {}) do keep.argv[j] = a end
        end
        out[i] = {
            is_split = n.is_split and true or false,
            vertical = n.vertical and true or false,
            ratio = n.ratio or 0.5,
            first = n.first or 1,
            second = n.second or 1,
            kind = n.kind or "terminal",
            home_space_id = n.home_space_id,
            home_tab_id = n.home_tab_id,
            session_id = n.session_id or 0,
            buffer_id = n.buffer_id or 0,
            pane_name = n.pane_name or "",
            keep = keep,
        }
    end
    return out
end

M.copy_nodes = deep_copy_nodes

local function built_in_templates()
    return {
        {
            id = "shell",
            title = "Shell",
            icon = ">_",
            desc = "Interactive login shell in Space directory",
            kind = "terminal",
            argv = {},
            harness = "",
            keep = true,
        },
        {
            id = "claude",
            title = "Claude Code",
            icon = "CL",
            desc = "Launch official Claude CLI in Space directory",
            kind = "terminal",
            argv = {"claude"},
            harness = "claude",
            keep = true,
        },
        {
            id = "codex",
            title = "Codex CLI",
            icon = "CX",
            desc = "Launch official Codex CLI in Space directory",
            kind = "terminal",
            argv = {"codex"},
            harness = "codex",
            keep = true,
        },
        {
            id = "agy",
            title = "Antigravity CLI",
            icon = "AG",
            desc = "Launch official Antigravity CLI in Space directory",
            kind = "terminal",
            argv = {"agy"},
            harness = "agy",
            keep = true,
        },
        {
            id = "editor",
            title = "Editor",
            icon = "<>",
            desc = "Scratch or code buffer",
            kind = "editor",
        },
        {
            id = "dev-split",
            title = "Dev Split",
            icon = "||",
            desc = "Editor + Shell side by side",
            kind = "split",
        },
    }
end

local registry = built_in_templates()

-- Allow user-defined templates in ~/.config/side2/templates.lua
local function load_user_templates()
    if os.getenv("SIDE2_NO_USER_CONFIG") then return end
    local home = os.getenv("HOME")
    if not home or home == "" then return end
    local path = home .. "/.config/side2/templates.lua"
    local f = io.open(path, "r")
    if not f then return end
    f:close()
    local chunk = loadfile(path)
    if not chunk then return end
    local ok, extra = pcall(chunk, M)
    if ok and type(extra) == "table" then
        for _, t in ipairs(extra) do
            if type(t) == "table" and t.id then
                local replaced = false
                for i, cur in ipairs(registry) do
                    if cur.id == t.id then registry[i] = t; replaced = true; break end
                end
                if not replaced then registry[#registry + 1] = t end
            end
        end
    end
end

load_user_templates()

function M.list()
    return registry
end

function M.get(id)
    for _, t in ipairs(registry) do
        if t.id == id then return t end
    end
    return registry[1]
end

function M.resume_argv(keep)
    if not keep then return {} end
    local h = (keep.harness or ""):lower()
    local ext = keep.external_session_id or ""
    if h == "claude" and ext ~= "" then
        return {"claude", "--resume", ext}
    elseif h == "codex" and ext ~= "" then
        return {"codex", "resume", ext}
    elseif h == "agy" and ext ~= "" then
        return {"agy", "--resume", ext}
    elseif keep.argv and #keep.argv > 0 then
        return keep.argv
    end
    return {}
end

-- Shared across UI module reloads and windows, scoped to the host that owns the PTY.
side2._tab_recovery = side2._tab_recovery or {hosts = {}}
local recovery = side2._tab_recovery
local function host_recovery(host)
    if not recovery.hosts[host] then recovery.hosts[host] = {seen = {}, attempts = {}} end
    return recovery.hosts[host]
end

local function attempt_key(tab, i)
    return tab.id .. "/" .. i .. "/" .. (tab.nodes[i].keep.external_session_id or "")
end

function M.resume_error(host, tab, i)
    local result = host_recovery(host).attempts[attempt_key(tab, i)]
    return type(result) == "string" and result or nil
end

function M.resume_leaf(host, tab, i, manual)
    local state = host_recovery(host)
    local key = attempt_key(tab, i)
    if not manual and state.attempts[key] then return end
    state.attempts[key] = true
    local keep = tab.nodes[i].keep
    local cwd = keep.cwd or ""
    local select = manual or i == tab.active_leaf
    local ok, sid = pcall(api.terminal_create, cwd, M.resume_argv(keep), select)
    if not ok or type(sid) ~= "number" or sid <= 0 then
        state.attempts[key] = ok and "Terminal did not start" or tostring(sid)
        return
    end
    state.seen[sid] = true
    local nodes = M.copy_nodes(tab.nodes)
    nodes[i].session_id = sid
    local updated, err = pcall(spaces.tab_update, tab.id, {
        title = tab.title, pinned = tab.pinned, active_leaf = manual and i or tab.active_leaf,
        nodes = nodes, labels = tab.labels, meta = tab.meta,
    })
    if not updated then
        state.attempts[key] = tostring(err)
        if api.terminal_kill then pcall(api.terminal_kill, sid) end
        return
    end
    if spaces.register_session and (keep.harness or "") ~= "" and (keep.external_session_id or "") ~= "" then
        pcall(spaces.register_session, sid, keep.harness, keep.external_session_id, cwd)
    end
    if manual then api.focus("terminal") end
    return sid
end

function M.visit_tab(host, ws, sp, tab, summaries)
    local state = host_recovery(host)
    for sid, sum in pairs(summaries) do
        if sum.alive then state.seen[sid] = true end
    end
    if not sp or not tab or sp.id ~= ws.active_space_id or tab.id ~= sp.active_tab_id then return end
    local visited = recovery.host ~= host or recovery.tab ~= tab.id
    recovery.host, recovery.tab = host, tab.id
    local resumed
    for i, node in ipairs(tab.nodes or {}) do
        if not node.is_split and node.kind == "terminal" and not M.is_tool(node) then
            local sid, keep = node.session_id or 0, node.keep
            local status = sid > 0 and spaces.status(sid) or {}
            if sid > 0 and (status.unread or (visited and status.attention)) then
                spaces.clear_flags(sid)
            end
            if not resumed and not (summaries[sid] and summaries[sid].alive) and not status.alive
                and not state.seen[sid] and not status.was_alive and keep
                and (not side2._settings or side2._settings.auto_resume_tabs ~= false)
                and (keep.enabled or ((keep.harness or "") ~= "" and (keep.external_session_id or "") ~= ""))
                and #M.resume_argv(keep) > 0 then
                -- Refresh the workspace before considering another leaf in this split.
                resumed = M.resume_leaf(host, tab, i, false)
            end
        end
    end
    return resumed
end

function M.spawn_tab(template_id, space)
    local is_remote = api.info and ((api.info().host or "local") ~= "local")
    if not space then
        local host_lbl = (side2.hosts and side2.hosts.active_label and side2.hosts.active_label()) or "Workspace"
        local sid = spaces.create(host_lbl, "", {}, "")
        spaces.select(sid)
        local ws = spaces.state()
        for _, sp in ipairs(ws.spaces or {}) do
            if sp.id == sid then space = sp; break end
        end
        if not space then return nil end
    end
    local tpl = M.get(template_id)
    local cwd = (space and space.cwd and space.cwd ~= "") and space.cwd
        or ((not is_remote and side2.ui.cwd and side2.ui.cwd()) or "")
    local nodes = {}
    local labels = {template = tpl.id}
    if tpl.kind == "editor" then
        local bid = api.buffer()
        nodes = {{is_split = false, kind = "editor", buffer_id = bid}}
        api.focus("editor")
    elseif tpl.kind == "split" then
        local bid = api.buffer()
        local sid = api.terminal_create(cwd, {})
        nodes = {
            {is_split = true, vertical = true, ratio = 0.5, first = 2, second = 3},
            {is_split = false, kind = "editor", buffer_id = bid},
            {
                is_split = false,
                kind = "terminal",
                session_id = sid,
                keep = {enabled = true, template = "shell", cwd = cwd, argv = {}},
            },
        }
        api.focus("terminal")
    else
        local sid = api.terminal_create(cwd, tpl.argv or {})
        nodes = {
            {
                is_split = false,
                kind = "terminal",
                session_id = sid,
                keep = {
                    enabled = tpl.keep and true or false,
                    template = tpl.id,
                    cwd = cwd,
                    harness = tpl.harness or "",
                    argv = tpl.argv or {},
                },
            },
        }
        api.focus("terminal")
    end
    local tid = spaces.tab_create(space.id, {
        title = tpl.title,
        pinned = false,
        nodes = nodes,
        labels = labels,
        meta = "",
    })
    spaces.tab_select(space.id, tid)
    return tid
end

-- Translate the logical tool kind and store home IDs in the existing native
-- Custom/pane_name and tab-label fields. Keep unrelated user labels and meta.
function M.layout(tab, nodes, idx)
    local labels = {}
    for k, v in pairs(tab.labels or {}) do
        if k:sub(1, #home_prefix) ~= home_prefix then labels[k] = v end
    end
    local wire = deep_copy_nodes(nodes)
    for _, n in ipairs(wire) do
        local key = M.entity_key(n)
        local home, tid = M.home(tab, n)
        if key and home then
            labels[home_prefix .. key] = tid and (home .. ":" .. tid) or tostring(home)
        end
        if M.is_tool(n) then n.kind = "custom" end
    end
    return {title = tab.title, pinned = tab.pinned, nodes = wire,
        active_leaf = idx, labels = labels, meta = tab.meta}
end

-- Pass an entity descriptor to split an existing view without creating a
-- resource. The legacy editor/terminal forms still create fresh resources.
function M.split_leaf(tab, leaf_idx, vertical, new_kind, cwd_or_name)
    if not tab or not tab.nodes or #tab.nodes == 0 then return false end
    local nodes = deep_copy_nodes(tab.nodes)
    local idx = math.max(1, math.min(#nodes, leaf_idx or tab.active_leaf or 1))
    if nodes[idx].is_split then
        -- Find first leaf
        for i, n in ipairs(nodes) do
            if not n.is_split then idx = i; break end
        end
    end
    local old_leaf = nodes[idx]
    local new_leaf
    if #nodes + 2 > 64 then return false end
    if type(new_kind) == "table" then
        if not M.entity_key(new_kind) then return false end
        new_leaf = deep_copy_nodes({new_kind})[1]
    elseif new_kind == "pane" then
        if not tools[cwd_or_name] then return false end
        new_leaf = {kind = "pane", pane_name = cwd_or_name, home_space_id = tab.space_id}
    elseif new_kind == "editor" then
        new_leaf = {is_split = false, kind = "editor", buffer_id = api.buffer()}
        api.focus("editor")
    else
        local cwd = cwd_or_name or ""
        local sid = api.terminal_create(cwd, {})
        new_leaf = {
            is_split = false,
            kind = "terminal",
            session_id = sid,
            keep = {enabled = true, template = "shell", cwd = cwd, argv = {}},
        }
        api.focus("terminal")
    end
    local first_idx = #nodes + 1
    local second_idx = #nodes + 2
    nodes[first_idx] = old_leaf
    nodes[second_idx] = new_leaf
    nodes[idx] = {
        is_split = true,
        vertical = vertical and true or false,
        ratio = 0.5,
        first = first_idx,
        second = second_idx,
    }
    spaces.tab_update(tab.id, M.layout(tab, nodes, second_idx))
    local map = {}
    for i = 1, #tab.nodes do map[i] = i end
    map[idx] = first_idx
    side2.ui.load("pane_windows.lua").reindex(tab, map)
    return true, second_idx
end

function M.close_leaf(tab, leaf_idx)
    if not tab or not tab.nodes then return false end
    local idx = leaf_idx or tab.active_leaf or 1
    if not tab.nodes[idx] or tab.nodes[idx].is_split then return false end
    if #tab.nodes == 1 then
        spaces.tab_close(tab.id)
        side2.ui.load("pane_windows.lua").reindex(tab, {})
        return true
    end
    local nodes = deep_copy_nodes(tab.nodes)
    local parent_idx, sibling_idx
    for i, n in ipairs(nodes) do
        if n.is_split then
            if n.first == idx then parent_idx = i; sibling_idx = n.second; break
            elseif n.second == idx then parent_idx = i; sibling_idx = n.first; break end
        end
    end
    if not parent_idx then return false end
    -- Replace parent with sibling subtree and compact reachable nodes.
    nodes[parent_idx] = nodes[sibling_idx]
    local compacted = {}
    local map = {}
    local function clone_sub(old_i)
        local n = nodes[old_i]
        local new_i = #compacted + 1
        map[old_i] = new_i
        compacted[new_i] = {}
        if n.is_split then
            local f = clone_sub(n.first)
            local s = clone_sub(n.second)
            compacted[new_i] = {
                is_split = true,
                vertical = n.vertical,
                ratio = n.ratio,
                first = f,
                second = s,
            }
        else
            compacted[new_i] = n
        end
        return new_i
    end
    clone_sub(1)
    map[sibling_idx] = map[parent_idx]
    map[parent_idx] = nil
    local next_leaf = map[tab.active_leaf]
    if not next_leaf or compacted[next_leaf].is_split then
        next_leaf = map[sibling_idx]
        while compacted[next_leaf].is_split do next_leaf = compacted[next_leaf].first end
    end
    spaces.tab_update(tab.id, M.layout(tab, compacted, next_leaf))
    side2.ui.load("pane_windows.lua").reindex(tab, map)
    return true, next_leaf
end

return M
