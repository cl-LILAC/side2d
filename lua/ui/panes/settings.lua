local ui = side2.ui
local T = ui.load("toolkit.lua")

local function themes()
    local ok, mod = pcall(ui.load, "themes.lua")
    return ok and mod or nil
end

-- Behavior & UX toggles. Persisted in settings.lua next to fonts/theme and
-- mirrored live into the shared side2._settings table, so other modules (pane
-- actions, sidebar, harness view, ...) read them with zero coupling:
--     local on = side2._settings and side2._settings.focus_follows_mouse
local BEHAVIOR = {
    {key = "focus_follows_mouse", kind = "bool", default = false,
        title = "Focus follows mouse", desc = "Hovering a pane focuses it without clicking."},
    {key = "space_chord_ms", kind = "number", default = 85, steps = {60, 85, 120, 150},
        title = "Space chord threshold", desc = "How long Space must be held before it acts as a chord leader (ms)."},
    {key = "space_chord_instant", kind = "bool", default = true,
        title = "Instant Space chord prefixes", desc = "Fire Space-chords immediately when the next key can only be a chord."},
    {key = "auto_dim_unfocused", kind = "bool", default = false,
        title = "Dim unfocused panes", desc = "Fade every pane except the focused one."},
    {key = "show_herdr_sidebar", kind = "bool", default = true,
        title = "Show herdr fleet in sidebar", desc = "List herdr agents from other hosts under Spaces."},
    {key = "auto_resume_tabs", kind = "bool", default = true,
        title = "Resume sessions on tab visit", desc = "Reopen saved terminal sessions when you visit their tab after a restart."},
    {key = "harness_ui_default", kind = "bool", default = false,
        title = "Open agents in Chat view", desc = "Claude, Codex and Antigravity panes open in the chat view (Alt+V toggles)."},
    {key = "sync_config_across_hosts", kind = "bool", default = true,
        title = "Sync config across hosts", desc = "Propagate keybinds, themes, preferences and fleet.lua to online hosts (fonts stay per-machine)."},
    {key = "terminal_min_contrast", kind = "float", default = 4.0, steps = {0, 3.0, 4.0, 5.5, 7.0},
        title = "Terminal minimum contrast", desc = "Boost low-contrast terminal text so light & dark themes stay readable (WCAG ratio)."},
    {key = "terminal_overlays", kind = "bool", default = true,
        title = "Terminal semantic overlays", desc = "Highlight clickable links, file:line paths, and OSC-133 command blocks."},
    {key = "show_host_identity", kind = "bool", default = true,
        title = "Show host identity", desc = "Show host badges and accent stripes on panes, tabs, and sidebar."},
    {key = "host_tint_strength", kind = "float", default = 0, steps = {0, 1, 2},
        title = "Remote pane tint", desc = "Subtle host-colored tint on remote panes (1 = subtle, 2 = medium)."},
    -- Shader & layout preferences (rendered in the Shaders tab / sidebar drag handle, persisted with preferences.lua)
    {key = "global_crt", kind = "bool", default = false, hidden = true,
        title = "Global CRT shader", desc = "Apply the retro CRT post-process pass to the whole window."},
    {key = "pane_shader_fx", kind = "enum", default = "none", hidden = true,
        values = {"none", "focus_pulse", "vignette", "crt", "phosphor"},
        title = "Default pane shader", desc = "Default shader effect applied to editor and terminal panes."},
    {key = "pane_vignette_strength", kind = "float", default = 0.65, hidden = true,
        steps = {0.25, 0.45, 0.65, 0.85, 1.0},
        title = "Vignette strength", desc = "Intensity of the pane vignette shader."},
    {key = "pane_focus_pulse", kind = "bool", default = false, hidden = true,
        title = "Pane focus pulse", desc = "Briefly highlight a pane with a subtle glow when focus changes."},
    {key = "sidebar_width", kind = "number", default = 220, hidden = true, min = 150, max = 420,
        title = "Spaces sidebar width", desc = "Persisted width of the Spaces sidebar in logical pixels."},
    -- Chat view preferences (rendered in the dedicated Chat tab, persisted & synced in preferences.lua)
    {key = "chat_density", kind = "enum", default = "comfortable", hidden = true,
        values = {"compact", "comfortable", "spacious"},
        title = "Reading Density", desc = "Vertical spacing and breathing room between chat messages."},
    {key = "chat_max_width", kind = "enum", default = "medium", hidden = true,
        values = {"narrow", "medium", "wide", "full"},
        title = "Reading Column Width", desc = "Maximum prose column width inside agent chat panes."},
    {key = "chat_style", kind = "enum", default = "bubbles", hidden = true,
        values = {"bubbles", "cards", "flat"},
        title = "Message Style", desc = "Visual presentation of user prompts and assistant replies."},
    {key = "chat_show_timestamps", kind = "bool", default = false, hidden = true,
        title = "Show Timestamps", desc = "Display message timestamps alongside sender labels."},
    {key = "chat_thinking_mode", kind = "enum", default = "collapsed", hidden = true,
        values = {"collapsed", "expanded", "hidden"},
        title = "Thinking Blocks", desc = "Default state for assistant reasoning and thinking blocks."},
    {key = "chat_tool_mode", kind = "enum", default = "collapsed", hidden = true,
        values = {"collapsed", "expanded", "compact"},
        title = "Tool Call Cards", desc = "Default layout for tool invocation and result cards."},
    {key = "chat_inline_images", kind = "bool", default = true, hidden = true,
        title = "Render Inline Images", desc = "Render inline image thumbnails inside chat transcripts."},
    {key = "chat_image_paths", kind = "enum", default = "all", hidden = true,
        values = {"off", "local", "all"},
        title = "Markdown File-Path Images", desc = "Resolve markdown image file paths from local or remote hosts."},
    {key = "chat_image_max_height", kind = "number", default = 240, hidden = true,
        steps = {160, 240, 320, 480}, min = 120, max = 800,
        title = "Max Thumbnail Height", desc = "Maximum rendered height (px) for inline chat image thumbnails."},
    {key = "chat_code_max_lines", kind = "number", default = 24, hidden = true,
        steps = {12, 24, 48, 0}, min = 0, max = 500,
        title = "Code Block Fold Limit", desc = "Fold fenced code blocks taller than this many lines (All disables folding)."},
}
local BEHAVIOR_BY_KEY = {}
for _, b in ipairs(BEHAVIOR) do BEHAVIOR_BY_KEY[b.key] = b end

-- Shared live table: identity survives Ctrl+Shift+R module reloads.
side2._settings = side2._settings or {}
local live = side2._settings
for _, b in ipairs(BEHAVIOR) do
    if live[b.key] == nil then live[b.key] = b.default end
end

local function coerce(b, v)
    if b.kind == "bool" then
        if type(v) == "boolean" then return v end
        return nil
    end
    if b.kind == "enum" then
        if type(v) ~= "string" then return nil end
        for _, opt in ipairs(b.values or {}) do
            if v == opt then return v end
        end
        return nil
    end
    v = tonumber(v)
    if not v then return nil end
    if b.kind == "float" then
        local c = math.max(0.0, math.min(21.0, v))
        return math.floor(c * 100 + 0.5) / 100
    end
    local lo, hi = b.min or 20, b.max or 1000
    return math.max(lo, math.min(hi, math.floor(v + 0.5)))
end

-- Push settings that need a native call (space chord timing, min contrast) to C++.
local function apply_behavior()
    if side2.system and type(side2.system.set_space_chord) == "function" then
        pcall(side2.system.set_space_chord, {
            threshold_ms = live.space_chord_ms,
            instant_prefix = live.space_chord_instant and true or false,
        })
    end
    if side2.system and type(side2.system.set_min_contrast) == "function" then
        pcall(side2.system.set_min_contrast, live.terminal_min_contrast or 0)
    end
    if side2._root_state then
        side2._root_state.crt = live.global_crt and true or false
        if live.sidebar_width then side2._root_state.sidebar_w = live.sidebar_width end
    end
end

local function broadcast_config(relpath, content)
    if side2.ui and side2.ui.load then
        local ok, cs = pcall(side2.ui.load, "config_sync.lua")
        if ok and cs and cs.broadcast_file then
            pcall(cs.broadcast_file, relpath, content)
        end
    end
end

