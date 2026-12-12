-- Exercise the normal desktop render path against the gate's private daemon.
local app = dofile(os.getenv("SIDE2_ROOT") .. "/lua/ui/init.lua")
local init, draw = app.init, app.draw
local spaces, api = side2.spaces, side2.state
local original_tab, original_space, background, recovery_space, target, resumed, live_tab, live_sid
local frame, attempts = 0, 0

local function current_sid(tab_id)
    for _, tab in ipairs(spaces.state().tabs) do
        if tab.id == tab_id then return tab.nodes[1].session_id end
    end
end

app.init = function(s)
    init(s)
    local ws = spaces.state()
    original_space, original_tab = ws.active_space_id, ws.spaces[1].active_tab_id
    recovery_space = spaces.create("Recovery", "", {}, "")
    local function fixture(title, sid)
        return spaces.tab_create(recovery_space, {title = title, nodes = {{
            kind = "terminal", session_id = sid, keep = {
                enabled = true, cwd = os.getenv("SIDE2_GATE_DIR"), argv = {"/bin/cat"},
            },
        }}})
    end
    target = fixture("Recover on visit", 0)
    background = fixture("Stay dormant", 0)
    live_sid = api.terminal_create("", {"/bin/cat"})
    live_tab = fixture("Live exit", live_sid)
    spaces.tab_select(recovery_space, target)
    spaces.tab_select(original_space, original_tab)
    local create = api.terminal_create
    api.terminal_create = function(...)
        attempts = attempts + 1
        return create(...)
    end
end

app.draw = function(s, w, h, id)
    draw(s, w, h, id)
    frame = frame + 1
    if frame == 1 then
        assert(attempts == 0 and current_sid(target) == 0, "background Space spawned")
        spaces.tab_select(recovery_space, target)
    elseif frame == 2 then
        resumed = current_sid(target)
        assert(resumed > 0 and current_sid(background) == 0 and attempts == 1)
        assert(api.terminal_kill(resumed))
        assert(api.terminal_kill(live_sid))
        spaces.tab_select(original_space, original_tab)
    elseif frame == 3 then
        spaces.tab_select(recovery_space, target)
    elseif frame == 4 then
        assert(current_sid(target) == resumed and attempts == 1, "auto-resumed twice")
        spaces.tab_select(recovery_space, live_tab)
    elseif frame == 5 then
        assert(not spaces.status(live_sid).alive and not spaces.status(resumed).alive)
        assert(current_sid(live_tab) == live_sid and attempts == 1, "hijacked live exit")
        assert(current_sid(background) == 0)
        print("active tab resume, dormant background tabs and deliberate exits verified")
    end
end

return app
