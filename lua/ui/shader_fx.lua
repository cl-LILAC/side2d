local ui = side2.ui
local W, nav, templates = ui.load("pane_windows.lua"), ui.load("navigation.lua"), ui.load("templates.lua")
local M = {presets = {"none", "focus_pulse", "vignette", "crt", "phosphor"}}
local cycle = {none = "vignette", focus_pulse = "vignette", vignette = "crt", crt = "phosphor", phosphor = "none"}
local names = {none = "None", vignette = "Vignette", crt = "CRT", phosphor = "Phosphor"}
local duration = 250

local function preset(s, id)
    local default = (side2._settings or {}).pane_shader_fx
    return (s.pane_shaders and s.pane_shaders[id]) or (cycle[default] and default) or "none"
end

local function focused(s)
    local host = side2.state.info().host or "local"
    local view = s.popouts and s.popouts[s.pane_event_window]
    if view and view.host == host then return host, view.key end
    local _, _, tab = nav.active()
    local i = tab and W.current_leaf(tab)
    return host, i and templates.entity_key(tab.nodes[i])
end

local function pulse_enabled(s, id)
    if s.pane_focus_pulse ~= nil then return s.pane_focus_pulse end
    if side2._settings and side2._settings.pane_focus_pulse then return true end
    return preset(s, id) == "focus_pulse"
end

function M.register(s)
    side2.commands.register("pane.cycle_shader", {title = "Cycle Pane Shader Effect", category = "View",
        chords = {"Space f g"}, run = function()
            local host, key = focused(s)
            if not key then return false end
            local id = host .. ":" .. key
            local effect = cycle[preset(s, id)]
            s.pane_shaders = s.pane_shaders or {}
            s.pane_shaders[id] = effect
            s.pane_shader_notice = "Pane shader: " .. names[effect]
            local version = (s.pane_shader_notice_version or 0) + 1
            s.pane_shader_notice_version = version
            if ui.after then ui.after(1400, function()
                if s.pane_shader_notice_version == version then s.pane_shader_notice = nil end
            end) end
            return true
        end})
    side2.commands.register("view.toggle_focus_pulse", {title = "Toggle Pane Focus Pulse", category = "View",
        run = function()
            local host, key = focused(s)
            s.pane_focus_pulse = not pulse_enabled(s, host .. ":" .. (key or ""))
            s.shader_pulse_start, s.shader_focus = nil, nil
            return true
        end})
end

-- Safe to call on every paint of the focused leaf. A host switch also counts
-- as a focus change when the two daemons happen to use the same entity ID.
function M.on_focus_change(s, key, host)
    local id = key and (host or side2.state.info().host or "local") .. ":" .. key
    if id == s.shader_focus then return end
    s.shader_focus = id
    s.shader_pulse_start = id and pulse_enabled(s, id) and side2.system.now_ms() or nil
end

local function push(d, effect, uniforms)
    -- The renderer shares 32 effect slots between the whole window and all
    -- its leaves. Additional panes still draw normally when they are full.
    local ok, err = pcall(d.push_shader, "shaders/effects/" .. effect .. ".frag", uniforms)
    if not ok and not tostring(err):find("maximum 32 shader scopes", 1, true) then error(err, 0) end
    return ok
end

-- Call within the leaf clip. ShaderPush uses the current clip as its target.
function M.push_pane_shader(s, d, host, key, focused_leaf, accent)
    if not key then return false end
    local id = host .. ":" .. key
    if focused_leaf and id == s.shader_focus and s.shader_pulse_start then
        local elapsed = side2.system.now_ms() - s.shader_pulse_start
        if elapsed >= 0 and elapsed < duration then
            local strength = (1 - elapsed / duration) ^ 2
            accent = accent or 0x94dec3ff
            local pushed = push(d, "focus_glow", {strength,
                math.floor(accent / 0x1000000) % 256 / 255, math.floor(accent / 0x10000) % 256 / 255,
                math.floor(accent / 0x100) % 256 / 255})
            local frame = ui.request_frame or ui.request_animation_frame
            if frame then frame() end
            return pushed
        end
        s.shader_pulse_start = nil
    end
    local effect = preset(s, id)
    if effect == "none" or effect == "focus_pulse" then return false end
    local strength = effect == "vignette" and (tonumber((side2._settings or {}).pane_vignette_strength) or 0.65)
    return push(d, effect, strength and {strength} or nil)
end

function M.pop_pane_shader(d, pushed)
    if pushed then d.pop_shader() end
end

return M
