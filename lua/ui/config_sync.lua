-- Lightweight Last-Writer-Wins Config Chatter across online SIDE2 hosts.
-- Syncs portable user configs (`keybinds.lua`, `preferences.lua`, `fleet.lua`,
-- `themes/*.lua`) over the existing authenticated side2d SSH connections.
-- Per-machine font config (`settings.lua`) and per-machine `hosts.lua` stay local.

local M = {}

-- Keep executable values and cyclic tables out of downstream consumers.
local function is_data(value, seen, depth)
    local kind = type(value)
    if kind ~= "table" then
        return kind == "string" or kind == "number" or kind == "boolean"
    end
    if depth > 64 then return false end
    if seen[value] ~= nil then return seen[value] end
    seen[value] = false
    for k, v in pairs(value) do
        if not is_data(k, seen, depth + 1) or not is_data(v, seen, depth + 1) then return false end
    end
    seen[value] = true
    return true
end

-- Synced files may come from any connected peer. LuaJIT's text-only mode
-- rejects binary chunks before decoding. Each config gets fresh, empty globals.
function M.load_table(src, name)
    if type(src) ~= "string" then return nil, "missing config" end
    local chunk, err = load(src, name, "t", {})
    if not chunk then return nil, err end
    if jit then jit.off(chunk, true) end -- keep the UI instruction hook effective
    local ok, data = pcall(chunk)
    if not ok then return nil, tostring(data) end
    if type(data) ~= "table" or not is_data(data, {}, 0) then
        return nil, name .. " must return a data table"
    end
    return data
end

local function now_ms()
    if side2.system and side2.system.now_ms then
        local ok, v = pcall(side2.system.now_ms)
        if ok and type(v) == "number" and v > 0 then return math.floor(v) end
    end
    return os.time() * 1000
end

function M.is_allowed(relpath)
    if type(relpath) ~= "string" then return false end
    if relpath == "keybinds.lua" or relpath == "preferences.lua" or relpath == "fleet.lua" then
        return true
    end
    local name = relpath:match("^themes/([A-Za-z0-9][A-Za-z0-9._-]*%.lua)$")
    if name and not name:find("..", 1, true) then return true end
    return false
end

function M.is_enabled()
    if os.getenv("SIDE2_NO_USER_CONFIG") and not M._allow_in_tests then return false end
    if side2._settings and side2._settings.sync_config_across_hosts == false then return false end
    local H = side2.hosts
    return H ~= nil and type(H.config_manifest) == "function"
        and type(H.config_get) == "function" and type(H.config_put) == "function"
end

