-- Round 2 Lua UI verification:
-- 1. Live modifier-filtered & submenu-following Which-Key (commands.lua + whichkey.lua)
-- 2. Results panel ✕ close button & click consumption (results.lua)
-- 3. Settings Shaders & Config tabs (settings.lua + shader_fx.lua)
-- 4. Global Spaces sidebar toggle + sidebar width clamping
-- 5. Dedicated Chat Settings tab, live preview, chat font & synced preferences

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
        list_fonts = function()
            return {
                {family = "JetBrains Mono", monospace = true},
                {family = "Inter", monospace = false},
                {family = "IBM Plex Sans", monospace = false},
            }
        end,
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

-- 5. Dedicated Chat Settings tab, live preview, controls, chat font & persistence
local chat_font_calls = {}
local chat_font_cur = {family = "", size = 0}
side2.system.set_chat_font = function(family, size)
    chat_font_cur = {family = family or "", size = size or 0}
    chat_font_calls[#chat_font_calls + 1] = {family = chat_font_cur.family, size = chat_font_cur.size}
end
side2.system.get_chat_font = function()
    return {family = chat_font_cur.family, size = chat_font_cur.size}
end

local chat_text_calls = {}
local function with_fake_config(fn)
    local real_getenv = os.getenv
    os.getenv = function(k) if k == "SIDE2_NO_USER_CONFIG" then return nil end return real_getenv(k) end
    local ok, err = pcall(fn)
    os.getenv = real_getenv
    assert(ok, err)
end

local function click_id(st, target_id)
    ui.hit = function(id, x, y, w, h)
        local hres = real_hit(id, x, y, w, h)
        if id == target_id then hres.clicked = true end
        return hres
    end
    run_frame(function() SET.draw(st, side2.draw, {x = 0, y = 0, w = 1200, h = 800}) end)
    ui.hit = real_hit
end

-- Open Chat tab via toggle(st, "chat"); works even before d.chat_text exists (fallback to d.text)
local chat_st = {}
SET.init(chat_st)
SET.toggle(chat_st, "chat")
assert(chat_st.open and chat_st.tab == "chat", "toggle(st, 'chat') opens Chat tab")
drawn = {}
run_frame(function() SET.draw(chat_st, side2.draw, {x = 0, y = 0, w = 1200, h = 800}) end)
local chat_txt = table.concat(drawn, "\n")
assert(chat_txt:find("Live Chat Preview", 1, true), "Chat tab renders Live Chat Preview")
assert(chat_txt:find("Typography", 1, true) and chat_txt:find("Chat Font Family", 1, true) and chat_txt:find("Chat Font Size", 1, true),
    "Chat tab renders Typography controls")
assert(chat_txt:find("Layout & Appearance", 1, true) and chat_txt:find("Message Style", 1, true),
    "Chat tab renders Layout & Appearance section")

-- Wire native d.chat_text / d.measure_chat and verify live preview uses d.chat_text
side2.draw.chat_text = function(x, y, s)
    chat_text_calls[#chat_text_calls + 1] = tostring(s)
    drawn[#drawn + 1] = tostring(s)
end
side2.draw.measure_chat = function(s) return #tostring(s) * 8, 17 end
chat_text_calls = {}
run_frame(function() SET.draw(chat_st, side2.draw, {x = 0, y = 0, w = 1200, h = 800}) end)
assert(#chat_text_calls >= 1 and chat_text_calls[1]:find("Updated chat typography", 1, true),
    "Live Chat Preview renders sample assistant reply via d.chat_text")

-- Clicking Chat controls updates side2._settings and persists into preferences.lua & settings.lua
written = {}
with_fake_config(function()
    -- Scroll through and click every Chat control across all sections
    chat_st.scroll_chat.scroll = 180
    click_id(chat_st, "chat_sw_harness_ui_default")
    assert(side2._settings.harness_ui_default == true, "harness_ui_default toggled")
    click_id(chat_st, "chat_opt_chat_style_cards")
    assert(side2._settings.chat_style == "cards", "chat_style -> cards")
    click_id(chat_st, "chat_opt_chat_density_compact")
    assert(side2._settings.chat_density == "compact", "chat_density -> compact")
    click_id(chat_st, "chat_opt_chat_max_width_wide")
    assert(side2._settings.chat_max_width == "wide", "chat_max_width -> wide")
    click_id(chat_st, "chat_sw_chat_show_timestamps")
    assert(side2._settings.chat_show_timestamps == true, "chat_show_timestamps -> true")

    -- Scroll further down to Blocks & Cards and Inline Images
    assert(SET.on_event(chat_st, {
        kind = "wheel",
        x = chat_st.chat_list_r.x + 20,
        y = chat_st.chat_list_r.y + 20,
        delta = -15,
    }) == true, "wheel scrolls Chat tab")
    chat_st.scroll_chat.scroll = math.max(0, (chat_st.chat_content_h or 0) - (chat_st.chat_list_r.h or 300))
    click_id(chat_st, "chat_opt_chat_thinking_mode_expanded")
    assert(side2._settings.chat_thinking_mode == "expanded", "chat_thinking_mode -> expanded")
    click_id(chat_st, "chat_opt_chat_tool_mode_compact")
    assert(side2._settings.chat_tool_mode == "compact", "chat_tool_mode -> compact")
    click_id(chat_st, "chat_opt_chat_code_max_lines_0")
    assert(side2._settings.chat_code_max_lines == 0, "chat_code_max_lines -> 0 (All)")
    click_id(chat_st, "chat_sw_chat_inline_images")
    assert(side2._settings.chat_inline_images == false, "chat_inline_images -> false")
    click_id(chat_st, "chat_opt_chat_image_paths_local")
    assert(side2._settings.chat_image_paths == "local", "chat_image_paths -> local")
    click_id(chat_st, "chat_opt_chat_image_max_height_480")
    assert(side2._settings.chat_image_max_height == 480, "chat_image_max_height -> 480")

    -- Verify preferences.lua has all synced chat settings and NO per-machine chat_family/chat_size
    local pref_src = written["preferences.lua"]
    assert(pref_src and pref_src ~= "", "preferences.lua written")
    local pref_tbl = assert(loadstring(pref_src))()
    assert(pref_tbl.chat_style == "cards", "preferences.lua persisted chat_style")
    assert(pref_tbl.chat_density == "compact", "preferences.lua persisted chat_density")
    assert(pref_tbl.chat_max_width == "wide", "preferences.lua persisted chat_max_width")
    assert(pref_tbl.chat_show_timestamps == true, "preferences.lua persisted chat_show_timestamps")
    assert(pref_tbl.chat_thinking_mode == "expanded", "preferences.lua persisted chat_thinking_mode")
    assert(pref_tbl.chat_tool_mode == "compact", "preferences.lua persisted chat_tool_mode")
    assert(pref_tbl.chat_code_max_lines == 0, "preferences.lua persisted chat_code_max_lines")
    assert(pref_tbl.chat_inline_images == false, "preferences.lua persisted chat_inline_images")
    assert(pref_tbl.chat_image_paths == "local", "preferences.lua persisted chat_image_paths")
    assert(pref_tbl.chat_image_max_height == 480, "preferences.lua persisted chat_image_max_height")
    assert(pref_tbl.chat_family == nil and pref_tbl.chat_size == nil,
        "chat_family and chat_size must stay per-machine and NOT be written to preferences.lua")

    -- Scroll back to top and verify Chat font size + font picker call set_chat_font & persist into settings.lua
    chat_st.scroll_chat.scroll = 0
    local calls_before = #chat_font_calls
    click_id(chat_st, "chat_sz_preset_17")
    assert(#chat_font_calls == calls_before + 1 and chat_font_cur.size == 17, "chat_sz_preset_17 calls set_chat_font(_, 17)")
    click_id(chat_st, "chat_sz_inc")
    assert(chat_font_cur.size == 18, "chat_sz_inc increments chat font size to 18")
    click_id(chat_st, "chat_sz_dec")
    assert(chat_font_cur.size == 17, "chat_sz_dec decrements chat font size to 17")

    -- Open inline chat font picker, filter for "Inter", and select it
    click_id(chat_st, "chat_font_picker_btn")
    assert(chat_st.chat_font_picker_open == true, "font picker opens")
    assert(SET.on_event(chat_st, {kind = "text", key = "Inter"}) == true, "typing filters chat font picker")
    assert(chat_st.chat_font_query.text == "Inter", "chat font query updated")
    click_id(chat_st, "chat_font_row_1")
    assert(chat_font_cur.family == "Inter" and chat_font_cur.size == 17,
        "selecting Inter calls set_chat_font('Inter', 17), got: " .. tostring(chat_font_cur.family) .. "/" .. tostring(chat_font_cur.size))

    local set_src = written["settings.lua"]
    assert(set_src and set_src ~= "", "settings.lua written on chat font change")
    local set_tbl = assert(loadstring(set_src))()
    assert(set_tbl.chat_family == "Inter" and set_tbl.chat_size == 17,
        "settings.lua persists chat_family and chat_size")

    -- Escape closes font picker first, second Escape closes settings modal
    assert(SET.on_event(chat_st, {kind = "key", key = "Escape"}) == true)
    assert(chat_st.chat_font_picker_open == false and chat_st.open == true, "first Escape closes font picker only")
    assert(SET.on_event(chat_st, {kind = "key", key = "Escape"}) == true)
    assert(chat_st.open == false, "second Escape closes Settings modal")

    -- Startup load_settings() restores chat_family & chat_size via set_chat_font and registers settings.chat command
    chat_font_cur = {family = "", size = 0}
    local n_before_load = #chat_font_calls
    SET.load_settings()
    assert(#chat_font_calls > n_before_load and chat_font_cur.family == "Inter" and chat_font_cur.size == 17,
        "load_settings restores chat_family & chat_size via set_chat_font")
    assert(side2.commands.get("settings.chat") ~= nil, "settings.chat command registered")

    -- Inherit UI Font + Inherit size buttons reset back to "" and 0
    SET.toggle(chat_st, "chat")
    chat_st.scroll_chat.scroll = 0
    click_id(chat_st, "chat_font_inherit")
    click_id(chat_st, "chat_sz_inherit")
    assert(chat_font_cur.family == "" and chat_font_cur.size == 0, "Inherit resets chat font to '', 0")
end)

-- Verify hidden chat_* settings stay out of the generic Behavior tab
drawn = {}
chat_st.tab = "behavior"
chat_st.scroll_beh = {scroll = 0}
run_frame(function() SET.draw(chat_st, side2.draw, {x = 0, y = 0, w = 1200, h = 800}) end)
local beh_txt = table.concat(drawn, "\n")
assert(not beh_txt:find("Reading Column Width", 1, true) and not beh_txt:find("Max Thumbnail Height", 1, true),
    "chat_* settings stay hidden from generic Behavior tab")

-- 6. Sidebar nested tabs (active auto-expanded, chevron expand/collapse, click-to-select) & 2-row footer
local selected_space, selected_tab, cleared_sids = nil, nil, {}
local sb_ws = {
    active_space_id = 1,
    spaces = {
        {id = 1, name = "alpha", cwd = "/tmp/alpha", active_tab_id = 11, tab_order = {11, 12}},
        {id = 2, name = "beta", cwd = "/tmp/beta", active_tab_id = 21, tab_order = {21}},
    },
    tabs = {
        {id = 11, space_id = 1, title = "Claude", nodes = {{is_split = false, kind = "terminal", session_id = 101}}, labels = {template = "claude"}},
        {id = 12, space_id = 1, title = "Shell", nodes = {{is_split = false, kind = "terminal", session_id = 102}}, labels = {template = "shell"}},
        {id = 21, space_id = 2, title = "Build", nodes = {{is_split = false, kind = "terminal", session_id = 201}}, labels = {template = "shell"}},
    },
}
side2.spaces.state = function() return sb_ws end
side2.spaces.select = function(sid) selected_space = sid; sb_ws.active_space_id = sid end
side2.spaces.tab_select = function(sid, tid) selected_tab = {sid, tid} end
side2.spaces.clear_flags = function(tsid) cleared_sids[#cleared_sids + 1] = tsid end
side2.spaces.status = function() return {} end
side2.hosts = {
    all_spaces = function()
        return {{id = "local", label = "local", status = "connected", active = true, workspace = sb_ws, statuses = {}}}
    end,
    attention_items = function() return {{id = 1}} end,
}
local SB = ui.load("panes/sidebar.lua")
local sb_st = {}
SB.init(sb_st)
local seen_hits = {}
ui.hit = function(id, x, y, w, h)
    seen_hits[id] = {x = x, y = y, w = w, h = h}
    return real_hit(id, x, y, w, h)
end
run_frame(function() SB.draw(sb_st, side2.draw, {x = 0, y = 0, w = 240, h = 760}) end)
assert(seen_hits["tab_local_1_11"] and seen_hits["tab_local_1_12"], "active space tabs rendered nested in sidebar")
assert(not seen_hits["tab_local_2_21"], "inactive space collapsed by default")
assert(seen_hits["act_inbox"] and seen_hits["act_palette"] and seen_hits["act_settings"], "top footer row has Inbox/Cmd/Prefs")
assert(seen_hits["toggle_explorer"] and seen_hits["open_overview"] and seen_hits["open_active_agents"], "bottom footer row has Files/Grid/Active")
assert(seen_hits["act_inbox"].y < seen_hits["toggle_explorer"].y, "Inbox/Cmd/Prefs row sits above Files/Grid/Active row")

-- Click chevron on inactive space beta to expand its nested tab
ui.hit = function(id, x, y, w, h)
    local hres = real_hit(id, x, y, w, h)
    if id == "space_exp_local_2" then hres.clicked = true end
    return hres
end
run_frame(function() SB.draw(sb_st, side2.draw, {x = 0, y = 0, w = 240, h = 760}) end)
seen_hits = {}
ui.hit = function(id, x, y, w, h)
    seen_hits[id] = {x = x, y = y, w = w, h = h}
    return real_hit(id, x, y, w, h)
end
run_frame(function() SB.draw(sb_st, side2.draw, {x = 0, y = 0, w = 240, h = 760}) end)
assert(seen_hits["tab_local_2_21"], "clicking chevron expands inactive space tabs")

-- Click nested tab in space beta -> selects space beta + tab 21 + clears flags
ui.hit = function(id, x, y, w, h)
    local hres = real_hit(id, x, y, w, h)
    if id == "tab_local_2_21" then hres.clicked = true end
    return hres
end
run_frame(function() SB.draw(sb_st, side2.draw, {x = 0, y = 0, w = 240, h = 760}) end)
ui.hit = real_hit
assert(selected_space == 2 and selected_tab and selected_tab[1] == 2 and selected_tab[2] == 21,
    "clicking nested tab switches space and selects tab")
assert(cleared_sids[#cleared_sids] == 201, "clicking nested tab clears terminal flags")

print("ui_round2: modifier-filtered whichkey, results close, shaders/config/chat settings tabs, nested sidebar tabs and global sidebar toggle verified")
