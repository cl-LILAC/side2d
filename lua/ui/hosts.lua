-- Host-agnostic fleet loader for SIDE2.
-- Combines three composable layers (later overrides earlier by id):
--   1. Optional Switchyard auto-discovery (`switchyard hosts` JSON, auto_connect = false by default)
--   2. Shared fleet roster (`$SIDE2_FLEET_FILE` or `~/.config/side2/fleet.lua`, syncable across hosts)
--   3. Per-machine overrides (`~/.config/side2/hosts.lua`, edited by "+ Add Host" UI)
--
-- Self-host detection: any entry matching this machine's hostname is NOT added
-- as an SSH remote; instead its label is applied to the local host via
-- side2.hosts.set_local_label() so the sidebar looks identical on every host.
--
-- LAN -> Tailscale fallback: every remote gets an ordered `ssh_fallbacks` list
-- that the desktop client tries, within the same connect attempt, when the
-- primary `ssh` target is unreachable (laptop off the home network):
--   ssh_fallbacks = {...} / ssh_fallback = "..."   explicit targets
--   tailscale = "steam-machine1" or "me@100.96.43.31"  (user@ from ssh if omitted)
--   tailscale_host / tailscale_ip                   discovered (e.g. Switchyard)
--   synthesized "<user>@<hostname or id>" when `ssh` is a LAN address, unless
--   no_tailscale_fallback = true (which also drops discovered Tailscale targets)

local M = {}

local function trim(s)
    return (tostring(s or ""):gsub("^%s+", ""):gsub("%s+$", ""))
end

local function short_host(name)
    local h = trim(name):lower()
    if h == "" then return "" end
    local at = h:find("@", 1, true)
    if at then h = h:sub(at + 1) end
    local colon = h:find(":", 1, true)
    if colon then h = h:sub(1, colon - 1) end
    local dot = h:find(".", 1, true)
    if dot and not h:match("^%d+%.%d+%.%d+%.%d+$") then
        h = h:sub(1, dot - 1)
    end
    return h
end

function M.local_hostname()
    if M._hostname_override ~= nil then return short_host(M._hostname_override) end
    if side2.system and side2.system.hostname then
        local ok, h = pcall(side2.system.hostname)
        if ok and type(h) == "string" and trim(h) ~= "" then
            return short_host(h)
        end
    end
    local env = os.getenv("HOSTNAME")
    if env and trim(env) ~= "" then return short_host(env) end
    for _, path in ipairs({"/proc/sys/kernel/hostname", "/etc/hostname"}) do
        local f = io.open(path, "r")
        if f then
            local line = f:read("*l")
            f:close()
            if line and trim(line) ~= "" then return short_host(line) end
        end
    end
    return "local"
end

function M.is_self(spec, self_name)
    local me = short_host(self_name or M.local_hostname())
    if me == "" or me == "local" or type(spec) ~= "table" then return false end
    local candidates = {
        spec.id,
        spec.hostname,
        spec.expected_hostname,
        spec.label,
        spec.ssh,
    }
    for _, c in ipairs(candidates) do
        if type(c) == "string" and c ~= "" then
            local sc = short_host(c)
            if sc ~= "" and sc == me then return true end
        end
    end
    return false
end

-- Transport class of an ssh target; mirrors classify_transport() in
-- client/hosts.cpp: "tailscale" (100.64/10, fd7a:115c:a1e0::/48, *.ts.net,
-- short MagicDNS names), "lan" (RFC 1918, link-local, *.lan/.local/.home.arpa)
-- or "custom".
function M.classify_transport(target)
    local h = trim(target):lower()
    h = h:match("@([^@]*)$") or h
    if h:sub(1, 1) == "[" then h = h:match("^%[([^%]]*)%]") or h:sub(2) end
    if h == "" then return "custom" end
    local a, b, c, d = h:match("^(%d+)%.(%d+)%.(%d+)%.(%d+)$")
    if a then
        a, b = tonumber(a), tonumber(b)
        if a > 255 or b > 255 or tonumber(c) > 255 or tonumber(d) > 255 then return "custom" end
        if a == 100 and b >= 64 and b <= 127 then return "tailscale" end
        if a == 10 or (a == 192 and b == 168) or (a == 172 and b >= 16 and b <= 31)
            or (a == 169 and b == 254) then
            return "lan"
        end
        return "custom"
    end
    local hostport = h:match("^([^:]+):%d+$")
    if h:find(":", 1, true) and not hostport then -- IPv6 literal
        if h:match("^fd7a:115c:a1e0:") then return "tailscale" end
        if h:match("^f[cd]%x%x:") or h:match("^fe[89ab]%x:") then return "lan" end
        return "custom"
    end
    h = hostport or h
    h = h:gsub("%.$", "")
    if h:match("%.ts%.net$") then return "tailscale" end
    if h:match("%.lan$") or h:match("%.local$") or h:match("%.home%.arpa$") or h:match("%.localdomain$") then
        return "lan"
    end
    if h == "localhost" then return "custom" end
    if not h:find(".", 1, true) then return "tailscale" end
    return "custom"