local function format_preferences()
    local rows = {
        "-- Auto-generated by SIDE2 Preferences (synced across hosts; fonts stay local in settings.lua).",
        "return {",
        ("    theme = %q,"):format((themes() and themes().current()) or "slate-cyan"),
        "    -- Behavior",
    }
    for _, b in ipairs(BEHAVIOR) do
        local v = live[b.key]
        if v == nil then v = b.default end
        if b.kind == "bool" then
            rows[#rows + 1] = ("    %s = %s,"):format(b.key, v and "true" or "false")
        elseif b.kind == "enum" then
            rows[#rows + 1] = ("    %s = %q,"):format(b.key, tostring(v))
        elseif b.kind == "float" then
            rows[#rows + 1] = ("    %s = %.2f,"):format(b.key, v)
        else
            rows[#rows + 1] = ("    %s = %d,"):format(b.key, v)
        end
    end
    rows[#rows + 1] = "}"
    return table.concat(rows, "\n") .. "\n"
end

-- Per-machine Chat font state (persisted in settings.lua, never synced via preferences.lua).
-- family == "" inherits the UI font family; size == 0 inherits the UI font size.
local chat_font_state = {family = "", size = 0}

local function sanitize_chat_font(family, size)
    local fam = type(family) == "string" and family or ""
    local sz = tonumber(size) or 0
    if sz ~= 0 then
        sz = math.max(10, math.min(28, math.floor(sz + 0.5)))
    end
    return fam, sz
end

local function get_chat_font()
    if side2.system and type(side2.system.get_chat_font) == "function" then
        local ok, cf = pcall(side2.system.get_chat_font)
        if ok and type(cf) == "table" then
            local fam, sz = sanitize_chat_font(cf.family, cf.size)
            chat_font_state.family = fam
            chat_font_state.size = sz
            return {family = fam, size = sz}
        end
    end
    return {family = chat_font_state.family or "", size = chat_font_state.size or 0}
end

local function save_settings(opts)
    if os.getenv("SIDE2_NO_USER_CONFIG") or not side2.system or not side2.system.config_write then
        return
    end
    local f = side2.system.get_font()
    local cf = get_chat_font()
    local rows = {
        "-- Auto-generated by SIDE2 Settings. Safe to edit manually.",
        "return {",
        ("    family = %q,"):format(f.family or "monospace"),
        ("    size = %d,"):format(f.size or 14),
        ("    ui_family = %q,"):format(f.ui_family or "sans-serif"),
        ("    ui_size = %d,"):format(f.ui_size or 13),
        ("    ui_scale = %.2f,"):format(f.ui_scale or 1.0),
        ("    chat_family = %q,"):format(cf.family or ""),
        ("    chat_size = %d,"):format(cf.size or 0),
        ("    theme = %q,"):format((themes() and themes().current()) or "slate-cyan"),
        "    -- Behavior",
    }
    for _, b in ipairs(BEHAVIOR) do
        local v = live[b.key]
        if v == nil then v = b.default end
        if b.kind == "bool" then
            rows[#rows + 1] = ("    %s = %s,"):format(b.key, v and "true" or "false")
        elseif b.kind == "enum" then
            rows[#rows + 1] = ("    %s = %q,"):format(b.key, tostring(v))
        elseif b.kind == "float" then
            rows[#rows + 1] = ("    %s = %.2f,"):format(b.key, v)
        else
            rows[#rows + 1] = ("    %s = %d,"):format(b.key, v)
        end
    end
    rows[#rows + 1] = "}"
    pcall(side2.system.config_write, "settings.lua", table.concat(rows, "\n") .. "\n")
    if not (opts and opts.fonts_only) then
        local pref_src = format_preferences()
        pcall(side2.system.config_write, "preferences.lua", pref_src)
        broadcast_config("preferences.lua", pref_src)
    end
end

local function read_config_table(name)
    if os.getenv("SIDE2_NO_USER_CONFIG") or not side2.system or not side2.system.config_read then
        return nil
    end
    local src = side2.system.config_read(name)
    if not src or src == "" then return nil end
    if name == "preferences.lua" then
        return ui.load("config_sync.lua").load_table(src, name)
    end
    local chunk = loadstring(src, name)
    if not chunk then return nil end
    local ok, tbl = pcall(chunk)
    if ok and type(tbl) == "table" then return tbl end
    return nil
end

local function read_settings()
    return read_config_table("settings.lua")
end

-- Startup: fonts + persisted theme, user theme discovery and theme commands.
local function load_behavior(tbl)
    for _, b in ipairs(BEHAVIOR) do
        local v = tbl and coerce(b, tbl[b.key])
        if v == nil then v = b.default end
        live[b.key] = v
    end
    apply_behavior()
end

-- Apply synced preferences.lua (theme + behavior) without touching local fonts,
-- and mirror the synced theme/behavior into local settings.lua (preserving local fonts).
local function load_preferences()
    local prefs = read_config_table("preferences.lua")
    if not prefs then return false end
    load_behavior(prefs)
    local th = themes()
    if th and type(prefs.theme) == "string" then
        if not th.apply(prefs.theme) then th.apply("slate-cyan") end
    end
    save_settings({fonts_only = true})
    return true
end

local function load_settings()
    local tbl = read_settings()
    if tbl and side2.system and side2.system.set_font then
        side2.system.set_font(tbl)
    end
    if tbl then
        local cf_fam, cf_sz = sanitize_chat_font(tbl.chat_family, tbl.chat_size)
        chat_font_state.family = cf_fam
        chat_font_state.size = cf_sz
        if side2.system and type(side2.system.set_chat_font) == "function" then
            pcall(side2.system.set_chat_font, cf_fam, cf_sz)
        end
    end
    local prefs = read_config_table("preferences.lua")
    local merged = {}
    if prefs then for k, v in pairs(prefs) do merged[k] = v end end
    if tbl then for k, v in pairs(tbl) do merged[k] = v end end
    load_behavior(merged)
    if side2.commands and side2.commands.register and not (side2.commands.get and side2.commands.get("settings.chat")) then
        side2.commands.register("settings.chat", {
            title = "Chat View Settings…",
            category = "Settings",
            run = function()
                local st = ui.state("settings")
                if not st then return false end
                local mod = ui.load("panes/settings.lua")
                if not st.open then mod.toggle(st, "chat") else st.tab = "chat" end
            end,
        })
    end
    if side2.commands and side2.commands.register and not (side2.commands.get and side2.commands.get("settings.behavior")) then
        side2.commands.register("settings.behavior", {
            title = "Open Behavior Settings",
            category = "Settings",
            run = function()
                local st = ui.state("settings")
                if not st then return false end
                local mod = ui.load("panes/settings.lua")
                if not st.open then mod.toggle(st, "behavior") else st.tab = "behavior" end
            end,
        })
    end
    if side2.commands and side2.commands.register and not (side2.commands.get and side2.commands.get("settings.shaders")) then
        side2.commands.register("settings.shaders", {
            title = "Open Shader Settings",
            category = "Settings",
            run = function()
                local st = ui.state("settings")
                if not st then return false end
                local mod = ui.load("panes/settings.lua")
                if not st.open then mod.toggle(st, "shaders") else st.tab = "shaders" end
            end,
        })
    end
    if side2.commands and side2.commands.register and not (side2.commands.get and side2.commands.get("settings.config")) then
        side2.commands.register("settings.config", {
            title = "Open Config Settings",
            category = "Settings",
            run = function()
                local st = ui.state("settings")
                if not st then return false end
                local mod = ui.load("panes/settings.lua")
                if not st.open then mod.toggle(st, "config") else st.tab = "config" end
            end,
        })
    end
    if side2.commands and side2.commands.register and not (side2.commands.get and side2.commands.get("settings.refresh_fonts")) then
        side2.commands.register("settings.refresh_fonts", {
            title = "Refresh Installed Fonts",
            category = "Settings",
            run = function()
                local st = ui.state("settings")
                if side2.system and side2.system.list_fonts then
                    local list = side2.system.list_fonts(true) or {}
                    if st then
                        st.fonts = list
                        st.fonts_reload = nil
                        if st.scroll_fonts then st.scroll_fonts.scroll = 0 end
                        if st.scroll_chat_fonts then st.scroll_chat_fonts.scroll = 0 end
                        st.notice = ("Reloaded %d installed fonts"):format(#list)
                    end
                    return true
                end
                return false
            end,
        })
    end
    local th = themes()
    if th then
        th.rescan()
        th.register_commands(side2.commands)
        local name = type(merged.theme) == "string" and merged.theme or th.current()
        if not th.apply(name) then th.apply("slate-cyan") end
    end
end

local save_gen = 0
local function schedule_save(opts)
    save_gen = save_gen + 1
    local gen = save_gen
    if side2.ui and side2.ui.after then
        side2.ui.after(350, function() -- milliseconds
            if gen == save_gen then save_settings(opts) end
        end)
    else
        save_settings(opts)
    end
end

-- Change one behavior setting live (mirrors into side2._settings, applies
-- native hooks, debounced persist). Returns the stored value.
local function set_behavior(key, value)
    local b = BEHAVIOR_BY_KEY[key]
    if not b then return nil end
    local v = coerce(b, value)
    if v == nil then return live[key] end
    live[key] = v
    apply_behavior()
    schedule_save()
    return v
end

local function apply_font(patch)
    local cur = side2.system.get_font()
    for k, v in pairs(patch) do cur[k] = v end
    side2.system.set_font(cur)
    schedule_save({fonts_only = true})
end

local function apply_chat_font(patch, opts)
    local cur = get_chat_font()
    local fam = patch.family ~= nil and patch.family or cur.family
    local sz = patch.size ~= nil and patch.size or cur.size
    fam, sz = sanitize_chat_font(fam, sz)
    chat_font_state.family = fam
    chat_font_state.size = sz
    if side2.system and type(side2.system.set_chat_font) == "function" then
        pcall(side2.system.set_chat_font, fam, sz)
    end
    if not (opts and opts.no_save) then
        schedule_save({fonts_only = true})
    end
    return {family = fam, size = sz}
end

-- Theme picker: grid of cards showing each theme's chrome, syntax and ANSI
-- colors; click applies live and persists. Returns the height used.
local function draw_themes(s, d, area, lh)
    local th = T.theme
    local mod = themes()
    if not mod then return 0 end
    local items = mod.list()
    local cur = mod.current()
    local head_h = lh + 6
    d.text(area.x, area.y, "Color Theme", th.muted)
    local errs = mod.errors()
    local dir = mod.user_dir()
    local hint
    if #errs > 0 then
        hint = ("%d user theme error(s): %s"):format(#errs, T.short_path and T.short_path(errs[1].path) or errs[1].path)
    elseif dir then
        hint = "Ctrl+Shift+R reloads " .. (T.short_path and T.short_path(dir) or dir)
    end
    if hint then
        hint = T.truncate(hint, math.max(40, area.w - 120))
        local hw = d.measure_text(hint)
        d.text(area.x + area.w - hw, area.y, hint, #errs > 0 and th.exited or th.dim)
    end

    local gap = 8
    local card_h = lh + 30
    local per_row = math.max(1, math.min(#items, math.floor((area.w + gap) / (150 + gap))))
    local card_w = math.floor((area.w - gap * (per_row - 1)) / per_row)
    local rows = math.ceil(#items / per_row)
    local visible_rows = math.min(rows, 2)
    local grid = {x = area.x, y = area.y + head_h, w = area.w, h = visible_rows * card_h + (visible_rows - 1) * gap}
    s.theme_grid_r = grid
    s.theme_content_h = rows * card_h + (rows - 1) * gap
    s.scroll_themes = s.scroll_themes or {scroll = 0}
    s.theme_rects = {}

    T.scroll_area("set_themes_scroll", s.scroll_themes, grid, s.theme_content_h, function(scroll)
        for i, it in ipairs(items) do
            local col = (i - 1) % per_row
            local row = math.floor((i - 1) / per_row)
            local r = {x = grid.x + col * (card_w + gap), y = grid.y + row * (card_h + gap) - scroll, w = card_w, h = card_h}
            if r.y + r.h >= grid.y and r.y <= grid.y + grid.h then
                local t = it.theme
                local hit = ui.hit("theme_card_" .. it.name, r.x, r.y, r.w, r.h)
                if hit.hovered and ui.set_cursor then ui.set_cursor("pointer") end
                local sel = it.name == cur
                local border = sel and th.accent or (hit.hovered and th.border_hi or th.divider)
                d.rect(r.x, r.y, r.w, r.h, border, 6)
                d.rect(r.x + (sel and 2 or 1), r.y + (sel and 2 or 1), r.w - (sel and 4 or 2), r.h - (sel and 4 or 2), t.ui.editor_bg, 5)
                -- chrome strip (rail + accent) on the left edge
                d.rect(r.x + 3, r.y + 3, 6, r.h - 6, t.ui.rail_bg, 3)
                d.rect(r.x + 4, r.y + 6, 4, 10, t.ui.accent, 2)
                local label = (sel and "✓ " or "") .. T.truncate(it.label, r.w - 34)
                d.text(r.x + 16, r.y + 5, label, sel and t.ui.accent or t.ui.ink)
                if it.source == "user" then
                    local tag = "user"
                    local tw = d.measure_text(tag)
                    d.text(r.x + r.w - tw - 8, r.y + 5, tag, t.ui.dim)
                end
                -- syntax swatches
                local sy = r.y + lh + 10
                local sx = r.x + 16
                local sw = math.max(6, math.min(14, math.floor((r.w - 26) / 16)))
                for _, k in ipairs(mod.SYNTAX_KEYS) do
                    d.rect(sx, sy, sw - 2, 8, t.syntax[k], 2)
                    sx = sx + sw
                end
                -- ANSI 1..6 + bright row as thin bars
                sx = r.x + 16
                local bw = math.max(3, math.floor(((r.w - 26) - 2 * 6) / 12))
                for a = 2, 7 do
                    d.rect(sx, sy + 11, bw, 4, t.terminal.ansi[a])
                    d.rect(sx, sy + 15, bw, 4, t.terminal.ansi[a + 8])
                    sx = sx + bw
                end
                s.theme_rects[it.name] = r
                if hit.clicked then
                    local applied, err = mod.apply(it.name, {persist = true})
                    s.notice = applied and ("Theme: " .. applied.label) or err
                end
            end
        end
    end)
    return head_h + grid.h + 14
end

-- Small pill switch; returns the hit.
local function draw_switch(d, id, r, on)
    local th = T.theme
    local h = ui.hit(id, r.x, r.y, r.w, r.h)
    if h.hovered and ui.set_cursor then ui.set_cursor("pointer") end
    local track = on and th.accent_dim or th.input_bg
    d.border(r.x, r.y, r.w, r.h, track, math.floor(r.h / 2), 1, on and th.accent or (h.hovered and th.border_hi or th.panel_border))
    local knob = r.h - 6
    local kx = on and (r.x + r.w - knob - 3) or (r.x + 3)
    d.circle(kx + knob / 2, r.y + r.h / 2, knob / 2, on and th.accent or th.muted)
    return h
end

local function draw_behavior(s, d, body, lh)
    local th = T.theme
    local row_h = lh * 2 + 22
    local head_h = lh + 8
    s.behavior_rects = {}
    d.text(body.x, body.y, "Behavior", th.muted)
    local list_r = {x = body.x, y = body.y + head_h, w = body.w, h = math.max(60, body.h - head_h)}
    s.beh_list_r = list_r
    s.scroll_beh = s.scroll_beh or {scroll = 0}
    local has_chord = side2.system and side2.system.set_space_chord
    local visible = {}
    for _, b in ipairs(BEHAVIOR) do
        if not b.hidden then visible[#visible + 1] = b end
    end
    s.beh_content_h = #visible * (row_h + 4) + (has_chord and 8 or (lh + 16))
    T.scroll_area("set_beh_scroll", s.scroll_beh, list_r, s.beh_content_h, function(scroll)
        local y = list_r.y - scroll
        for i, b in ipairs(visible) do
            local r = {x = list_r.x, y = y, w = list_r.w - 8, h = row_h}
            if r.y + r.h >= list_r.y and r.y <= list_r.y + list_r.h then
                if i % 2 == 0 then d.rect(r.x, r.y, r.w, r.h, th.row_alt, 6) end
                d.text(r.x + 12, r.y + 8, b.title, th.ink)
                local ctl_w = b.kind == "bool" and 90 or (#b.steps * 50 + 30)
                d.text(r.x + 12, r.y + 12 + lh, T.truncate(b.desc, math.max(40, r.w - ctl_w - 24)), th.dim)
                local v = live[b.key]
                if b.kind == "bool" then
                    local sw = {x = r.x + r.w - 62, y = r.y + math.floor((row_h - 22) / 2), w = 46, h = 22}
                    s.behavior_rects[b.key] = sw
                    if draw_switch(d, "beh_" .. b.key, sw, v).clicked then
                        set_behavior(b.key, not v)
                        s.notice = ("%s: %s"):format(b.title, (not v) and "on" or "off")
                    end
                else
                    local bw, gap = 46, 4
                    local x0 = r.x + r.w - (#b.steps * (bw + gap)) - 12
                    for j, step in ipairs(b.steps) do
                        local br = {x = x0 + (j - 1) * (bw + gap), y = r.y + math.floor((row_h - lh - 10) / 2), w = bw, h = lh + 10}
                        s.behavior_rects[b.key .. "_" .. step] = br
                        local active = b.kind == "float" and math.abs((v or 0) - step) < 0.05 or (v == step)
                        local lbl = (b.kind == "float") and (step == 0 and "Off" or ("%.1f"):format(step)) or tostring(step)
                        if T.button("beh_" .. b.key .. "_" .. j, br, lbl, {
                            active = active, bg = th.input_bg, fg = active and th.accent or th.muted,
                        }).clicked then
                            set_behavior(b.key, step)
                            if b.kind == "float" then
                                s.notice = ("%s: %s"):format(b.title, step == 0 and "off" or ("%.1f:1"):format(step))
                            else
                                s.notice = ("%s: %d ms"):format(b.title, step)
                            end
                        end
                    end
                end
            end
            y = y + row_h + 4
        end
        if not has_chord then
            d.text(list_r.x + 12, y + 4, "Space chord timing applies once the client exposes side2.system.set_space_chord.", th.dim)
        end
    end)
end

local SHADER_PRESETS = {
    {id = "none", label = "None"},
    {id = "focus_pulse", label = "Focus Pulse"},
    {id = "vignette", label = "Vignette"},
    {id = "crt", label = "CRT"},
    {id = "phosphor", label = "Phosphor"},
}

local function draw_shaders(s, d, body, lh)
    local th = T.theme
    local row_h = lh * 2 + 20
    local y = body.y
    s.shader_rects = {}

    local r1 = {x = body.x, y = y, w = body.w, h = row_h}
    d.rect(r1.x, r1.y, r1.w, r1.h, th.row_alt, 6)
    d.text(r1.x + 12, r1.y + 8, "Global Window CRT Shader", th.ink)
    d.text(r1.x + 12, r1.y + 12 + lh, "Apply retro CRT scanlines & curvature across the whole SIDE2 window.", th.dim)
    local crt_on = (side2._root_state and side2._root_state.crt) or live.global_crt
    local sw1 = {x = r1.x + r1.w - 62, y = r1.y + math.floor((row_h - 22) / 2), w = 46, h = 22}
    s.shader_rects.global_crt = sw1
    if draw_switch(d, "sh_global_crt", sw1, crt_on).clicked then
        set_behavior("global_crt", not crt_on)
        s.notice = ("Global CRT shader: %s"):format((not crt_on) and "on" or "off")
    end
    y = y + row_h + 8

    local r2 = {x = body.x, y = y, w = body.w, h = row_h + lh + 10}
    d.text(r2.x + 12, r2.y + 6, "Default Pane Shader Effect", th.ink)
    d.text(r2.x + 12, r2.y + 10 + lh, "Applies to all editor and terminal panes without a per-pane override.", th.dim)
    local py = r2.y + lh * 2 + 18
    local cur_preset = live.pane_shader_fx or "none"
    local pcols = T.row({x = r2.x + 12, y = py, w = r2.w - 24, h = lh + 10},
        {{flex = 1}, {flex = 1.2}, {flex = 1}, {flex = 0.8}, {flex = 1.1}}, {gap = 6})
    for i, opt in ipairs(SHADER_PRESETS) do
        local active = (cur_preset == opt.id)
        s.shader_rects["preset_" .. opt.id] = pcols[i]
        if T.button("sh_preset_" .. opt.id, pcols[i], opt.label, {
            active = active, bg = th.input_bg, fg = active and th.accent or th.muted,
        }).clicked then
            set_behavior("pane_shader_fx", opt.id)
            s.notice = "Default pane shader: " .. opt.label
        end
    end
    y = y + r2.h + 10

    local r3 = {x = body.x, y = y, w = body.w, h = row_h}
    d.rect(r3.x, r3.y, r3.w, r3.h, th.row_alt, 6)
    d.text(r3.x + 12, r3.y + 8, "Pane Vignette Strength", th.ink)
    d.text(r3.x + 12, r3.y + 12 + lh, "Edge darkening intensity when Vignette is active on a pane.", th.dim)
    local vsteps = {0.25, 0.45, 0.65, 0.85, 1.0}
    local bw, gap = 46, 4
    local x0 = r3.x + r3.w - (#vsteps * (bw + gap)) - 12
    local cur_v = tonumber(live.pane_vignette_strength) or 0.65
    for i, step in ipairs(vsteps) do
        local br = {x = x0 + (i - 1) * (bw + gap), y = r3.y + math.floor((row_h - lh - 10) / 2), w = bw, h = lh + 10}
        local active = math.abs(cur_v - step) < 0.03
        if T.button("sh_vig_" .. i, br, ("%.2f"):format(step), {
            active = active, bg = th.input_bg, fg = active and th.accent or th.muted,
        }).clicked then
            set_behavior("pane_vignette_strength", step)
            s.notice = ("Vignette strength: %.2f"):format(step)
        end
    end
    y = y + row_h + 8

    local r4 = {x = body.x, y = y, w = body.w, h = row_h}
    d.text(r4.x + 12, r4.y + 8, "Focus Change Glow Pulse", th.ink)
    d.text(r4.x + 12, r4.y + 12 + lh, "Briefly pulse an accent glow on the newly focused pane.", th.dim)
    local pulse_on = live.pane_focus_pulse and true or false
    local sw2 = {x = r4.x + r4.w - 62, y = r4.y + math.floor((row_h - 22) / 2), w = 46, h = 22}
    s.shader_rects.focus_pulse = sw2
    if draw_switch(d, "sh_focus_pulse", sw2, pulse_on).clicked then
        set_behavior("pane_focus_pulse", not pulse_on)
        if side2._root_state then side2._root_state.pane_focus_pulse = not pulse_on end
        s.notice = ("Pane focus pulse: %s"):format((not pulse_on) and "on" or "off")
    end
    y = y + row_h + 12

    local overrides = 0
    if side2._root_state and side2._root_state.pane_shaders then
        for _ in pairs(side2._root_state.pane_shaders) do overrides = overrides + 1 end
    end
    local r5 = {x = body.x, y = y, w = body.w, h = lh * 2 + 26}
    T.panel(r5, th.input_bg, th.divider, 6)
    d.text(r5.x + 12, r5.y + 8, ("Per-pane shader overrides active: %d"):format(overrides), th.muted)
    local act_cols = T.row({x = r5.x + 12, y = r5.y + lh + 14, w = r5.w - 24, h = lh + 10},
        {{flex = 1}, {flex = 1}}, {gap = 8})
    if T.button("sh_cycle_focused", act_cols[1], "Cycle Focused Pane Shader", {
        bg = th.hover_bg, fg = th.accent,
    }).clicked then
        if side2.commands and side2.commands.run then side2.commands.run("pane.cycle_shader") end
        s.notice = (side2._root_state and side2._root_state.pane_shader_notice) or "Cycled focused pane shader"
    end
    if T.button("sh_reset_overrides", act_cols[2], "Reset Per-Pane Overrides", {
        bg = th.hover_bg, fg = overrides > 0 and th.ink or th.dim,
    }).clicked then
        if side2._root_state then side2._root_state.pane_shaders = {} end
        s.notice = "Cleared all per-pane shader overrides"
    end
end

local CONFIG_FILES = {
    {name = "init.lua", synced = false, desc = "Custom Lua startup hook & personal commands."},
    {name = "preferences.lua", synced = true, desc = "Theme, behavior, and shader settings (synced across hosts)."},
    {name = "settings.lua", synced = false, desc = "Per-machine code, UI, and chat font families, sizes, and scale."},
    {name = "keybinds.lua", synced = true, desc = "Custom keybindings and multi-step chords."},
    {name = "fleet.lua", synced = true, desc = "Shared multi-host SSH fleet roster & host colors."},
    {name = "templates.lua", synced = false, desc = "Custom tab/split templates for new tabs."},
    {name = "hosts.lua", synced = false, desc = "Per-machine host overrides."},
}

local function draw_config(s, d, body, lh)
    local th = T.theme
    local y = body.y
    local cfg_dir = (side2.system and side2.system.config_dir and side2.system.config_dir()) or "~/.config/side2"
    local ok_cs, cs = pcall(ui.load, "config_sync.lua")
    local sync_on = ok_cs and cs and cs.is_enabled and cs.is_enabled()
    local peers = (ok_cs and cs and cs.connected_hosts and cs.connected_hosts()) or {"local"}

    local sum_h = lh * 2 + 46
    T.panel({x = body.x, y = y, w = body.w, h = sum_h}, th.input_bg, th.divider, 6)
    d.text(body.x + 12, y + 8, "Config Directory: " .. T.short_path(cfg_dir), th.ink)
    local sync_lbl = ("Fleet Sync: %s  ·  Connected hosts: %s"):format(
        sync_on and "enabled" or "disabled", table.concat(peers, ", "))
    d.text(body.x + 12, y + 12 + lh, T.truncate(sync_lbl, body.w - 24), sync_on and th.accent or th.muted)

    local btn_row = T.row({x = body.x + 12, y = y + lh * 2 + 18, w = body.w - 24, h = lh + 10},
        {{flex = 1}, {flex = 1}, {flex = 1}}, {gap = 8})
    if T.button("cfg_reload", btn_row[1], "Reload Config Now", {bg = th.hover_bg, fg = th.accent}).clicked then
        load_settings()
        if side2.ui and side2.ui.reload then pcall(side2.ui.reload) end
        s.notice = "Reloaded config & UI modules"
    end
    if T.button("cfg_sync_now", btn_row[2], "Sync Fleet Now", {
        bg = th.hover_bg, fg = sync_on and th.ink or th.dim,
    }).clicked then
        if ok_cs and cs and cs.sync_all then
            local ok, res = pcall(cs.sync_all, side2._root_state)
            s.notice = ok and ("Config sync complete (" .. tostring(#peers) .. " host(s))") or ("Sync error: " .. tostring(res))
        else
            s.notice = "Config sync unavailable"
        end
    end
    if T.button("cfg_toggle_sync", btn_row[3], live.sync_config_across_hosts and "Disable Sync" or "Enable Sync", {
        bg = th.hover_bg, fg = th.muted,
    }).clicked then
        local nxt = not live.sync_config_across_hosts
        set_behavior("sync_config_across_hosts", nxt)
        s.notice = ("Fleet config sync: %s"):format(nxt and "enabled" or "disabled")
    end
    y = y + sum_h + 10

    local list_r = {x = body.x, y = y, w = body.w, h = math.max(60, body.y + body.h - y)}
    s.cfg_list_r = list_r
    T.panel(list_r, th.input_bg, th.divider, 6)
    local row_h = lh * 2 + 14
    s.cfg_content_h = #CONFIG_FILES * (row_h + 2) + 8
    T.scroll_area("set_cfg_scroll", s.scroll_cfg, list_r, s.cfg_content_h, function(scroll)
        local ry = list_r.y + 4 - scroll
        for i, f in ipairs(CONFIG_FILES) do
            if ry + row_h >= list_r.y and ry <= list_r.y + list_r.h then
                if i % 2 == 0 then d.rect(list_r.x + 6, ry, list_r.w - 14, row_h, th.row_alt, 4) end
                local exists = side2.system and side2.system.config_read and (side2.system.config_read(f.name) or "") ~= ""
                d.text(list_r.x + 14, ry + 6, f.name, exists and th.ink or th.muted, exists)
                local tag = f.synced and "synced" or "local"
                local tw = d.measure_text(tag) + 10
                local tag_x = list_r.x + 14 + d.measure_text(f.name) + 10
                d.rect(tag_x, ry + 5, tw, lh + 2, f.synced and th.accent_dim or th.chip_bg, 4)
                d.text(tag_x + 5, ry + 6, tag, f.synced and th.accent or th.dim)
                if not exists then
                    d.text(tag_x + tw + 8, ry + 6, "(not created)", th.dim)
                end
                d.text(list_r.x + 14, ry + lh + 9, T.truncate(f.desc, math.max(40, list_r.w - 110)), th.dim)
                local edit_r = {x = list_r.x + list_r.w - 78, y = ry + math.floor((row_h - lh - 10) / 2), w = 62, h = lh + 10}
                if T.button("cfg_edit_" .. i, edit_r, "Edit", {bg = th.hover_bg, fg = th.accent}).clicked then
                    local full = cfg_dir:gsub("/$", "") .. "/" .. f.name
                    if not exists and side2.system and side2.system.config_write then
                        pcall(side2.system.config_write, f.name, "-- SIDE2 " .. f.name .. "\nreturn {}\n")
                    end
                    if side2.editor and side2.editor.jump then
                        pcall(side2.editor.jump, full, 1, 1)
                        if side2.state and side2.state.focus then pcall(side2.state.focus, "editor") end
                        s.open = false
                    else
                        s.notice = "Path: " .. full
                    end
                end
            end
            ry = ry + row_h + 2
        end
    end)
end

-- Live Chat Preview banner + dedicated Chat settings tab.
local CHAT_STYLE_OPTS = {
    {id = "bubbles", label = "Bubbles"},
    {id = "cards",   label = "Cards"},
    {id = "flat",    label = "Flat"},
}
local CHAT_DENSITY_OPTS = {
    {id = "compact",     label = "Compact"},
    {id = "comfortable", label = "Comfortable"},
    {id = "spacious",    label = "Spacious"},
}
local CHAT_WIDTH_OPTS = {
    {id = "narrow", label = "Narrow"},
    {id = "medium", label = "Medium"},
    {id = "wide",   label = "Wide"},
    {id = "full",   label = "Full"},
}
local CHAT_THINKING_OPTS = {
    {id = "collapsed", label = "Collapsed"},
    {id = "expanded",  label = "Expanded"},
    {id = "hidden",    label = "Hidden"},
}
local CHAT_TOOL_OPTS = {
    {id = "collapsed", label = "Collapsed"},
    {id = "expanded",  label = "Expanded"},
    {id = "compact",   label = "Compact"},
}
local CHAT_CODE_LINES_OPTS = {
    {id = 12, label = "12"},
    {id = 24, label = "24"},
    {id = 48, label = "48"},
    {id = 0,  label = "All"},
}
local CHAT_IMG_PATHS_OPTS = {
    {id = "off",   label = "Off"},
    {id = "local", label = "Local only"},
    {id = "all",   label = "All hosts"},
}
local CHAT_IMG_HEIGHT_OPTS = {
    {id = 160, label = "160px"},
    {id = 240, label = "240px"},
    {id = 320, label = "320px"},
    {id = 480, label = "480px"},
}
local CHAT_SIZE_PRESETS = {
    {size = 0,  label = "Auto"},
    {size = 13, label = "13"},
    {size = 15, label = "15"},
    {size = 17, label = "17"},
    {size = 20, label = "20"},
}

local function truncate_with(measure_fn, text, max_w)
    if not text or max_w <= 8 then return "" end
    if measure_fn(text) <= max_w then return text end
    local lo, hi = 0, #text
    local ell = "…"
    local ew = measure_fn(ell)
    while lo < hi do
        local mid = math.floor((lo + hi + 1) / 2)
        if measure_fn(text:sub(1, mid)) + ew <= max_w then
            lo = mid
        else
            hi = mid - 1
        end
    end
    return text:sub(1, lo) .. ell
end

local function draw_chat_preview(d, prev_r, lh, f, cf)
    local th = T.theme
    local chat_text = d.chat_text or d.text
    local measure_chat = d.measure_chat or d.measure_text
    local style = live.chat_style or "bubbles"
    local density = live.chat_density or "comfortable"
    local max_width = live.chat_max_width or "medium"
    local show_ts = live.chat_show_timestamps and true or false
    local think_mode = live.chat_thinking_mode or "collapsed"
    local tool_mode = live.chat_tool_mode or "collapsed"
    local inline_img = live.chat_inline_images ~= false
    local img_h = tonumber(live.chat_image_max_height) or 240

    T.panel(prev_r, th.terminal_bg, th.divider, 6)
    d.push_clip(prev_r.x + 1, prev_r.y + 1, math.max(1, prev_r.w - 2), math.max(1, prev_r.h - 2))

    -- Preview header strip
    local hy = prev_r.y + 6
    local title = "Live Chat Preview"
    d.text(prev_r.x + 12, hy, title, th.accent, true)
    local fam_lbl = (cf.family and cf.family ~= "") and cf.family or ("Inherit UI (" .. (f.ui_family or "sans-serif") .. ")")
    local sz_lbl = (cf.size and cf.size > 0) and (tostring(cf.size) .. "px") or ("Auto (" .. tostring(f.ui_size or 13) .. "px)")
    local meta = ("%s · %s · %s · %s"):format(fam_lbl, sz_lbl, style, density)
    local title_w = d.measure_text(title)
    local meta_max = math.max(40, prev_r.w - title_w - 36)
    meta = T.truncate(meta, meta_max)
    local mw_txt = d.measure_text(meta)
    d.text(prev_r.x + prev_r.w - mw_txt - 12, hy, meta, th.dim)

    -- Inner preview column reflecting chat_max_width + chat_density
    local width_frac = (max_width == "narrow" and 0.68) or (max_width == "medium" and 0.80)
        or (max_width == "wide" and 0.92) or 1.0
    local col_w = math.max(220, math.floor((prev_r.w - 24) * width_frac))
    local col_x = prev_r.x + math.floor((prev_r.w - col_w) / 2)
    local gap = (density == "compact" and 3) or (density == "spacious" and 7) or 5
    local py = hy + lh + gap

    -- 1) Mini User Prompt
    local user_h = lh + (density == "spacious" and 8 or (density == "compact" and 4 or 6))
    local user_tag = show_ts and "You · 14:31" or "You"
    local prompt_str = "Show the chat layout preview"
    local user_line = user_tag .. "  " .. prompt_str
    if style == "bubbles" then
        local bw = math.min(math.floor(col_w * 0.72), d.measure_text(user_line) + 22)
        local bx = col_x + col_w - bw
        d.border(bx, py, bw, user_h, th.accent_dim, 8, 1, th.accent)
        d.text(bx + 10, py + math.floor((user_h - lh) / 2), T.truncate(user_line, math.max(20, bw - 20)), th.ink)
    elseif style == "cards" then
        d.border(col_x, py, col_w, user_h, th.active_bg, 5, 1, th.border_hi)
        d.text(col_x + 10, py + math.floor((user_h - lh) / 2), T.truncate(user_line, math.max(20, col_w - 20)), th.ink)
    else
        d.rect(col_x, py + 2, 2, user_h - 4, th.unread, 1)
        d.text(col_x + 10, py + math.floor((user_h - lh) / 2), T.truncate(user_line, math.max(20, col_w - 14)), th.ink)
    end
    py = py + user_h + gap

    -- 2) Thinking & Tool Preview Pills
    local pill_h = lh + 4
    local px = col_x
    if think_mode ~= "hidden" then
        local t_lbl = think_mode == "expanded" and "▾ Thinking: checking font & spacing…" or "▸ Thinking (2s)"
        local tw = math.min(math.floor(col_w * 0.56), d.measure_text(t_lbl) + 16)
        d.border(px, py, tw, pill_h, th.chip_bg, 4, 1, th.divider)
        d.text(px + 8, py + 2, T.truncate(t_lbl, math.max(20, tw - 16)), th.muted)
        px = px + tw + 6
    end
    local tool_lbl = (tool_mode == "compact" and "⚙ Read")
        or (tool_mode == "expanded" and "▾ ⚙ Read settings.lua · ok")
        or "▸ ⚙ Read settings.lua"
    local rem_w = math.max(48, col_x + col_w - px)
    local tool_w = math.min(rem_w, d.measure_text(tool_lbl) + 16)
    d.border(px, py, tool_w, pill_h, th.chip_bg, 4, 1, th.divider)
    d.text(px + 8, py + 2, T.truncate(tool_lbl, math.max(20, tool_w - 16)), th.dim)
    py = py + pill_h + gap

    -- 3) Sample Assistant Reply (rendered with d.chat_text) + Inline Image Badge
    local _, chat_lh = measure_chat("M")
    chat_lh = chat_lh or lh
    local avail_asst_h = math.max(lh + 14, prev_r.y + prev_r.h - py - 6)
    local want_asst_h = lh + math.max(lh, chat_lh) + (density == "spacious" and 14 or 10)
    local asst_h = math.min(avail_asst_h, want_asst_h)
    local asst_w = (style == "bubbles") and math.floor(col_w * 0.92) or col_w
    if style == "bubbles" then
        d.border(col_x, py, asst_w, asst_h, th.panel_bg, 8, 1, th.panel_border)
    elseif style == "cards" then
        d.border(col_x, py, asst_w, asst_h, th.panel_bg, 5, 1, th.border_hi)
    else
        d.rect(col_x, py + 2, 2, asst_h - 4, th.accent, 1)
    end

    local badge_w = inline_img and 106 or 84
    local badge_h = math.min(asst_h - 8, lh + 10)
    local badge_x = col_x + asst_w - badge_w - 8
    local badge_y = py + math.floor((asst_h - badge_h) / 2)
    if inline_img then
        d.border(badge_x, badge_y, badge_w, badge_h, th.chip_bg, 5, 1, th.accent_dim)
        -- Mini image thumbnail icon
        local ix, iy = badge_x + 6, badge_y + math.floor((badge_h - 12) / 2)
        d.border(ix, iy, 16, 12, th.input_bg, 2, 1, th.accent)
        d.circle(ix + 5, iy + 4, 2, th.attention)
        d.rect(ix + 3, iy + 8, 10, 3, th.accent_dim, 1)
        d.text(ix + 21, badge_y + math.floor((badge_h - lh) / 2), ("img %dpx"):format(img_h), th.accent)
    else
        d.border(badge_x, badge_y, badge_w, badge_h, th.input_bg, 5, 1, th.divider)
        local off_lbl = "images off"
        local ow = d.measure_text(off_lbl)
        d.text(badge_x + math.floor((badge_w - ow) / 2), badge_y + math.floor((badge_h - lh) / 2), off_lbl, th.dim)
    end

    local text_x = col_x + 10
    local text_max_w = math.max(40, badge_x - text_x - 10)
    local asst_hdr = show_ts and "Assistant · 14:32" or "Assistant"
    d.text(text_x, py + 4, T.truncate(asst_hdr, text_max_w), th.accent)
    local sample = "Updated chat typography and inline previews."
    chat_text(text_x, py + lh + 6, truncate_with(measure_chat, sample, text_max_w), th.ink)

    d.pop_clip()
end

local function draw_chat(s, d, body, lh)
    local th = T.theme
    local f = (side2.system and side2.system.get_font and side2.system.get_font()) or {ui_family = "sans-serif", ui_size = 13}
    local cf = get_chat_font()

    s.scroll_chat = s.scroll_chat or {scroll = 0}
    s.scroll_chat_fonts = s.scroll_chat_fonts or {scroll = 0}
    s.chat_font_query = s.chat_font_query or T.input_init("")
    s.chat_rects = {}

    -- Pinned Live Chat Preview banner at top
    local prev_h = math.min(math.max(120, lh * 5 + 56), math.max(108, math.floor(body.h * 0.34)))
    local prev_r = {x = body.x, y = body.y, w = body.w, h = prev_h}
    draw_chat_preview(d, prev_r, lh, f, cf)

    local list_y = prev_r.y + prev_r.h + 10
    local list_r = {x = body.x, y = list_y, w = body.w, h = math.max(80, body.y + body.h - list_y)}
    s.chat_list_r = list_r
    s.chat_font_list_r = nil

    local ctrl_h = lh + 10
    local sec_h = lh + 16
    local row_h = lh * 2 + 20
    local sz_row_h = lh * 2 + ctrl_h + 24
    local picker_h = ctrl_h + 8 + 136
    local row_w = list_r.w - 10

    -- Deterministic content height so scrollbar clamps accurately on frame 1
    local content_h = 0
    content_h = content_h + sec_h + row_h + (s.chat_font_picker_open and (picker_h + 6) or 0) + 4 + sz_row_h + 10
    content_h = content_h + sec_h + 5 * (row_h + 4) + 8
    content_h = content_h + sec_h + 3 * (row_h + 4) + 8
    content_h = content_h + sec_h + 3 * (row_h + 4) + 12
    s.chat_content_h = content_h

    local function draw_section(y, title, badge, synced)
        if y + sec_h >= list_r.y and y <= list_r.y + list_r.h then
            d.text(list_r.x + 4, y + 4, title, th.muted, true)
            if badge then
                local bx = list_r.x + 12 + d.measure_text(title)
                local bw = d.measure_text(badge) + 12
                d.rect(bx, y + 3, bw, lh + 2, synced and th.accent_dim or th.chip_bg, 4)
                d.text(bx + 6, y + 4, badge, synced and th.accent or th.dim)
            end
            d.rect(list_r.x + 4, y + lh + 11, row_w - 8, 1, th.divider)
        end
        return y + sec_h
    end

    local function draw_bool_row(y, idx, key, title, desc)
        local r = {x = list_r.x, y = y, w = row_w, h = row_h}
        if r.y + r.h >= list_r.y and r.y <= list_r.y + list_r.h then
            if idx % 2 == 0 then d.rect(r.x, r.y, r.w, r.h, th.row_alt, 6) end
            d.text(r.x + 12, r.y + 8, title, th.ink)
            d.text(r.x + 12, r.y + 12 + lh, T.truncate(desc, math.max(40, r.w - 116)), th.dim)
            local v = live[key] and true or false
            local state_lbl = v and "On" or "Off"
            local sw = {x = r.x + r.w - 58, y = r.y + math.floor((row_h - 22) / 2), w = 46, h = 22}
            local st_w = d.measure_text(state_lbl)
            d.text(sw.x - st_w - 10, r.y + math.floor((row_h - lh) / 2), state_lbl, v and th.accent or th.dim)
            s.chat_rects[key] = sw
            if draw_switch(d, "chat_sw_" .. key, sw, v).clicked then
                set_behavior(key, not v)
                s.notice = ("%s: %s"):format(title, (not v) and "on" or "off")
            end
        end
        return y + row_h + 4
    end

    local function draw_seg_row(y, idx, key, title, desc, opts)
        local r = {x = list_r.x, y = y, w = row_w, h = row_h}
        if r.y + r.h >= list_r.y and r.y <= list_r.y + list_r.h then
            if idx % 2 == 0 then d.rect(r.x, r.y, r.w, r.h, th.row_alt, 6) end
            local gap = 4
            local widths, total_pw = {}, 0
            for j, opt in ipairs(opts) do
                local bw = math.max(44, d.measure_text(opt.label) + 16)
                widths[j] = bw
                total_pw = total_pw + bw + (j > 1 and gap or 0)
            end
            local max_pw = math.floor(r.w * 0.56)
            if total_pw > max_pw then
                local sc = (max_pw - gap * (#opts - 1)) / math.max(1, total_pw - gap * (#opts - 1))
                total_pw = 0
                for j = 1, #opts do
                    widths[j] = math.max(32, math.floor(widths[j] * sc))
                    total_pw = total_pw + widths[j] + (j > 1 and gap or 0)
                end
            end
            local text_w = math.max(60, r.w - total_pw - 28)
            d.text(r.x + 12, r.y + 8, T.truncate(title, text_w), th.ink)
            d.text(r.x + 12, r.y + 12 + lh, T.truncate(desc, text_w), th.dim)

            local cur_v = live[key]
            local bx = r.x + r.w - total_pw - 12
            local by = r.y + math.floor((row_h - ctrl_h) / 2)
            for j, opt in ipairs(opts) do
                local br = {x = bx, y = by, w = widths[j], h = ctrl_h}
                local active = (cur_v == opt.id)
                local rid = key .. "_" .. tostring(opt.id)
                s.chat_rects[rid] = br
                if T.button("chat_opt_" .. rid, br, opt.label, {
                    active = active, bg = th.input_bg, fg = active and th.accent or th.muted,
                }).clicked then
                    set_behavior(key, opt.id)
                    s.notice = ("%s: %s"):format(title, opt.label)
                end
                bx = bx + widths[j] + gap
            end
        end
        return y + row_h + 4
    end

    T.scroll_area("set_chat_scroll", s.scroll_chat, list_r, s.chat_content_h, function(scroll)
        local y = list_r.y - scroll

        -- Section 1: Typography (Per-Machine)
        y = draw_section(y, "Typography", "Per-Machine", false)

        -- 1a. Chat Font Family
        local fam_r = {x = list_r.x, y = y, w = row_w, h = row_h}
        if fam_r.y + fam_r.h >= list_r.y and fam_r.y <= list_r.y + list_r.h then
            local inherit_on = (cf.family == nil or cf.family == "")
            local btn_w1 = math.max(108, d.measure_text("Inherit UI Font") + 16)
            local pick_lbl = s.chat_font_picker_open and "Hide Fonts" or "Choose Font…"
            local btn_w2 = math.max(96, d.measure_text(pick_lbl) + 16)
            local controls_w = btn_w1 + btn_w2 + 6
            local sub = inherit_on
                and ("Inheriting UI font (" .. (f.ui_family or "sans-serif") .. ")")
                or ("Using " .. cf.family .. " · saved locally in settings.lua")
            d.text(fam_r.x + 12, fam_r.y + 8, "Chat Font Family", th.ink)
            d.text(fam_r.x + 12, fam_r.y + 12 + lh, T.truncate(sub, math.max(40, fam_r.w - controls_w - 28)), th.dim)

            local by = fam_r.y + math.floor((row_h - ctrl_h) / 2)
            local inh_r = {x = fam_r.x + fam_r.w - controls_w - 12, y = by, w = btn_w1, h = ctrl_h}
            local pick_r = {x = inh_r.x + btn_w1 + 6, y = by, w = btn_w2, h = ctrl_h}
            s.chat_rects.chat_font_inherit = inh_r
            s.chat_rects.chat_font_picker = pick_r
            if T.button("chat_font_inherit", inh_r, "Inherit UI Font", {
                active = inherit_on, bg = th.input_bg, fg = inherit_on and th.accent or th.muted,
            }).clicked then
                apply_chat_font({family = ""})
                s.notice = "Chat font: Inherit UI Font"
            end
            if T.button("chat_font_picker_btn", pick_r, pick_lbl, {
                active = s.chat_font_picker_open, bg = th.hover_bg, fg = s.chat_font_picker_open and th.accent or th.ink,
            }).clicked then
                s.chat_font_picker_open = not s.chat_font_picker_open
                if s.chat_font_picker_open and not s.fonts and side2.system and side2.system.list_fonts then
                    s.fonts = side2.system.list_fonts(s.fonts_reload and true or false) or {}
                    s.fonts_reload = nil
                end
            end
        end
        y = y + row_h + 4

        -- Inline searchable font picker (when expanded)
        if s.chat_font_picker_open then
            local pk_r = {x = list_r.x + 8, y = y, w = row_w - 16, h = picker_h}
            if pk_r.y + pk_r.h >= list_r.y and pk_r.y <= list_r.y + list_r.h then
                T.panel(pk_r, th.input_bg, th.panel_border, 6)
                local bar = T.row({x = pk_r.x + 8, y = pk_r.y + 6, w = pk_r.w - 16, h = ctrl_h},
                    {{flex = 1}, {size = 86}, {size = 34}}, {gap = 6})
                T.input_draw("chat_font_search", s.chat_font_query, bar[1], {
                    focused = true, placeholder = "Filter installed chat fonts…",
                })
                if T.button("chat_font_mono", bar[2], s.chat_mono_only and "Mono Only" or "All Fonts", {
                    active = s.chat_mono_only, bg = th.panel_bg, fg = s.chat_mono_only and th.accent or th.muted,
                }).clicked then
                    s.chat_mono_only = not s.chat_mono_only
                    s.scroll_chat_fonts.scroll = 0
                end
                if T.button("chat_font_refresh", bar[3], "↻", {bg = th.hover_bg, fg = th.ink}).clicked then
                    if side2.system and side2.system.list_fonts then
                        s.fonts = side2.system.list_fonts(true) or {}
                        s.fonts_reload = nil
                        s.scroll_chat_fonts.scroll = 0
                        s.notice = ("Reloaded %d installed fonts"):format(#s.fonts)
                    end
                end

                local flist_r = {x = pk_r.x + 8, y = pk_r.y + ctrl_h + 12, w = pk_r.w - 16, h = picker_h - ctrl_h - 18}
                s.chat_font_list_r = flist_r
                local q = (s.chat_font_query.text or ""):lower()
                local items = {}
                local builtins = {
                    {value = "", label = "Inherit UI Font (" .. (f.ui_family or "sans-serif") .. ")", monospace = false},
                    {value = "sans-serif", label = "sans-serif", monospace = false},
                    {value = "serif", label = "serif", monospace = false},
                    {value = "monospace", label = "monospace", monospace = true},
                }
                for _, bi in ipairs(builtins) do
                    if (not s.chat_mono_only or bi.monospace or bi.value == "") and (q == "" or bi.label:lower():find(q, 1, true)) then
                        items[#items + 1] = bi
                    end
                end
                for _, fam in ipairs(s.fonts or {}) do
                    if (not s.chat_mono_only or fam.monospace) and (q == "" or fam.family:lower():find(q, 1, true)) then
                        items[#items + 1] = {value = fam.family, label = fam.family, monospace = fam.monospace}
                    end
                end
                local frow_h = lh + 8
                s.chat_font_content_h = #items * frow_h + 6
                T.scroll_area("set_chat_fonts_scroll", s.scroll_chat_fonts, flist_r, s.chat_font_content_h, function(fscroll)
                    local first = math.max(1, math.floor(fscroll / frow_h))
                    local last = math.min(#items, first + math.ceil(flist_r.h / frow_h) + 2)
                    for i = first, last do
                        local it = items[i]
                        local ry = flist_r.y + 3 + (i - 1) * frow_h - fscroll
                        local hit = ui.hit("chat_font_row_" .. i, flist_r.x + 2, ry, flist_r.w - 10, frow_h)
                        if hit.hovered and ui.set_cursor then ui.set_cursor("pointer") end
                        local sel = (cf.family or "") == it.value
                        if sel then
                            d.rect(flist_r.x + 2, ry, flist_r.w - 10, frow_h, th.active_bg, 4)
                        elseif hit.hovered then
                            d.rect(flist_r.x + 2, ry, flist_r.w - 10, frow_h, th.hover_bg, 4)
                        end
                        d.text(flist_r.x + 10, ry + 4, (sel and "✓  " or "    ") .. T.truncate(it.label, math.max(40, flist_r.w - 72)), sel and th.accent or th.ink)
                        if it.monospace then
                            local tag = "mono"
                            local tw = d.measure_text(tag)
                            d.text(flist_r.x + flist_r.w - tw - 16, ry + 4, tag, th.dim)
                        end
                        if hit.clicked then
                            apply_chat_font({family = it.value})
                            s.notice = "Chat font: " .. (it.value == "" and "Inherit UI Font" or it.value)
                        end
                    end
                end)
            end
            y = y + picker_h + 6
        end

        -- 1b. Chat Font Size (Inherit, -, readout, +, and quick presets Auto / 13 / 15 / 17 / 20)
        local sz_r = {x = list_r.x, y = y, w = row_w, h = sz_row_h}
        if sz_r.y + sz_r.h >= list_r.y and sz_r.y <= list_r.y + list_r.h then
            d.rect(sz_r.x, sz_r.y, sz_r.w, sz_r.h, th.row_alt, 6)
            d.text(sz_r.x + 12, sz_r.y + 8, "Chat Font Size", th.ink)
            d.text(sz_r.x + 12, sz_r.y + 12 + lh, T.truncate("Prose size for chat transcripts (10–28 px, or Auto to inherit UI size).", math.max(40, sz_r.w - 24)), th.dim)

            local cy = sz_r.y + lh * 2 + 16
            local is_auto = (not cf.size or cf.size == 0)
            local step_row = T.row({x = sz_r.x + 12, y = cy, w = math.min(200, math.floor((sz_r.w - 36) * 0.46)), h = ctrl_h},
                {{size = 58}, {size = 28}, {flex = 1}, {size = 28}}, {gap = 4})
            s.chat_rects.chat_sz_inherit = step_row[1]
            if T.button("chat_sz_inherit", step_row[1], "Inherit", {
                active = is_auto, bg = th.input_bg, fg = is_auto and th.accent or th.muted,
            }).clicked then
                apply_chat_font({size = 0})
                s.notice = "Chat font size: Auto (inherit UI)"
            end
            s.chat_rects.chat_sz_dec = step_row[2]
            if T.button("chat_sz_dec", step_row[2], "−", {bg = th.hover_bg, fg = th.ink}).clicked then
                local base = is_auto and (f.ui_size or 13) or cf.size
                local nxt = math.max(10, base - 1)
                apply_chat_font({size = nxt})
                s.notice = ("Chat font size: %d px"):format(nxt)
            end
            d.rect(step_row[3].x, step_row[3].y, step_row[3].w, step_row[3].h, th.input_bg, 5)
            local sz_lbl = is_auto and "Auto" or (tostring(cf.size) .. " px")
            local szw = d.measure_text(sz_lbl)
            d.text(step_row[3].x + math.floor((step_row[3].w - szw) / 2), step_row[3].y + math.floor((step_row[3].h - lh) / 2), sz_lbl, is_auto and th.accent or th.ink)
            s.chat_rects.chat_sz_inc = step_row[4]
            if T.button("chat_sz_inc", step_row[4], "+", {bg = th.hover_bg, fg = th.ink}).clicked then
                local base = is_auto and (f.ui_size or 13) or cf.size
                local nxt = math.min(28, base + 1)
                apply_chat_font({size = nxt})
                s.notice = ("Chat font size: %d px"):format(nxt)
            end

            local pre_x = step_row[4].x + step_row[4].w + 12
            local pre_w = math.max(150, sz_r.x + sz_r.w - 12 - pre_x)
            local pre_cols = T.row({x = pre_x, y = cy, w = math.min(240, pre_w), h = ctrl_h},
                {{flex = 1.25}, {flex = 1}, {flex = 1}, {flex = 1}, {flex = 1}}, {gap = 4})
            for i, pr in ipairs(CHAT_SIZE_PRESETS) do
                local active = (cf.size or 0) == pr.size
                s.chat_rects["chat_sz_preset_" .. pr.size] = pre_cols[i]
                if T.button("chat_sz_preset_" .. pr.size, pre_cols[i], pr.label, {
                    active = active, bg = th.input_bg, fg = active and th.accent or th.muted,
                }).clicked then
                    apply_chat_font({size = pr.size})
                    s.notice = pr.size == 0 and "Chat font size: Auto (inherit UI)" or ("Chat font size: %d px"):format(pr.size)
                end
            end
        end
        y = y + sz_row_h + 10

        -- Section 2: Layout & Appearance (Synced across hosts)
        y = draw_section(y, "Layout & Appearance", "Synced across hosts", true)
        y = draw_bool_row(y, 1, "harness_ui_default", "Open agents in Chat view by default",
            "Claude, Codex and Antigravity panes open in the Chat view (Alt+V toggles).")
        y = draw_seg_row(y, 2, "chat_style", "Message Style",
            "Presentation of user prompts and assistant replies.", CHAT_STYLE_OPTS)
        y = draw_seg_row(y, 3, "chat_density", "Reading Density",
            "Spacing and padding between turns and blocks.", CHAT_DENSITY_OPTS)
        y = draw_seg_row(y, 4, "chat_max_width", "Reading Column Width",
            "Maximum text column width inside chat panes.", CHAT_WIDTH_OPTS)
        y = draw_bool_row(y, 5, "chat_show_timestamps", "Show Timestamps",
            "Show message timestamps alongside sender headers.")
        y = y + 8

        -- Section 3: Blocks & Cards
        y = draw_section(y, "Blocks & Cards", "Synced", true)
        y = draw_seg_row(y, 1, "chat_thinking_mode", "Thinking Blocks",
            "Default presentation for assistant reasoning blocks.", CHAT_THINKING_OPTS)
        y = draw_seg_row(y, 2, "chat_tool_mode", "Tool Call Cards",
            "Default presentation for tool call and output cards.", CHAT_TOOL_OPTS)
        y = draw_seg_row(y, 3, "chat_code_max_lines", "Code Block Fold Limit",
            "Fold fenced code blocks longer than this many lines.", CHAT_CODE_LINES_OPTS)
        y = y + 8

        -- Section 4: Inline Images
        y = draw_section(y, "Inline Images", "Synced", true)
        y = draw_bool_row(y, 1, "chat_inline_images", "Render Inline Images",
            "Show inline image thumbnails inside agent transcripts.")
        y = draw_seg_row(y, 2, "chat_image_paths", "Markdown File-Path Images",
            "Load local or remote file paths referenced by markdown images.", CHAT_IMG_PATHS_OPTS)
        y = draw_seg_row(y, 3, "chat_image_max_height", "Max Thumbnail Height",
            "Maximum rendered height for inline image previews.", CHAT_IMG_HEIGHT_OPTS)
    end)
end

return {
    load_settings = load_settings,
    load_preferences = load_preferences,
    save_settings = save_settings,
    draw_themes = draw_themes,
    behavior = BEHAVIOR,
    set_behavior = set_behavior,
    get_behavior = function(key) return live[key] end,
    apply_behavior = apply_behavior,
    get_chat_font = get_chat_font,
    set_chat_font = apply_chat_font,

    -- Ctrl+Shift+R: re-read ~/.config/side2/themes, re-apply theme, and rescan installed fonts.
    on_reload = function(s)
        local th = themes()
        if th then
            th.reload()
            th.register_commands(side2.commands)
        end
        if s then
            if s.open and side2.system and side2.system.list_fonts then
                s.fonts = side2.system.list_fonts(true) or {}
                s.fonts_reload = nil
            else
                s.fonts = nil
                s.fonts_reload = true
            end
        end
    end,

    init = function(s)
        s.open = false
        s.tab = "fonts" -- "fonts" | "chat" | "keybinds" | "behavior" | "shaders" | "config"
        s.fonts = nil
        s.fonts_reload = nil
        s.font_target = "code" -- "code" | "ui"
        s.mono_only = true
        s.chat_mono_only = false
        s.chat_font_picker_open = false
        s.font_query = T.input_init("")
        s.chat_font_query = T.input_init("")
        s.kb_query = T.input_init("")
        s.scroll_fonts = {scroll = 0}
        s.scroll_chat = {scroll = 0}
        s.scroll_chat_fonts = {scroll = 0}
        s.scroll_kb = {scroll = 0}
        s.scroll_beh = {scroll = 0}
        s.scroll_cfg = {scroll = 0}
        s.capturing_cmd = nil
        s.notice = nil
    end,

    toggle = function(s, tab)
        if tab and s.open and s.tab ~= tab then
            s.tab = tab
            if not s.fonts and side2.system and side2.system.list_fonts then
                s.fonts = side2.system.list_fonts(s.fonts_reload and true or false) or {}
                s.fonts_reload = nil
            end
            return
        end
        s.open = not s.open
        if tab then s.tab = tab end
        s.capturing_cmd = nil
        s.notice = nil
        if s.open and not s.fonts and side2.system and side2.system.list_fonts then
            s.fonts = side2.system.list_fonts(s.fonts_reload and true or false) or {}
            s.fonts_reload = nil
        end
    end,

    on_event = function(s, ev)
        if not s.open then return false end
        if s.capturing_cmd then
            if ev.kind == "key" then
                s.capture_seq = s.capture_seq or {}
                if ev.key == "Escape" then
                    s.capturing_cmd = nil
                    s.capture_seq = nil
                    s.notice = "Rebind cancelled"
                    return true
                end
                if (ev.key == "Return" or ev.key == "Keypad Enter") and #s.capture_seq > 0 then
                    local chord = table.concat(s.capture_seq, " ")
                    local conflict = side2.commands.rebind(s.capturing_cmd, chord)
                    if conflict then
                        s.notice = ("Bound %s (unbound %s)"):format(chord, conflict)
                    else
                        s.notice = ("Bound %s → %s"):format(chord, s.capturing_cmd)
                    end
                    s.capturing_cmd = nil
                    s.capture_seq = nil
                    return true
                end
                if ev.key == "Backspace" and #s.capture_seq > 0 and not ev.ctrl and not ev.alt then
                    table.remove(s.capture_seq)
                    return true
                end
                local step = side2.keys.format_event(ev)
                if step and #s.capture_seq < 5 then
                    s.capture_seq[#s.capture_seq + 1] = step
                    s.notice = ("Recording: %s  (press more keys for Emacs chord, or Return to save)"):format(table.concat(s.capture_seq, " "))
                end
                return true
            end
            return ev.kind == "text"
        end
        if ev.kind == "down" and s.box and not T.inside(s.box, ev.x, ev.y) then
            s.open = false
            return true
        end
        if ev.kind == "wheel" then
            if s.tab == "fonts" and s.theme_grid_r and T.inside(s.theme_grid_r, ev.x, ev.y) then
                if T.scroll_wheel(s.scroll_themes, s.theme_grid_r, s.theme_content_h or 0, ev) then return true end
            end
            if s.tab == "fonts" and s.font_list_r then
                if T.scroll_wheel(s.scroll_fonts, s.font_list_r, s.font_content_h or 0, ev) then return true end
            elseif s.tab == "chat" then
                if s.chat_font_picker_open and s.chat_font_list_r and T.inside(s.chat_font_list_r, ev.x, ev.y) then
                    if T.scroll_wheel(s.scroll_chat_fonts, s.chat_font_list_r, s.chat_font_content_h or 0, ev) then return true end
                end
                if s.chat_list_r then
                    if T.scroll_wheel(s.scroll_chat, s.chat_list_r, s.chat_content_h or 0, ev) then return true end
                end
            elseif s.tab == "keybinds" and s.kb_list_r then
                if T.scroll_wheel(s.scroll_kb, s.kb_list_r, s.kb_content_h or 0, ev) then return true end
            elseif s.tab == "behavior" and s.beh_list_r then
                if T.scroll_wheel(s.scroll_beh, s.beh_list_r, s.beh_content_h or 0, ev) then return true end
            elseif s.tab == "config" and s.cfg_list_r then
                if T.scroll_wheel(s.scroll_cfg, s.cfg_list_r, s.cfg_content_h or 0, ev) then return true end
            end
        end
        if s.tab == "chat" then
            s.scroll_chat = s.scroll_chat or {scroll = 0}
            s.scroll_chat_fonts = s.scroll_chat_fonts or {scroll = 0}
            s.chat_font_query = s.chat_font_query or T.input_init("")
            if s.chat_font_picker_open then
                if T.input_event(s.chat_font_query, ev, {
                    on_cancel = function() s.chat_font_picker_open = false end,
                    on_change = function() s.scroll_chat_fonts.scroll = 0 end,
                }) then
                    return true
                end
            end
            if ev.kind == "key" then
                local view_h = (s.chat_list_r and s.chat_list_r.h) or 300
                local max_s = math.max(0, (s.chat_content_h or 0) - view_h)
                if ev.key == "Escape" then
                    s.open = false
                elseif ev.key == "Down" or (not s.chat_font_picker_open and ev.key == "j") then
                    s.scroll_chat.scroll = math.min(max_s, (s.scroll_chat.scroll or 0) + 40)
                elseif ev.key == "Up" or (not s.chat_font_picker_open and ev.key == "k") then
                    s.scroll_chat.scroll = math.max(0, (s.scroll_chat.scroll or 0) - 40)
                elseif ev.key == "Page Down" or ev.key == "PageDown" then
                    s.scroll_chat.scroll = math.min(max_s, (s.scroll_chat.scroll or 0) + math.max(120, view_h - 40))
                elseif ev.key == "Page Up" or ev.key == "PageUp" then
                    s.scroll_chat.scroll = math.max(0, (s.scroll_chat.scroll or 0) - math.max(120, view_h - 40))
                elseif ev.key == "Home" then
                    s.scroll_chat.scroll = 0
                elseif ev.key == "End" then
                    s.scroll_chat.scroll = max_s
                end
            end
            return ev.kind == "key" or ev.kind == "text"
        end
        if s.tab == "behavior" or s.tab == "shaders" or s.tab == "config" then
            if ev.kind == "key" and ev.key == "Escape" then s.open = false end
            return ev.kind == "key" or ev.kind == "text"
        end
        local active_in = s.tab == "fonts" and s.font_query or s.kb_query
        if T.input_event(active_in, ev, {
            on_cancel = function() s.open = false end,
            on_change = function()
                if s.tab == "fonts" then s.scroll_fonts.scroll = 0
                else s.scroll_kb.scroll = 0 end
            end,
        }) then
            return true
        end
        return ev.kind == "key" or ev.kind == "text"
    end,

    draw = function(s, d, r)
        if not s.open then return end
        local th = T.theme
        local _, lh = d.measure_text("M")
        d.rect(r.x, r.y, r.w, r.h, th.overlay)

        local mw = math.min(820, math.max(520, r.w - 48))
        local mh = math.min(660, math.max(360, r.h - 48))
        local mx = r.x + math.floor((r.w - mw) / 2)
        local my = r.y + math.floor((r.h - mh) / 2)
        s.box = {x = mx, y = my, w = mw, h = mh}

        d.shadow(mx, my, mw, mh, 12, 16, th.shadow)
        T.panel({x = mx, y = my, w = mw, h = mh}, th.panel_bg, th.panel_border, 10)

        -- Header bar with tabs
        local hh = lh + 26
        d.rect(mx, my, mw, hh, th.rail_bg, 10)
        d.rect(mx, my + hh - 1, mw, 1, th.divider)
        d.text(mx + 18, my + math.floor((hh - lh) / 2), "Settings", th.ink, true)

        local tab_defs = {
            {id = "fonts", label = "Appearance", bid = "set_tab_fonts"},
            {id = "chat", label = "Chat", bid = "set_tab_chat"},
            {id = "keybinds", label = "Keybindings", bid = "set_tab_kb"},
            {id = "behavior", label = "Behavior", bid = "set_tab_behavior"},
            {id = "shaders", label = "Shaders", bid = "set_tab_shaders"},
            {id = "config", label = "Config", bid = "set_tab_config"},
        }
        local tx = mx + 98
        local tab_gap = 5
        local avail_tabs_w = math.max(180, (mx + mw - 94) - tx)
        local raw_widths, total_w = {}, 0
        for i, td in ipairs(tab_defs) do
            local tw = math.max(58, d.measure_text(td.label) + 18)
            raw_widths[i] = tw
            total_w = total_w + tw + (i > 1 and tab_gap or 0)
        end
        local scale = total_w > avail_tabs_w
            and (avail_tabs_w - tab_gap * (#tab_defs - 1)) / math.max(1, total_w - tab_gap * (#tab_defs - 1))
            or 1
        for i, td in ipairs(tab_defs) do
            local tw = math.max(36, math.floor(raw_widths[i] * scale))
            local btn = T.button(td.bid, {x = tx, y = my + 6, w = tw, h = hh - 12}, td.label, {
                active = s.tab == td.id, fg = s.tab == td.id and th.accent or th.muted,
            })
            if btn.clicked then
                s.tab = td.id
                s.capturing_cmd = nil
                if td.id == "chat" and not s.fonts and side2.system and side2.system.list_fonts then
                    s.fonts = side2.system.list_fonts(s.fonts_reload and true or false) or {}
                    s.fonts_reload = nil
                end
            end
            tx = tx + tw + tab_gap
        end

        local close_b = T.button("set_close", {x = mx + mw - 86, y = my + 6, w = 72, h = hh - 12}, "Done", {
            bg = th.hover_bg, fg = th.ink,
        })
        if close_b.clicked then s.open = false; return end

        local body = {x = mx + 18, y = my + hh + 14, w = mw - 36, h = mh - hh - 56}

        if s.tab == "chat" then
            draw_chat(s, d, body, lh)
        elseif s.tab == "behavior" then
            draw_behavior(s, d, body, lh)
        elseif s.tab == "shaders" then
            draw_shaders(s, d, body, lh)
        elseif s.tab == "config" then
            draw_config(s, d, body, lh)
        elseif s.tab == "fonts" then
            local f = side2.system.get_font()
            local y = body.y
            local ctrl_h = lh + 12

            -- Row 1: Code font size, UI font size, UI Scale
            local cols = T.row({x = body.x, y = y, w = body.w, h = ctrl_h + lh + 8},
                {{flex = 1}, {flex = 1}, {flex = 1.4}}, {gap = 12})

            -- Code Size
            d.text(cols[1].x, y, "Code / Terminal Size", th.muted)
            local cs = T.row({x = cols[1].x, y = y + lh + 6, w = cols[1].w, h = ctrl_h},
                {{size = 30}, {flex = 1}, {size = 30}}, {gap = 4})
            if T.button("code_sz_dec", cs[1], "−", {bg = th.hover_bg, fg = th.ink}).clicked then
                apply_font({size = math.max(9, (f.size or 14) - 1)})
            end
            d.rect(cs[2].x, cs[2].y, cs[2].w, cs[2].h, th.input_bg, 5)
            local cs_lbl = tostring(f.size or 14) .. " px"
            local csw = d.measure_text(cs_lbl)
            d.text(cs[2].x + math.floor((cs[2].w - csw) / 2), cs[2].y + math.floor((cs[2].h - lh) / 2), cs_lbl, th.ink)
            if T.button("code_sz_inc", cs[3], "+", {bg = th.hover_bg, fg = th.ink}).clicked then
                apply_font({size = math.min(32, (f.size or 14) + 1)})
            end

            -- UI Size
            d.text(cols[2].x, y, "UI Chrome Size", th.muted)
            local us = T.row({x = cols[2].x, y = y + lh + 6, w = cols[2].w, h = ctrl_h},
                {{size = 30}, {flex = 1}, {size = 30}}, {gap = 4})
            if T.button("ui_sz_dec", us[1], "−", {bg = th.hover_bg, fg = th.ink}).clicked then
                apply_font({ui_size = math.max(10, (f.ui_size or 13) - 1)})
            end
            d.rect(us[2].x, us[2].y, us[2].w, us[2].h, th.input_bg, 5)
            local us_lbl = tostring(f.ui_size or 13) .. " px"
            local usw = d.measure_text(us_lbl)
            d.text(us[2].x + math.floor((us[2].w - usw) / 2), us[2].y + math.floor((us[2].h - lh) / 2), us_lbl, th.ink)
            if T.button("ui_sz_inc", us[3], "+", {bg = th.hover_bg, fg = th.ink}).clicked then
                apply_font({ui_size = math.min(22, (f.ui_size or 13) + 1)})
            end

            -- UI Scale presets
            d.text(cols[3].x, y, "Extra Scale Multiplier", th.muted)
            local scales = {
                {v = 0.85, lbl = "0.85x"},
                {v = 1.0,  lbl = "1.0x"},
                {v = 1.15, lbl = "1.15x"},
                {v = 1.25, lbl = "1.25x"},
            }
            local sc_cols = T.row({x = cols[3].x, y = y + lh + 6, w = cols[3].w, h = ctrl_h},
                {{flex = 1}, {flex = 1}, {flex = 1}, {flex = 1}}, {gap = 4})
            for i, sc in ipairs(scales) do
                local active = math.abs((f.ui_scale or 1.0) - sc.v) < 0.03
                if T.button("sc_" .. i, sc_cols[i], sc.lbl, {
                    active = active, bg = th.input_bg, fg = active and th.accent or th.muted,
                }).clicked then
                    apply_font({ui_scale = sc.v})
                end
            end

            y = y + ctrl_h + lh + 20

            -- Color theme picker (live apply, persisted as theme = "..." in settings.lua)
            y = y + draw_themes(s, d, {x = body.x, y = y, w = body.w}, lh)

            -- Live Preview strip
            local prev_h = lh * 2 + 22
            T.panel({x = body.x, y = y, w = body.w, h = prev_h}, th.terminal_bg, th.divider, 6)
            d.text(body.x + 12, y + 6, ("UI (%s %dpx): Spaces · Tabs · Command Palette"):format(f.ui_family or "sans-serif", f.ui_size or 13), th.muted)
            if d.mono_text then
                local mod = themes()
                local active = mod and (mod.active() or mod.get(mod.current()))
                local syn = active and active.syntax
                local px, py = body.x + 12, y + lh + 10
                local head = ("%s %dpx  "):format(f.family or "monospace", f.size or 14)
                if syn and d.measure_mono then
                    -- Sample line in the active theme's syntax colors.
                    local toks = {
                        {head, th.dim}, {"fn ", syn.keyword}, {"main", syn.func}, {"() -> ", syn.operator},
                        {"Result", syn.type}, {"<(), ", syn.operator}, {"Error", syn.type}, {"> { ", syn.operator},
                        {"self", syn.keyword}, {".", syn.operator}, {"len", syn.property}, {" + ", syn.operator},
                        {"0x2A", syn.number}, {"; ", syn.operator}, {"Some", syn.constant}, {"(", syn.operator},
                        {"\"ok\"", syn.string}, {") } ", syn.operator}, {"// live", syn.comment},
                    }
                    d.push_clip(body.x + 1, y + 1, body.w - 2, prev_h - 2)
                    for _, tk in ipairs(toks) do
                        d.mono_text(px, py, tk[1], tk[2])
                        px = px + d.measure_mono(tk[1])
                    end
                    d.pop_clip()
                else
                    d.mono_text(px, py, ("Code (%s %dpx): fn main() -> Result<(), Error> { 0x94DEC3 }"):format(f.family or "monospace", f.size or 14), th.accent)
                end
            end
            y = y + prev_h + 14

            -- Font selector target + search bar + refresh
            local bar = T.row({x = body.x, y = y, w = body.w, h = ctrl_h},
                {{size = 112}, {size = 96}, {size = 94}, {flex = 1}, {size = 86}}, {gap = 6})
            if T.button("ft_code", bar[1], "Code Font", {
                active = s.font_target == "code", bg = th.input_bg, fg = s.font_target == "code" and th.accent or th.muted,
            }).clicked then s.font_target = "code"; s.mono_only = true; s.scroll_fonts.scroll = 0 end
            if T.button("ft_ui", bar[2], "UI Font", {
                active = s.font_target == "ui", bg = th.input_bg, fg = s.font_target == "ui" and th.accent or th.muted,
            }).clicked then s.font_target = "ui"; s.mono_only = false; s.scroll_fonts.scroll = 0 end
            if T.button("ft_mono", bar[3], s.mono_only and "Mono Only" or "All Fonts", {
                active = s.mono_only, bg = th.input_bg, fg = s.mono_only and th.accent or th.muted,
            }).clicked then s.mono_only = not s.mono_only; s.scroll_fonts.scroll = 0 end
            T.input_draw("font_search", s.font_query, bar[4], {
                focused = true, placeholder = "Filter installed fonts…",
            })
            if T.button("ft_refresh", bar[5], "↻ Refresh", {
                bg = th.hover_bg, fg = th.ink,
            }).clicked then
                if side2.system and side2.system.list_fonts then
                    s.fonts = side2.system.list_fonts(true) or {}
                    s.fonts_reload = nil
                    s.scroll_fonts.scroll = 0
                    s.notice = ("Reloaded %d installed fonts"):format(#s.fonts)
                end
            end
            y = y + ctrl_h + 10

            -- Filtered font list
            local list_r = {x = body.x, y = y, w = body.w, h = math.max(60, body.y + body.h - y)}
            s.font_list_r = list_r
            T.panel(list_r, th.input_bg, th.divider, 6)

            local q = (s.font_query.text or ""):lower()
            local items = {}
            -- Always include generic defaults at top
            local generics = s.font_target == "code" and {"monospace"} or {"sans-serif", "monospace"}
            for _, g in ipairs(generics) do
                if q == "" or g:find(q, 1, true) then items[#items + 1] = {family = g, monospace = g == "monospace"} end
            end
            for _, fam in ipairs(s.fonts or {}) do
                if (not s.mono_only or fam.monospace) and (q == "" or fam.family:lower():find(q, 1, true)) then
                    items[#items + 1] = fam
                end
            end
            local cur_fam = s.font_target == "code" and f.family or f.ui_family
            local row_h = lh + 10
            s.font_content_h = #items * row_h + 8
            T.scroll_area("set_fonts_scroll", s.scroll_fonts, list_r, s.font_content_h, function(scroll)
                local first = math.max(1, math.floor(scroll / row_h))
                local last = math.min(#items, first + math.ceil(list_r.h / row_h) + 2)
                for i = first, last do
                    local it = items[i]
                    local ry = list_r.y + 4 + (i - 1) * row_h - scroll
                    local hit = ui.hit("font_row_" .. i, list_r.x + 6, ry, list_r.w - 14, row_h)
                    if hit.hovered and ui.set_cursor then ui.set_cursor("pointer") end
                    local sel = it.family == cur_fam
                    if sel then
                        d.rect(list_r.x + 6, ry, list_r.w - 14, row_h, th.active_bg, 5)
                    elseif hit.hovered then
                        d.rect(list_r.x + 6, ry, list_r.w - 14, row_h, th.hover_bg, 5)
                    end
                    d.text(list_r.x + 14, ry + 5, (sel and "✓  " or "    ") .. it.family, sel and th.accent or th.ink)
                    if it.monospace then
                        local tag = "mono"
                        local tw = d.measure_text(tag)
                        d.text(list_r.x + list_r.w - tw - 20, ry + 5, tag, th.dim)
                    end
                    if hit.clicked then
                        if s.font_target == "code" then apply_font({family = it.family})
                        else apply_font({ui_family = it.family}) end
                    end
                end
            end)
        else
            -- Keybindings Editor tab
            local y = body.y
            local ctrl_h = lh + 12
            local bar = T.row({x = body.x, y = y, w = body.w, h = ctrl_h}, {{flex = 1}, {size = 136}}, {gap = 8})
            T.input_draw("kb_search", s.kb_query, bar[1], {
                focused = not s.capturing_cmd,
                placeholder = "Search commands or shortcuts…",
            })
            if T.button("kb_reset_all", bar[2], "Reset All Defaults", {bg = th.hover_bg, fg = th.muted}).clicked then
                side2.commands.reset_all_bindings()
                s.notice = "Reset all keybindings to defaults"
            end
            y = y + ctrl_h + 10

            local list_r = {x = body.x, y = y, w = body.w, h = math.max(60, body.y + body.h - y)}
            s.kb_list_r = list_r
            T.panel(list_r, th.input_bg, th.divider, 6)

            local q = s.kb_query.text or ""
            local rows = {}
            for _, cmd in ipairs(side2.commands.list()) do
                local hay = (cmd.category or "") .. " " .. (cmd.title or "") .. " " .. (cmd.shortcut or "") .. " " .. (cmd.id or "")
                if q == "" or T.fuzzy_score(hay, q) then
                    rows[#rows + 1] = cmd
                end
            end
            local row_h = lh + 14
            s.kb_content_h = #rows * row_h + 8
            T.scroll_area("set_kb_scroll", s.scroll_kb, list_r, s.kb_content_h, function(scroll)
                local first = math.max(1, math.floor(scroll / row_h))
                local last = math.min(#rows, first + math.ceil(list_r.h / row_h) + 2)
                for i = first, last do
                    local cmd = rows[i]
                    local ry = list_r.y + 4 + (i - 1) * row_h - scroll
                    local capturing = s.capturing_cmd == cmd.id
                    if capturing then
                        d.rect(list_r.x + 6, ry, list_r.w - 14, row_h, th.accent_dim, 5)
                    elseif i % 2 == 0 then
                        d.rect(list_r.x + 6, ry, list_r.w - 14, row_h, th.row_alt, 4)
                    end
                    local ty = ry + math.floor((row_h - lh) / 2)
                    local cat = cmd.category or "General"
                    local cw = 84
                    d.text(list_r.x + 14, ty, T.truncate(cat, cw - 6), th.accent)
                    local right_area = 284
                    local title_w = math.max(60, list_r.w - cw - right_area - 24)
                    d.text(list_r.x + 14 + cw, ty, T.truncate(cmd.title, title_w), th.ink)

                    local sc_x = list_r.x + list_r.w - right_area
                    local rec_str = (capturing and s.capture_seq and #s.capture_seq > 0)
                        and (table.concat(s.capture_seq, " ") .. " [Ret]")
                        or "Press keys… (Ret)"
                    local sc_lbl = capturing and rec_str or ((cmd.shortcut and cmd.shortcut ~= "") and cmd.shortcut or "(unbound)")
                    local sc_w = 140
                    d.rect(sc_x, ry + 3, sc_w, row_h - 6, capturing and th.panel_bg or th.chip_bg, 4)
                    d.text(sc_x + 8, ty, T.truncate(sc_lbl, sc_w - 12), capturing and th.attention or ((cmd.shortcut ~= "") and th.ink or th.dim))

                    local rb = T.button("kb_rb_" .. i, {x = sc_x + sc_w + 6, y = ry + 3, w = 60, h = row_h - 6},
                        capturing and "Save" or "Rebind", {bg = th.hover_bg, fg = th.accent})
                    if rb.clicked then
                        if capturing and s.capture_seq and #s.capture_seq > 0 then
                            local chord = table.concat(s.capture_seq, " ")
                            side2.commands.rebind(cmd.id, chord)
                            s.notice = ("Bound %s → %s"):format(chord, cmd.id)
                            s.capturing_cmd = nil
                            s.capture_seq = nil
                        else
                            s.capturing_cmd = capturing and nil or cmd.id
                            s.capture_seq = {}
                        end
                    end
                    local customized = (cmd.shortcut or "") ~= (cmd.default_shortcut or "")
                    local rst = T.button("kb_rst_" .. i, {x = sc_x + sc_w + 70, y = ry + 3, w = 50, h = row_h - 6},
                        customized and "Reset" or "Clear", {bg = th.hover_bg, fg = th.muted})
                    if rst.clicked then
                        if customized then
                            side2.commands.reset_binding(cmd.id)
                            s.notice = "Reset " .. cmd.title
                        else
                            side2.commands.rebind(cmd.id, "")
                            s.notice = "Unbound " .. cmd.title
                        end
                    end
                end
            end)
        end

        -- Footer note
        local fy = my + mh - lh - 14
        local cfg_path = side2.system and side2.system.config_dir and side2.system.config_dir() or "~/.config/side2"
        d.text(mx + 18, fy, s.notice or ("Saved automatically to " .. T.short_path(cfg_path)), s.notice and th.accent or th.dim)
    end,
}
