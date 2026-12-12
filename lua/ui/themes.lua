-- Unified color themes for SIDE2.
--
-- A theme is one table with four sections; every section and key is optional in
-- user themes (missing values come from `extends`, default "slate-cyan"):
--
--   return {
--       name = "my-theme", label = "My Theme", dark = true, extends = "tokyo-night",
--       ui       = { rail_bg = 0x0d1116ff, accent = "#94dec3", ... },   -- keys of T.theme
--       syntax   = { keyword, type, func, string, comment, number, operator, property, constant },
--       terminal = { bg, fg, cursor, selection, ansi = { [1..16] = ANSI 0..15 } },
--       editor   = { bg, fg, cursor, selection, gutter_bg, gutter_separator, gutter_fg, gutter_current },
--   }
--
-- Colors are 0xRRGGBBAA numbers or "#rrggbb" / "#rrggbbaa" strings. User themes
-- live in ~/.config/side2/themes/*.lua (skipped with SIDE2_NO_USER_CONFIG) and
-- are rescanned on every UI reload (Ctrl+Shift+R).
--
-- Applying a theme rewrites T.theme in place (so every pane that cached it
-- repaints) and, when the client exposes it, pushes the syntax/terminal/editor
-- palette to C++ through side2.system.set_theme(flat) where `flat` maps
-- "syntax.keyword", "terminal.ansi.0" ... "editor.gutter_fg" to tints.

local ui = side2.ui
local T = ui.load("toolkit.lua")

local M = {}

-- State shared across UI reloads (ui.load caches are reset on reload).
local S = side2._theme_state or {current = "slate-cyan", user = {}, user_order = {}, errors = {}}
side2._theme_state = S

M.SYNTAX_KEYS = {"keyword", "type", "func", "string", "comment", "number", "operator", "property", "constant"}
M.TERMINAL_KEYS = {"bg", "fg", "cursor", "selection"}
M.EDITOR_KEYS = {"bg", "fg", "cursor", "selection", "gutter_bg", "gutter_separator", "gutter_fg", "gutter_current"}

local function copy(t)
    local o = {}
    for k, v in pairs(t) do o[k] = type(v) == "table" and copy(v) or v end
    return o
end

-- Built-in presets ---------------------------------------------------------

local builtin, order = {}, {}
local function preset(t)
    t.ui.text = t.ui.text or t.ui.ink -- `text` is an alias of `ink`
    builtin[t.name] = t
    order[#order + 1] = t.name
end

-- The exact SIDE2 defaults (toolkit DEFAULT_THEME + client/panes.cpp tints).
preset({
    name = "slate-cyan", label = "Slate Cyan", dark = true,
    ui = copy(T.default_theme),
    syntax = {
        keyword = 0xc792eaff, type = 0x4fd6beff, func = 0x82aaffff, string = 0xc3e88dff,
        comment = 0x697b8cff, number = 0xff9e64ff, operator = 0x89ddffff, property = 0x7dcfffff,
        constant = 0xf7768eff,
    },
    terminal = {
        bg = 0x11161bff, fg = 0xdde4eaff, cursor = 0x91e8c3ff, selection = 0x94dec344,
        ansi = {0x171a20ff, 0xe06c75ff, 0x98c379ff, 0xe5c07bff, 0x61afefff, 0xc678ddff, 0x56b6c2ff, 0xabb2bfff,
                0x667080ff, 0xff858eff, 0xb0db92ff, 0xf8d99aff, 0x86caffff, 0xdc9aefff, 0x7cd8dfff, 0xe6eaf1ff},
    },
    editor = {
        bg = 0x171c22ff, fg = 0xdde4eaff, cursor = 0x89d6baff, selection = 0x39546bff,
        gutter_bg = 0x161c22ff, gutter_separator = 0x26313bff, gutter_fg = 0x56646fff, gutter_current = 0xc8d3dcff,
    },
})

preset({
    name = "tokyo-night", label = "Tokyo Night", dark = true,
    ui = {
        rail_bg = 0x121319ff, sidebar_bg = 0x16161eff, header_bg = 0x191a24ff, editor_bg = 0x1a1b26ff,
        terminal_bg = 0x16161eff, panel_bg = 0x1f2335ff, panel_border = 0x3b4261ff, border_hi = 0x545c7eff,
        hover_bg = 0x292e42ff, active_bg = 0x2e3c64ff, input_bg = 0x121319ff, footer_bg = 0x181923ff,
        divider = 0x24283bff, accent = 0x7aa2f7ff, accent_dim = 0x2b3b66ff, attention = 0xff9e64ff,
        unread = 0x7dcfffff, running = 0x9ece6aff, exited = 0xf7768eff, recoverable = 0xbb9af7ff,
        ink = 0xc0caf5ff, muted = 0x9aa5ceff, dim = 0x565f89ff, shadow = 0x00000099,
        overlay = 0x08090ecc, row_alt = 0x181925ff, selection = 0x283457ff, scrollbar = 0x545c7e88, chip_bg = 0x1f2335ff,
    },
    syntax = {
        keyword = 0xbb9af7ff, type = 0x2ac3deff, func = 0x7aa2f7ff, string = 0x9ece6aff,
        comment = 0x565f89ff, number = 0xff9e64ff, operator = 0x89ddffff, property = 0x73dacaff,
        constant = 0xf7768eff,
    },
    terminal = {
        bg = 0x16161eff, fg = 0xc0caf5ff, cursor = 0xc0caf5ff, selection = 0x7aa2f744,
        ansi = {0x15161eff, 0xf7768eff, 0x9ece6aff, 0xe0af68ff, 0x7aa2f7ff, 0xbb9af7ff, 0x7dcfffff, 0xa9b1d6ff,
                0x414868ff, 0xff899dff, 0x9fe044ff, 0xfaba4aff, 0x8db0ffff, 0xc7a9ffff, 0xa4daffff, 0xc0caf5ff},
    },
    editor = {
        bg = 0x1a1b26ff, fg = 0xc0caf5ff, cursor = 0xc0caf5ff, selection = 0x283457ff,
        gutter_bg = 0x181923ff, gutter_separator = 0x24283bff, gutter_fg = 0x3b4261ff, gutter_current = 0x737aa2ff,
    },
})

preset({
    name = "gruvbox-dark", label = "Gruvbox Dark", dark = true,
    ui = {
        rail_bg = 0x1b1c1dff, sidebar_bg = 0x1d2021ff, header_bg = 0x232526ff, editor_bg = 0x282828ff,
        terminal_bg = 0x1d2021ff, panel_bg = 0x32302fff, panel_border = 0x504945ff, border_hi = 0x665c54ff,
        hover_bg = 0x3c3836ff, active_bg = 0x45403dff, input_bg = 0x1d2021ff, footer_bg = 0x242322ff,
        divider = 0x3c3836ff, accent = 0x8ec07cff, accent_dim = 0x37452fff, attention = 0xfe8019ff,
        unread = 0x83a598ff, running = 0xb8bb26ff, exited = 0xfb4934ff, recoverable = 0xd3869bff,
        ink = 0xebdbb2ff, muted = 0xa89984ff, dim = 0x7c6f64ff, shadow = 0x00000099,
        overlay = 0x0d0e0ecc, row_alt = 0x222526ff, selection = 0x504945ff, scrollbar = 0x7c6f6488, chip_bg = 0x32302fff,
    },
    syntax = {
        keyword = 0xfb4934ff, type = 0xfabd2fff, func = 0x8ec07cff, string = 0xb8bb26ff,
        comment = 0x928374ff, number = 0xd3869bff, operator = 0xfe8019ff, property = 0x83a598ff,
        constant = 0xd3869bff,
    },
    terminal = {
        bg = 0x1d2021ff, fg = 0xebdbb2ff, cursor = 0xebdbb2ff, selection = 0xa8998444,
        ansi = {0x282828ff, 0xcc241dff, 0x98971aff, 0xd79921ff, 0x458588ff, 0xb16286ff, 0x689d6aff, 0xa89984ff,
                0x928374ff, 0xfb4934ff, 0xb8bb26ff, 0xfabd2fff, 0x83a598ff, 0xd3869bff, 0x8ec07cff, 0xebdbb2ff},
    },
    editor = {
        bg = 0x282828ff, fg = 0xebdbb2ff, cursor = 0xfabd2fff, selection = 0x504945ff,
        gutter_bg = 0x242424ff, gutter_separator = 0x3c3836ff, gutter_fg = 0x665c54ff, gutter_current = 0xd5c4a1ff,
    },
})

preset({
    name = "catppuccin-mocha", label = "Catppuccin Mocha", dark = true,
    ui = {
        rail_bg = 0x11111bff, sidebar_bg = 0x181825ff, header_bg = 0x1b1b29ff, editor_bg = 0x1e1e2eff,
        terminal_bg = 0x181825ff, panel_bg = 0x232334ff, panel_border = 0x45475aff, border_hi = 0x585b70ff,
        hover_bg = 0x313244ff, active_bg = 0x3a3c55ff, input_bg = 0x11111bff, footer_bg = 0x181825ff,
        divider = 0x313244ff, accent = 0xcba6f7ff, accent_dim = 0x3f3456ff, attention = 0xfab387ff,
        unread = 0x89b4faff, running = 0xa6e3a1ff, exited = 0xf38ba8ff, recoverable = 0xf5c2e7ff,
        ink = 0xcdd6f4ff, muted = 0xa6adc8ff, dim = 0x6c7086ff, shadow = 0x00000099,
        overlay = 0x0b0b12cc, row_alt = 0x1c1c2bff, selection = 0x45475aff, scrollbar = 0x6c708688, chip_bg = 0x24243aff,
    },
    syntax = {
        keyword = 0xcba6f7ff, type = 0xf9e2afff, func = 0x89b4faff, string = 0xa6e3a1ff,
        comment = 0x6c7086ff, number = 0xfab387ff, operator = 0x89dcebff, property = 0xb4befeff,
        constant = 0xeba0acff,
    },
    terminal = {
        bg = 0x181825ff, fg = 0xcdd6f4ff, cursor = 0xf5e0dcff, selection = 0x9399b244,
        ansi = {0x45475aff, 0xf38ba8ff, 0xa6e3a1ff, 0xf9e2afff, 0x89b4faff, 0xf5c2e7ff, 0x94e2d5ff, 0xbac2deff,
                0x585b70ff, 0xf38ba8ff, 0xa6e3a1ff, 0xf9e2afff, 0x89b4faff, 0xf5c2e7ff, 0x94e2d5ff, 0xa6adc8ff},
    },
    editor = {
        bg = 0x1e1e2eff, fg = 0xcdd6f4ff, cursor = 0xf5e0dcff, selection = 0x45475aff,
        gutter_bg = 0x1b1b2aff, gutter_separator = 0x313244ff, gutter_fg = 0x585b70ff, gutter_current = 0xb4befeff,
    },
})

preset({
    name = "crt-amber", label = "CRT Amber", dark = true,
    ui = {
        rail_bg = 0x0a0704ff, sidebar_bg = 0x0d0a06ff, header_bg = 0x110d07ff, editor_bg = 0x130e08ff,
        terminal_bg = 0x0c0905ff, panel_bg = 0x1a1309ff, panel_border = 0x4a3410ff, border_hi = 0x6b4b14ff,
        hover_bg = 0x241a0cff, active_bg = 0x33240eff, input_bg = 0x0a0704ff, footer_bg = 0x110d07ff,
        divider = 0x2e210dff, accent = 0xffb000ff, accent_dim = 0x4a3305ff, attention = 0xffd36bff,
        unread = 0xffc94dff, running = 0xffcc55ff, exited = 0xff6a3dff, recoverable = 0xd99a5bff,
        ink = 0xffb547ff, muted = 0xb07a1eff, dim = 0x7a5414ff, shadow = 0x000000aa,
        overlay = 0x050302cc, row_alt = 0x100c07ff, selection = 0x5a3e0cff, scrollbar = 0x8a5f0088, chip_bg = 0x1a1309ff,
    },
    syntax = {
        keyword = 0xffd27aff, type = 0xffc24dff, func = 0xffe3a3ff, string = 0xe8a33aff,
        comment = 0x7a5a28ff, number = 0xffa040ff, operator = 0xd98e1fff, property = 0xf0b866ff,
        constant = 0xff9a3cff,
    },
    terminal = {
        bg = 0x0c0905ff, fg = 0xffb547ff, cursor = 0xffb000ff, selection = 0xffb00040,
        ansi = {0x1a1209ff, 0xff6a2aff, 0xd6b84aff, 0xffc23dff, 0xb98a4aff, 0xe08a5aff, 0xe6b870ff, 0xffb547ff,
                0x6b4b1aff, 0xff8a4dff, 0xe8cc66ff, 0xffd66bff, 0xd4a466ff, 0xf0a47aff, 0xf5cf8fff, 0xffe0a3ff},
    },
    editor = {
        bg = 0x130e08ff, fg = 0xffb547ff, cursor = 0xffb000ff, selection = 0x5a3e0cff,
        gutter_bg = 0x100b06ff, gutter_separator = 0x2e210dff, gutter_fg = 0x6b4b14ff, gutter_current = 0xffb000ff,
    },
})

preset({
    name = "paper-light", label = "Paper Light", dark = false,
    ui = {
        rail_bg = 0xebe5d8ff, sidebar_bg = 0xf1ece1ff, header_bg = 0xf4f0e6ff, editor_bg = 0xfbf8f1ff,
        terminal_bg = 0xf7f3eaff, panel_bg = 0xfdfbf6ff, panel_border = 0xd5ccbaff, border_hi = 0xbfb39dff,
        hover_bg = 0xe8e1d2ff, active_bg = 0xd9e8e2ff, input_bg = 0xffffffff, footer_bg = 0xeee8dcff,
        divider = 0xe0d8c8ff, accent = 0x16806eff, accent_dim = 0xcfe6dfff, attention = 0xc2640cff,
        unread = 0x1f6fbfff, running = 0x2e8b46ff, exited = 0xc0392bff, recoverable = 0x8a4fc7ff,
        ink = 0x26231fff, muted = 0x6b645aff, dim = 0x9c9486ff, shadow = 0x0000002e,
        overlay = 0x1e1a1466, row_alt = 0xf3eee4ff, selection = 0xbfdcf5ff, scrollbar = 0x9c948688, chip_bg = 0xefe9dcff,
    },
    syntax = {
        keyword = 0x8a3fb8ff, type = 0x0f7b8aff, func = 0x2861c9ff, string = 0x3f7d1fff,
        comment = 0x9a9284ff, number = 0xb5530aff, operator = 0x4d5b6aff, property = 0x1f6f9fff,
        constant = 0xc0392bff,
    },
    terminal = {
        bg = 0xf7f3eaff, fg = 0x2b2925ff, cursor = 0x16806eff, selection = 0x2861c933,
        ansi = {0x3b3a36ff, 0xc0392bff, 0x3f7d1fff, 0xa86b00ff, 0x2861c9ff, 0x8a3fb8ff, 0x0f7b8aff, 0xe3ddd0ff,
                0x7a756bff, 0xe0533fff, 0x5a9a35ff, 0xc48a12ff, 0x4a85e0ff, 0xa965d4ff, 0x2a9cabff, 0xf6f2e9ff},
    },
    editor = {
        bg = 0xfbf8f1ff, fg = 0x26231fff, cursor = 0x16806eff, selection = 0xbfdcf5ff,
        gutter_bg = 0xf3eee4ff, gutter_separator = 0xe0d8c8ff, gutter_fg = 0xb0a898ff, gutter_current = 0x3d3830ff,
    },
})

M.builtin = builtin
M.builtin_order = order

-- Normalization ----------------------------------------------------------------

-- 0xRRGGBBAA number, "#rgb", "#rrggbb" or "#rrggbbaa" -> tint (nil if invalid).
function M.color(v)
    if type(v) == "number" then
        if v >= 0 and v <= 0xffffffff then return math.floor(v) end
        return nil
    end
    if type(v) ~= "string" then return nil end
    local hex = v:match("^%s*#?(%x+)%s*$")
    if not hex then return nil end
    if #hex == 3 then hex = hex:gsub(".", "%0%0") end
    if #hex == 6 then hex = hex .. "ff" end
    if #hex ~= 8 then return nil end
    return tonumber(hex, 16)
end

local function merge_section(dst, src, problems, where)
    for k, v in pairs(src or {}) do
        if k ~= "ansi" then
            local c = M.color(v)
            if c then dst[k] = c
            elseif problems then problems[#problems + 1] = ("%s.%s: bad color %s"):format(where, tostring(k), tostring(v)) end
        end
    end
end

-- Resolve `t` (possibly partial, possibly `extends` another theme) into a full
-- theme. Returns theme, problems (list of strings for invalid colors).
function M.resolve(t, seen)
    seen = seen or {}
    local problems = {}
    local base_name = t.extends or "slate-cyan"
    local base
    if base_name == t.name or seen[base_name] then
        -- Self-extension means "tweak the built-in of the same name"; a cycle
        -- between user themes falls back to that built-in (or slate-cyan).
        base = builtin[base_name]
        if not base then problems[#problems + 1] = "extends cycle at " .. tostring(base_name) end
    else
        local parent = M._get(base_name, seen)
        if parent then base = parent
        else problems[#problems + 1] = "extends unknown theme " .. tostring(base_name) end
    end
    local out = copy(base or builtin["slate-cyan"])
    out.name, out.label, out.extends = t.name, t.label or t.name, t.extends
    if t.dark ~= nil then out.dark = t.dark end
    merge_section(out.ui, t.ui, problems, "ui")
    merge_section(out.syntax, t.syntax, problems, "syntax")
    merge_section(out.editor, t.editor, problems, "editor")
    merge_section(out.terminal, t.terminal, problems, "terminal")
    if t.terminal and type(t.terminal.ansi) == "table" then
        for i = 1, 16 do
            local v = t.terminal.ansi[i]
            if v ~= nil then
                local c = M.color(v)
                if c then out.terminal.ansi[i] = c
                else problems[#problems + 1] = ("terminal.ansi[%d]: bad color %s"):format(i, tostring(v)) end
            end
        end
    end
    if t.ui and t.ui.ink and not t.ui.text then out.ui.text = out.ui.ink end
    -- A theme that only restyles the chrome keeps editor/terminal backdrops in step.
    if t.ui and t.ui.editor_bg and not (t.editor and t.editor.bg) then out.editor.bg = out.ui.editor_bg end
    if t.ui and t.ui.terminal_bg and not (t.terminal and t.terminal.bg) then out.terminal.bg = out.ui.terminal_bg end
    return out, problems
end

-- Flat payload for side2.system.set_theme (see client/theme.hpp theme_assign).
function M.payload(theme)
    local flat = {name = theme.name, dark = theme.dark and true or false}
    for _, k in ipairs(M.SYNTAX_KEYS) do flat["syntax." .. k] = theme.syntax[k] end
    for _, k in ipairs(M.TERMINAL_KEYS) do flat["terminal." .. k] = theme.terminal[k] end
    for i = 1, 16 do flat["terminal.ansi." .. (i - 1)] = theme.terminal.ansi[i] end
    for _, k in ipairs(M.EDITOR_KEYS) do flat["editor." .. k] = theme.editor[k] end
    return flat
end

-- Discovery --------------------------------------------------------------------

local function user_dir()
    if S.dir_override then return S.dir_override end
    if os.getenv("SIDE2_NO_USER_CONFIG") then return nil end
    local base = side2.system and side2.system.config_dir and side2.system.config_dir()
    if not base or base == "" then
        local xdg = os.getenv("XDG_CONFIG_HOME")
        local home = os.getenv("HOME")
        base = (xdg and xdg ~= "") and (xdg .. "/side2") or (home and (home .. "/.config/side2"))
    end
    return base and (base .. "/themes") or nil
end

local function list_lua(dir)
    local out = {}
    if side2.fs and side2.fs.list then
        for _, e in ipairs(side2.fs.list(dir) or {}) do
            if not e.is_dir and e.name:match("%.lua$") then out[#out + 1] = {name = e.name, path = e.path} end
        end
    end
    table.sort(out, function(a, b) return a.name < b.name end)
    return out
end

-- Load one user theme file. Returns raw table or nil, err.
local function load_file(path)
    local file, err = io.open(path, "rb")
    if not file then return nil, err end
    local src = file:read("*a")
    file:close()
    return ui.load("config_sync.lua").load_table(src, "@" .. path)
end

-- Rescan the user theme directory. Returns number of themes loaded.
function M.rescan()
    S.user, S.user_order, S.errors = {}, {}, {}
    local dir = user_dir()
    if not dir then return 0 end
    for _, f in ipairs(list_lua(dir)) do
        local raw, err = load_file(f.path)
        if raw then
            raw.name = type(raw.name) == "string" and raw.name ~= "" and raw.name or f.name:gsub("%.lua$", "")
            raw.label = raw.label or raw.name
            raw._path = f.path
            if not S.user[raw.name] then S.user_order[#S.user_order + 1] = raw.name end
            S.user[raw.name] = raw
        else
            S.errors[#S.errors + 1] = {path = f.path, error = err}
        end
    end
    return #S.user_order
end

-- Directory used for user themes (nil with SIDE2_NO_USER_CONFIG).
M.user_dir = user_dir
-- Test hook: point discovery at another directory (nil to restore).
function M.set_user_dir(dir) S.dir_override = dir end

function M.errors() return S.errors end

-- Resolved theme by name (user themes shadow built-ins of the same name).
function M._get(name, seen)
    local raw = S.user[name]
    if raw and not (seen and seen[name]) then
        seen = seen or {}
        seen[name] = true
        local t, problems = M.resolve(raw, seen)
        t.source, t.path, t.problems = "user", raw._path, problems
        return t
    end
    local b = builtin[name]
    if b then
        local t = copy(b)
        t.source = "builtin"
        return t
    end
    return nil
end
function M.get(name) return M._get(name, nil) end

-- Ordered list of {name, label, source, dark, theme} for pickers.
function M.list()
    local out, seen = {}, {}
    for _, n in ipairs(order) do
        local t = M.get(n)
        out[#out + 1] = {name = n, label = t.label, source = t.source, dark = t.dark, theme = t}
        seen[n] = true
    end
    for _, n in ipairs(S.user_order) do
        if not seen[n] then
            local t = M.get(n)
            out[#out + 1] = {name = n, label = t.label, source = "user", dark = t.dark, theme = t}
        end
    end
    return out
end

function M.current() return S.current end
function M.active() return S.active end

-- Apply ------------------------------------------------------------------------

-- Apply a theme by name (or a theme table). opts.persist saves settings.lua.
-- Returns the resolved theme, or nil, err.
function M.apply(name_or_theme, opts)
    opts = opts or {}
    local theme
    if type(name_or_theme) == "table" then
        theme = M.resolve(name_or_theme)
    else
        theme = M.get(name_or_theme)
        if not theme then return nil, "unknown theme " .. tostring(name_or_theme) end
    end
    T.set_theme_colors(theme.ui)
    S.current, S.active = theme.name, theme
    S.pushed = false
    if side2.system and side2.system.set_theme then
        local ok, err = pcall(side2.system.set_theme, M.payload(theme))
        S.pushed = ok
        if not ok then S.push_error = tostring(err) end
    end
    if opts.persist then
        local ok, settings = pcall(ui.load, "panes/settings.lua")
        if ok and settings and settings.save_settings then pcall(settings.save_settings) end
    end
    if ui.after then pcall(ui.after, 1, function() end) end -- timers invalidate windows: redraw
    return theme
end

-- Re-read user themes and re-apply the current one (Ctrl+Shift+R).
function M.reload()
    M.rescan()
    if not M.apply(S.current) then M.apply("slate-cyan") end
end

-- Cycle through all themes (dir = 1 or -1). Persists the choice.
function M.cycle(dir)
    local items = M.list()
    if #items == 0 then return nil end
    local idx = 1
    for i, it in ipairs(items) do if it.name == S.current then idx = i end end
    idx = (idx - 1 + (dir or 1)) % #items + 1
    return M.apply(items[idx].name, {persist = true})
end

-- Commands -----------------------------------------------------------------------

local function notify(msg)
    local km = ui.state and ui.state("keymap")
    if km then km.message = msg end
end

function M.register_commands(C)
    C = C or side2.commands
    if not C or not C.register then return end
    C.register("theme.cycle", {
        title = "Cycle Color Theme", category = "Appearance",
        run = function()
            local t = M.cycle(1)
            if t then notify("Theme: " .. t.label) end
        end,
    })
    C.register("theme.cycle_back", {
        title = "Cycle Color Theme (Previous)", category = "Appearance",
        run = function()
            local t = M.cycle(-1)
            if t then notify("Theme: " .. t.label) end
        end,
    })
    -- theme.select: with a name (commands.run("theme.select", "tokyo-night") or
    -- {theme = "..."}) applies it; without, opens Settings on the theme picker.
    C.register("theme.select", {
        title = "Select Color Theme…", category = "Appearance",
        run = function(ctx)
            local name = type(ctx) == "string" and ctx or (type(ctx) == "table" and ctx.theme)
            if name then
                local t, err = M.apply(name, {persist = true})
                notify(t and ("Theme: " .. t.label) or err)
                return t ~= nil
            end
            local st = ui.state and ui.state("settings")
            if st then
                local mod = ui.load("panes/settings.lua")
                if not st.open then mod.toggle(st, "fonts") else st.tab = "fonts" end
                st.notice = "Click a theme to apply it (saved to settings.lua)"
            end
        end,
    })
    for _, it in ipairs(M.list()) do
        local name = it.name
        C.register("theme.use." .. name, {
            title = "Theme: " .. it.label .. (it.source == "user" and " (user)" or ""),
            category = "Appearance",
            run = function()
                local t, err = M.apply(name, {persist = true})
                notify(t and ("Theme: " .. t.label) or err)
            end,
        })
    end
end

return M
