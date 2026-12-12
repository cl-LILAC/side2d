-- Run from the worktree with SIDE2_NO_USER_CONFIG=1 luajit tests/indicators_and_resume.lua.
local modules, marks, launches, registrations, cleared = {}, {}, {}, {}, {}
local statuses, tabs = {}, {}
local function load_ui(path)
    if not modules[path] then modules[path] = dofile("lua/ui/" .. path) end
    return modules[path]
end
local function record_shape(...) marks[#marks + 1] = {...} end
local function status(sid) return statuses[sid] or {} end
local fail_launch, fail_update, killed
side2 = {
    draw = {circle = record_shape, rect = record_shape},
    ui = {load = load_ui},
    state = {
        terminal_create = function(cwd, argv, select)
            launches[#launches + 1] = {cwd = cwd, argv = argv, select = select}
            if fail_launch then error("launch failed") end
            return 100 + #launches
        end,
        terminal_kill = function(sid) killed = sid end,
        focus = function(kind) assert(kind == "terminal") end,
    },
    spaces = {
        status = status,
        clear_flags = function(sid)
            cleared[#cleared + 1] = sid
            statuses[sid].unread, statuses[sid].attention = false, false
        end,
        tab_update = function(id, spec)
            if fail_update then error("update failed") end
            tabs[id].nodes, tabs[id].active_leaf = spec.nodes, spec.active_leaf
        end,
        register_session = function(...) registrations[#registrations + 1] = {...} end,
    },
    _settings = {},
}
local templates = load_ui("templates.lua")
local T = load_ui("toolkit.lua")
local sidebar, tabbar = load_ui("panes/sidebar.lua"), load_ui("panes/tabbar.lua")
local function leaf(sid, keep) return {kind = "terminal", session_id = sid, keep = keep} end
local function keep(h, id) return {cwd = "/work", harness = h, external_session_id = id} end
local function tab(id, nodes)
    tabs[id] = {id = id, title = "Agent", active_leaf = 1, nodes = nodes}
    return tabs[id]
end
local function counts(c, blocked, working, unread, running)
    assert(c.blocked == blocked and c.working == working and c.unread == unread and c.running == running)
end
local one = tab(1, {leaf(11), leaf(12), leaf(13), leaf(14)})
local two = tab(2, {leaf(12), leaf(15)})
statuses[11] = {alive = true, pending_prompt = true}
statuses[12] = {alive = true, agent_state = "working"}
statuses[13] = {alive = true, unread = true}
statuses[14] = {alive = true, agent_state = "unknown"}
statuses[15] = {alive = true, agent_state = "blocked", attention = true}
local sp = {id = 4, active_tab_id = 1, tab_order = {1, 2}}
local ws = {active_space_id = 4}
local c = tabbar.tab_status(one, status)
counts(c, 1, 1, 1, 4)
counts(sidebar.space_status_from(sp, tabs, statuses), 2, 1, 1, 5)
T.status_pips(0, 0, c)
assert(#marks == 3 and marks[1][5] == T.theme.attention and marks[2][5] == T.theme.running
    and marks[3][4] == T.theme.unread, "all three indicators must be painted")
marks = {}
T.status_pips(0, 0, tabbar.tab_status({nodes = {leaf(14)}}, status))
assert(#marks == 1 and marks[1][4] == T.theme.dim, "plain shell uses a quiet pip")

local function visit(t, summaries, host)
    return templates.visit_tab(host or "local", ws, sp, t, summaries or {})
end
visit(one)
assert(#cleared == 1 and cleared[1] == 13 and statuses[15].attention, "only the visited tab clears")
statuses[13].unread = true
visit(one)
assert(#cleared == 2 and cleared[2] == 13, "visible completion clears on next render")
local recover = tab(3, {leaf(0, keep("codex", "chat")), leaf(0, keep("agy", "second"))})
visit(recover)
sp.active_tab_id, ws.active_space_id = 3, 99
visit(recover)
assert(#launches == 0, "inactive tabs and spaces stay dormant")
ws.active_space_id = 4
side2._settings.auto_resume_tabs = false
visit(recover)
assert(#launches == 0, "setting disables launches")
side2._settings.auto_resume_tabs = true
assert(visit(recover) == 101)
assert(table.concat(launches[1].argv, " ") == "codex resume chat" and launches[1].cwd == "/work")
assert(table.concat(registrations[1], " ") == "101 codex chat /work")
assert(visit(recover) == 102 and table.concat(launches[2].argv, " ") == "agy --resume second")
assert(not launches[2].select and recover.nodes[1].session_id == 101 and recover.active_leaf == 1)
sp.active_tab_id = 1
visit(one)
sp.active_tab_id = 3
visit(recover)
assert(#launches == 2, "exited auto-resumes do not loop on revisit")
local live = tab(4, {leaf(81, keep("claude", "live"))})
visit(recover, {[81] = {alive = true}})
sp.active_tab_id = 4
visit(live)
assert(#launches == 2, "observed background session exited in this client")
statuses[81] = {was_alive = true}
visit(live, {}, "remote")
assert(#launches == 2, "native client saw the session between Lua frames")
statuses[81] = nil
assert(visit(live, {}, "remote") == 103 and table.concat(launches[3].argv, " ") == "claude --resume live")

local failed = tab(5, {leaf(0, {enabled = true, cwd = "/test", argv = {"test-command"}})})
sp.active_tab_id = 5
fail_launch = true
visit(failed)
visit(failed)
assert(#launches == 4 and failed.nodes[1].session_id == 0 and templates.resume_error("local", failed, 1))
fail_launch, fail_update = false, true
templates.resume_leaf("local", failed, 1, true)
assert(killed == 105 and templates.resume_error("local", failed, 1):match("update failed"))
visit(failed)
assert(#launches == 5)
fail_update = false
assert(templates.resume_leaf("local", failed, 1, true) == 106)
assert(failed.nodes[1].session_id == 106 and not templates.resume_error("local", failed, 1))
print("indicators_and_resume: counts, rendering, visits, host isolation, live exits and manual retries verified")
