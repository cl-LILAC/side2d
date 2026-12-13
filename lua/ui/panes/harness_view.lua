-- Polished chat view for native agent harnesses (Claude Code, Codex, Antigravity).
--
-- Renders a transcript-backed conversation over a harness terminal leaf instead
-- of the raw PTY. The agent keeps running in its terminal; this view only reads
-- the transcript the CLI writes (lua/ui/harness_transcript.lua) and types into
-- the PTY when you submit from the composer. Alt+V (harness.toggle_view, chords
-- `Space f v` / `Alt+Space v`) or the Chat / Terminal pill switch views.
--
-- Integration (lua/ui/init.lua, terminal branch of draw_split_tree):
--
--     local HV = ui.load("panes/harness_view.lua")
--     if HV.is_active(sid, node, summaries[sid]) then
--         HV.draw_leaf(s, d, r, sid, node, summaries[sid], info)   -- chat view, returns true
--     else
--         d.terminal(...); ui.mount("terminal_links_" .. node_idx, ...)
--         HV.draw_leaf(s, d, r, sid, node, summaries[sid], info)   -- "Chat" pill, returns false
--     end
--
-- and once at startup / reload: HV.register(s). M.on_event(s, ev) is an optional
-- root-level hook (Alt+V fallback when no command registry exists).
--
-- Remote hosts and shell-launched agents: when the daemon offers
-- side2.state.transcript_find / transcript_tail, transcripts are located and
-- streamed through it (local or over SSH), so the view works on remote hosts
-- too; agents typed into a plain shell are recognized from agent status /
-- title cues or found on demand when you press Alt+V. The toggle never does
-- nothing silently: undetected panes get an inline notice with an agent picker.
--
-- This file is both a helper module (ui.load) and the mounted pane (ui.mount):
-- mounted pane states carry `_hv = true`, and everything shared lives in
-- side2._harness_ui so both instances (and reloads) see the same views.

local d = side2.draw
local ui = side2.ui
local T = ui.load("toolkit.lua")
local HT = ui.load("harness_transcript.lua")

local M = {}

local SELF_PATH = (SIDE2_UI_DIR or "lua/ui") .. "/panes/harness_view.lua"
local POLL_MS = 300          -- local transcript polls
local REMOTE_IDLE_MS = 350   -- daemon (transcript_tail) polls while the agent is idle
local REMOTE_BUSY_MS = 150   -- ... while it is working or catching up
local PUSH_FALLBACK_MS = 5000 -- slow safety fallback / re-watch check when push-watched
local RERESOLVE_S = 5
local REMOTE_RERESOLVE_S = 10

local shared = side2._harness_ui or {}
side2._harness_ui = shared
shared.views = shared.views or {}       -- sid -> {mode = "chat" | "raw"}
shared.readers = shared.readers or {}   -- sid -> {key, harness, path, how, reader, tried}
shared.watched = shared.watched or {}   -- "host\0path" -> refcount of active push watches
shared.overrides = shared.overrides or {} -- sid -> transcript path (tests / manual)
shared.seen = shared.seen or {}         -- sids drawn since the last poll tick
shared.pill_rects = shared.pill_rects or {} -- sid -> raw-mode Chat/Terminal pill rect
shared.nodes = shared.nodes or {}       -- sid -> last drawn leaf node (toggle fallback)
shared.picked = shared.picked or {}     -- sid -> harness chosen in the inline picker
shared.found = shared.found or {}       -- sid -> last transcript_find result
shared.forced = shared.forced or {}     -- sid -> chat requested on an undetected pane
shared.titles = shared.titles or {}     -- sid -> tab title (cached once a second)
shared.img_cache = shared.img_cache or {} -- "host\0key" -> {status="ok"|"error", id, w, h, err, resolved_path}
shared.img_cache_order = shared.img_cache_order or {}
shared.clock = shared.clock or 0        -- virtual ms clock advanced by the poll loop
shared.gen = (shared.gen or 0) + 1      -- poll loops from older module loads stop
local GEN = shared.gen
shared.loop = false

---------------------------------------------------------------------------
-- small helpers
---------------------------------------------------------------------------
local function settings() return side2._settings or {} end

local function draw_chat_text(x, y, s, c, bold, italic)
    if d.chat_text then
        return d.chat_text(x, y, s, c, bold, italic)
    end
    return d.text(x, y, s, c, bold)
end

local function measure_chat(s, bold, italic)
    if d.measure_chat then
        return d.measure_chat(s, bold, italic)
    end
    return d.measure_text(s)
end

local function chat_prefs()
    local s = settings()
    local density = s.chat_density
    if density ~= "compact" and density ~= "comfortable" and density ~= "spacious" then
        density = "comfortable"
    end
    local max_w_key = s.chat_max_width
    if max_w_key ~= "narrow" and max_w_key ~= "medium" and max_w_key ~= "wide" and max_w_key ~= "full" then
        max_w_key = "medium"
    end
    local style = s.chat_style
    if style ~= "bubbles" and style ~= "cards" and style ~= "flat" then
        style = "bubbles"
    end
    local thinking_mode = s.chat_thinking_mode
    if thinking_mode ~= "collapsed" and thinking_mode ~= "expanded" and thinking_mode ~= "hidden" then
        thinking_mode = "collapsed"
    end
    local tool_mode = s.chat_tool_mode
    if tool_mode ~= "collapsed" and tool_mode ~= "expanded" and tool_mode ~= "compact" then
        tool_mode = "collapsed"
    end
    local image_paths = s.chat_image_paths
    if image_paths ~= "off" and image_paths ~= "local" and image_paths ~= "all" then
        image_paths = "all"
    end
    local img_max_h = tonumber(s.chat_image_max_height)
    if not img_max_h or img_max_h < 48 then img_max_h = 240 end
    local code_max = tonumber(s.chat_code_max_lines)
    if code_max == nil then code_max = 24 end
    code_max = math.max(0, math.floor(code_max))
    return {
        density = density,
        dscale = density == "compact" and 0.72 or (density == "spacious" and 1.35 or 1.0),
        max_width_key = max_w_key,
        max_width = max_w_key == "narrow" and 680 or (max_w_key == "medium" and 860 or (max_w_key == "wide" and 1120 or nil)),
        style = style,
        show_timestamps = s.chat_show_timestamps == true,
        thinking_mode = thinking_mode,
        tool_mode = tool_mode,
        inline_images = s.chat_inline_images ~= false,
        image_paths = image_paths,
        image_max_height = img_max_h,
        code_max_lines = code_max,
    }
end
M._chat_prefs = chat_prefs

local function prefs_cache_key(p)
    return table.concat({
        p.density, p.max_width_key, p.style,
        p.show_timestamps and "1" or "0",
        p.thinking_mode, p.tool_mode,
        p.inline_images and "1" or "0",
        p.image_paths, tostring(p.image_max_height), tostring(p.code_max_lines),
    }, "|")
end

local function dpx(base, ctx)
    local sc = (ctx and ctx.dscale) or 1.0
    if sc == 1.0 then return base end
    return math.max(1, math.floor(base * sc + 0.5))
end

local function is_expanded(st, uid, default_open)
    local v = st.expanded and st.expanded[uid]
    if v ~= nil then return v end
    return default_open and true or false
end

function M.clear_image_cache()
    shared.img_cache = {}
    shared.img_cache_order = {}
end

local function after(ms, fn)
    local a = (ui and ui.after) or (side2.system and side2.system.after)
    if a then a(ms, fn) else fn() end
end

local function now() return os.time() end

local function with_alpha(c, a)
    return math.floor(c / 256) * 256 + a
end

local function mix_color(a, b, t)
    local ar = math.floor(a / 16777216) % 256
    local ag = math.floor(a / 65536) % 256
    local ab = math.floor(a / 256) % 256
    local aa = a % 256
    local br = math.floor(b / 16777216) % 256
    local bg = math.floor(b / 65536) % 256
    local bb = math.floor(b / 256) % 256
    local r = math.floor(ar + (br - ar) * t + 0.5)
    local g = math.floor(ag + (bg - ag) * t + 0.5)
    local bl = math.floor(ab + (bb - ab) * t + 0.5)
    return r * 16777216 + g * 65536 + bl * 256 + aa
end

local function color(c)
    if type(c) == "string" then
        local th = T.theme
        if th[c] then return th[c] end
        if c == "italic_ink" then return mix_color(th.ink, th.accent, 0.28) end
        if c == "code_bg" then return th.chip_bg or th.input_bg or th.panel_bg end
        if c == "code_hdr" then return th.header_bg or th.panel_bg end
        if c == "quote_bg" then return with_alpha(th.panel_bg or th.input_bg, 0xaa) end
        if c == "table_stripe" then return with_alpha(th.panel_bg or th.input_bg, 0x77) end
        if c == "code_kw" then return th.accent end
        if c == "code_str" then return th.running or th.accent end
        if c == "code_num" then return th.attention or th.accent end
        if c == "code_comment" then return th.dim or th.muted end
        return th.ink
    end
    return c
end

local function api_info()
    local ok, info = pcall(function() return side2.state.info() end)
    return ok and info or {}
end

local function status_of(sid)
    if side2.spaces and side2.spaces.status then
        local ok, st = pcall(side2.spaces.status, sid)
        if ok and type(st) == "table" then return st end
    end
    return {}
end

local function send_fn()
    if side2.spaces and side2.spaces.send then return side2.spaces.send end
    if side2.terminal and side2.terminal.send then return side2.terminal.send end
end

local function clipboard_get()
    local fns = {
        side2.editor and side2.editor.clipboard_get,
        side2.clipboard and side2.clipboard.get,
    }
    for _, fn in pairs(fns) do
        if type(fn) == "function" then
            local ok, v = pcall(fn)
            if ok and type(v) == "string" then return v end
        end
    end
    return ""
end

local function state_fn(name)
    local st = side2.state
    local f = st and st[name]
    return type(f) == "function" and f or nil
end

local function has_remote_tail() return state_fn("transcript_tail") ~= nil end
local function has_transcript_push()
    return state_fn("transcript_watch") ~= nil and state_fn("transcript_drain") ~= nil
end

-- Status line feedback (keymap bar) + remembered for tests.
local function notify(msg)
    shared.last_notice = msg
    local km = ui.state and ui.state("keymap")
    if km then km.message = msg end
end
M.notify = notify

local function clipboard_set(text)
    if side2.clipboard and side2.clipboard.set then pcall(side2.clipboard.set, text) end
end

local function harness_color(h)
    if h == "claude" then return T.theme.attention
    elseif h == "codex" then return T.theme.unread
    elseif h == "agy" then return T.theme.recoverable end
    return T.theme.accent
end

local function short_id(id)
    if type(id) ~= "string" or id == "" then return "" end
    return #id > 8 and id:sub(1, 8) or id
end

---------------------------------------------------------------------------
-- view state / offer rules
---------------------------------------------------------------------------
local function host_name()
    local h = api_info().host
    return (type(h) == "string" and h ~= "") and h or "local"
end

local function view(sid, host)
    host = host or host_name()
    local key = host == "local" and sid or (host .. ":" .. sid)
    local v = shared.views[key]
    if not v then
        v = {mode = settings().harness_ui_default and "chat" or "raw"}
        shared.views[key] = v
    end
    return v
end

local function is_remote() return host_name() ~= "local" end
M.is_remote = is_remote

-- Tab titles by session id, refreshed at most once a second.
local function tab_title(sid)
    if not sid then return nil end
    local t = os.time()
    if shared.titles_at ~= t then
        shared.titles_at = t
        local titles = {}
        local ok, ws = pcall(function() return side2.spaces.state() end)
        if ok and type(ws) == "table" then
            for _, tab in ipairs(ws.tabs or {}) do
                for _, n in ipairs(tab.nodes or {}) do
                    if n.session_id and n.session_id ~= 0 and not titles[n.session_id] then
                        titles[n.session_id] = tab.title
                    end
                end
            end
        end
        shared.titles = titles
    end
    return shared.titles[sid]
end

local function term_title(sid)
    local f = side2.terminal and side2.terminal.title
    if type(f) ~= "function" or not sid then return nil end
    local ok, t = pcall(f, sid)
    return ok and type(t) == "string" and t or nil
end

-- Harness without the transcript_find fallback (stable cache key).
local function detect(node, summary, status, sid)
    sid = sid or (type(node) == "table" and node.session_id) or nil
    if sid and shared.picked[sid] then return shared.picked[sid] end
    local h = HT.detect_harness(node, summary)
    if h then return h end
    status = status or {}
    h = HT.canonical(status.agent_harness) or HT.canonical(status.harness)
    if h then return h end
    -- shell-launched agents: status detail / source and titles
    return HT.harness_from_text(status.agent_detail, status.detail, status.agent_source, status.source)
        or HT.harness_from_title(type(node) == "table" and node.title or nil, tab_title(sid), term_title(sid))
end

-- node.keep → picker choice → agent status → status / title cues → last
-- transcript_find result.
function M.harness_of(node, summary, status, sid)
    sid = sid or (type(node) == "table" and node.session_id) or nil
    local h = detect(node, summary, status, sid)
    if h then return h end
    local f = sid and shared.found[sid]
    return f and f.harness or nil
end

-- A live, plain terminal leaf (not an editor, tool pane or dead session).
local function eligible(node, summary)
    if type(node) ~= "table" or node.is_split or node.kind == "editor" then return false end
    if node.pane_name and node.pane_name ~= "" then return false end
    if summary and summary.alive == false then return false end
    return true
end

function M.should_offer(node, summary)
    if not eligible(node, summary) then return false end
    -- remote transcripts are only reachable through the daemon's transcript_tail
    if is_remote() and not has_remote_tail() then return false end
    local sid = node.session_id
    local st = (sid and sid ~= 0) and status_of(sid) or {}
    return M.harness_of(node, summary, st, sid) ~= nil
end

function M.is_active(sid, node, summary)
    if view(sid).mode ~= "chat" or not eligible(node, summary) then return false end
    return shared.forced[sid] == true or M.should_offer(node, summary)
end

local unwatch_rs -- forward declared for mode/picker/override cleanup

-- Inline picker / manual choice.
function M.pick(sid, harness)
    harness = HT.canonical(harness)
    shared.picked[sid] = harness
    if unwatch_rs then unwatch_rs(shared.readers[sid]) end
    shared.readers[sid] = nil
    if harness then
        shared.forced[sid] = nil
        view(sid).mode = "chat"
    end
    return harness
end

function M.set_mode(sid, mode)
    local next_mode = mode == "chat" and "chat" or "raw"
    view(sid).mode = next_mode
    if next_mode ~= "chat" and unwatch_rs then unwatch_rs(shared.readers[sid]) end
    return next_mode
end

function M.mode(sid) return view(sid).mode end

function M.toggle(sid)
    local v = view(sid)
    v.mode = v.mode == "chat" and "raw" or "chat"
    if v.mode ~= "chat" and unwatch_rs then unwatch_rs(shared.readers[sid]) end
    return v.mode
end

-- Test / manual hooks.
function M.set_override(sid, path)
    if unwatch_rs then unwatch_rs(shared.readers[sid]) end
    shared.overrides[sid] = path
    shared.readers[sid] = nil
end
function M.set_home(path)
    if unwatch_rs then
        for _, rs in pairs(shared.readers) do unwatch_rs(rs) end
    end
    shared.home = path
    shared.readers = {}
end
M.shared = shared

---------------------------------------------------------------------------
-- transcript readers
---------------------------------------------------------------------------
local function ext_session_id(node, summary, status)
    local keep = node and node.keep or {}
    for _, v in ipairs({keep.external_session_id, summary and summary.external_session_id,
        status.external_session_id, status.agent_external_session_id}) do
        if type(v) == "string" and v ~= "" then return v end
    end
    return ""
end

local function leaf_cwd(node, summary, remote)
    local keep = node and node.keep or {}
    if type(keep.cwd) == "string" and keep.cwd ~= "" then return keep.cwd end
    if summary and type(summary.cwd) == "string" and summary.cwd ~= "" then return summary.cwd end
    local ok, ws = pcall(function() return side2.spaces.state() end)
    if ok and ws then
        for _, sp in ipairs(ws.spaces or {}) do
            if sp.id == ws.active_space_id and sp.cwd and sp.cwd ~= "" then return sp.cwd end
        end
    end
    if remote then return "" end
    return (ui.cwd and ui.cwd()) or ""
end

-- side2.state.transcript_find(sid, harness, cwd, ext_id), remembered per sid.
local function find_transcript(sid, h, cwd, ext)
    local find = state_fn("transcript_find")
    if not find then return nil end
    local ok, res = pcall(find, sid, h or "", cwd or "", ext or "")
    if not ok or type(res) ~= "table" or type(res.path) ~= "string" or res.path == "" then return nil end
    local f = {
        path = res.path, harness = HT.canonical(res.harness) or HT.canonical(h),
        external_session_id = type(res.external_session_id) == "string" and res.external_session_id or "",
    }
    shared.found[sid] = f
    return f
end
M._find_transcript = find_transcript

local function remote_reader(h, path)
    return HT.new_reader(h, path, {
        transport = HT.remote_transport(state_fn("transcript_tail")),
        poll_bytes = HT.REMOTE_POLL_BYTES, remote = true,
    })
end