function M.connected_hosts()
    local out, seen = {"local"}, {["local"] = true}
    local H = side2.hosts
    if not H then return out end
    local list = (type(H.list) == "function" and H.list())
        or (type(H.all_spaces) == "function" and H.all_spaces()) or {}
    for _, h in ipairs(list) do
        if type(h) == "table" and type(h.id) == "string" and h.id ~= "" and not seen[h.id] then
            if h.status == "connected" then
                seen[h.id] = true
                out[#out + 1] = h.id
            end
        end
    end
    table.sort(out)
    return out
end

function M.apply_relpath(s, relpath)
    if M._applying then return end
    M._applying = true
    pcall(function()
        if relpath == "keybinds.lua" then
            if side2.commands and side2.commands.load_user_keybinds then
                side2.commands.load_user_keybinds()
            end
        elseif relpath == "preferences.lua" then
            if side2.ui and side2.ui.load then
                local smod = side2.ui.load("panes/settings.lua")
                if smod and smod.load_preferences then
                    smod.load_preferences()
                elseif smod and smod.load_settings then
                    smod.load_settings()
                end
            end
        elseif relpath == "fleet.lua" then
            if side2.ui and side2.ui.load then
                local hmod = side2.ui.load("hosts.lua")
                if hmod and hmod.reload then hmod.reload(s) end
            end
        elseif relpath:match("^themes/.+%.lua$") then
            if side2.ui and side2.ui.load then
                local tmod = side2.ui.load("themes.lua")
                if tmod and tmod.reload then tmod.reload() end
            end
        end
    end)
    M._applying = false
end

local function is_newer_winner(a, b)
    if not b then return true end
    local ma, mb = tonumber(a.mtime_ms) or 0, tonumber(b.mtime_ms) or 0
    if ma ~= mb then return ma > mb end
    return tostring(a.sha256 or "") > tostring(b.sha256 or "")
end

-- Ack also covers no-op writes (e.g. older peers refusing timestamp ties).
-- Read the actual target back before reporting success or applying locally.
local function put_verified(hid, rp, ts, content, expected_hash)
    local H = side2.hosts
    local ok, result = pcall(H.config_put, hid, rp, ts, content)
    if not ok or not result then return false end
    local read, file = pcall(H.config_get, hid, rp)
    return read and type(file) == "table" and file.content == content
        and (not expected_hash or file.sha256 == expected_hash)
end

-- Compare manifests across `local` + all connected hosts and propagate the newest
-- version of each allowed config file (loop-proof: identical sha256 is a no-op).
function M.sync_all(s)
    local stats = {pulled = 0, pushed = 0, skipped = 0, applied = {}}
    if not M.is_enabled() then return stats end
    local hosts = M.connected_hosts()
    if #hosts < 2 then return stats end

    local H = side2.hosts
    local responding = {}
    local files = {} -- relpath -> { [host_id] = meta }
    for _, hid in ipairs(hosts) do
        local ok, manifest = pcall(H.config_manifest, hid)
        if ok and type(manifest) == "table" then
            responding[#responding + 1] = hid
            for _, meta in ipairs(manifest) do
                if type(meta) == "table" and M.is_allowed(meta.relpath) then
                    files[meta.relpath] = files[meta.relpath] or {}
                    files[meta.relpath][hid] = meta
                end
            end
        end
    end
    if #responding < 2 then return stats end

    local relpaths = {}
    for rp in pairs(files) do relpaths[#relpaths + 1] = rp end
    table.sort(relpaths)

    for _, rp in ipairs(relpaths) do
        local per_host = files[rp]
        local win_hid, win_meta
        for _, hid in ipairs(responding) do
            local m = per_host[hid]
            if m and is_newer_winner(m, win_meta) then
                win_hid, win_meta = hid, m
            end
        end
        if win_hid and win_meta then
            local targets = {}
            for _, hid in ipairs(responding) do
                if hid ~= win_hid then
                    local cur = per_host[hid]
                    if not cur or cur.sha256 ~= win_meta.sha256 then
                        targets[#targets + 1] = hid
                    end
                end
            end
            if #targets > 0 then
                local ok_get, data = pcall(H.config_get, win_hid, rp)
                if not ok_get or type(data) ~= "table" or type(data.content) ~= "string"
                    or not win_meta.sha256 or data.sha256 ~= win_meta.sha256
                    or data.mtime_ms ~= win_meta.mtime_ms then
                    -- The winner changed between listing and reading. Re-elect next pass.
                    stats.skipped = stats.skipped + #targets
                else
                    for _, hid in ipairs(targets) do
                        if not put_verified(hid, rp, data.mtime_ms, data.content, win_meta.sha256) then
                            stats.skipped = stats.skipped + 1
                        elseif hid == "local" then
                            stats.pulled = stats.pulled + 1
                            stats.applied[#stats.applied + 1] = rp
                        else
                            stats.pushed = stats.pushed + 1
                        end
                    end
                end
            end
        end
    end

    for _, rp in ipairs(stats.applied) do
        M.apply_relpath(s, rp)
    end
    return stats
end

-- Immediately fan out a freshly saved config file to every currently connected host.
function M.broadcast_file(relpath, content, mtime_ms)
    if M._applying or not M.is_allowed(relpath) or type(content) ~= "string" then return 0 end
    if not M.is_enabled() then return 0 end
    local ts = tonumber(mtime_ms) or now_ms()
    local sent = 0
    for _, hid in ipairs(M.connected_hosts()) do
        if hid ~= "local" and put_verified(hid, relpath, ts, content) then
            sent = sent + 1
        end
    end
    return sent
end

-- Cheap per-frame hook: syncs when the set of connected hosts changes, and drains
-- live ConfigChanged push notifications from local or remote daemons.
function M.poll(s)
    if not M.is_enabled() then return end
    local hosts = M.connected_hosts()
    local sig = table.concat(hosts, ",")
    if sig ~= M._last_host_sig then
        M._last_host_sig = sig
        if #hosts >= 2 then
            M.sync_all(s)
        end
    end
    local H = side2.hosts
    if type(H.config_changes) == "function" then
        local ok, changes = pcall(H.config_changes)
        if ok and type(changes) == "table" and #changes > 0 then
            local need_sync = false
            local local_applied = {}
            for _, ch in ipairs(changes) do
                if type(ch) == "table" and M.is_allowed(ch.relpath) then
                    if ch.host == "local" then
                        local_applied[ch.relpath] = true
                    else
                        need_sync = true
                    end
                end
            end
            for rp in pairs(local_applied) do
                M.apply_relpath(s, rp)
            end
            if need_sync then
                M.sync_all(s)
            end
        end
    end
end

function M.register_commands(s, C)
    if not C or not C.register then return end
    C.register("config.sync_now", {
        title = "Fleet: Sync Config Across Hosts Now",
        category = "Hosts",
        run = function()
            M.sync_all(s)
        end,
    })
end

return M
