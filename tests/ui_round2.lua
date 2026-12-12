-- Round 2 Lua UI verification:
-- 1. Live modifier-filtered & submenu-following Which-Key (commands.lua + whichkey.lua)
-- 2. Results panel ✕ close button & click consumption (results.lua)
-- 3. Settings Shaders & Config tabs (settings.lua + shader_fx.lua)
-- 4. Global Spaces sidebar toggle + sidebar width clamping

local root = os.getenv("SIDE2_ROOT") or "."
local clips = {{0, 0, 10000, 10000}}
local drawn = {}
local written = {}
local jumped = nil
local cur_focus = "terminal"
local mods_state = {ctrl = false, shift = false, alt = false, super = false}

_G.SIDE2_UI_DIR = root .. "/lua/ui"
_G.SIDE2_UI_PATH = root .. "/tests/ui_round2.lua"
_G.side2 = {
    draw = {
        rect = function() end,
        border = function() end,
        circle = function() end,
        line = function() end,
        shadow = function() end,
        gradient = function() end,
        text = function(x, y, s) drawn[#drawn + 1] = tostring(s) end,
        mono_text = function(x, y, s) drawn[#drawn + 1] = tostring(s) end,
        measure_text = function(s) return #tostring(s) * 7, 16 end,
        measure_mono = function(s) return #tostring(s) * 8, 16 end,
        clip = function() local c = clips[#clips]; return c[1], c[2], c[3], c[4], #clips end,
        push_clip = function(x, y, w, h) clips[#clips + 1] = {x, y, w, h} end,
        pop_clip = function() if #clips > 1 then clips[#clips] = nil end end,
        restore_clip = function(depth) while #clips > depth do clips[#clips] = nil end end,
        shader_scope = function() return 0 end,
        push_shader = function() end,
        pop_shader = function() end,
        request_animation_frame = function() end,
    },
    system = {
        after = function(_, fn) fn() end,
        set_cursor = function() end,
        cwd = function() return "/work/side2" end,
        now_ms = function() return 1000 end,
        modifiers = function() return mods_state end,
        get_font = function() return {family = "monospace", size = 14, ui_family = "sans-serif", ui_size = 13, ui_scale = 1.0} end,
        set_font = function() end,
        set_space_chord = function() end,
        set_min_contrast = function() end,
        config_dir = function() return "/tmp/side2-test-cfg" end,
        config_read = function(name) return written[name] or (name == "settings.lua" and "return {}" or "") end,
        config_write = function(name, content) written[name] = content; return true end,
        list_fonts = function() return {{family = "JetBrains Mono", monospace = true}} end,
    },
    window = {list = function() return {1} end},
    state = {
        info = function() return {focus = cur_focus, host = "local", path = "/work/a.lua", dirty = false, reloads = 1, diagnostics = 0, notice = "", line = 16, ui_line = 16} end,
        focus = function(f) if f then cur_focus = f end; return cur_focus end,
        diagnostics = function() return {} end,
        summaries = function() return {} end,
    },
    spaces = {
        state = function() return {active_space_id = 1, spaces = {{id = 1, name = "Main", cwd = "/work", active_tab_id = 1, tab_order = {1}}}, tabs = {{id = 1, space_id = 1, title = "Shell", active_leaf = 1, nodes = {{is_split = false, kind = "terminal", session_id = 1}}}}} end,
        status = function() return {alive = true, agent_state = "idle"} end,
    },
    editor = {
        proposals = function() return {} end,
        jump = function(path, l, c) jumped = {path = path, line = l, col = c}; return 1 end,
    },
    clipboard = {get = function() return "" end, set = function() end},
}

dofile(root .. "/lua/ui/runtime.lua")
local ui = side2.ui
ui.load("commands.lua")
local C = side2.commands
local WK = ui.load("panes/whichkey.lua")
local RES = ui.load("panes/results.lua")
local SET = ui.load("panes/settings.lua")

-- 1. Live modifier-filtered + submenu-following Which-Key
local ran = {}
C.register("test.chomp_left", {title = "Chomp Left", category = "Panes", chords = {"Space f c h"}, run = function() ran[#ran + 1] = "chomp_left" end})
C.register("test.chomp_right", {title = "Chomp Right", category = "Panes", chords = {"Space f c l"}, run = function() ran[#ran + 1] = "chomp_right" end})
C.register("test.kill_pane", {title = "Kill Pane", category = "Panes", chords = {"Space f Shift+K"}, run = function() ran[#ran + 1] = "kill" end})
C.register("test.sidebar_toggle", {
    title = "Toggle Spaces Sidebar",
    category = "View",
    shortcut = "Ctrl+Shift+B",
    chords = {{"Ctrl+B", when = "editor"}, "Space b s", "Space f Shift+B"},
    run = function() ran[#ran + 1] = "sidebar" end,
})
C.register("test.files", {title = "Find Files", category = "Nav", chords = {"Space f f"}, run = function() ran[#ran + 1] = "files" end})

-- Verify global Ctrl+Shift+B works even when terminal has focus!
cur_focus = "terminal"
assert(side2.keys.dispatch({kind = "key", key = "B", ctrl = true, shift = true}, {}), "Ctrl+Shift+B fires in terminal")
assert(ran[#ran] == "sidebar", "sidebar toggled from terminal")
-- Verify Ctrl+B does NOT steal terminal Ctrl+B, but DOES work in editor
local before_n = #ran
assert(not side2.keys.dispatch({kind = "key", key = "b", ctrl = true}, {}), "Ctrl+B stays free in terminal")
assert(#ran == before_n)
cur_focus = "editor"
assert(side2.keys.dispatch({kind = "key", key = "b", ctrl = true}, {}), "Ctrl+B works in editor")
assert(ran[#ran] == "sidebar")

-- Start Space f via Space-chord in terminal
cur_focus = "terminal"
assert(side2.keys.dispatch_space_chord({kind = "key", key = "f"}, {}), "Space+f starts chord")
local info_all = side2.keys.pending_info()
assert(info_all and not info_all.filtered and info_all.prefix == "space f", "unfiltered Space f info")
local saw_c_group = false
for _, it in ipairs(info_all.items) do
    if it.key == "c" and it.is_group and it.title:find("Chomp", 1, true) then saw_c_group = true end
end
assert(saw_c_group, "c group shows descriptive preview")

-- Hold Shift while pending Space f -> filters ONLY to Shift+B and Shift+K!
mods_state = {ctrl = false, shift = true, alt = false, super = false}
local info_shift = side2.keys.pending_info()
assert(info_shift.filtered and info_shift.held_prefix == "Shift+", "Shift filter active")
assert(#info_shift.items == 2, "only 2 Shift+ items under Space f: got " .. tostring(#info_shift.items))
local dkeys = {}
for _, it in ipairs(info_shift.items) do dkeys[it.display_key] = true end
assert(dkeys["B"] and dkeys["K"], "stripped display keys B and K shown when Shift held")
drawn = {}
WK.draw({}, side2.draw, {x = 0, y = 0, w = 1000, h = 700})
local joined = table.concat(drawn, "\n")
assert(joined:find("Shift+", 1, true) and joined:find("2/", 1, true), "whichkey renders held modifier badge + count")

-- Hold Ctrl+Alt -> 0 matches, graceful empty hint
mods_state = {ctrl = true, shift = false, alt = true, super = false}
local info_none = side2.keys.pending_info()
assert(info_none.filtered and #info_none.items == 0 and info_none.total_count >= 4)
drawn = {}
WK.draw({}, side2.draw, {x = 0, y = 0, w = 1000, h = 700})
assert(table.concat(drawn, "\n"):find("No completions for Ctrl+Alt+", 1, true), "empty modifier hint rendered")

-- Release modifiers and drill into 'c' submenu -> shows Chomp Left & Chomp Right
mods_state = {ctrl = false, shift = false, alt = false, super = false}
assert(side2.keys.dispatch({kind = "key", key = "c"}, {}), "advance into c submenu")
local info_c = side2.keys.pending_info()
assert(info_c and info_c.prefix == "space f c" and #info_c.items == 2, "submenu shows chomp children")
assert(side2.keys.dispatch({kind = "key", key = "h"}, {}), "finish Space f c h")
assert(ran[#ran] == "chomp_left" and not side2.keys.is_pending(), "chomp_left executed and chord cleared")

local frame_fn = nil
local app = side2_wrap({
    init = function() end,
    draw = function() if frame_fn then frame_fn() end end,
})
local app_state = {}
app.init(app_state)
local function run_frame(fn)
    frame_fn = fn
    app.draw(app_state, 1200, 800, 1)
end

-- 2. Results panel ✕ close button + click consumption
local res_state = {}
RES.init(res_state)
local closed = false
res_state.on_close = function() closed = true end
local res_r = {x = 220, y = 500, w = 800, h = 200}
run_frame(function() RES.draw(res_state, side2.draw, res_r) end)
assert(RES.on_event(res_state, {kind = "down", x = res_r.x + res_r.w - 18, y = res_r.y + 10, button = 1}) == true,
    "results consumes clicks inside its rect")
-- Simulate click via ui.hit override
local real_hit = ui.hit
ui.hit = function(id, x, y, w, h)
    local hres = real_hit(id, x, y, w, h)
    if id == "res_close" then hres.clicked = true end
    return hres
end
run_frame(function() RES.draw(res_state, side2.draw, res_r) end)
ui.hit = real_hit
assert(closed == true, "clicking res_close closes results panel")

-- 3. Settings Shaders & Config tabs
side2._root_state = {crt = false, pane_shaders = {["local:t1"] = "crt"}, sidebar_w = 220}
local set_state = {}
SET.init(set_state)
set_state.open = true
set_state.tab = "shaders"
SET.set_behavior("global_crt", true)
assert(side2._root_state.crt == true, "global_crt updates root state")
SET.set_behavior("pane_shader_fx", "vignette")
assert(SET.get_behavior("pane_shader_fx") == "vignette", "pane_shader_fx enum coerced & stored")
SET.set_behavior("pane_vignette_strength", 0.85)
assert(math.abs(SET.get_behavior("pane_vignette_strength") - 0.85) < 0.01, "vignette strength stored")
SET.set_behavior("sidebar_width", 310)
assert(side2._root_state.sidebar_w == 310, "sidebar_width synced to root state")
SET.set_behavior("sidebar_width", 999)
assert(SET.get_behavior("sidebar_width") == 420, "sidebar_width clamped to max 420")
drawn = {}
run_frame(function() SET.draw(set_state, side2.draw, {x = 0, y = 0, w = 1200, h = 800}) end)
local sh_txt = table.concat(drawn, "\n")
assert(sh_txt:find("Global Window CRT Shader", 1, true) and sh_txt:find("Default Pane Shader Effect", 1, true), "Shaders tab renders")

set_state.tab = "config"
drawn = {}
run_frame(function() SET.draw(set_state, side2.draw, {x = 0, y = 0, w = 1200, h = 800}) end)
local cfg_txt = table.concat(drawn, "\n")
assert(cfg_txt:find("Config Directory:", 1, true) and cfg_txt:find("preferences.lua", 1, true) and cfg_txt:find("keybinds.lua", 1, true), "Config tab renders")

-- Click Edit on preferences.lua (2nd file in CONFIG_FILES) -> jumps editor + closes Settings
ui.hit = function(id, x, y, w, h)
    local hres = real_hit(id, x, y, w, h)
    if id == "cfg_edit_2" then hres.clicked = true end
    return hres
end
run_frame(function() SET.draw(set_state, side2.draw, {x = 0, y = 0, w = 1200, h = 800}) end)
ui.hit = real_hit
assert(jumped and jumped.path == "/tmp/side2-test-cfg/preferences.lua" and not set_state.open, "Config tab Edit opens file in editor")

print("ui_round2: modifier-filtered whichkey, results close, shaders/config settings tabs and global sidebar toggle verified")