end

local function ssh_user(target)
    return trim(target):match("^(.*)@")
end

local function ssh_host(target)
    local t = trim(target)
    return t:match("@([^@]*)$") or t
end

-- A bare MagicDNS-style machine name (steam-machine1), not an IP or FQDN.
local function machine_name(n)
    if type(n) ~= "string" then return nil end
    n = trim(n):lower()
    if n == "" or n == "local" or n == "localhost" or not n:match("^%a[%w%-]*$") then return nil end
    return n
end

-- Ordered, de-duplicated fallback targets for a host spec.
-- Returns the list and a set of entries derived from other fields (Tailscale
-- names, synthesized targets) so serialization only persists explicit ones.
function M.fallbacks_for(spec)
    local out, derived, seen = {}, {}, {}
    if type(spec) ~= "table" then return out, derived end
    local primary = trim(spec.ssh or "")
    seen[primary] = true
    local user = ssh_user(primary)
    local function with_user(t)
        if not t:find("@", 1, true) and user and user ~= "" then return user .. "@" .. t end
        return t
    end
    local function add(t, is_derived, add_user)
        if type(t) ~= "string" then return end
        t = trim(t)
        if t == "" then return end
        if add_user then t = with_user(t) end
        if seen[t] then return end
        seen[t] = true
        out[#out + 1] = t
        if is_derived then derived[t] = true end
    end
    local was_derived = type(spec._derived_fallbacks) == "table" and spec._derived_fallbacks or {}
    if type(spec.ssh_fallbacks) == "table" then
        for _, t in ipairs(spec.ssh_fallbacks) do
            if not was_derived[t] then add(t, false, false) end
        end
    elseif type(spec.ssh_fallbacks) == "string" then
        add(spec.ssh_fallbacks, false, false)
    end
    add(spec.ssh_fallback, true, false)
    add(spec.tailscale, true, true)
    if primary == "" then return out, derived end
    if spec.no_tailscale_fallback ~= true then
        add(spec.tailscale_host, true, true)
        add(spec.tailscale_ip, true, true)
        local has_ts = false
        for _, t in ipairs(out) do
            if M.classify_transport(t) == "tailscale" then has_ts = true end
        end
        if not has_ts and M.classify_transport(primary) == "lan" then
            local primary_host = ssh_host(primary):lower()
            local cands = {spec.hostname, spec.expected_hostname, spec.id}
            for i = 1, 3 do -- not ipairs: earlier candidates may be nil
                local name = machine_name(cands[i])
                if name and name ~= primary_host then
                    add(name, true, true)
                    break
                end
            end
        end
    end
    return out, derived
end

-- Copy of a spec with `ssh_fallbacks` resolved, as handed to side2.hosts.add.
function M.host_spec(spec)
    local copy = {}
    for k, v in pairs(spec or {}) do copy[k] = v end
    copy.ssh_fallbacks, copy._derived_fallbacks = M.fallbacks_for(spec)
    return copy
end

local function read_lua_table(src, chunk_name)
    if type(src) ~= "string" or trim(src) == "" then return nil end
    local fn, lerr = loadstring(src, chunk_name or "@hosts.lua")
    if not fn then return nil, lerr end
    local ok, res = pcall(fn)
    if not ok then return nil, res end
    if type(res) ~= "table" then return nil, chunk_name .. " must return a table" end
    return res, nil
end

local function configured_local_hosts()
    if M._hosts_read_override then
        local src = M._hosts_read_override()
        if not src then return {} end
        return assert(read_lua_table(src, "@hosts.lua"))
    end
    if not (side2.system and side2.system.config_read) then return {} end
    local src = side2.system.config_read("hosts.lua")
    if not src then return {} end
    return assert(read_lua_table(src, "@hosts.lua"))
end

-- Read shared fleet.lua (either $SIDE2_FLEET_FILE or ~/.config/side2/fleet.lua).
-- Accepts either a plain list of host specs, or { hosts = {...}, switchyard = bool, switchyard_auto_connect = bool }.
function M.read_fleet()
    local src
    if M._fleet_read_override then
        src = M._fleet_read_override()
    else
        local env_path = os.getenv("SIDE2_FLEET_FILE")
        if env_path and env_path ~= "" then
            local f = io.open(env_path, "r")
            if f then src = f:read("*a"); f:close() end
        end
        if not src and side2.system and side2.system.config_read then
            src = side2.system.config_read("fleet.lua")
        end
    end
    if not src then return {hosts = {}, switchyard = true, switchyard_auto_connect = false} end
    -- hosts.lua also runs outside the desktop in the standalone Lua tests.
    local sync = side2.ui and side2.ui.load and side2.ui.load("config_sync.lua")
        or dofile(assert(os.getenv("SIDE2_ROOT")) .. "/lua/ui/config_sync.lua")
    local tbl, err = sync.load_table(src, "@fleet.lua")
    if not tbl then
        return {hosts = {}, switchyard = true, switchyard_auto_connect = false, error = tostring(err)}
    end
    -- A custom bridge executes locally. Only the machine's own hosts.lua may
    -- supply one, even if a synced entry has the same id.
    for _, spec in ipairs(type(tbl.hosts) == "table" and tbl.hosts or tbl) do
        if type(spec) == "table" then spec.cmd = nil end
    end
    if type(tbl.hosts) == "table" then
        return {
            hosts = tbl.hosts,
            switchyard = tbl.switchyard ~= false,
            switchyard_auto_connect = tbl.switchyard_auto_connect == true,
        }
    end
    return {hosts = tbl, switchyard = true, switchyard_auto_connect = false}
end

local function load_json_decoder()
    if side2.ui and side2.ui.load then
        local ok, h = pcall(side2.ui.load, "herdr.lua")
        if ok and h and h.json_decode then return h.json_decode end
    end
    local root = os.getenv("SIDE2_ROOT")
    if root then
        local ok, h = pcall(dofile, root .. "/lua/ui/herdr.lua")
        if ok and h and h.json_decode then return h.json_decode end
    end
    return nil
end

local function run_cmd(cmd)
    if M._exec then return M._exec(cmd) end
    local p = io.popen(cmd)
    if not p then return nil, "failed to run command" end
    local out = p:read("*a") or ""
    p:close()
    return out, nil
end

function M.parse_switchyard_hosts(raw, auto_connect)
    if type(raw) ~= "string" or trim(raw) == "" then return {} end
    local decode = load_json_decoder()
    if not decode then return {} end
    -- Strip any trailing SSH connection banner lines after the JSON object.
    local start_idx = raw:find("{", 1, true)
    if not start_idx then return {} end
    local data = decode(raw:sub(start_idx))
    if type(data) ~= "table" or type(data.hosts) ~= "table" then return {} end
    local out = {}
    -- Tailscale coordinates may sit on the host or its collector, flat or nested.
    local function tailscale_of(h)
        local host, ip
        for _, src in ipairs({h, h.collector}) do
            if type(src) == "table" then
                local ts = src.tailscale
                if type(ts) == "table" then
                    host = host or ts.host or ts.hostname or ts.dns_name or ts.name
                    ip = ip or ts.ip or (type(ts.ips) == "table" and ts.ips[1]) or nil
                elseif type(ts) == "string" and ts ~= "" then
                    if M.classify_transport(ts) == "tailscale" and ts:match("^[%d%.]+$") then ip = ip or ts
                    else host = host or ts end
                end
                host = host or src.tailscale_host or src.tailscale_dns or src.tailscale_hostname
                ip = ip or src.tailscale_ip
            end
        end
        local function clean(v)
            if type(v) ~= "string" then return nil end
            v = trim(v):gsub("%.$", "")
            return v ~= "" and v or nil
        end
        return clean(host), clean(ip)
    end
    for _, h in ipairs(data.hosts) do
        if type(h) == "table" and h.platform == "linux" and type(h.collector) == "table"
            and h.collector.transport == "ssh" and type(h.collector.target) == "string"
            and h.collector.target ~= "" and type(h.id) == "string" and h.id ~= "" then
            local ts_host, ts_ip = tailscale_of(h)
            local spec = {
                id = h.id,
                label = (type(h.id) == "string" and h.id ~= "") and h.id or h.name,
                ssh = h.collector.target,
                hostname = h.collector.expected_hostname or h.id,
                tailscale_host = ts_host,
                tailscale_ip = ts_ip,
                auto_connect = auto_connect == true,
                source = "switchyard",
            }
            -- LAN target + Tailscale/hostname: works off-LAN out of the box.
            spec.ssh_fallbacks, spec._derived_fallbacks = M.fallbacks_for(spec)
            out[#out + 1] = spec
        end
    end
    return out
end

function M.discover_switchyard(force, auto_connect)
    if os.getenv("SIDE2_NO_SWITCHYARD") == "1" then return {} end
    local now = os.time()
    if not force and M._sy_cache and (now - (M._sy_cache_at or 0)) < 120 then
        return M._sy_cache
    end
    local cmd
    if M._exec then
        cmd = "switchyard hosts"
    else
        local check = io.popen("command -v switchyard 2>/dev/null")
        local bin = check and trim(check:read("*a") or "") or ""
        if check then check:close() end
        if bin == "" then
            M._sy_cache, M._sy_cache_at = {}, now
            return {}
        end
        cmd = "timeout 3 switchyard hosts 2>/dev/null"
    end
    local raw = run_cmd(cmd)
    local parsed = M.parse_switchyard_hosts(raw or "", auto_connect)
    M._sy_cache, M._sy_cache_at = parsed, now
    return parsed
end

-- Serialize one host entry for hosts.lua / fleet.lua.
local function entry(h)
    local fields = {"id = " .. string.format("%q", h.id)}
    for _, key in ipairs({"label", "ssh", "hostname", "ssh_fallback", "tailscale", "tailscale_host", "tailscale_ip"}) do
        if type(h[key]) == "string" and h[key] ~= "" then
            fields[#fields + 1] = key .. " = " .. string.format("%q", h[key])
        end
    end
    -- Only explicit fallbacks; derived ones are recomputed on every load.
    if type(h.ssh_fallbacks) == "table" then
        local derived = type(h._derived_fallbacks) == "table" and h._derived_fallbacks or {}
        local list = {}
        for _, t in ipairs(h.ssh_fallbacks) do
            if type(t) == "string" and t ~= "" and not derived[t] then list[#list + 1] = string.format("%q", t) end
        end
        if #list > 0 then fields[#fields + 1] = "ssh_fallbacks = {" .. table.concat(list, ", ") .. "}" end
    end
    if h.no_tailscale_fallback == true then fields[#fields + 1] = "no_tailscale_fallback = true" end
    if h.cmd then
        local args = {}
        for i, arg in ipairs(h.cmd) do args[i] = string.format("%q", arg) end
        fields[#fields + 1] = "cmd = {" .. table.concat(args, ", ") .. "}"
    end
    if type(h.color) == "string" and h.color ~= "" then fields[#fields + 1] = ("color = %q"):format(h.color) end
    if h.auto_connect ~= nil then fields[#fields + 1] = "auto_connect = " .. tostring(h.auto_connect) end
    if h.disabled then fields[#fields + 1] = "disabled = true" end
    return "    {" .. table.concat(fields, ", ") .. "},"
end

function M.edit(id, spec)
    if id == "" or id == "local" then return end
    if not os.getenv("SIDE2_NO_USER_CONFIG") then
        local lines = {"return {"}
        for _, h in ipairs(configured_local_hosts()) do
            if h.id ~= id then lines[#lines + 1] = entry(h) end
        end
        if spec then lines[#lines + 1] = entry(spec) end
        lines[#lines + 1] = "}\n"
        if side2.system and side2.system.config_write then
            side2.system.config_write("hosts.lua", table.concat(lines, "\n"))
        end
    end
    if spec then
        if side2.hosts and side2.hosts.add then side2.hosts.add(M.host_spec(spec)) end
    else
        if side2.hosts and side2.hosts.remove then side2.hosts.remove(id) end
    end
end

-- Promote a host (e.g. Switchyard-discovered) into shared fleet.lua with auto_connect = true.
function M.save_to_fleet(spec)
    if type(spec) ~= "table" or type(spec.id) ~= "string" or spec.id == "" then return false end
    -- Keep local bridge commands (and their arguments) out of broadcasts.
    if spec.cmd or os.getenv("SIDE2_NO_USER_CONFIG") then return false end
    local fleet = M.read_fleet()
    local next_hosts = {}
    local replaced = false
    for _, h in ipairs(fleet.hosts or {}) do
        if type(h) == "table" and h.id == spec.id then
            next_hosts[#next_hosts + 1] = spec
            replaced = true
        elseif type(h) == "table" then
            next_hosts[#next_hosts + 1] = h
        end
    end
    if not replaced then next_hosts[#next_hosts + 1] = spec end
    local lines = {"return {"}
    for _, h in ipairs(next_hosts) do lines[#lines + 1] = entry(h) end
    lines[#lines + 1] = "}\n"
    local content = table.concat(lines, "\n")
    local env_path = os.getenv("SIDE2_FLEET_FILE")
    if env_path and env_path ~= "" then
        local f = io.open(env_path, "wb")
        if f then f:write(content); f:close() end
    elseif side2.system and side2.system.config_write then
        side2.system.config_write("fleet.lua", content)
    end
    if side2.ui and side2.ui.load then
        local ok, cs = pcall(side2.ui.load, "config_sync.lua")
        if ok and cs and cs.broadcast_file then
            pcall(cs.broadcast_file, "fleet.lua", content)
        end
    end
    if not M.is_self(spec) and side2.hosts and side2.hosts.add then
        side2.hosts.add(M.host_spec(spec))
    end
    return true
end

-- Resolve merged fleet view (pure helper, easy to test).
-- Returns: remotes (ordered list), self_label (string), meta_by_id (table)
function M.resolve_fleet(opts)
    opts = opts or {}
    local self_name = M.local_hostname()
    local by_id, order = {}, {}
    local function merge_list(list, source)
        for _, h in ipairs(list or {}) do
            if type(h) == "table" and type(h.id) == "string" and h.id ~= "" and h.id ~= "local" then
                local existing = by_id[h.id]
                if not existing then
                    order[#order + 1] = h.id
                    existing = {id = h.id}
                    by_id[h.id] = existing
                end
                for k, v in pairs(h) do existing[k] = v end
                if source then existing.source = h.source or source end
            end
        end
    end

    local fleet = opts.fleet or M.read_fleet()
    if opts.switchyard_hosts then
        merge_list(opts.switchyard_hosts, "switchyard")
    elseif fleet.switchyard ~= false and not opts.skip_switchyard then
        merge_list(M.discover_switchyard(opts.force_switchyard, fleet.switchyard_auto_connect), "switchyard")
    end
    merge_list(fleet.hosts, "fleet")

    local ok_local, local_list = true, opts.local_hosts
    if local_list == nil then
        ok_local, local_list = pcall(configured_local_hosts)
        if not ok_local then local_list = {} end
    end
    merge_list(local_list, "hosts")

    local self_label = self_name ~= "local" and self_name or "Local"
    local remotes = {}
    local meta = {}
    for _, id in ipairs(order) do
        local h = by_id[id]
        if h and not h.disabled then
            if M.is_self(h, self_name) then
                self_label = h.label or h.id or self_label
            else
                if h.auto_connect == nil then h.auto_connect = (h.source ~= "switchyard") end
                h.ssh_fallbacks, h._derived_fallbacks = M.fallbacks_for(h)
                remotes[#remotes + 1] = h
                meta[h.id] = h
            end
        end
    end
    table.sort(remotes, function(a, b)
        return (a.label or a.id):lower() < (b.label or b.id):lower()
    end)
    return remotes, self_label, meta
end

function M.local_label()
    return M._local_label or (M.local_hostname() ~= "local" and M.local_hostname() or "Local")
end

function M.display_label(host)
    if not host then return "Local" end
    if host.id == "local" then
        if host.label and host.label ~= "" and host.label ~= "Local" then return host.label end
        return M.local_label()
    end
    return (host.label and host.label ~= "") and host.label or host.id
end

function M.meta_for(id)
    return M._meta and M._meta[id] or nil
end

function M.reload(s, opts)
    opts = opts or {}
    if not side2.hosts or os.getenv("SIDE2_NO_USER_CONFIG") then return end
    local remotes, self_label, meta = M.resolve_fleet(opts)
    M._local_label = self_label
    M._meta = meta
    if side2.hosts.set_local_label and self_label and self_label ~= "" then
        pcall(side2.hosts.set_local_label, self_label)
    end
    local ids = {}
    for _, h in ipairs(remotes) do
        ids[h.id] = true
        side2.hosts.add(h)
    end
    if s then
        for id in pairs(s.configured_hosts or {}) do
            if not ids[id] then side2.hosts.remove(id) end
        end
        s.configured_hosts = ids
    end
end

function M.register_commands(s, C)
    if not C or not C.register then return end
    C.register("hosts.sync_switchyard", {
        title = "Fleet: Refresh Switchyard Hosts",
        category = "Hosts",
        run = function()
            M.reload(s, {force_switchyard = true})
        end,
    })
end

return M