-- Feed a daemon-pushed TranscriptUpdate into an existing reader.
-- Returns (changed, needs_resync).
local function apply_push_update(reader, upd)
    if not reader or type(upd) ~= "table" then return false, false end
    reader.changed = false
    reader.missing = false
    local data = type(upd.data) == "string" and upd.data or ""
    local size = tonumber(upd.file_size) or 0
    local nexto = tonumber(upd.next_offset) or (reader.offset + #data)
    local start = nexto - #data
    if upd.truncated or size < reader.offset or start < reader.offset then
        reader:reset()
        reader.changed = true
        if start == 0 and size <= HT.BACKFILL_BYTES then
            reader.sized = true
            reader.offset = nexto
            reader.size = size
            reader.pending_bytes = math.max(0, size - nexto)
            reader.bytes_read = reader.bytes_read + #data
            if #data > 0 then reader:feed(data) end
        else
            reader.size = size
            reader.pending_bytes = size
            if reader.changed then reader.rev = reader.rev + 1 end
            return true, true
        end
    else
        reader.sized = true
        if start > reader.offset then
            reader.partial, reader.skip_partial, reader.truncated_head = "", true, true
        end
        reader.offset = nexto
        reader.size = size
        reader.pending_bytes = math.max(0, size - nexto)
        reader.bytes_read = reader.bytes_read + #data
        if #data > 0 then reader:feed(data) end
    end
    if reader.changed then reader.rev = reader.rev + 1 end
    return reader.changed, false
end

unwatch_rs = function(rs)
    if not rs or not rs.watched or not rs.watch_path then return end
    local wpath, whost = rs.watch_path, rs.watch_host
    rs.watched, rs.watch_path, rs.watch_host = false, nil, nil
    local key = (whost or "") .. "\0" .. wpath
    local n = (shared.watched[key] or 1) - 1
    if n <= 0 then
        shared.watched[key] = nil
        local unwatch_fn = state_fn("transcript_unwatch")
        if unwatch_fn and whost == host_name() then
            pcall(unwatch_fn, wpath)
        end
    else
        shared.watched[key] = n
    end
end

local function try_watch(rs, force)
    if not rs or not rs.reader or not rs.path or rs.reader.missing then return false end
    if not has_transcript_push() then return false end
    if not rs.reader.remote and rs.how == "override" then return false end
    local cur_host = host_name()
    if rs.watched and not force and rs.watch_host == cur_host and rs.watch_path == rs.path then
        return true
    end
    local watch_fn = state_fn("transcript_watch")
    local ok, res = pcall(watch_fn, rs.path, rs.reader.offset, HT.REMOTE_POLL_BYTES)
    rs.watch_tried_at = now()
    if not ok or type(res) ~= "table" then
        if rs.watched then unwatch_rs(rs) end
        return false
    end
    if rs.watched and (rs.watch_host ~= cur_host or rs.watch_path ~= rs.path) then
        unwatch_rs(rs)
    end
    if not rs.watched then
        local key = cur_host .. "\0" .. rs.path
        shared.watched[key] = (shared.watched[key] or 0) + 1
        rs.watched = true
        rs.watch_host = cur_host
        rs.watch_path = rs.path
    end
    local _, needs_resync = apply_push_update(rs.reader, res)
    if needs_resync then
        rs.reader:poll()
        pcall(watch_fn, rs.path, rs.reader.offset, HT.REMOTE_POLL_BYTES)
    end
    return true
end

local function drain_pushes()
    local drain = state_fn("transcript_drain")
    if not drain then return 0 end
    local ok, updates = pcall(drain)
    if not ok or type(updates) ~= "table" or #updates == 0 then return 0 end
    local cur_host = host_name()
    for _, upd in ipairs(updates) do
        if type(upd) == "table" and type(upd.path) == "string" then
            for _, rs in pairs(shared.readers) do
                if rs.reader and rs.path == upd.path
                    and (not rs.watch_host or rs.watch_host == cur_host) then
                    local _, needs_resync = apply_push_update(rs.reader, upd)
                    if needs_resync then
                        rs.reader:poll()
                        try_watch(rs, true)
                    elseif not rs.reader:caught_up() then
                        rs.next_at = shared.clock
                    end
                end
            end
        end
    end
    return #updates
end
M.drain_pushes = drain_pushes

-- Returns the reader slot for a leaf, resolving / re-resolving its path.
-- Local host: the CLI's files on disk (HT.resolve_path), else transcript_find.
-- Remote host: transcript_find + transcript_watch (or transcript_tail) through the daemon.
function M.reader_for(sid, node, summary)
    local status = status_of(sid)
    local hq = detect(node, summary, status, sid)
    local remote = is_remote()
    local can_find = state_fn("transcript_find") ~= nil
    if not hq and not can_find and not shared.found[sid] then return nil end
    if remote and not has_remote_tail() then return nil end
    local ext = ext_session_id(node, summary, status)
    local cwd = leaf_cwd(node, summary, remote)
    local override = shared.overrides[sid]
    local key = table.concat({hq or "?", ext, cwd, override or "", host_name()}, "|")
    local rs = shared.readers[sid]
    if rs and rs.key == key then
        local every = remote and REMOTE_RERESOLVE_S or RERESOLVE_S
        local stale = (not rs.reader and now() - rs.tried >= 3)
            or ((rs.how == "cwd" or (rs.how == "find" and ext == "")) and now() - rs.tried >= every)
        if not stale then
            if rs.reader and not rs.reader.missing and not rs.watched and has_transcript_push()
                and (rs.reader.remote or rs.how ~= "override")
                and (now() - (rs.watch_tried_at or 0) >= 5) then
                if try_watch(rs) then rs.next_at = shared.clock + PUSH_FALLBACK_MS - 20 end
            end
            return rs
        end
    end
    local h, path, how, ext_found = hq, nil, nil, nil
    if override and override ~= "" then
        path, how = override, "override"
    elseif not remote and hq then
        path, how = HT.resolve_path(hq, {external_session_id = ext, cwd = cwd, home = shared.home})
    end
    if not path and can_find then
        local f = find_transcript(sid, hq, cwd, ext)
        if f then
            path, how, ext_found = f.path, "find", f.external_session_id
            h = h or f.harness
        end
    end
    if not h then
        local f = shared.found[sid]
        h = f and f.harness
    end
    if not h then
        unwatch_rs(rs)
        rs = {key = key, tried = now(), cwd = cwd, ext = ext, remote = remote}
        shared.readers[sid] = rs
        return rs
    end
    if rs and rs.key == key and rs.path == path and rs.reader then
        rs.tried = now()
        if not rs.reader.missing and not rs.watched and has_transcript_push()
            and (rs.reader.remote or rs.how ~= "override")
            and (now() - (rs.watch_tried_at or 0) >= 5) then
            if try_watch(rs) then rs.next_at = shared.clock + PUSH_FALLBACK_MS - 20 end
        end
        return rs
    end
    unwatch_rs(rs)
    rs = {key = key, harness = h, path = path, how = how, tried = now(), cwd = cwd, remote = remote,
        ext = (ext ~= "" and ext) or ext_found or ""}
    if path then
        if remote and how ~= "override" then
            rs.reader = remote_reader(h, path)
        else
            rs.reader = HT.new_reader(h, path)
        end
        rs.reader:poll()
        -- local file unreadable from this process (other user / sandbox): stream
        -- it through the daemon instead
        if rs.reader.missing and not rs.reader.remote and has_remote_tail() and how ~= "override" then
            rs.reader = remote_reader(h, path)
            rs.reader:poll()
        end
        if not rs.reader.missing and try_watch(rs) then
            rs.next_at = shared.clock + PUSH_FALLBACK_MS - 20
        end
    end
    shared.readers[sid] = rs
    return rs
end

-- Poll cadence per reader: push-watched readers use a slow safety fallback;
-- otherwise local files poll every POLL_MS and daemon streams gently,
-- faster while the agent works or the backfill is still catching up.
local function interval(rs, sid)
    local r = rs.reader
    if rs.watched and r:caught_up() then return PUSH_FALLBACK_MS end
    if not r.remote then return POLL_MS end
    local busy = status_of(sid).agent_state == "working" or r.meta.status_hint == "working" or not r:caught_up()
    return busy and REMOTE_BUSY_MS or REMOTE_IDLE_MS
end
M._interval = interval

-- One loop tick: drain pushed updates, advance the virtual clock by dt, poll
-- readers that are due, unwatch closed panes, and return the delay until next tick.
local function poll_all(dt)
    shared.clock = shared.clock + (dt or POLL_MS)
    drain_pushes()
    local delay
    for sid, args in pairs(shared.seen) do
        local rs = M.reader_for(sid, args[1], args[2])
        if rs and rs.reader then
            rs.unseen_ticks = 0
            local iv = interval(rs, sid)
            if shared.clock >= (rs.next_at or 0) then
                if rs.watched and rs.reader:caught_up() then
                    if not try_watch(rs, true) then rs.reader:poll() end
                else
                    rs.reader:poll()
                    if not rs.reader.missing and rs.reader:caught_up() then
                        try_watch(rs, rs.watched)
                    end
                end
                iv = interval(rs, sid)
                rs.next_at = shared.clock + iv - 20
            end
            delay = math.min(delay or iv, iv)
        end
    end
    for sid, rs in pairs(shared.readers) do
        if not shared.seen[sid] and rs.watched then
            rs.unseen_ticks = (rs.unseen_ticks or 0) + 1
            if rs.unseen_ticks >= 2 then unwatch_rs(rs) end
        end
    end
    shared.seen = {}
    return delay or POLL_MS
end
M.poll_all = poll_all

local function ensure_loop()
    if shared.loop then return end
    shared.loop = true
    local function tick(dt)
        if shared.gen ~= GEN then return end
        if next(shared.seen) == nil then
            for _, rs in pairs(shared.readers) do
                if rs.watched then unwatch_rs(rs) end
            end
            shared.loop = false
            return
        end
        local delay = poll_all(dt)
        after(delay, function() tick(delay) end)
    end
    after(POLL_MS, function() tick(POLL_MS) end)
end

---------------------------------------------------------------------------
-- text measurement + wrapping (cached; independent chat font and mono font)
---------------------------------------------------------------------------
local wcache, wcache_n, font_key = {}, 0, nil

local function check_font()
    local mw, lh = measure_chat("Mg")
    local cw, mlh = 7, lh
    if d.measure_mono then cw, mlh = d.measure_mono("M") end
    local umw, ulh = d.measure_text("Mg")
    local key = ("%g/%g/%g/%g/%g/%g"):format(mw, lh, cw, mlh or lh, umw, ulh)
    if key ~= font_key then
        font_key = key
        wcache, wcache_n = {}, 0
    end
    return lh, cw, (mlh or lh), key
end

local function tw(s, bold, italic)
    local ck = (bold and "B:" or "") .. (italic and "I:" or "") .. s
    local w = wcache[ck]
    if w then return w end
    w = measure_chat(s, bold, italic)
    if wcache_n > 20000 then wcache, wcache_n = {}, 0 end
    wcache[ck] = w
    wcache_n = wcache_n + 1
    return w
end

local function truncate_chat(text, max_w)
    if not text or max_w <= 8 then return "" end
    if tw(text) <= max_w then return text end
    local ell = "…"
    local ell_w = tw(ell)
    if max_w <= ell_w then return "" end
    local avail = max_w - ell_w
    local lo, hi = 0, #text
    while lo < hi do
        local mid = math.floor((lo + hi + 1) / 2)
        while mid > lo and (text:byte(mid + 1) or 0) >= 128 and (text:byte(mid + 1) or 0) < 192 do mid = mid - 1 end
        if mid <= lo then break end
        if tw(text:sub(1, mid)) <= avail then lo = mid else hi = mid - 1 end
    end
    return text:sub(1, lo) .. ell
end

local function utf8_len(s)
    local _, n = s:gsub("[^\128-\191]", "")
    return n
end

local function utf8_next(s, i) -- byte index of the char after the one starting at i
    i = i + 1
    while i <= #s do
        local b = s:byte(i)
        if b < 128 or b >= 192 then break end
        i = i + 1
    end
    return i
end

-- Bytes of tok that fit into avail pixels (at least one character).
local function fit_bytes(tok, avail)
    local first = utf8_next(tok, 1) - 1
    if tw(tok:sub(1, first)) > avail then return first end
    local lo, hi = first, #tok
    while lo < hi do
        local mid = math.floor((lo + hi + 1) / 2)
        while mid > lo and (tok:byte(mid + 1) or 0) >= 128 and (tok:byte(mid + 1) or 0) < 192 do mid = mid - 1 end
        if mid <= lo then break end
        if measure_chat(tok:sub(1, mid)) <= avail then lo = mid else hi = mid - 1 end
    end
    return math.max(first, lo)
end

-- Greedy word wrap of one line; returns {{a, b}, ...} 1-based inclusive byte
-- ranges (trailing spaces stay on the row they follow).
local function wrap_ranges(str, maxw)
    local n = #str
    if n == 0 then return {{1, 0}} end
    maxw = math.max(8, maxw)
    local rows = {}
    local row_s, row_w, pos, last_break = 1, 0, 1, nil
    while pos <= n do
        local s, e = str:find("^%s+", pos)
        local space = s ~= nil
        if not s then s, e = str:find("^%S+", pos) end
        local tok = str:sub(s, e)
        local w = tw(tok)
        if space then
            row_w = row_w + w
            last_break = e
            pos = e + 1
        elseif row_w + w <= maxw then
            row_w = row_w + w
            pos = e + 1
        elseif row_s < s and last_break and last_break >= row_s then
            rows[#rows + 1] = {row_s, last_break}
            row_s, row_w, last_break = s, 0, nil
        else
            local fit = fit_bytes(tok, maxw - row_w)
            rows[#rows + 1] = {row_s, s + fit - 1}
            row_s, row_w, last_break = s + fit, 0, nil
            pos = row_s
        end
    end
    rows[#rows + 1] = {row_s, n}
    return rows
end
M._wrap_ranges = wrap_ranges

local function wrap(text, maxw)
    local out = {}
    for line in ((text or "") .. "\n"):gmatch("(.-)\r?\n") do
        line = line:gsub("\t", "    ")
        if line == "" or tw(line) <= maxw then
            out[#out + 1] = line
        else
            for _, r in ipairs(wrap_ranges(line, maxw)) do
                out[#out + 1] = (line:sub(r[1], r[2]):gsub("%s+$", ""))
            end
        end
    end
    return out
end
M._wrap = wrap

-- markdown-lite → blocks
---------------------------------------------------------------------------
local function file_ref(token, explicit)
    local uri = token:match("^file://(/.*)")
    if token:match("^%a[%w+.-]*://") and not uri then return end
    token = uri or token
    local path, line, col = token:match("^(.-):(%d+):(%d+)$")
    if not path then path, line = token:match("^(.-)#L(%d+)%-L%d+$") end
    if not path then path, line = token:match("^(.-)#L(%d+)$") end
    if not path then path, line = token:match("^(.-):(%d+)$") end
    path = path or token
    if path == "" or path:match("[:%c]") or path:sub(-1) == "/" then return end
    if not (explicit or line or path:find("/", 1, true) or path:match("%.[%a][%w_-]*$")
            or path == "Makefile") then return end
    if uri then path = path:gsub("%%(%x%x)", function(h) return string.char(tonumber(h, 16)) end) end
    if not path:find("%c") then return {path = path, line = tonumber(line) or 1, col = tonumber(col) or 1} end
end

-- Byte spans refer to displayed text, so a Markdown label keeps its destination
-- and inline formatting even when it wraps across visual rows.
local function is_word_byte(b)
    if not b then return false end
    return (b >= 48 and b <= 57) or (b >= 65 and b <= 90) or (b >= 97 and b <= 122) or b == 95
end

local function find_unescaped_close(s, open_end, delim, word_boundary)
    local pos = open_end + 1
    local dlen = #delim
    while pos <= #s do
        local i = s:find(delim, pos, true)
        if not i then return nil end
        -- Skip leading whitespace right before closing delimiter, or escaped delimiters.
        if i > open_end + 1 and s:sub(i - 1, i - 1) ~= "\\" and not s:sub(i - 1, i - 1):match("%s") then
            if not word_boundary or not is_word_byte(s:byte(i + dlen)) then
                return i
            end
        end
        pos = i + 1
    end
    return nil
end

local function parse_inline(s, markdown)
    s = tostring(s or "")
    local parts, links, styles, size = {}, {}, {}, 0
    local function append(text, ref, st)
        if text == "" then return end
        local first, last = size + 1, size + #text
        if ref then
            ref.first, ref.last = first, last
            links[#links + 1] = ref
        end
        if st and (st.bold or st.italic or st.code or st.strike or st.url) then
            styles[#styles + 1] = {
                first = first, last = last,
                bold = st.bold, italic = st.italic, code = st.code, strike = st.strike, url = st.url,
            }
        end
        parts[#parts + 1], size = text, last
    end

    local function merge_style(base, extra)
        if not base then return extra end
        if not extra then return base end
        return {
            bold = base.bold or extra.bold,
            italic = base.italic or extra.italic,
            code = base.code or extra.code,
            strike = base.strike or extra.strike,
            url = extra.url or base.url,
        }
    end

    local function emit_plain(text, cur)
        local pos = 1
        while true do
            local a, b = text:find("[^%s%[%]()<>{}\"'`=,;]+", pos)
            if not a then append(text:sub(pos), nil, cur); break end
            append(text:sub(pos, a - 1), nil, cur)
            local token = text:sub(a, b):gsub("[.!?:]+$", "")
            append(token, file_ref(token), cur)
            append(text:sub(a + #token, b), nil, cur)
            pos = b + 1
        end
    end

    local function scan(str, cur)
        local pos = 1
        local n = #str
        while pos <= n do
            local a = str:find("[`!%[%*_~\\]", pos)
            if not a then
                emit_plain(str:sub(pos), cur)
                return
            end
            if a > pos then emit_plain(str:sub(pos, a - 1), cur) end
            local ch = str:sub(a, a)
            if ch == "\\" and a < n and str:sub(a + 1, a + 1):match("[%*_~`%[%]\\!]") then
                append(str:sub(a + 1, a + 1), nil, cur)
                pos = a + 2
            elseif ch == "!" then
                local _, b, alt, dest = str:find("^!%[([^%]]*)%]%(([^%)]+)%)", a)
                if b then
                    if dest:lower():match("^https?://") then
                        local lbl = (alt ~= "" and alt) or "image"
                        append("[image: " .. lbl .. "]", nil, merge_style(cur, {url = dest}))
                        pos = b + 1
                    else
                        local desc = HT.parse_markdown_image(alt, dest)
                        if desc then
                            local lbl = (alt ~= "" and alt) or (desc.path and desc.path:match("([^/]+)$")) or "image"
                            append("[image: " .. lbl .. "]", desc.path and file_ref(desc.path, true) or nil, merge_style(cur, {code = true}))
                            pos = b + 1
                        else
                            append("!", nil, cur)
                            pos = a + 1
                        end
                    end
                else
                    append("!", nil, cur)
                    pos = a + 1
                end
            elseif ch == "`" then
                local ticks = str:match("^(`+)", a)
                local tlen = #ticks
                local close_i = str:find(ticks, a + tlen, true)
                if close_i then
                    local inner = str:sub(a + tlen, close_i - 1)
                    if tlen > 1 then inner = inner:gsub("^ ", ""):gsub(" $", "") end
                    local cst = merge_style(cur, {code = true})
                    if not inner:find("%s") then
                        append(inner, file_ref(inner), cst)
                    else
                        emit_plain(inner, cst)
                    end
                    pos = close_i + tlen
                else
                    append(ticks, nil, cur)
                    pos = a + tlen
                end
            elseif ch == "[" then
                local _, b, label, dest = str:find("^%[([^%]]+)%]%(([^%)]+)%)", a)
                if b then
                    local fref = file_ref(dest, true)
                    if fref then
                        append(label, fref, cur)
                    elseif dest:match("^https?://") then
                        append(label, nil, merge_style(cur, {url = dest}))
                    else
                        scan(label, cur)
                    end
                    pos = b + 1
                else
                    append("[", nil, cur)
                    pos = a + 1
                end
            elseif str:sub(a, a + 2) == "***" and not str:sub(a + 3, a + 3):match("%s") then
                local ci = find_unescaped_close(str, a + 2, "***", false)
                if ci then
                    scan(str:sub(a + 3, ci - 1), merge_style(cur, {bold = true, italic = true}))
                    pos = ci + 3
                else
                    append("***", nil, cur)
                    pos = a + 3
                end
            elseif (str:sub(a, a + 1) == "**" or str:sub(a, a + 1) == "__")
                and not str:sub(a + 2, a + 2):match("%s")
                and (ch ~= "_" or not is_word_byte(str:byte(a - 1))) then
                local delim = str:sub(a, a + 1)
                local ci = find_unescaped_close(str, a + 1, delim, ch == "_")
                if ci then
                    scan(str:sub(a + 2, ci - 1), merge_style(cur, {bold = true}))
                    pos = ci + 2
                else
                    append(delim, nil, cur)
                    pos = a + 2
                end
            elseif str:sub(a, a + 1) == "~~" and not str:sub(a + 2, a + 2):match("%s") then
                local ci = find_unescaped_close(str, a + 1, "~~", false)
                if ci then
                    scan(str:sub(a + 2, ci - 1), merge_style(cur, {strike = true}))
                    pos = ci + 2
                else
                    append("~~", nil, cur)
                    pos = a + 2
                end
            elseif (ch == "*" or ch == "_")
                and str:sub(a + 1, a + 1) ~= ch
                and not str:sub(a + 1, a + 1):match("%s")
                and (ch ~= "_" or not is_word_byte(str:byte(a - 1))) then
                local ci = find_unescaped_close(str, a, ch, ch == "_")
                if ci then
                    scan(str:sub(a + 1, ci - 1), merge_style(cur, {italic = true}))
                    pos = ci + 1
                else
                    append(ch, nil, cur)
                    pos = a + 1
                end
            else
                append(ch, nil, cur)
                pos = a + 1
            end
        end
    end

    if markdown == false then
        emit_plain(s, nil)
    else
        scan(s, nil)
    end
    return table.concat(parts), links, styles
end

local function inline(s, markdown)
    local plain, links = parse_inline(s, markdown)
    return plain, links
end
M.file_links = inline
M._parse_inline = parse_inline

local function open_ref(ref, st)
    local path = ref.path
    if path:sub(1, 1) ~= "/" and st.cwd and st.cwd ~= "" then
        path = st.cwd:gsub("/$", "") .. "/" .. path
    end
    if is_remote() then
        local dir, name = path:match("^(.*)/([^/]+)$")
        local found
        for _, item in ipairs(side2.state.search("files", name or path, dir == "" and "/" or dir or ".") or {}) do
            if item.label == (name or path) then found = item.path; break end
        end
        if not found then return end
        path = found
    elseif not side2.editor.is_file(path) then return end
    local bid = side2.editor.jump(path, ref.line, ref.col)
    if not bid then return end
    local _, _, tab = ui.load("navigation.lua").active()
    if not tab then return end
    local templates = ui.load("templates.lua")
    local source = tab.active_leaf
    local editor
    for i, n in ipairs(tab.nodes) do
        if not n.is_split and n.kind == "editor" and (not editor or n.buffer_id == bid) then editor = i end
        if not n.is_split and n.session_id == st.sid then source = i end
    end
    if editor then
        local nodes = templates.copy_nodes(tab.nodes)
        nodes[editor].buffer_id = bid
        side2.spaces.tab_update(tab.id, templates.layout(tab, nodes, editor))
    else
        templates.split_leaf(tab, source, true, {kind = "editor", buffer_id = bid})
    end
end

M.open_ref = open_ref

local function split_table_row(line)
    local s = line:gsub("^%s*|", ""):gsub("|%s*$", "")
    local cells, cur, i = {}, {}, 1
    while i <= #s do
        local ch = s:sub(i, i)
        if ch == "\\" and s:sub(i + 1, i + 1) == "|" then
            cur[#cur + 1] = "|"
            i = i + 2
        elseif ch == "|" then
            cells[#cells + 1] = (table.concat(cur):gsub("^%s+", ""):gsub("%s+$", ""))
            cur = {}
            i = i + 1
        else
            cur[#cur + 1] = ch
            i = i + 1
        end
    end
    cells[#cells + 1] = (table.concat(cur):gsub("^%s+", ""):gsub("%s+$", ""))
    return cells
end

local function parse_table_sep(line)
    local cells = split_table_row(line)
    if #cells == 0 then return nil end
    local aligns = {}
    for _, cell in ipairs(cells) do
        if not cell:match("^:?%-+:?$") then return nil end
        local left = cell:sub(1, 1) == ":"
        local right = cell:sub(-1) == ":"
        aligns[#aligns + 1] = (left and right and "center") or (right and "right") or "left"
    end
    return aligns
end

local function is_hr_line(line)
    local trimmed = line:gsub("^%s+", ""):gsub("%s+$", "")
    if #trimmed < 3 then return false end
    local ch = trimmed:sub(1, 1)
    if ch ~= "-" and ch ~= "*" and ch ~= "_" then return false end
    local stripped = trimmed:gsub("%s+", "")
    return #stripped >= 3 and stripped:match("^%" .. ch .. "+$") ~= nil
end

local function split_line_images(line)
    if not line:find("![", 1, true) then return nil end
    local segs, pos, n, found = {}, 1, #line, false
    local text_start = 1
    while pos <= n do
        local a = line:find("[`!]", pos)
        if not a then break end
        local ch = line:sub(a, a)
        if ch == "`" then
            local ticks = line:match("^(`+)", a)
            local ci = line:find(ticks, a + #ticks, true)
            pos = ci and (ci + #ticks) or (a + #ticks)
        else
            local _, b, alt, target = line:find("^!%[([^%]]*)%]%(([^%)]+)%)", a)
            if b then
                local desc = HT.parse_markdown_image(alt, target)
                if desc then
                    found = true
                    local pre = line:sub(text_start, a - 1):gsub("^%s+", ""):gsub("%s+$", "")
                    if pre ~= "" then segs[#segs + 1] = {kind = "text", text = pre} end
                    segs[#segs + 1] = {kind = "image", img = desc}
                    text_start = b + 1
                end
                pos = b + 1
            else
                pos = a + 1
            end
        end
    end
    if not found then return nil end
    local tail = line:sub(text_start):gsub("^%s+", ""):gsub("%s+$", "")
    if tail ~= "" then segs[#segs + 1] = {kind = "text", text = tail} end
    return segs
end

local function md_blocks(text)
    local blocks = {}
    local code
    for line in ((text or "") .. "\n"):gmatch("(.-)\r?\n") do
        if code then
            if line:match("^%s*" .. code.fence .. "+%s*$") then
                blocks[#blocks + 1] = code
                code = nil
            else
                code.lines[#code.lines + 1] = line
            end
        else
            local fence, lang = line:match("^%s*(```+)%s*([%w_+%-%.]*)")
            if not fence then fence, lang = line:match("^%s*(~~~+)%s*([%w_+%-%.]*)") end
            if fence then
                code = {kind = "code", lang = lang, fence = fence:sub(1, 3), lines = {}}
            elseif line:match("^%s*|") then
                local last = blocks[#blocks]
                if last and last.kind == "table" then last.lines[#last.lines + 1] = line
                else blocks[#blocks + 1] = {kind = "table", lines = {line}} end
            elseif is_hr_line(line) then
                blocks[#blocks + 1] = {kind = "hr"}
            else
                local quote_body = line:match("^%s*>%s?(.*)$")
                if quote_body ~= nil then
                    local last = blocks[#blocks]
                    if last and last.kind == "quote" then
                        last.text = last.text .. "\n" .. quote_body
                    else
                        blocks[#blocks + 1] = {kind = "quote", text = quote_body}
                    end
                else
                    local hashes, head = line:match("^%s*(#+)%s+(.*)$")
                    if hashes and #hashes <= 6 then
                        head = head:gsub("%s+#+%s*$", "")
                        blocks[#blocks + 1] = {kind = "heading", text = head, level = #hashes}
                    else
                        local lead, sym, rest = line:match("^(%s*)([-*+])%s+(.*)$")
                        local num_lead, num_mark, num_rest
                        if not sym then
                            num_lead, num_mark, num_rest = line:match("^(%s*)(%d+[.)])%s+(.*)$")
                        end
                        if sym then
                            local depth = math.min(4, math.floor(#lead / 2))
                            local checked, task_rest = rest:match("^%[([xX ])%]%s+(.*)$")
                            local glyphs = {"•", "◦", "▪", "▫", "·"}
                            local mark = (checked and (checked ~= " " and "☑  " or "☐  "))
                                or (glyphs[depth + 1] .. "  ")
                            local item = {
                                kind = "bullet",
                                mark = mark,
                                mark_color = checked and (checked ~= " " and "running" or "muted") or "accent",
                                depth = depth,
                                text = task_rest or rest,
                            }
                            if checked ~= nil then item.checked = (checked ~= " ") end
                            blocks[#blocks + 1] = item
                        elseif num_mark then
                            local depth = math.min(4, math.floor(#num_lead / 2))
                            blocks[#blocks + 1] = {
                                kind = "bullet",
                                mark = num_mark .. " ",
                                mark_color = "accent",
                                depth = depth,
                                ordered = true,
                                text = num_rest,
                            }
                        else
                            local img_segs = split_line_images(line)
                            if img_segs then
                                for _, seg in ipairs(img_segs) do
                                    if seg.kind == "image" then
                                        blocks[#blocks + 1] = {kind = "image", img = seg.img}
                                    else
                                        local last = blocks[#blocks]
                                        if last and last.kind == "para" then
                                            last.text = last.text .. "\n" .. seg.text
                                        else
                                            blocks[#blocks + 1] = {kind = "para", text = seg.text}
                                        end
                                    end
                                end
                            else
                                local last = blocks[#blocks]
                                if line:match("^%s*$") then
                                    if last and last.kind ~= "gap" then
                                        blocks[#blocks + 1] = {kind = "gap"}
                                    end
                                elseif last and last.kind == "para" then
                                    last.text = last.text .. "\n" .. line
                                else
                                    blocks[#blocks + 1] = {kind = "para", text = line}
                                end
                            end
                        end
                    end
                end
            end
        end
    end
    if code then blocks[#blocks + 1] = code end
    for _, block in ipairs(blocks) do
        if block.text then block.source, block.text = block.text, inline(block.text) end
        if block.kind == "table" and #block.lines >= 2 then
            local aligns = parse_table_sep(block.lines[2])
            if aligns then
                block.headers = split_table_row(block.lines[1])
                block.aligns = aligns
                block.rows = {}
                for i = 3, #block.lines do
                    block.rows[#block.rows + 1] = split_table_row(block.lines[i])
                end
            end
        end
    end
    return blocks
end
M._md_blocks = md_blocks

---------------------------------------------------------------------------
-- entry layout → cached draw ops (positions relative to the entry origin)
---------------------------------------------------------------------------
-- ops: {k = "rect"|"border"|"text"|"mono"|"hit"|"circle", ...}; colors are theme
-- keys (strings) or numbers, resolved at draw time so themes repaint live.

local function diff_color(line)
    if line:match("^@@") or line:match("^%*%*%* ") then return "accent" end
    if line:sub(1, 1) == "+" then return "running" end
    if line:sub(1, 1) == "-" then return "exited" end
end

local CODE_KEYWORDS = {
    ["local"] = true, ["function"] = true, ["return"] = true, ["if"] = true, ["then"] = true,
    ["else"] = true, ["elseif"] = true, ["end"] = true, ["for"] = true, ["while"] = true,
    ["do"] = true, ["in"] = true, ["and"] = true, ["or"] = true, ["not"] = true, ["nil"] = true,
    ["true"] = true, ["false"] = true, ["const"] = true, ["let"] = true, ["var"] = true,
    ["val"] = true, ["fun"] = true, ["class"] = true, ["struct"] = true, ["enum"] = true,
    ["void"] = true, ["int"] = true, ["bool"] = true, ["auto"] = true, ["def"] = true,
    ["import"] = true, ["from"] = true, ["export"] = true, ["async"] = true, ["await"] = true,
    ["match"] = true, ["when"] = true, ["switch"] = true, ["case"] = true, ["break"] = true,
    ["continue"] = true, ["pub"] = true, ["fn"] = true, ["impl"] = true, ["trait"] = true,
    ["try"] = true, ["catch"] = true, ["throw"] = true, ["private"] = true, ["public"] = true,
    ["static"] = true, ["override"] = true, ["namespace"] = true, ["using"] = true,
    ["nullptr"] = true, ["null"] = true, ["None"] = true, ["True"] = true, ["False"] = true,
}

local function emit_code_tokens(ops, seg, x, y, cw, base_color)
    -- Whole-line comment fast path
    local trimmed = seg:match("^%s*(.*)$") or ""
    if trimmed:sub(1, 2) == "//" or trimmed:sub(1, 2) == "--" or trimmed:sub(1, 1) == "#" then
        ops[#ops + 1] = {k = "mono", x = x, y = y, s = seg, c = "code_comment"}
        return
    end
    local pos, col = 1, 0
    local n = #seg
    local function push_run(str, c)
        if str == "" then return end
        ops[#ops + 1] = {k = "mono", x = x + col * cw, y = y, s = str, c = c}
        col = col + utf8_len(str)
    end
    while pos <= n do
        -- Inline comment tail
        local two = seg:sub(pos, pos + 1)
        if two == "//" or two == "--" then
            push_run(seg:sub(pos), "code_comment")
            return
        end
        local ch = seg:sub(pos, pos)
        if ch == '"' or ch == "'" then
            local j = pos + 1
            while j <= n do
                local c = seg:sub(j, j)
                if c == "\\" then j = j + 2
                elseif c == ch then j = j + 1; break
                else j = j + 1 end
            end
            push_run(seg:sub(pos, j - 1), "code_str")
            pos = j
        elseif ch:match("[%a_]") then
            local _, e = seg:find("^[%a_][%w_]*", pos)
            local word = seg:sub(pos, e)
            push_run(word, CODE_KEYWORDS[word] and "code_kw" or base_color)
            pos = e + 1
        elseif ch:match("%d") then
            local _, e = seg:find("^0[xX]%x+", pos)
            if not e then _, e = seg:find("^%d+%.?%d*", pos) end
            push_run(seg:sub(pos, e), "code_num")
            pos = e + 1
        else
            local _, e = seg:find("^[^%a_%d\"'/%-]+", pos)
            if not e then e = pos end
            push_run(seg:sub(pos, e), base_color)
            pos = e + 1
        end
    end
end

local function linked_lines(ops, text, x, y, width, ctx, uid, style)
    local height = style.mono and ctx.mlh or ctx.lh
    local function measure(str)
        return style.mono and utf8_len(str) * ctx.cw or tw(str)
    end
    local rows = 0
    for source in (text .. "\n"):gmatch("(.-)\r?\n") do
        source = source:gsub("\t", "    "):gsub("\27%[[%d;]*%a", "")
        local line, refs, styles = parse_inline(source, not style.mono)
        local ranges
        if style.mono and #line <= math.max(1, math.floor(width / ctx.cw)) then
            ranges = {{1, #line}}
        elseif style.mono then
            ranges = {}
            local cols, i = math.max(1, math.floor(width / ctx.cw)), 1
            repeat
                local first = i
                for _ = 1, cols do
                    if i > #line then break end
                    i = utf8_next(line, i)
                end
                ranges[#ranges + 1] = {first, i - 1}
            until i > #line
        else
            ranges = wrap_ranges(line, width)
        end
        local tint = style.diff and diff_color(line)
        local first_ref = 1
        for _, span in ipairs(ranges) do
            if style.max_rows and rows >= style.max_rows then return y, true end
            rows = rows + 1
            local a, b = span[1], span[2]
            local seg = line:sub(a, b)
            if tint then
                ops[#ops + 1] = {k = "tint", x = x - 4, y = y, w = width + 8, h = height, c = tint}
            end
            if style.mono then
                if style.syntax and not tint then
                    emit_code_tokens(ops, seg, x, y, ctx.cw, style.color or "ink")
                else
                    ops[#ops + 1] = {k = "mono", x = x, y = y, s = seg, c = tint or style.color}
                end
            else
                -- Collect style spans intersecting [a, b]
                local active = {}
                for _, st in ipairs(styles) do
                    if st.last >= a and st.first <= b then
                        active[#active + 1] = st
                    end
                end
                if #active == 0 then
                    ops[#ops + 1] = {k = "text", x = x, y = y, s = seg,
                        c = tint or style.color, bold = style.bold}
                else
                    -- Split [a, b] at style boundaries
                    local cuts = {[a] = true, [b + 1] = true}
                    for _, st in ipairs(active) do
                        local l = math.max(a, st.first)
                        local r = math.min(b, st.last) + 1
                        cuts[l] = true
                        cuts[r] = true
                    end
                    local pts = {}
                    for p in pairs(cuts) do pts[#pts + 1] = p end
                    table.sort(pts)
                    local cx = x
                    for pi = 1, #pts - 1 do
                        local ra, rb = pts[pi], pts[pi + 1] - 1
                        if ra <= rb then
                            local sub = line:sub(ra, rb)
                            local is_bold = style.bold
                            local is_italic, is_code, is_strike, url = false, false, false, nil
                            for _, st in ipairs(active) do
                                if st.first <= ra and st.last >= rb then
                                    if st.bold then is_bold = true end
                                    if st.italic then is_italic = true end
                                    if st.code then is_code = true end
                                    if st.strike then is_strike = true end
                                    if st.url then url = st.url end
                                end
                            end
                            local sw = is_code and (utf8_len(sub) * ctx.cw) or tw(sub, is_bold, is_italic)
                            if is_code then
                                ops[#ops + 1] = {k = "rect", x = cx - 2, y = y + 1, w = sw + 4, h = height - 2,
                                    c = "code_bg", r = 3}
                                ops[#ops + 1] = {k = "mono", x = cx, y = y, s = sub,
                                    c = url and "accent" or (tint or "accent")}
                            else
                                local run_col = tint or (url and "accent") or (is_strike and "dim")
                                    or (is_italic and not is_bold and "italic_ink") or style.color
                                ops[#ops + 1] = {k = "text", x = cx, y = y, s = sub,
                                    c = run_col, bold = is_bold, italic = is_italic}
                            end
                            if is_strike then
                                ops[#ops + 1] = {k = "rect", x = cx, y = y + math.floor(height * 0.52),
                                    w = sw, h = 1, c = "dim"}
                            end
                            if url then
                                ops[#ops + 1] = {k = "url_link", url = url,
                                    id = "url_" .. uid .. "_" .. #ops .. "_" .. y,
                                    x = cx, y = y, w = sw, h = height}
                            end
                            cx = cx + sw
                        end
                    end
                end
            end
            while refs[first_ref] and refs[first_ref].last < a do first_ref = first_ref + 1 end
            for i = first_ref, #refs do
                local ref = refs[i]
                if ref.first > b then break end
                local l, r = math.max(a, ref.first), math.min(b, ref.last)
                if l <= r then
                    ops[#ops + 1] = {k = "link", ref = ref, id = "ref_" .. uid .. "_" .. #ops .. "_" .. y,
                        x = x + measure(line:sub(a, l - 1)), y = y, w = measure(line:sub(l, r)), h = height}
                end
            end
            y = y + height
        end
    end
    return y
end

local function layout_code(ops, lines, y, w, ctx, uid, n, lang, st)
    local pad = 10
    local hdr_h = ctx.lh + 8
    local box = {k = "border", x = 0, y = y, w = w, bg = "input_bg", r = 6, bc = "divider"}
    ops[#ops + 1] = box
    -- Compact header strip (language badge + non-overlapping Copy button)
    ops[#ops + 1] = {k = "rect", x = 1, y = y + 1, w = w - 2, h = hdr_h - 1, c = "code_hdr", r = 5}
    ops[#ops + 1] = {k = "rect", x = 1, y = y + hdr_h, w = w - 2, h = 1, c = "divider"}
    local lbl = (lang and lang ~= "") and lang or "code"
    ops[#ops + 1] = {k = "text", x = pad, y = y + 4, s = lbl, c = "dim"}
    local full_text = table.concat(lines, "\n")
    local code_key = ("code_%d_%d"):format(uid, n)
    local limit = ctx.prefs and ctx.prefs.code_max_lines or 24
    local code_open = st and st.code_expanded and st.code_expanded[code_key] == true
    local needs_toggle = (limit > 0 and #lines > limit)
    local display_text = full_text
    if needs_toggle and not code_open then
        display_text = table.concat(lines, "\n", 1, limit)
    end
    local is_diff = (lang == "diff" or lang == "patch")
    local bottom = linked_lines(ops, display_text, pad, y + hdr_h + 6, w - pad * 2, ctx, uid, {
        mono = true, color = "ink",
        diff = is_diff, syntax = not is_diff,
    })
    if needs_toggle then
        local tbar_y = bottom + 4
        local tbar_h = ctx.lh + 8
        ops[#ops + 1] = {k = "rect", x = 1, y = tbar_y, w = w - 2, h = 1, c = "divider"}
        ops[#ops + 1] = {k = "rect", x = 1, y = tbar_y + 1, w = w - 2, h = tbar_h - 1, c = "code_hdr", r = 5}
        local tlabel = code_open and "▴ Show fewer lines" or ("▾ Show all %d lines"):format(#lines)
        ops[#ops + 1] = {k = "text", x = pad, y = tbar_y + 4, s = tlabel, c = "accent"}
        ops[#ops + 1] = {
            k = "hit", id = ("code_toggle_%d_%d"):format(uid, n),
            x = 1, y = tbar_y, w = w - 2, h = tbar_h,
            act = "toggle_code", code_key = code_key, uid = uid, hover = true,
        }
        bottom = tbar_y + tbar_h
    end
    local h = bottom - y + (needs_toggle and 1 or (pad - 2))
    box.h = h
    ops[#ops + 1] = {k = "copy", id = ("copy_%d_%d"):format(uid, n), x = w - 60, y = y + 2, w = 54, h = hdr_h - 4,
        text = full_text, always = true}
    return h
end

---------------------------------------------------------------------------
-- inline image resolution, caching & layout
---------------------------------------------------------------------------
local MAX_IMG_CACHE = 256
local MAX_DECODES_PER_FRAME = 2

local function img_cache_put(cache_key, entry)
    if shared.img_cache[cache_key] == nil then
        shared.img_cache_order[#shared.img_cache_order + 1] = cache_key
        while #shared.img_cache_order > MAX_IMG_CACHE do
            local oldest = table.remove(shared.img_cache_order, 1)
            if oldest then shared.img_cache[oldest] = nil end
        end
    end
    shared.img_cache[cache_key] = entry
    return entry
end

local function img_basename(img)
    if type(img.path) == "string" and img.path ~= "" then
        return img.path:match("([^/]+)$") or img.path
    end
    if type(img.alt) == "string" and img.alt ~= "" then return img.alt end
    return "image"
end

local function resolve_img_path(path, cwd)
    if type(path) ~= "string" or path == "" then return "" end
    if path:sub(1, 1) == "/" then return path end
    if cwd and cwd ~= "" then
        return cwd:gsub("/+$", "") .. "/" .. path:gsub("^%./", "")
    end
    return path
end

local function resolve_image(img, st, ctx)
    local host = host_name()
    local remote = (host ~= "local")
    local resolved = img.kind == "path" and resolve_img_path(img.path, st and st.cwd) or nil
    local cache_key = host .. "\0" .. (img.kind == "path" and ("path:" .. resolved) or (img.key or ""))
    local cached = shared.img_cache[cache_key]
    if cached then return cached end

    -- Fast probe via d.image_info (no decode cost if already resident in native cache)
    if d.image_info then
        local probe_key = img.kind == "path" and (not remote and resolved or nil) or img.key
        if probe_key then
            local ok, info = pcall(d.image_info, probe_key)
            if ok and type(info) == "table" and info.ok and info.id and (info.w or 0) > 0 and (info.h or 0) > 0 then
                return img_cache_put(cache_key, {
                    status = "ok", id = info.id, w = info.w, h = info.h, resolved_path = resolved,
                })
            end
        end
    end

    local budget = ctx.decode_budget
    if budget then
        if budget.used >= budget.limit then
            budget.more = true
            return {status = "pending"}
        end
        budget.used = budget.used + 1
    end

    if img.kind == "base64" then
        if d.image_load_base64 and type(img.data) == "string" and #img.data > 0 then
            local ok, res = pcall(d.image_load_base64, img.key or "b64", img.data)
            if ok and type(res) == "table" and res.ok and res.id and (res.w or 0) > 0 and (res.h or 0) > 0 then
                return img_cache_put(cache_key, {status = "ok", id = res.id, w = res.w, h = res.h})
            end
            return img_cache_put(cache_key, {
                status = "error",
                err = (ok and type(res) == "table" and res.err) or (not ok and tostring(res)) or "decode failed",
            })
        end
        return img_cache_put(cache_key, {status = "error", err = "unsupported"})
    elseif img.kind == "path" then
        if not remote then
            if d.image_load_file then
                local ok, res = pcall(d.image_load_file, resolved)
                if ok and type(res) == "table" and res.ok and res.id and (res.w or 0) > 0 and (res.h or 0) > 0 then
                    return img_cache_put(cache_key, {
                        status = "ok", id = res.id, w = res.w, h = res.h, resolved_path = resolved,
                    })
                end
                return img_cache_put(cache_key, {
                    status = "error",
                    err = (ok and type(res) == "table" and res.err) or (not ok and tostring(res)) or "load failed",
                    resolved_path = resolved,
                })
            end
            return img_cache_put(cache_key, {status = "error", err = "unsupported", resolved_path = resolved})
        else
            local fetch_fn = state_fn("image_fetch")
            if fetch_fn and d.image_load_bytes then
                local ok, fetched, ferr = pcall(fetch_fn, img.path, st and st.cwd)
                if ok and type(fetched) == "table" and type(fetched.bytes) == "string" and #fetched.bytes > 0 then
                    local fpath = fetched.path or resolved
                    local bkey = host .. ":" .. fpath .. ":" .. tostring(fetched.mtime_ms or 0)
                    local lok, res = pcall(d.image_load_bytes, bkey, fetched.bytes)
                    if lok and type(res) == "table" and res.ok and res.id and (res.w or 0) > 0 and (res.h or 0) > 0 then
                        return img_cache_put(cache_key, {
                            status = "ok", id = res.id, w = res.w, h = res.h, resolved_path = fpath,
                        })
                    end
                    return img_cache_put(cache_key, {
                        status = "error",
                        err = (lok and type(res) == "table" and res.err) or "decode failed",
                        resolved_path = fpath,
                    })
                end
                return img_cache_put(cache_key, {
                    status = "error",
                    err = (not ok and tostring(fetched)) or ferr or "fetch failed",
                    resolved_path = resolved,
                })
            end
            return img_cache_put(cache_key, {status = "error", err = "fetch unavailable", resolved_path = resolved})
        end
    end
    return img_cache_put(cache_key, {status = "error", err = "unknown image kind"})
end

local function layout_image(ops, img, x, y, max_w, ctx, uid, img_idx, st)
    local prefs = ctx.prefs or chat_prefs()
    local label = img_basename(img)
    local can_draw = prefs.inline_images and (d.image ~= nil)
    if can_draw and img.kind == "path" then
        if prefs.image_paths == "off" then
            can_draw = false
        elseif prefs.image_paths == "local" and is_remote() then
            can_draw = false
        end
    end

    local function draw_pill_fallback(text)
        local pill_s = truncate_chat(text, math.max(40, max_w - 16))
        local pw = math.min(max_w, tw(pill_s) + 16)
        local ph = ctx.lh + 6
        ops[#ops + 1] = {k = "border", x = x, y = y, w = pw, h = ph, bg = "chip_bg", r = 6, bc = "divider"}
        ops[#ops + 1] = {k = "text", x = x + 8, y = y + 3, s = pill_s, c = "muted"}
        return ph + dpx(4, ctx)
    end

    if not can_draw then
        return draw_pill_fallback("[image: " .. label .. "]")
    end

    local res = resolve_image(img, st, ctx)
    if res.status == "pending" then
        ctx.has_pending_img = true
        local pw = math.min(max_w, 220)
        local ph = math.min(prefs.image_max_height or 240, ctx.lh + 32)
        ops[#ops + 1] = {k = "border", x = x, y = y, w = pw, h = ph, bg = "input_bg", r = 8, bc = "divider"}
        ops[#ops + 1] = {k = "text", x = x + 12, y = y + math.floor((ph - ctx.lh) / 2), s = "Loading image…", c = "dim"}
        return ph + dpx(4, ctx)
    end

    if res.status ~= "ok" then
        return draw_pill_fallback("[image: " .. label .. "]")
    end

    local pad = 4
    local avail_w = math.max(16, max_w - pad * 2)
    local max_h = math.max(32, prefs.image_max_height or 240)
    local iw, ih = math.max(1, res.w), math.max(1, res.h)
    local scale = math.min(1.0, avail_w / iw, max_h / ih)
    local draw_w = math.max(16, math.floor(iw * scale + 0.5))
    local draw_h = math.max(16, math.floor(ih * scale + 0.5))
    local box_w = math.min(max_w, draw_w + pad * 2)
    local box_h = draw_h + pad * 2
    local title = (type(img.alt) == "string" and img.alt ~= "" and img.alt) or label

    ops[#ops + 1] = {k = "border", x = x, y = y, w = box_w, h = box_h, bg = "input_bg", r = 8, bc = "divider"}
    ops[#ops + 1] = {k = "image", id = res.id, x = x + pad, y = y + pad, w = draw_w, h = draw_h, r = 6}
    ops[#ops + 1] = {
        k = "hit",
        id = ("img_%d_%d"):format(uid, img_idx),
        x = x, y = y, w = box_w, h = box_h,
        act = "lightbox",
        img_info = {
            id = res.id,
            w = res.w,
            h = res.h,
            title = title,
            path = res.resolved_path or img.path,
        },
    }
    local cap_text = truncate_chat(("%s · %d×%d"):format(title, res.w, res.h), math.max(24, max_w - 4))
    ops[#ops + 1] = {k = "text", x = x + 2, y = y + box_h + 3, s = cap_text, c = "dim"}
    return box_h + 3 + ctx.lh + dpx(4, ctx)
end

local function layout_table(ops, block, y, w, ctx, uid)
    local ncols = math.max(#block.headers, #block.aligns)
    if ncols == 0 then return 0 end
    local cell_pad = 8
    -- Measure natural widths from plain inline text
    local nat = {}
    for c = 1, ncols do
        local hplain = inline(block.headers[c] or "")
        nat[c] = math.max(36, tw(hplain) + cell_pad * 2)
        for _, row in ipairs(block.rows) do
            local plain = inline(row[c] or "")
            nat[c] = math.max(nat[c], math.min(260, tw(plain) + cell_pad * 2))
        end
    end
    local sum = 0
    for c = 1, ncols do sum = sum + nat[c] end
    local col_w = {}
    local used = 0
    for c = 1, ncols do
        local cw = math.max(44, math.floor(w * nat[c] / math.max(1, sum)))
        if c == ncols then cw = math.max(44, w - used) end
        col_w[c] = cw
        used = used + cw
    end

    local box = {k = "border", x = 0, y = y, w = w, bg = "input_bg", r = 6, bc = "divider"}
    ops[#ops + 1] = box
    local cy = y

    local function draw_row(cells, is_header, stripe)
        local row_top = cy
        local bg_op
        if is_header then
            bg_op = {k = "rect", x = 1, y = row_top + 1, w = w - 2, h = 0, c = "code_hdr", r = 5}
            ops[#ops + 1] = bg_op
        elseif stripe then
            bg_op = {k = "rect", x = 1, y = row_top, w = w - 2, h = 0, c = "table_stripe"}
            ops[#ops + 1] = bg_op
        end
        local max_bottom = row_top + ctx.lh + 10
        local cx = 0
        for c = 1, ncols do
            local cw = col_w[c]
            local cell_text = cells[c] or ""
            local bottom = linked_lines(ops, cell_text, cx + cell_pad, row_top + 5,
                math.max(16, cw - cell_pad * 2), ctx, uid, {
                    color = is_header and "ink" or "ink",
                    bold = is_header,
                })
            max_bottom = math.max(max_bottom, bottom + 5)
            cx = cx + cw
        end
        local rh = max_bottom - row_top
        if bg_op then bg_op.h = is_header and (rh - 1) or rh end
        cy = max_bottom
        return rh
    end

    draw_row(block.headers, true, false)
    ops[#ops + 1] = {k = "rect", x = 1, y = cy, w = w - 2, h = 1, c = "divider"}
    cy = cy + 1
    for ri, row in ipairs(block.rows) do
        if ri > 1 then
            ops[#ops + 1] = {k = "rect", x = 1, y = cy, w = w - 2, h = 1, c = "divider"}
            cy = cy + 1
        end
        draw_row(row, false, (ri % 2) == 0)
    end
    local total_h = cy - y
    box.h = total_h
    -- Subtle vertical column dividers
    local vx = 0
    for c = 1, ncols - 1 do
        vx = vx + col_w[c]
        ops[#ops + 1] = {k = "rect", x = vx, y = y + 1, w = 1, h = math.max(0, total_h - 2), c = "divider"}
    end
    return total_h
end

local function layout_markdown(ops, text, y, w, ctx, uid, fg, st, img_counter)
    local start = y
    local n = 0
    local img_n = img_counter and img_counter.n or 0
    for _, b in ipairs(md_blocks(text)) do
        if b.kind == "gap" then
            y = y + math.floor(ctx.lh * 0.5 * (ctx.dscale or 1.0))
        elseif b.kind == "hr" then
            y = y + dpx(6, ctx)
            ops[#ops + 1] = {k = "rect", x = 0, y = y, w = w, h = 1, c = "divider"}
            y = y + dpx(7, ctx)
        elseif b.kind == "image" and b.img then
            img_n = img_n + 1
            y = y + dpx(4, ctx)
            y = y + layout_image(ops, b.img, 0, y, w, ctx, uid, img_n, st)
        elseif b.kind == "quote" then
            y = y + dpx(3, ctx)
            local qy = y
            local bg = {k = "rect", x = 0, y = qy, w = w, h = 0, c = "quote_bg", r = 4}
            local bar = {k = "rect", x = 0, y = qy, w = 3, h = 0, c = "accent", r = 2}
            ops[#ops + 1] = bg
            ops[#ops + 1] = bar
            local bottom = linked_lines(ops, b.source, 12, qy + 5, math.max(32, w - 20), ctx, uid, {color = "muted"})
            local qh = (bottom - qy) + 5
            bg.h, bar.h = qh, qh
            y = qy + qh + dpx(5, ctx)
        elseif b.kind == "heading" then
            local lvl = b.level or 1
            y = y + dpx(lvl == 1 and 8 or lvl == 2 and 6 or 4, ctx)
            local hcol = (lvl == 1 or lvl == 3) and "accent" or fg
            y = linked_lines(ops, b.source, 0, y, w, ctx, uid, {color = hcol, bold = true})
            if lvl <= 2 then
                y = y + 2
                ops[#ops + 1] = {k = "rect", x = 0, y = y, w = lvl == 1 and w or math.min(w, 180), h = 1,
                    c = lvl == 1 and "divider" or "accent_dim"}
                y = y + dpx(5, ctx)
            else
                y = y + dpx(3, ctx)
            end
        elseif b.kind == "bullet" then
            local indent = (b.depth or 0) * 14
            local mw = tw(b.mark or "•  ")
            ops[#ops + 1] = {k = "text", x = indent, y = y, s = b.mark, c = b.mark_color or "accent"}
            local tx = indent + mw
            y = linked_lines(ops, b.source, tx, y, math.max(32, w - tx), ctx, uid, {color = fg})
            y = y + dpx(2, ctx)
        elseif b.text then
            y = linked_lines(ops, b.source, 0, y, w, ctx, uid, {color = fg})
            y = y + dpx(3, ctx)
        elseif b.kind == "table" and b.headers then
            y = y + dpx(4, ctx)
            y = y + layout_table(ops, b, y, w, ctx, uid) + dpx(6, ctx)
        elseif b.kind == "code" or b.kind == "table" then
            n = n + 1
            y = y + dpx(4, ctx)
            y = y + layout_code(ops, b.lines, y, w, ctx, uid, n, b.lang, st) + dpx(6, ctx)
        end
    end
    if img_counter then img_counter.n = img_n end
    return y - start
end

local function shift_ops(dst, src, dx, dy)
    for _, op in ipairs(src) do
        op.x = (op.x or 0) + dx
        op.y = (op.y or 0) + dy
        dst[#dst + 1] = op
    end
end

local function layout_entry(e, w, ctx, st, prev)
    local ops = {}
    local h = 0
    local lh = ctx.lh
    local prefs = ctx.prefs or chat_prefs()
    local style = prefs.style
    local show_ts = prefs.show_timestamps and type(e.timestamp) == "string" and e.timestamp ~= ""
    local img_counter = {n = 0}
    local has_imgs = type(e.images) == "table" and #e.images > 0

    local function append_attached_images(dst, x, cy, max_w)
        if not has_imgs then return cy end
        for _, img in ipairs(e.images) do
            img_counter.n = img_counter.n + 1
            cy = cy + dpx(4, ctx)
            cy = cy + layout_image(dst, img, x, cy, max_w, ctx, e.uid, img_counter.n, st)
        end
        return cy
    end

    if e.role == "user" then
        local vpad = dpx(8, ctx)
        if style == "cards" then
            local hdr_h = lh + dpx(10, ctx)
            local card = {k = "border", x = 0, y = 0, w = w, bg = "panel_bg", r = 8, bc = "accent_dim"}
            ops[#ops + 1] = card
            ops[#ops + 1] = {k = "rect", x = 1, y = 1, w = w - 2, h = hdr_h - 1, c = "code_hdr", r = 7}
            ops[#ops + 1] = {k = "rect", x = 1, y = hdr_h, w = w - 2, h = 1, c = "divider"}
            local hy = math.floor((hdr_h - lh) / 2)
            ops[#ops + 1] = {k = "text", x = 12, y = hy, s = "You", c = "accent", bold = true}
            if show_ts then
                ops[#ops + 1] = {k = "text", x = w - tw(e.timestamp) - 12, y = hy, s = e.timestamp, c = "dim"}
            end
            local cy = hdr_h + vpad
            local inner_w = math.max(60, w - 24)
            if e.text and e.text ~= "" then
                local body_ops = {}
                local bh = layout_markdown(body_ops, e.text, 0, inner_w, ctx, e.uid, "ink", st, img_counter)
                shift_ops(ops, body_ops, 12, cy)
                cy = cy + bh
            end
            cy = append_attached_images(ops, 12, cy, inner_w)
            h = cy + vpad
            card.h = h
        elseif style == "flat" then
            local bar = {k = "rect", x = 0, y = 0, w = 3, h = lh, c = "accent", r = 1}
            ops[#ops + 1] = bar
            ops[#ops + 1] = {k = "text", x = 12, y = 0, s = "You", c = "accent", bold = true}
            if show_ts then
                ops[#ops + 1] = {k = "text", x = 12 + tw("You", true) + 10, y = 0, s = e.timestamp, c = "dim"}
            end
            local cy = lh + dpx(3, ctx)
            local inner_w = math.max(60, w - 12)
            if e.text and e.text ~= "" then
                local body_ops = {}
                local bh = layout_markdown(body_ops, e.text, 0, inner_w, ctx, e.uid, "ink", st, img_counter)
                shift_ops(ops, body_ops, 12, cy)
                cy = cy + bh
            end
            cy = append_attached_images(ops, 12, cy, inner_w)
            h = math.max(lh, cy)
            bar.h = h
        else -- "bubbles" (default)
            local top_y = 0
            if show_ts then
                ops[#ops + 1] = {k = "text", x = w - tw(e.timestamp) - 4, y = 0, s = e.timestamp, c = "dim"}
                top_y = lh + 2
            end
            local maxw = math.max(120, math.floor(w * 0.82))
            local has_md_img = e.text and e.text:find("![", 1, true) ~= nil
            local bw = 0
            if e.text and e.text ~= "" then
                local rows = wrap(inline(e.text), maxw - 28)
                for _, row in ipairs(rows) do bw = math.max(bw, tw(row)) end
            end
            if has_imgs or has_md_img then
                bw = math.max(bw, math.min(maxw - 28, 360))
            end
            bw = math.min(maxw, math.max(48, bw + 28))
            local bx = w - bw
            local bubble = {k = "border", x = bx, y = top_y, w = bw, bg = "active_bg", r = 10, bc = "accent_dim"}
            ops[#ops + 1] = bubble
            local cy = top_y + vpad
            local inner_w = math.max(40, bw - 28)
            if e.text and e.text ~= "" then
                if has_md_img then
                    local body_ops = {}
                    local bh = layout_markdown(body_ops, e.text, 0, inner_w, ctx, e.uid, "ink", st, img_counter)
                    shift_ops(ops, body_ops, bx + 14, cy)
                    cy = cy + bh
                else
                    cy = linked_lines(ops, e.text, bx + 14, cy, inner_w, ctx, e.uid, {color = "ink"})
                end
            end
            cy = append_attached_images(ops, bx + 14, cy, inner_w)
            local bh = (cy - top_y) + vpad
            bubble.h = bh
            h = top_y + bh
        end
    elseif e.role == "assistant" then
        local vpad = dpx(8, ctx)
        if style == "cards" then
            local hdr_h = lh + dpx(10, ctx)
            local card = {k = "border", x = 0, y = 0, w = w, bg = "panel_bg", r = 8, bc = "divider"}
            ops[#ops + 1] = card
            ops[#ops + 1] = {k = "rect", x = 1, y = 1, w = w - 2, h = hdr_h - 1, c = "code_hdr", r = 7}
            ops[#ops + 1] = {k = "rect", x = 1, y = hdr_h, w = w - 2, h = 1, c = "divider"}
            local hy = math.floor((hdr_h - lh) / 2)
            ops[#ops + 1] = {k = "circle", x = 14, y = math.floor(hdr_h / 2), r = 4, c = ctx.hcolor}
            ops[#ops + 1] = {k = "text", x = 25, y = hy, s = ctx.label, c = "muted", bold = true}
            if show_ts then
                ops[#ops + 1] = {k = "text", x = w - tw(e.timestamp) - 12, y = hy, s = e.timestamp, c = "dim"}
            end
            local cy = hdr_h + vpad
            local inner_w = math.max(60, w - 24)
            if e.text and e.text ~= "" then
                local body_ops = {}
                local bh = layout_markdown(body_ops, e.text, 0, inner_w, ctx, e.uid, "ink", st, img_counter)
                shift_ops(ops, body_ops, 12, cy)
                cy = cy + bh
            end
            cy = append_attached_images(ops, 12, cy, inner_w)
            h = cy + vpad
            card.h = h
        elseif style == "flat" then
            local bar = {k = "rect", x = 0, y = 0, w = 2, h = lh, c = ctx.hcolor, r = 1}
            ops[#ops + 1] = bar
            local cy = 0
            local inner_w = math.max(60, w - 12)
            if e.text and e.text ~= "" then
                local body_ops = {}
                local bh = layout_markdown(body_ops, e.text, 0, inner_w, ctx, e.uid, "ink", st, img_counter)
                shift_ops(ops, body_ops, 12, cy)
                cy = cy + bh
            end
            cy = append_attached_images(ops, 12, cy, inner_w)
            h = math.max(lh, cy)
            bar.h = h
        else -- "bubbles" (default)
            local cy = 0
            if e.text and e.text ~= "" then
                cy = cy + layout_markdown(ops, e.text, cy, w, ctx, e.uid, "ink", st, img_counter)
            end
            cy = append_attached_images(ops, 0, cy, w)
            h = cy
        end
    elseif e.role == "thinking" then
        local default_open = (prefs.thinking_mode == "expanded")
        local open = is_expanded(st, e.uid, default_open)
        local has = e.text ~= ""
        local label = "Thinking"
        if e.duration_ms and e.duration_ms > 0 then label = label .. ("  %.1fs"):format(e.duration_ms / 1000) end
        if has then
            local _, breaks = e.text:gsub("\n", "")
            label = (open and "▾ " or "▸ ") .. label .. " · " .. (breaks + 1) .. (breaks == 0 and " line" or " lines")
        end
        ops[#ops + 1] = {k = "text", x = 0, y = 0, s = label, c = "dim"}
        if has then
            ops[#ops + 1] = {
                k = "hit", id = "think_" .. e.uid, x = 0, y = 0,
                w = math.min(w, tw(label) + 12), h = lh,
                act = "expand", uid = e.uid, default_open = default_open,
            }
        end
        h = lh
        if open and has then
            local th_ops = {}
            local th_h = layout_markdown(th_ops, e.text, 0, math.max(40, w - 14), ctx, e.uid, "muted", st, img_counter)
            ops[#ops + 1] = {k = "rect", x = 2, y = lh + 4, w = 2, h = math.max(lh, th_h), c = "divider"}
            shift_ops(ops, th_ops, 12, lh + 4)
            h = lh + 8 + math.max(lh, th_h)
        end
    elseif e.role == "tool" then
        local tool_mode = prefs.tool_mode
        local default_open = (tool_mode == "expanded")
        local open = is_expanded(st, e.uid, default_open)
        local compact = (tool_mode == "compact")
        local hh = compact and (lh + dpx(4, ctx)) or (lh + dpx(12, ctx))
        local ty = math.floor((hh - lh) / 2)
        local glyph, gcol = "⋯", "attention"
        if e.done then
            if e.is_error then glyph, gcol = "✗", "exited" else glyph, gcol = "✓", "running" end
        end
        local body = {}
        local bh = 0
        if open then
            local function section(title, text, diff)
                if not text or text == "" then return end
                body[#body + 1] = {k = "text", x = 12, y = hh + bh + 4, s = title, c = "dim"}
                bh = bh + lh + 6
                local box = {k = "rect", x = 10, y = hh + bh, w = w - 20, c = "input_bg", r = 5}
                body[#body + 1] = box
                local bottom = linked_lines(body, text, 18, box.y + 6, w - 36, ctx, e.uid, {
                    mono = true, diff = diff or text:match("^@@") or text:find("\n@@", 1, true),
                    color = title == "Output" and e.is_error and "exited" or "ink",
                })
                box.h = bottom - box.y + 6
                bh = bh + box.h + 4
            end
            section("Changes", e.diff, true)
            local patch = (e.name or ""):match("apply_patch$") ~= nil
            section("Input", e.input, patch)
            section("Output", e.output or (e.done and "" or "(running…)"), patch or e.diff ~= nil)
            if has_imgs then
                local iy = hh + bh + 4
                iy = append_attached_images(body, 12, iy, math.max(60, w - 24))
                bh = iy - hh
            end
            bh = bh + 6
        end
        h = hh + bh
        local name = e.name or "tool"
        if compact and not open then
            local summary = e.target or e.summary or ""
            local gx = 8
            local nx = gx + tw(glyph) + 6
            local sx = nx + tw(name, true) + 8
            local pill_w = sx + 8
            local trunc_sum
            if summary ~= "" and w - sx - 16 > 20 then
                trunc_sum = truncate_chat(summary, w - sx - 16)
                pill_w = math.min(w, sx + tw(trunc_sum) + 12)
            end
            ops[#ops + 1] = {k = "border", x = 0, y = 0, w = pill_w, h = hh, bg = "chip_bg", r = math.floor(hh / 2), bc = "divider"}
            ops[#ops + 1] = {k = "hit", id = "tool_" .. e.uid, x = 0, y = 0, w = pill_w, h = hh, act = "expand", uid = e.uid, default_open = default_open, hover = true}
            ops[#ops + 1] = {k = "text", x = gx, y = ty, s = glyph, c = gcol}
            ops[#ops + 1] = {k = "text", x = nx, y = ty, s = name, c = "accent", bold = true}
            if trunc_sum then
                ops[#ops + 1] = {k = "text", x = sx, y = ty, s = trunc_sum, c = "muted"}
                local ref = e.target and file_ref(e.target, true)
                if ref then ops[#ops + 1] = {k = "link", id = "target_" .. e.uid, ref = ref, x = sx, y = ty, w = tw(trunc_sum), h = lh} end
            end
        else
            ops[#ops + 1] = {k = "border", x = 0, y = 0, w = w, h = h, bg = "panel_bg", r = 7, bc = open and "border_hi" or "divider"}
            ops[#ops + 1] = {k = "hit", id = "tool_" .. e.uid, x = 0, y = 0, w = w, h = hh, act = "expand", uid = e.uid, default_open = default_open, hover = true}
            ops[#ops + 1] = {k = "text", x = 10, y = ty, s = glyph, c = gcol}
            local nx = 10 + tw(glyph) + 8
            ops[#ops + 1] = {k = "text", x = nx, y = ty, s = name, c = "accent", bold = true}
            local sx = nx + tw(name, true) + 10
            local chev = open and "▾" or "▸"
            local count = 0
            for _, v in ipairs({e.input or "", e.output or ""}) do
                if v ~= "" then local _, n = v:gsub("\n", ""); count = count + n + 1 end
            end
            local count_label = count .. (count == 1 and " line" or " lines")
            local end_x = w - tw(chev) - 18
            if end_x - sx > tw(count_label) + 30 then
                end_x = end_x - tw(count_label) - 6
                ops[#ops + 1] = {k = "text", x = end_x, y = ty, s = count_label, c = "dim"}
            end
            local summary, room = e.target or e.summary, end_x - sx - 6
            if summary and summary ~= "" and room > 12 then
                local label = truncate_chat(summary, room)
                ops[#ops + 1] = {k = "text", x = sx, y = ty, s = label, c = "muted"}
                local ref = e.target and file_ref(e.target, true)
                if ref then ops[#ops + 1] = {k = "link", id = "target_" .. e.uid, ref = ref, x = sx, y = ty, w = tw(label), h = lh} end
            end
            ops[#ops + 1] = {k = "text", x = w - tw(chev) - 10, y = ty, s = chev, c = "dim"}
            for _, op in ipairs(body) do ops[#ops + 1] = op end
        end
    elseif e.role == "system" then
        local rows = wrap(e.text, w - 16)
        local more = #rows - 4
        ops[#ops + 1] = {k = "rect", x = 0, y = 0, w = 2, h = math.min(#rows, 4) * lh, c = "panel_border"}
        for i = 1, math.min(#rows, 4) do
            ops[#ops + 1] = {k = "text", x = 10, y = (i - 1) * lh, s = rows[i], c = "dim"}
        end
        h = math.min(#rows, 4) * lh
        if more > 0 then
            ops[#ops + 1] = {k = "text", x = 10, y = h, s = ("… %d more lines"):format(more), c = "dim"}
            h = h + lh
        end
    else -- meta
        local s = "— " .. (e.text or "") .. " —"
        ops[#ops + 1] = {k = "text", x = math.floor((w - tw(s)) / 2), y = 0, s = s, c = "dim"}
        h = lh
    end
    return {h = h, ops = ops}
end

local function gap_before(e, prev, ctx)
    if not prev then return 0 end
    local base
    if prev.role == "header" then base = 6
    elseif e.role == "tool" and prev.role == "tool" then base = 4
    elseif e.role == "user" or prev.role == "user" then base = 16
    elseif e.role == "assistant" and prev.role == "assistant" then base = 8
    else base = 10 end
    return dpx(base, ctx)
end

local function visible(e, entries, i, prefs)
    if e.role == "thinking" then
        if prefs and prefs.thinking_mode == "hidden" then return false end
        -- Empty reasoning stubs are noise, except as the live "thinking" tail.
        if e.text == "" then return i == #entries end
    end
    return true
end

---------------------------------------------------------------------------
-- draw helpers
---------------------------------------------------------------------------
local function req_raf()
    local f = (ui and ui.request_animation_frame) or (d and d.request_animation_frame)
    if f then f() end
end

local function run_ops(st, ops, ox, oy, clip)
    for _, op in ipairs(ops) do
        local k = op.k
        local y = oy + op.y
        if k == "text" then
            if y + 40 >= clip.y and y <= clip.y + clip.h then
                draw_chat_text(ox + op.x, y, op.s, color(op.c), op.bold, op.italic)
            end
        elseif k == "mono" then
            if y + 40 >= clip.y and y <= clip.y + clip.h then
                if d.mono_text then d.mono_text(ox + op.x, y, op.s, color(op.c)) else draw_chat_text(ox + op.x, y, op.s, color(op.c)) end
            end
        elseif k == "image" then
            if y + op.h > clip.y and y < clip.y + clip.h and d.image then
                d.image(op.id, ox + op.x, y, op.w, op.h, op.r or 6, op.tint)
            end
        elseif k == "tint" then
            if y + op.h > clip.y and y < clip.y + clip.h then
                d.rect(ox + op.x, y, op.w, op.h, with_alpha(color(op.c), 0x20))
            end
        elseif k == "link" then
            local x, hy = ox + op.x, math.max(y, clip.y)
            local h = math.min(y + op.h, clip.y + clip.h) - hy
            if h > 0 then
                st.hit_rects[op.id] = {x = x, y = hy, w = op.w, h = h}
                local hit = ui.hit(op.id, x, hy, op.w, h)
                if hit.hovered then
                    if ui.set_cursor then ui.set_cursor("pointer") end
                    d.rect(x, hy, op.w, h, with_alpha(T.theme.accent, 0x25))
                end
                d.rect(x, y + op.h - 1, op.w, 1, with_alpha(T.theme.accent, hit.hovered and 0xff or 0x88))
                if hit.clicked then open_ref(op.ref, st) end
            end
        elseif k == "url_link" then
            local x, hy = ox + op.x, math.max(y, clip.y)
            local h = math.min(y + op.h, clip.y + clip.h) - hy
            if h > 0 then
                st.hit_rects[op.id] = {x = x, y = hy, w = op.w, h = h}
                local hit = ui.hit(op.id, x, hy, op.w, h)
                if hit.hovered then
                    if ui.set_cursor then ui.set_cursor("pointer") end
                    d.rect(x, hy, op.w, h, with_alpha(T.theme.accent, 0x22))
                end
                d.rect(x, y + op.h - 1, op.w, 1, with_alpha(T.theme.accent, hit.hovered and 0xff or 0x88))
                if hit.clicked then
                    clipboard_set(op.url)
                    st.copied = op.id
                end
            end
        elseif k == "rect" then
            d.rect(ox + op.x, y, op.w, op.h, color(op.c), op.r or 0)
        elseif k == "border" then
            d.border(ox + op.x, y, op.w, op.h, color(op.bg), op.r or 6, 1, color(op.bc))
        elseif k == "circle" then
            d.circle(ox + op.x, y, op.r, color(op.c))
        elseif k == "hit" then
            local hy = math.max(y, clip.y)
            local hh = math.min(y + op.h, clip.y + clip.h) - hy
            if hh > 0 then
                st.hit_rects[op.id] = {x = ox + op.x, y = hy, w = op.w, h = hh}
                local hit = ui.hit(op.id, ox + op.x, hy, op.w, hh)
                if hit.hovered then
                    if ui.set_cursor then ui.set_cursor("pointer") end
                    if op.hover then d.rect(ox + op.x + 1, y + 1, op.w - 2, op.h - 2, with_alpha(T.theme.hover_bg, 0x99), 6) end
                end
                if hit.clicked then
                    if op.act == "expand" then
                        st.expanded[op.uid] = not is_expanded(st, op.uid, op.default_open)
                        -- Keep the header in place when opening a large result at the live edge.
                        st.follow, st.to_bottom, st.check_follow = false, false, true
                        req_raf()
                    elseif op.act == "toggle_code" and op.code_key then
                        st.code_expanded = st.code_expanded or {}
                        st.code_expanded[op.code_key] = not st.code_expanded[op.code_key]
                        st.entry_code_rev = st.entry_code_rev or {}
                        st.entry_code_rev[op.uid] = (st.entry_code_rev[op.uid] or 0) + 1
                        st.follow, st.to_bottom, st.check_follow = false, false, true
                        req_raf()
                    elseif op.act == "lightbox" and op.img_info then
                        shared.lightbox = {
                            id = op.img_info.id,
                            w = op.img_info.w,
                            h = op.img_info.h,
                            title = op.img_info.title,
                            path = op.img_info.path,
                        }
                        req_raf()
                    end
                end
            end
        elseif k == "copy" then
            if y >= clip.y and y + op.h <= clip.y + clip.h then
                local hit = ui.hit(op.id, ox + op.x, y, op.w, op.h)
                local copied = st.copied == op.id
                if op.always or hit.hovered or copied then
                    if hit.hovered and ui.set_cursor then ui.set_cursor("pointer") end
                    if hit.hovered or copied then
                        d.rect(ox + op.x, y, op.w, op.h, T.theme.hover_bg, 4)
                    end
                    local lbl = copied and "Copied" or "Copy"
                    draw_chat_text(ox + op.x + math.floor((op.w - tw(lbl)) / 2), y + 2, lbl,
                        copied and T.theme.running or (hit.hovered and T.theme.ink or T.theme.dim))
                end
                if hit.clicked then
                    clipboard_set(op.text)
                    st.copied = op.id
                end
            end
        end
    end
end

local function pill(id, x, y, label, fg, bg, border)
    local w = tw(label) + 18
    local _, lh = measure_chat("M")
    local h = lh + 6
    local hit = ui.hit(id, x, y, w, h)
    d.border(x, y, w, h, hit.hovered and T.theme.hover_bg or bg, math.floor(h / 2), 1, border or bg)
    draw_chat_text(x + 9, y + 3, label, fg)
    if hit.hovered and ui.set_cursor then ui.set_cursor("pointer") end
    return hit, w, h
end

local function toggle_shortcut()
    local c = side2.commands and side2.commands.get and side2.commands.get("harness.toggle_view")
    local sc = c and c.shortcut or ""
    return sc ~= "" and sc or "Alt+V"
end

local function focus_leaf(sid)
    pcall(function()
        if side2.state.terminal then side2.state.terminal(sid) end
        side2.state.focus("terminal")
        local ws = side2.spaces.state()
        local sp
        for _, x in ipairs(ws.spaces or {}) do if x.id == ws.active_space_id then sp = x end end
        for _, tab in ipairs(ws.tabs or {}) do
            if sp and tab.id == sp.active_tab_id then
                for i, n in ipairs(tab.nodes or {}) do
                    if not n.is_split and n.session_id == sid and tab.active_leaf ~= i then
                        local templates = ui.load("templates.lua")
                        side2.spaces.tab_update(tab.id, templates.layout(tab, tab.nodes, i))
                    end
                end
            end
        end
    end)
end

---------------------------------------------------------------------------
-- composer
---------------------------------------------------------------------------
local function comp_insert(c, s)
    c.text = c.text:sub(1, c.cursor) .. s .. c.text:sub(c.cursor + 1)
    c.cursor = c.cursor + #s
end

local function comp_delete(c, a, b) -- delete bytes (a, b], 0-based exclusive/inclusive
    if b <= a then return end
    c.text = c.text:sub(1, a) .. c.text:sub(b + 1)
    c.cursor = a
end

local function prev_char(s, i)
    if i <= 0 then return 0 end
    i = i - 1
    while i > 0 do
        local b = s:byte(i + 1)
        if b < 128 or b >= 192 then break end
        i = i - 1
    end
    return i
end

local function next_char(s, i)
    if i >= #s then return #s end
    return utf8_next(s, i + 1) - 1
end

local function word_back(s, i)
    while i > 0 and s:sub(i, i):match("%s") do i = i - 1 end
    while i > 0 and not s:sub(i, i):match("%s") do i = i - 1 end
    return i
end

local function word_fwd(s, i)
    while i < #s and s:sub(i + 1, i + 1):match("%s") do i = i + 1 end
    while i < #s and not s:sub(i + 1, i + 1):match("%s") do i = i + 1 end
    return i
end

local function line_bounds(s, i) -- 0-based start (bytes before line) and end of the line containing cursor i
    local a = i
    while a > 0 and s:sub(a, a) ~= "\n" do a = a - 1 end
    local b = i
    while b < #s and s:sub(b + 1, b + 1) ~= "\n" do b = b + 1 end
    return a, b
end

-- The view is keyed by (host, sid). Keep a submission at the front until
-- Enter has been sent so another body cannot join the same line.
local function send_next(v, host, sid)
    local function write(data)
        -- The native send binding resolves the active workspace on every call.
        if api_info().host ~= host then
            v.submissions = nil
            notify("Host changed. Submission stopped. Check the original terminal before retrying.")
            return false
        end
        local ok, result, err = pcall(send_fn(), sid, data)
        if not ok or result == false or err or api_info().host ~= host then
            v.submissions = nil
            notify("Could not send to terminal #" .. sid .. " — " .. tostring(err or result or "disconnected"))
            return false
        end
        return true
    end

    local body = v.submissions[1]
    if body:find("\n", 1, true) then body = "\27[200~" .. body .. "\27[201~" end
    if not write(body) then return false end
    -- Ink/TUI harnesses can treat a CR sent with the body as part of a paste.
    after(60, function()
        if not write("\r") then return end
        table.remove(v.submissions, 1)
        if #v.submissions > 0 then send_next(v, host, sid) end
    end)
    return true
end

function M.submit(sid, text)
    local host = api_info().host
    if not host or not send_fn() or not text or text:match("^%s*$") then return false end
    local v = view(sid, host)
    v.submissions = v.submissions or {}
    table.insert(v.submissions, text)
    if #v.submissions == 1 and not send_next(v, host, sid) then return false end
    local hist = v.history or {}
    v.history = hist
    if hist[#hist] ~= text then hist[#hist + 1] = text end
    while #hist > 100 do table.remove(hist, 1) end
    return true
end

local function history_step(st, sid, dir)
    local hist = view(sid).history or {}
    if #hist == 0 then return false end
    local c = st.comp
    if not st.hist_idx then
        if dir > 0 then return false end
        st.hist_draft = c.text
        st.hist_idx = #hist + 1
    end
    local idx = st.hist_idx + dir
    if idx < 1 then return true end
    if idx > #hist then
        st.hist_idx = nil
        c.text = st.hist_draft or ""
    else
        st.hist_idx = idx
        c.text = hist[idx]
    end
    c.cursor = #c.text
    return true
end

local function composer_key(st, sid, ev)
    local c = st.comp
    local k = ev.key
    local ctrl = ev.ctrl and not ev.alt and not ev.super
    if ev.alt or ev.super then return false end
    if k == "Return" or k == "Keypad Enter" or (ctrl and k == "J") then
        if ev.shift or k == "J" then
            comp_insert(c, "\n")
        elseif not c.text:match("^%s*$") then
            local text = c.text
            if M.submit(sid, text) then
                st.pending = {text = text, users = st.user_count or 0}
                c.text, c.cursor = "", 0
                st.hist_idx = nil
                st.follow = true
            end
        end
        return true
    elseif k == "Escape" then
        if c.text ~= "" then c.text, c.cursor = "", 0; st.hist_idx = nil; return true end
        return false -- reaches the agent (interrupt)
    elseif k == "Backspace" then
        if ctrl then comp_delete(c, word_back(c.text, c.cursor), c.cursor)
        else comp_delete(c, prev_char(c.text, c.cursor), c.cursor) end
        return true
    elseif k == "Delete" then
        comp_delete(c, c.cursor, next_char(c.text, c.cursor))
        return true
    elseif k == "Left" then
        c.cursor = ctrl and word_back(c.text, c.cursor) or prev_char(c.text, c.cursor)
        return true
    elseif k == "Right" then
        c.cursor = ctrl and word_fwd(c.text, c.cursor) or next_char(c.text, c.cursor)
        return true
    elseif k == "Home" then
        c.cursor = (line_bounds(c.text, c.cursor))
        return true
    elseif k == "End" then
        local _, b = line_bounds(c.text, c.cursor)
        c.cursor = b
        return true
    elseif k == "Up" or k == "Down" then
        local a, b = line_bounds(c.text, c.cursor)
        if k == "Up" then
            if a == 0 then return history_step(st, sid, -1) or true end
            local pa = line_bounds(c.text, a - 1)
            c.cursor = math.min(a - 1, pa + (c.cursor - a))
        else
            if b >= #c.text then return history_step(st, sid, 1) or true end
            local _, nb = line_bounds(c.text, b + 1)
            c.cursor = math.min(nb, b + 1 + (c.cursor - a))
        end
        return true
    elseif k == "PageUp" or k == "PageDown" then
        local step = math.max(40, (st.stream_r and st.stream_r.h or 200) - 40)
        st.scroll = (st.scroll or 0) + (k == "PageUp" and -step or step)
        st.follow = false
        st.check_follow = true
        return true
    elseif (ctrl and k == "V") or (ev.shift and k == "Insert") then
        local clip = clipboard_get():gsub("\r\n", "\n")
        if clip ~= "" then comp_insert(c, clip) end
        return true
    elseif ctrl and k == "W" then
        comp_delete(c, word_back(c.text, c.cursor), c.cursor)
        return true
    elseif ctrl and k == "U" then
        local a = line_bounds(c.text, c.cursor)
        comp_delete(c, a, c.cursor)
        return true
    elseif ctrl and k == "K" then
        local _, b = line_bounds(c.text, c.cursor)
        comp_delete(c, c.cursor, math.max(b, c.cursor + (b == c.cursor and 1 or 0)))
        return true
    elseif ctrl and k == "A" then
        c.cursor = (line_bounds(c.text, c.cursor))
        return true
    elseif ctrl and k == "E" then
        local _, b = line_bounds(c.text, c.cursor)
        c.cursor = b
        return true
    elseif k == "Tab" or ev.ctrl then
        return false -- Shift+Tab mode switches, Ctrl+C interrupts, global Ctrl chords
    end
    return true -- swallow plain keys (their text arrives as a "text" event)
end

-- Visual rows of the composer: {{a, b, s}} with 0-based byte offsets a..b.
local function composer_rows(text, maxw)
    local rows = {}
    local base = 0
    for line in (text .. "\n"):gmatch("(.-)\n") do
        if line == "" then
            rows[#rows + 1] = {a = base, b = base, s = ""}
        else
            for _, r in ipairs(wrap_ranges(line, maxw)) do
                rows[#rows + 1] = {a = base + r[1] - 1, b = base + r[2], s = line:sub(r[1], r[2])}
            end
        end
        base = base + #line + 1
    end
    return rows
end

local function draw_composer(st, sid, r, focused, ctx, rows)
    local th = T.theme
    local c = st.comp
    local lh = ctx.lh
    local hit = ui.hit("composer", r.x, r.y, r.w, r.h)
    if hit.hovered and ui.set_cursor then ui.set_cursor("text") end
    d.border(r.x, r.y, r.w, r.h, th.input_bg, 10, 1, focused and th.accent or th.panel_border)
    local tx, ty = r.x + 12, r.y + 9
    local max_rows = math.max(1, math.floor((r.h - 18) / lh))
    -- cursor row
    -- cursor row: last row starting at or before the cursor (a cursor on a
    -- soft-wrap boundary belongs to the following row)
    local crow = 1
    for i, row in ipairs(rows) do
        if row.a <= c.cursor then crow = i else break end
    end
    st.comp_top = st.comp_top or 1
    if crow < st.comp_top then st.comp_top = crow end
    if crow > st.comp_top + max_rows - 1 then st.comp_top = crow - max_rows + 1 end
    st.comp_top = math.max(1, math.min(st.comp_top, math.max(1, #rows - max_rows + 1)))
    d.push_clip(r.x + 2, r.y + 2, r.w - 76, r.h - 4)
    if c.text == "" then
        draw_chat_text(tx, ty, ("Message %s…   Enter send · Shift+Enter newline · %s terminal"):format(ctx.label, toggle_shortcut()), th.dim)
    end
    for i = st.comp_top, math.min(#rows, st.comp_top + max_rows - 1) do
        local row = rows[i]
        local y = ty + (i - st.comp_top) * lh
        if row.s ~= "" then draw_chat_text(tx, y, (row.s:gsub("%s+$", "")), th.ink) end
        if focused and i == crow then
            local cx = tx + measure_chat(c.text:sub(row.a + 1, c.cursor))
            d.rect(cx, y, 2, lh, th.accent, 1)
        end
    end
    d.pop_clip()
    local can_send = not c.text:match("^%s*$")
    local b = T.button("composer_send", {x = r.x + r.w - 66, y = r.y + r.h - lh - 16, w = 56, h = lh + 8}, "Send", {
        bg = can_send and th.accent_dim or th.hover_bg, fg = can_send and th.accent or th.dim, radius = 6,
    })
    if b.clicked and can_send then
        local text = c.text
        if M.submit(sid, text) then
            st.pending = {text = text, users = st.user_count or 0}
            c.text, c.cursor = "", 0
            st.follow = true
        end
    end
    if hit.clicked then focus_leaf(sid) end
    return #rows
end

---------------------------------------------------------------------------
-- pane: init / draw / on_event
---------------------------------------------------------------------------
function M.init(st)
    st._hv = true
    st.scroll = 0
    st.follow = true
    st.expanded = {}
    st.code_expanded = {}
    st.entry_code_rev = {}
    st.comp = {text = "", cursor = 0}
    st.cache = {}
end

local STATUS = {
    working = {"Working", "running"}, blocked = {"Needs input", "attention"},
    idle = {"Idle", "muted"}, exited = {"Exited", "exited"}, unknown = {"Idle", "muted"},
}

local function draw_header(st, sid, r, ctx, rs, status_key)
    local th = T.theme
    local lh = ctx.lh
    d.rect(r.x, r.y, r.w, r.h, th.header_bg)
    d.rect(r.x, r.y + r.h - 1, r.w, 1, th.divider)
    local y = r.y + math.floor((r.h - lh) / 2)
    -- harness badge
    local bw = tw(ctx.label, true) + 26
    d.border(r.x + 10, y - 3, bw, lh + 6, with_alpha(ctx.hcolor, 0x22), math.floor((lh + 6) / 2), 1, with_alpha(ctx.hcolor, 0x88))
    d.circle(r.x + 21, y + math.floor(lh / 2), 4, ctx.hcolor)
    draw_chat_text(r.x + 30, y, ctx.label, th.ink, true)
    local x = r.x + 10 + bw + 10
    -- right side: Raw PTY button, status pill
    local raw_label = "Raw PTY (" .. toggle_shortcut() .. ")"
    local rw = math.max(tw(raw_label), d.measure_text(raw_label)) + 20
    local rb = T.button("hv_raw", {x = r.x + r.w - rw - 8, y = y - 4, w = rw, h = lh + 8}, raw_label, {
        bg = th.hover_bg, fg = th.muted, radius = 6,
    })
    if rb.clicked then
        M.set_mode(sid, "raw")
        focus_leaf(sid)
    end
    local sdef = STATUS[status_key] or STATUS.unknown
    local slabel = sdef[1]
    local scol = th[sdef[2]] or th.muted
    local sw = tw(slabel) + 28
    local sx = r.x + r.w - rw - 16 - sw
    d.border(sx, y - 3, sw, lh + 6, with_alpha(scol, 0x1c), math.floor((lh + 6) / 2), 1, with_alpha(scol, 0x66))
    d.circle(sx + 12, y + math.floor(lh / 2), 4, scol)
    draw_chat_text(sx + 21, y, slabel, scol)
    -- model · session
    local meta = rs and rs.reader and rs.reader.meta or {}
    local bits = {}
    if meta.model then bits[#bits + 1] = meta.model end
    local id = (rs and rs.ext ~= "" and rs.ext) or meta.session_id
    if id then bits[#bits + 1] = short_id(id) end
    if rs and rs.how == "cwd" then bits[#bits + 1] = "latest in " .. T.short_path(rs.cwd) end
    local info = table.concat(bits, "  ·  ")
    local room = sx - x - 10
    if info ~= "" and room > 40 then draw_chat_text(x, y, truncate_chat(info, room), th.dim) end
end

-- Why there is nothing to show yet. Returns title, subtitle.
function M.notice_text(sid, harness, rs)
    local host = host_name()
    local remote = host ~= "local"
    if remote and not has_remote_tail() then
        return "Chat view is not available on " .. host,
            "This side2 daemon cannot stream transcripts (needs transcript_tail). Use the raw terminal."
    end
    if not harness then
        return "No Claude / Codex / Antigravity session detected in this pane",
            "Pick the agent running here, or go back to the raw terminal."
    end
    local label = HT.LABELS[harness] or harness
    local sub
    if rs and rs.ext and rs.ext ~= "" then sub = "session " .. short_id(rs.ext)
    elseif rs and rs.cwd and rs.cwd ~= "" then sub = "newest session in " .. T.short_path(rs.cwd) end
    if remote then
        return ("Waiting for %s transcript on %s…"):format(label, host), sub
    end
    return ("Waiting for %s transcript…"):format(label), sub
end

local PICK = {{"claude", "Claude Code"}, {"codex", "Codex"}, {"agy", "Antigravity"}}

local function draw_notice(st, sid, area, ctx, msg, sub, harness)
    local th = T.theme
    local lh = ctx.lh
    local bh, gap = lh + 10, 8
    -- buttons: one per agent (the current one highlighted) + Raw PTY
    local buttons = {}
    if not (is_remote() and not has_remote_tail()) then
        for _, p in ipairs(PICK) do buttons[#buttons + 1] = {id = p[1], label = p[2]} end
    end
    buttons[#buttons + 1] = {id = "raw", label = "Raw PTY (" .. toggle_shortcut() .. ")"}
    local max_w = math.max(120, area.w - 32)
    -- greedy rows of buttons that fit inside the card
    local rows, row, row_w = {}, {}, 0
    for _, b in ipairs(buttons) do
        b.w = tw(b.label) + 24
        local need = (#row > 0 and gap or 0) + b.w
        if #row > 0 and row_w + need > max_w - 32 then
            rows[#rows + 1] = {items = row, w = row_w}
            row, row_w, need = {}, 0, b.w
        end
        row[#row + 1] = b
        row_w = row_w + need
    end
    rows[#rows + 1] = {items = row, w = row_w}
    local widest = 0
    for _, r in ipairs(rows) do widest = math.max(widest, r.w) end
    local card_w = math.max(tw(msg), sub and tw(sub) or 0, widest) + 48
    card_w = math.min(max_w, math.max(math.min(max_w, 360), card_w))
    local card_h = 16 + lh + (sub and (lh + 6) or 0) + 18 + #rows * (bh + gap) - gap + 16
    local cx = area.x + math.floor((area.w - card_w) / 2)
    local cy = area.y + math.max(8, math.floor((area.h - card_h) / 2))
    d.shadow(cx, cy, card_w, card_h, 10, 12, th.shadow)
    d.border(cx, cy, card_w, card_h, th.panel_bg, 10, 1, th.panel_border)
    local y = cy + 16
    local m = truncate_chat(msg, card_w - 24)
    draw_chat_text(cx + math.max(12, math.floor((card_w - tw(m, true)) / 2)), y, m, th.ink, true)
    y = y + lh + 6
    if sub then
        local sb = truncate_chat(sub, card_w - 24)
        draw_chat_text(cx + math.max(12, math.floor((card_w - tw(sb)) / 2)), y, sb, th.dim)
        y = y + lh
    end
    y = y + 18
    st.notice_buttons = {}
    for _, r in ipairs(rows) do
        local bx = cx + math.max(12, math.floor((card_w - r.w) / 2))
        for _, b in ipairs(r.items) do
            local cur = b.id == harness
            local col = b.id == "raw" and th.muted or harness_color(b.id)
            local rect = {x = bx, y = y, w = math.min(b.w, card_w - 24), h = bh}
            local hit = T.button("hv_pick_" .. b.id, rect, b.label, {
                bg = cur and with_alpha(col, 0x33) or th.hover_bg, fg = b.id == "raw" and th.muted or th.ink,
                border = with_alpha(col, cur and 0xcc or 0x66), radius = 6,
            })
            st.notice_buttons[b.id] = rect
            if hit.clicked then
                if b.id == "raw" then
                    M.set_mode(sid, "raw")
                    shared.forced[sid] = nil
                else
                    M.pick(sid, b.id)
                end
                focus_leaf(sid)
            end
            bx = bx + b.w + gap
        end
        y = y + bh + gap
    end
end

local function draw_lightbox(st, r, ctx)
    local lb = shared.lightbox
    if not lb then
        st.lightbox_card_r, st.lightbox_close_r, st.lightbox_copy_r = nil, nil, nil
        return
    end
    local th = T.theme
    local lh = ctx.lh
    d.rect(r.x, r.y, r.w, r.h, th.overlay or 0x060a0ecc)
    local bg_hit = ui.hit("hv_lb_backdrop", r.x, r.y, r.w, r.h)

    local margin = math.min(24, math.floor(math.min(r.w, r.h) * 0.06))
    local hdr_h = lh + 16
    local pad = 12
    local max_cw = math.max(160, r.w - margin * 2)
    local max_ch = math.max(120, r.h - margin * 2)
    local avail_iw = math.max(40, max_cw - pad * 2)
    local avail_ih = math.max(40, max_ch - hdr_h - pad * 2)
    local iw, ih = math.max(1, lb.w or 1), math.max(1, lb.h or 1)
    local scale = math.min(avail_iw / iw, avail_ih / ih, 4.0)
    local draw_w = math.max(16, math.floor(iw * scale + 0.5))
    local draw_h = math.max(16, math.floor(ih * scale + 0.5))
    local card_w = math.min(max_cw, math.max(math.min(max_cw, 320), draw_w + pad * 2))
    local card_h = math.min(max_ch, hdr_h + draw_h + pad * 2)
    local cx = r.x + math.floor((r.w - card_w) / 2)
    local cy = r.y + math.floor((r.h - card_h) / 2)

    st.lightbox_card_r = {x = cx, y = cy, w = card_w, h = card_h}
    ui.hit("hv_lb_card", cx, cy, card_w, card_h)

    d.shadow(cx, cy, card_w, card_h, 10, 16, th.shadow)
    d.border(cx, cy, card_w, card_h, th.panel_bg, 10, 1, th.border_hi)
    d.rect(cx + 1, cy + 1, card_w - 2, hdr_h - 1, th.header_bg or th.panel_bg, 9)
    d.rect(cx + 1, cy + hdr_h, card_w - 2, 1, th.divider)

    local hy = cy + math.floor((hdr_h - lh) / 2)
    local close_w = math.max(lh + 12, d.measure_text("✕") + 16)
    local close_r = {x = cx + card_w - close_w - 8, y = cy + 4, w = close_w, h = hdr_h - 8}
    st.lightbox_close_r = close_r
    local close_hit = T.button("hv_lb_close", close_r, "✕", {
        bg = th.hover_bg, fg = th.ink, radius = 6,
    })

    local right_x = close_r.x - 8
    st.lightbox_copy_r = nil
    local copy_hit
    if type(lb.path) == "string" and lb.path ~= "" then
        local clbl = lb.copied and "Copied" or "Copy Path"
        local cw = math.max(tw(clbl), d.measure_text(clbl)) + 18
        local copy_r = {x = right_x - cw, y = cy + 4, w = cw, h = hdr_h - 8}
        st.lightbox_copy_r = copy_r
        copy_hit = T.button("hv_lb_copy", copy_r, clbl, {
            bg = th.hover_bg, fg = lb.copied and th.running or th.ink, radius = 6,
        })
        right_x = copy_r.x - 10
    end

    local title = ("%s  ·  %d×%d"):format(lb.title or "Image", lb.w or 0, lb.h or 0)
    local room = right_x - (cx + 12)
    if room > 24 then
        draw_chat_text(cx + 12, hy, truncate_chat(title, room), th.ink, true)
    end

    local ix = cx + math.floor((card_w - draw_w) / 2)
    local iy = cy + hdr_h + math.floor((card_h - hdr_h - draw_h) / 2)
    if d.image and lb.id then
        d.image(lb.id, ix, iy, draw_w, draw_h, 6)
    end

    if copy_hit and copy_hit.clicked then
        clipboard_set(lb.path)
        lb.copied = true
        notify("Copied image path: " .. lb.path)
    elseif close_hit.clicked or bg_hit.clicked then
        shared.lightbox = nil
        req_raf()
    end
end

-- Pane draw: mounted by M.draw_leaf via ui.mount.
function M.draw(st, dd, r, sid, node, summary, info)
    if not st._hv then M.init(st) end
    local th = T.theme
    local lh, cw, mlh = check_font()
    local prefs = chat_prefs()
    local pkey = prefs_cache_key(prefs)
    local cur_host = host_name()
    local v = view(sid)
    if st.session_view ~= v then
        M.init(st)
        v.comp = v.comp or {text = "", cursor = 0}
        v.expanded = v.expanded or {}
        v.code_expanded = v.code_expanded or {}
        st.comp, st.expanded, st.code_expanded, st.session_view = v.comp, v.expanded, v.code_expanded, v
        st.entry_code_rev = {}
        st.hist_idx, st.pending, st.last_reader, st.unseen, st.to_bottom = nil, nil, nil, false, false
    end
    st.sid, st.rect = sid, r
    shared.seen[sid] = {node, summary}
    local rs = M.reader_for(sid, node, summary)
    if rs then rs.unseen_ticks = 0 end
    drain_pushes()
    ensure_loop()
    local reader = rs and rs.reader
    st.cwd = reader and reader.meta.cwd or rs and rs.cwd
    local harness = rs and rs.harness or M.harness_of(node, summary, status_of(sid), sid)
    local decode_budget = {used = 0, limit = MAX_DECODES_PER_FRAME, more = false}
    local ctx = {
        lh = lh, cw = cw, mlh = mlh,
        label = harness and (HT.LABELS[harness] or harness) or "Agent",
        hcolor = harness_color(harness), harness = harness,
        prefs = prefs, dscale = prefs.dscale,
        decode_budget = decode_budget,
    }
    info = info or api_info()
    local focused = info.focus == "terminal" and info.session == sid
    st.focused = focused

    -- status
    local status = status_of(sid)
    local skey = status.agent_state
    if not skey or skey == "unknown" then skey = reader and reader.meta.status_hint or "idle" end
    if summary and summary.alive == false then skey = "exited" end

    d.rect(r.x, r.y, r.w, r.h, th.editor_bg)
    if focused then d.rect(r.x, r.y, r.w, 2, th.accent) end

    local hh = lh + 18
    local pad = 14
    local avail_comp_w = math.max(120, r.w - pad * 2)
    local col_comp_w = prefs.max_width and math.min(avail_comp_w, prefs.max_width) or avail_comp_w
    local comp_x = r.x + pad + math.floor((avail_comp_w - col_comp_w) / 2)
    local rows = composer_rows(st.comp.text, math.max(40, col_comp_w - 94))
    local comp_h = math.min(6, math.max(1, #rows)) * lh + 18
    local header_r = {x = r.x, y = r.y, w = r.w, h = hh}
    local comp_r = {x = comp_x, y = r.y + r.h - comp_h - pad, w = col_comp_w, h = comp_h}
    local banner_h = skey == "blocked" and (lh + 16) or 0
    local stream_r = {x = r.x, y = r.y + hh, w = r.w, h = math.max(10, comp_r.y - (r.y + hh) - 8 - banner_h)}
    st.stream_r = stream_r

    draw_header(st, sid, header_r, ctx, rs, skey)

    -- stream layout (constrained & centered by chat_max_width)
    local avail_w = math.max(80, stream_r.w - pad * 2 - 8)
    local content_w = prefs.max_width and math.min(avail_w, prefs.max_width) or avail_w
    local ox = stream_r.x + pad + math.floor((avail_w - content_w) / 2)
    st.content_w, st.content_x = content_w, ox

    local entries = reader and reader.entries or {}
    local cache = st.cache
    if cache.w ~= content_w or cache.font ~= font_key or cache.reader ~= reader
        or cache.prefs ~= pkey or cache.host ~= cur_host then
        st.cache = {w = content_w, font = font_key, reader = reader, prefs = pkey, host = cur_host, items = {}}
        cache = st.cache
    end
    local items = cache.items
    if reader and reader.dropped ~= cache.dropped then
        local first_uid = entries[1] and entries[1].uid or 0
        for uid in pairs(items) do
            if uid < first_uid then items[uid], st.expanded[uid] = nil, nil end
        end
        cache.dropped = reader.dropped
    end
    local y = dpx(12, ctx)
    local laid = {}
    if reader and (reader.dropped > 0 or reader.truncated_head) then
        laid[#laid + 1] = {y = y, l = {h = lh, ops = {{k = "text", x = math.floor((content_w - tw("Earlier history not shown")) / 2), y = 0,
            s = "Earlier history not shown", c = "dim"}}}}
        y = y + lh + dpx(12, ctx)
    end
    local prev
    local users = 0
    local function make_turn_header(ts)
        local hops = {
            {k = "circle", x = 5, y = math.floor(lh / 2), r = 4, c = ctx.hcolor},
            {k = "text", x = 16, y = 0, s = ctx.label, c = "muted", bold = true},
        }
        if prefs.show_timestamps and type(ts) == "string" and ts ~= "" then
            hops[#hops + 1] = {k = "text", x = 16 + tw(ctx.label, true) + 10, y = 0, s = ts, c = "dim"}
        end
        return {h = lh, ops = hops}
    end
    for i, e in ipairs(entries) do
        if e.role == "user" then users = users + 1 end
        if visible(e, entries, i, prefs) then
            -- agent turn header before the first reply item after a prompt
            -- (in "cards" style, assistant cards already include their own role header bar)
            local skip_hdr = (prefs.style == "cards" and e.role == "assistant")
            if not skip_hdr and e.role ~= "user" and e.role ~= "meta" and e.role ~= "system"
                and (not prev or prev.role == "user") then
                y = y + (prev and dpx(16, ctx) or 0)
                laid[#laid + 1] = {y = y, l = make_turn_header(e.timestamp)}
                y = y + lh
                prev = {role = "header"}
            end
            local default_open = (e.role == "thinking" and prefs.thinking_mode == "expanded")
                or (e.role == "tool" and prefs.tool_mode == "expanded")
            local ex = is_expanded(st, e.uid, default_open)
            local crev = (st.entry_code_rev and st.entry_code_rev[e.uid]) or 0
            local c = items[e.uid]
            if not c or c.v ~= e.v or c.ex ~= ex or c.prev_role ~= (prev and prev.role)
                or c.code_rev ~= crev or c.has_pending_img then
                ctx.has_pending_img = false
                c = layout_entry(e, content_w, ctx, st, prev)
                c.v, c.ex, c.prev_role, c.code_rev = e.v, ex, prev and prev.role, crev
                c.has_pending_img = ctx.has_pending_img
                items[e.uid] = c
            end
            y = y + gap_before(e, prev, ctx)
            laid[#laid + 1] = {y = y, l = c, uid = e.uid}
            y = y + c.h
            prev = e
        end
    end
    st.user_count = users
    -- optimistic bubble for a just-sent prompt until the transcript shows it
    if st.pending and users > st.pending.users then st.pending = nil end
    if st.pending then
        local pl = layout_entry({role = "user", text = st.pending.text, uid = -1}, content_w, ctx, st, prev)
        y = y + dpx(16, ctx)
        laid[#laid + 1] = {y = y, l = pl, faded = true}
        y = y + pl.h
    end
    -- live working indicator
    if skey == "working" and (not prev or prev.role ~= "thinking" or prev.text ~= "") then
        y = y + dpx(10, ctx)
        local dots = ("●"):rep(1 + (math.floor(os.clock() * 3) % 3))
        laid[#laid + 1] = {y = y, l = {h = lh, ops = {{k = "text", x = 0, y = 0, s = ctx.label .. " is working " .. dots, c = "dim"}}}}
        y = y + lh
    end
    local content_h = y + dpx(16, ctx)

    -- empty state: explain why, offer the agent picker and the way back
    st.notice = nil
    if not reader then
        local msg, sub = M.notice_text(sid, harness, rs)
        st.notice = msg
        draw_notice(st, sid, stream_r, ctx, msg, sub, harness)
    end

    -- scrolling
    local max_scroll = math.max(0, content_h - stream_r.h)
    if not st.follow and st.last_reader == reader and reader and st.last_rev ~= reader.rev then
        for _, item in ipairs(laid) do
            if item.uid and item.uid == st.anchor_uid then
                st.scroll = st.scroll + item.y - st.anchor_y
                break
            end
        end
    end
    if st.follow then
        if st.to_bottom and max_scroll - st.scroll > 2 then
            st.scroll = st.scroll + math.ceil((max_scroll - st.scroll) * 0.45)
            req_raf()
        else
            st.scroll, st.to_bottom = max_scroll, false
        end
    else
        st.to_bottom = false
    end
    st.scroll = math.max(0, math.min(max_scroll, st.scroll or 0))
    if st.check_follow then
        st.check_follow = false
        st.follow = st.scroll >= max_scroll - 2
    end
    st.max_scroll, st.content_h = max_scroll, content_h
    if st.follow or st.last_reader ~= reader then st.unseen = false
    elseif reader and reader.rev ~= st.last_rev then st.unseen = true end
    st.last_reader, st.last_rev = reader, reader and reader.rev

    st.hit_rects = {}
    d.push_clip(stream_r.x, stream_r.y, stream_r.w, stream_r.h)
    local oy = stream_r.y - st.scroll
    st.anchor_uid = nil
    for _, it in ipairs(laid) do
        local top = oy + it.y
        if top + it.l.h >= stream_r.y and top <= stream_r.y + stream_r.h then
            if not st.anchor_uid and it.uid then st.anchor_uid, st.anchor_y = it.uid, it.y end
            run_ops(st, it.l.ops, ox, top, stream_r)
            if it.faded then d.rect(ox, top, content_w, it.l.h, with_alpha(th.editor_bg, 0x77)) end
        end
    end
    -- scrollbar
    if max_scroll > 0 then
        local th_h = math.max(24, math.floor(stream_r.h * stream_r.h / content_h))
        local ty = stream_r.y + math.floor((stream_r.h - th_h) * st.scroll / max_scroll)
        d.rect(stream_r.x + stream_r.w - 6, ty, 4, th_h, th.scrollbar, 2)
    end
    d.pop_clip()

    -- jump to latest
    st.jump_r = nil
    if not st.follow and max_scroll - st.scroll > 4 then
        local lbl = st.unseen and "↓ New messages" or "↓ Jump to latest"
        local w = tw(lbl) + 24
        local jx = stream_r.x + math.max(0, stream_r.w - w - pad)
        local jy = stream_r.y + stream_r.h - lh - 18
        d.shadow(jx, jy, w, lh + 10, 8, 8, th.shadow)
        local hit = pill("hv_jump", jx, jy, lbl, st.unseen and th.accent or th.ink, th.panel_bg, th.border_hi)
        st.jump_r = {x = jx, y = jy, w = w, h = lh + 10}
        if hit.clicked then
            st.follow, st.to_bottom, st.unseen = true, true, false
            req_raf()
        end
    end

    -- blocked banner
    if banner_h > 0 then
        local br = {x = comp_r.x, y = comp_r.y - banner_h - 4, w = comp_r.w, h = banner_h}
        d.border(br.x, br.y, br.w, br.h, with_alpha(th.attention, 0x1e), 8, 1, with_alpha(th.attention, 0x88))
        local msg = "Waiting for approval in the terminal"
        draw_chat_text(br.x + 12, br.y + 8, truncate_chat(msg, br.w - 150), th.attention)
        local bl = "Open terminal"
        local bw_btn = math.max(tw(bl), d.measure_text(bl)) + 22
        local b = T.button("hv_blocked_raw", {x = br.x + br.w - bw_btn - 8, y = br.y + 4, w = bw_btn, h = lh + 8}, bl, {
            bg = th.hover_bg, fg = th.ink, radius = 6,
        })
        if b.clicked then M.set_mode(sid, "raw"); focus_leaf(sid) end
    end

    st.comp_rows = draw_composer(st, sid, comp_r, focused, ctx, rows)
    st.comp_r = comp_r

    if shared.lightbox then
        draw_lightbox(st, r, ctx)
    else
        st.lightbox_card_r, st.lightbox_close_r, st.lightbox_copy_r = nil, nil, nil
    end

    if decode_budget.more then
        req_raf()
    end
end

function M.on_event(st, ev)
    if not st or not st._hv then
        if shared.lightbox and ev.kind == "key" and ev.key == "Escape" then
            shared.lightbox = nil
            req_raf()
            return true
        end
        -- Root-level hook: Alt+V fallback when there is no command registry.
        if not (side2.commands and side2.commands.get and side2.commands.get("harness.toggle_view"))
            and ev.kind == "key" and ev.alt and not ev.ctrl and (ev.key == "V" or ev.key == "v") then
            return M.toggle_focused() ~= nil
        end
        return false
    end
    local r = st.rect
    if not r then return false end
    if shared.lightbox then
        if ev.kind == "key" then
            if ev.key == "Escape" then
                shared.lightbox = nil
                req_raf()
            end
            return true
        elseif ev.kind == "text" then
            return true
        elseif ev.kind == "wheel" then
            if T.inside(r, ev.x, ev.y) then return true end
            return false
        elseif ev.kind == "down" then
            if (ev.button or 1) == 1 and T.inside(r, ev.x, ev.y) then
                if st.lightbox_card_r and not T.inside(st.lightbox_card_r, ev.x, ev.y) then
                    shared.lightbox = nil
                    req_raf()
                end
                return true
            end
            return false
        end
    end
    local sid = st.sid
    if ev.kind == "wheel" then
        if not T.inside(r, ev.x, ev.y) then return false end
        if st.stream_r and T.inside(st.stream_r, ev.x, ev.y) then
            local max_scroll = st.max_scroll or 0
            if max_scroll > 0 then
                st.scroll = math.max(0, math.min(max_scroll, (st.scroll or 0) - math.floor((ev.delta or 0) * 48)))
                st.follow = st.scroll >= max_scroll - 2
            end
        end
        return true -- never scroll the hidden PTY underneath
    elseif ev.kind == "down" then
        if T.menu_open and T.menu_open() then return false end
        if (ev.button or 1) == 1 and T.inside(r, ev.x, ev.y) then
            focus_leaf(sid)
            return true
        end
        return false
    elseif ev.kind == "key" or ev.kind == "text" then
        local info = api_info()
        if not (info.focus == "terminal" and info.session == sid) then return false end
        if M.mode(sid) ~= "chat" then return false end
        if ev.kind == "text" then
            local s = ev.key or ev.text or ""
            if s == "" then return true end
            comp_insert(st.comp, s)
            st.hist_idx = nil
            return true
        end
        return composer_key(st, sid, ev)
    end
    return false
end

---------------------------------------------------------------------------
-- leaf entrypoint + raw-mode pill
---------------------------------------------------------------------------
function M.draw_pill(dd, r, sid)
    local th = T.theme
    local _, lh = d.measure_text("M")
    local seg = {"Chat", "Terminal"}
    local w1, w2 = d.measure_text(seg[1]) + 16, d.measure_text(seg[2]) + 16
    local w, h = w1 + w2 + 4, lh + 6
    local x, y = r.x + r.w - w - 12, r.y + 8
    if r.w < w + 40 or r.h < h + 20 then return nil end
    local hit = ui.hit("hv_pill_" .. sid, x, y, w, h)
    local hot = hit.hovered
    if hot and ui.set_cursor then ui.set_cursor("pointer") end
    local a = hot and 0xf0 or 0xa0
    d.border(x, y, w, h, with_alpha(th.panel_bg, a), math.floor(h / 2), 1, with_alpha(hot and th.accent or th.panel_border, a))
    d.text(x + 10, y + 3, seg[1], hot and th.accent or with_alpha(th.muted, a))
    d.rect(x + w1 + 1, y + 2, w2 + 1, h - 4, with_alpha(th.active_bg, a), math.floor((h - 4) / 2))
    d.text(x + w1 + 9, y + 3, seg[2], with_alpha(th.ink, a))
    if hit.clicked then
        M.set_mode(sid, "chat")
        focus_leaf(sid)
    end
    local rect = {x = x, y = y, w = w, h = h}
    shared.pill_rects = shared.pill_rects or {}
    shared.pill_rects[sid] = rect
    return rect
end

function M.draw_leaf(s, dd, r, sid, node, summary, info)
    if M.is_active(sid, node, summary) then
        shared.nodes[sid] = node
        if side2.commands and side2.commands.get and not side2.commands.get("harness.toggle_view") then M.register(s) end
        ui.mount("harness_view_" .. tostring(sid), r, SELF_PATH, sid, node, summary, info)
        return true
    end
    if not M.should_offer(node, summary) then
        if eligible(node, summary) then shared.nodes[sid] = node end
        return false
    end
    shared.nodes[sid] = node
    -- self-heal if init.lua has not registered the toggle (or commands reloaded)
    if side2.commands and side2.commands.get and not side2.commands.get("harness.toggle_view") then M.register(s) end
    M.draw_pill(dd, r, sid)
    return false
end

---------------------------------------------------------------------------
-- commands
---------------------------------------------------------------------------
local function focused_leaf()
    local info = api_info()
    local sid = info.focus == "terminal" and info.session or nil
    local node
    local ok, ws = pcall(function() return side2.spaces.state() end)
    if ok and ws then
        local sp
        for _, x in ipairs(ws.spaces or {}) do if x.id == ws.active_space_id then sp = x end end
        for _, tab in ipairs(ws.tabs or {}) do
            if sp and tab.id == sp.active_tab_id then
                for _, n in ipairs(tab.nodes or {}) do
                    if not n.is_split and sid and n.session_id == sid then node = n end
                end
                if not node and not sid then
                    local n = tab.nodes and tab.nodes[tab.active_leaf or 0]
                    if n and not n.is_split and n.kind ~= "editor" then node = n; sid = n.session_id end
                end
            end
        end
    end
    if not sid or sid == 0 then return nil end
    return sid, node or shared.nodes[sid] or {kind = "terminal", session_id = sid}
end

-- Toggle the focused terminal between chat and raw PTY. Never silent: returns
-- the new mode, or "notice" after telling the user why nothing could toggle.
function M.toggle_focused()
    local sid, node = focused_leaf()
    if not sid then
        notify("Chat view: focus an agent terminal first (Claude Code, Codex or Antigravity)")
        return "notice"
    end
    if view(sid).mode == "chat" then
        local mode = M.toggle(sid)
        shared.forced[sid] = nil
        focus_leaf(sid)
        return mode
    end
    if not eligible(node, nil) then
        notify("Chat view: this pane is not a live terminal")
        return "notice"
    end
    if is_remote() and not has_remote_tail() then
        -- still switch: the view explains that this daemon cannot stream
        shared.forced[sid] = true
        notify("Chat view needs transcript support from the daemon on " .. host_name())
    elseif not M.should_offer(node, nil) then
        -- not detected yet: ask the daemon on demand, else show the picker
        local f = find_transcript(sid, nil, leaf_cwd(node, nil, is_remote()), ext_session_id(node, nil, status_of(sid)))
        if f and f.harness then
            unwatch_rs(shared.readers[sid])
            shared.readers[sid] = nil
            notify("Chat view: found " .. (HT.LABELS[f.harness] or f.harness) .. " session")
        else
            shared.forced[sid] = true
            notify("No Claude / Codex / Antigravity session detected in this pane: pick one or press "
                .. toggle_shortcut() .. " to go back")
        end
    end
    local mode = M.set_mode(sid, "chat")
    focus_leaf(sid)
    return mode
end

function M.register(s)
    local C = side2.commands
    if not C or not C.register then return end
    C.register("harness.toggle_view", {
        title = "Toggle Agent Chat View / Raw Terminal",
        category = "Agents",
        shortcut = "Alt+V",
        chords = {"Space f v", "Alt+Space v"},
        run = function() return M.toggle_focused() ~= nil end,
    })
end

return M
