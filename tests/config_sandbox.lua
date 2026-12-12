-- Run with SIDE2_ROOT set to the source root. All config I/O uses fixtures.
local root = assert(os.getenv("SIDE2_ROOT"))
local modules, files = {}, {}
local path = os.tmpname()
local function write_theme(src)
    local f = assert(io.open(path, "wb"))
    f:write(src)
    f:close()
end
side2 = {
    draw = {},
    ui = {load = function(name)
        if not modules[name] then modules[name] = dofile(root .. "/lua/ui/" .. name) end
        return modules[name]
    end},
    system = {config_read = function(name) return files[name] end},
    fs = {list = function() return {{name = "test.lua", path = path}} end},
}
local load_ui = side2.ui.load
local commands = load_ui("commands.lua").commands
local hosts = load_ui("hosts.lua")
local themes = load_ui("themes.lua")
local settings = load_ui("panes/settings.lua")
local sync = load_ui("config_sync.lua")
themes.set_user_dir("fixture")
hosts._fleet_read_override = function() return files["fleet.lua"] end

local getenv = os.getenv
os.getenv = function(name)
    if name ~= "SIDE2_NO_USER_CONFIG" and name ~= "SIDE2_FLEET_FILE" then return getenv(name) end
end
files["preferences.lua"] = "return { focus_follows_mouse = true }"
files["keybinds.lua"] = 'return { ["ui.reload"] = "Ctrl+9" }'
files["fleet.lua"] = 'return { hosts = {{id="peer", ssh="me@peer", cmd={"local-only"}}} }'
write_theme('return {name="test", ui={accent="#ffffff"}}')
assert(settings.load_preferences() and side2._settings.focus_follows_mouse)
commands.load_user_keybinds()
assert(commands.get("ui.reload").shortcut == "Ctrl+9")
local entry = hosts.read_fleet().hosts[1]
assert(entry.ssh == "me@peer" and not entry.cmd)
local remotes = hosts.resolve_fleet({
    local_hosts = {{id="peer", cmd={"local-only"}}}, skip_switchyard = true,
})
assert(remotes[1].cmd[1] == "local-only" and not hosts.save_to_fleet(remotes[1]))
assert(themes.rescan() == 1 and themes.get("test").name == "test")

-- Tripwires make even a broken sandbox harmless to the machine.
local execute, open, calls = os.execute, io.open, 0
os.execute = function() calls = calls + 1 end
io.open = function(name, mode)
    if name == path then return open(name, mode) end
    calls = calls + 1
end
for _, src in ipairs({
    'os.execute("fixture"); return {}',
    'io.open("fixture"); return {}',
    'side2.system.config_read("fixture"); return {}',
    'require("ffi"); return {}',
    'debug.getregistry(); return {}',
    'loadfile("fixture"); return {}',
    'return {nested={hook=function() end}}',
    'local t = {}; t.self = t; return t',
    string.dump(function() return {} end),
}) do
    assert(not sync.load_table(src, "fixture"))
    files["preferences.lua"], files["keybinds.lua"], files["fleet.lua"] = src, src, src
    write_theme(src)
    assert(not settings.load_preferences() and side2._settings.focus_follows_mouse)
    commands.load_user_keybinds()
    assert(commands.get("ui.reload").shortcut == "Ctrl+9")
    assert(hosts.read_fleet().error)
    assert(themes.rescan() == 0 and #themes.errors() == 1)
end
os.execute, io.open, os.getenv = execute, open, getenv
os.remove(path)
assert(calls == 0, "synced config reached host APIs")
print("preferences, keybinds, fleet and themes accepted data and rejected global access and bytecode")
