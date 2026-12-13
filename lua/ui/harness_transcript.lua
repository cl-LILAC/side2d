-- Incremental transcript reader + normalizer for native agent harnesses.
--
-- Reads the JSONL transcripts the official CLIs already write to disk and turns
-- them into one normalized message list for lua/ui/panes/harness_view.lua:
--
--   Claude Code  ~/.claude/projects/<encoded-cwd>/<session-id>.jsonl
--   Codex        ~/.codex/sessions/YYYY/MM/DD/rollout-<stamp>-<session-id>.jsonl
--   Antigravity  ~/.gemini/antigravity-cli/brain/<id>/.system_generated/logs/transcript.jsonl
--
-- Readers only ever read newly appended bytes (from the last offset), so polling
-- a 50 MB transcript costs O(delta). Lines that cannot produce chat entries (API
-- request dumps, token counts, world state) are rejected by a cheap
-- prefix/substring check before any JSON decoding.
--
-- Bytes come from a pluggable tail transport: fn(path, offset, max_bytes) ->
-- {data, next_offset, file_size, truncated} | nil, err. M.local_tail reads the
-- file directly; M.remote_transport(side2.state.transcript_tail) streams the
-- same window from the daemon, which works on remote SSH hosts too. The reader
-- keeps one cursor / partial-line / truncation / backfill logic for both.
--
-- Self-contained: no side2.* calls, so it runs under plain LuaJIT for tests.

local M = {}

M.MAX_ENTRIES = 600              -- oldest entries are dropped beyond this
M.BACKFILL_BYTES = 6 * 1024 * 1024 -- first open of a huge transcript reads only its tail
M.POLL_BYTES = 4 * 1024 * 1024   -- per-poll read cap keeps frames smooth while catching up
M.REMOTE_POLL_BYTES = 1024 * 1024 -- smaller per-RPC cap for the daemon transport
M.PREVIEW_CHARS = 6000           -- default limit for abbreviated text

---------------------------------------------------------------------------
-- RFC 8259 JSON decoder (strings, numbers, true/false/null, arrays, objects,
-- \uXXXX escapes incl. surrogate pairs). null decodes to nil.
---------------------------------------------------------------------------
local byte, sub, find, char = string.byte, string.sub, string.find, string.char
local concat = table.concat

local function utf8_encode(cp)
    if cp < 0x80 then return char(cp)
    elseif cp < 0x800 then
        return char(0xC0 + math.floor(cp / 0x40), 0x80 + cp % 0x40)
    elseif cp < 0x10000 then
        return char(0xE0 + math.floor(cp / 0x1000), 0x80 + math.floor(cp / 0x40) % 0x40, 0x80 + cp % 0x40)
    end
    return char(0xF0 + math.floor(cp / 0x40000), 0x80 + math.floor(cp / 0x1000) % 0x40,
        0x80 + math.floor(cp / 0x40) % 0x40, 0x80 + cp % 0x40)
end

local escapes = {[34] = '"', [92] = "\\", [47] = "/", [98] = "\b", [102] = "\f", [110] = "\n", [114] = "\r", [116] = "\t"}

local decode_value

local function skip_ws(s, i)
    local _, e = find(s, "^[ \t\r\n]*", i)
    return e + 1
end

local function decode_string(s, i)
    -- s[i] == '"'
    local parts, n = nil, 0
    local pos = i + 1
    while true do
        local j = find(s, '["\\]', pos)
        if not j then error("unterminated string at " .. i) end
        local c = byte(s, j)
        if c == 34 then
            if not parts then return sub(s, pos, j - 1), j + 1 end
            n = n + 1; parts[n] = sub(s, pos, j - 1)
            return concat(parts), j + 1
        end
        parts = parts or {}
        n = n + 1; parts[n] = sub(s, pos, j - 1)
        local e = byte(s, j + 1)
        if e == 117 then -- \uXXXX
            local cp = tonumber(sub(s, j + 2, j + 5), 16)
            if not cp then error("bad \\u escape at " .. j) end
            pos = j + 6
            if cp >= 0xD800 and cp <= 0xDBFF and sub(s, pos, pos + 1) == "\\u" then
                local lo = tonumber(sub(s, pos + 2, pos + 5), 16)
                if lo and lo >= 0xDC00 and lo <= 0xDFFF then
                    cp = 0x10000 + (cp - 0xD800) * 0x400 + (lo - 0xDC00)
                    pos = pos + 6
                end
            end
            n = n + 1; parts[n] = utf8_encode(cp)
        else
            local rep = escapes[e]
            if not rep then error("bad escape at " .. j) end
            n = n + 1; parts[n] = rep
            pos = j + 2
        end
    end
end

local function decode_array(s, i)
    local arr, n = {}, 0
    i = skip_ws(s, i + 1)
    if byte(s, i) == 93 then return arr, i + 1 end
    while true do
        local v
        v, i = decode_value(s, i)
        n = n + 1; arr[n] = v
        i = skip_ws(s, i)
        local c = byte(s, i)
        if c == 93 then return arr, i + 1 end
        if c ~= 44 then error("expected , or ] at " .. i) end
        i = skip_ws(s, i + 1)
    end
end

local function decode_object(s, i)
    local obj = {}
    i = skip_ws(s, i + 1)
    if byte(s, i) == 125 then return obj, i + 1 end
    while true do
        if byte(s, i) ~= 34 then error("expected key at " .. i) end
        local k
        k, i = decode_string(s, i)
        i = skip_ws(s, i)
        if byte(s, i) ~= 58 then error("expected : at " .. i) end
        local v
        v, i = decode_value(s, skip_ws(s, i + 1))
        obj[k] = v
        i = skip_ws(s, i)
        local c = byte(s, i)
        if c == 125 then return obj, i + 1 end
        if c ~= 44 then error("expected , or } at " .. i) end
        i = skip_ws(s, i + 1)
    end
end

decode_value = function(s, i)
    i = skip_ws(s, i)
    local c = byte(s, i)
    if c == 34 then return decode_string(s, i)
    elseif c == 123 then return decode_object(s, i)
    elseif c == 91 then return decode_array(s, i)
    elseif c == 116 and sub(s, i, i + 3) == "true" then return true, i + 4
    elseif c == 102 and sub(s, i, i + 4) == "false" then return false, i + 5
    elseif c == 110 and sub(s, i, i + 3) == "null" then return nil, i + 4
    end
    local a, b = find(s, "^-?%d+%.?%d*[eE]?[-+]?%d*", i)
    if not a then error("unexpected character at " .. i) end
    return tonumber(sub(s, a, b)), b + 1
end

function M.json_decode(s)
    if type(s) ~= "string" then return nil, "not a string" end
    local ok, v, i = pcall(decode_value, s, 1)
    if not ok then return nil, v end
    i = skip_ws(s, i)
    if i <= #s then return nil, "trailing data at " .. i end
    return v
end

-- Compact JSON-ish rendering for tool arguments (stable key order).
local function render_value(v, indent, out)
    local t = type(v)
    if t == "table" then
        local keys = {}
        for k in pairs(v) do keys[#keys + 1] = k end
        if #v > 0 and #keys == #v then
            for _, x in ipairs(v) do
                out[#out + 1] = "\n" .. indent .. "- "
                render_value(x, indent .. "  ", out)
            end
            return
        end
        table.sort(keys, function(a, b) return tostring(a) < tostring(b) end)
        for _, k in ipairs(keys) do
            out[#out + 1] = "\n" .. indent .. tostring(k) .. ": "
            render_value(v[k], indent .. "  ", out)
        end
    else
        out[#out + 1] = tostring(v)
    end
end

function M.pretty(v)
    if type(v) ~= "table" then return tostring(v or "") end
    local out = {}
    render_value(v, "", out)
    return (concat(out):gsub("^\n", ""))
end

---------------------------------------------------------------------------
-- Helpers
---------------------------------------------------------------------------
local function cap(s, n)
    s = s or ""
    n = n or M.PREVIEW_CHARS
    if #s <= n then return s end
    -- do not cut a UTF-8 sequence in half
    local cut = n
    while cut > 0 and (byte(s, cut + 1) or 0) >= 0x80 and (byte(s, cut + 1) or 0) < 0xC0 do cut = cut - 1 end
    return sub(s, 1, cut) .. "\n… (" .. (#s - cut) .. " more bytes)"
end
M.cap = cap

local function trim(s)
    return ((s or ""):gsub("^%s+", ""):gsub("%s+$", ""))
end

local IMAGE_MIMES = {
    png = "image/png",
    jpg = "image/jpeg",
    jpeg = "image/jpeg",
    gif = "image/gif",
    bmp = "image/bmp",
    webp = "image/webp",
}

local function decode_percent(p)
    return (p:gsub("%%(%x%x)", function(h) return char(tonumber(h, 16)) end))
end

local function hash_string(s)
    local n = #s
    local h = 5381
    local function feed_range(a, b)
        for i = a, b do
            h = (h * 33 + byte(s, i)) % 4294967296
        end
    end
    if n <= 4096 then
        feed_range(1, n)
    else
        feed_range(1, 256)
        local q1 = math.floor(n * 0.25)
        local q2 = math.floor(n * 0.50)
        local q3 = math.floor(n * 0.75)
        feed_range(q1, math.min(n, q1 + 255))
        feed_range(q2, math.min(n, q2 + 255))
        feed_range(q3, math.min(n, q3 + 255))
        feed_range(n - 255, n)
    end
    return ("%08x"):format(h)
end

local function b64_key(media_type, data)
    return ("b64:%s:%d:%s"):format(media_type or "image", #data, hash_string(data))
end

local function parse_data_uri(uri)
    if type(uri) ~= "string" then return nil end
    local media, data = uri:match("^data:([^;,]+);base64,(.+)$")
    if media and data and data ~= "" then
        return media:lower(), data
    end
    return nil
end

function M.is_image_path(target)
    if type(target) ~= "string" or target == "" then return nil end
    local clean = target:gsub("[?#].*$", "")
    local ext = clean:match("%.([%a%d]+)$")
    if not ext then return nil end
    ext = ext:lower()
    local mime = IMAGE_MIMES[ext]
    if not mime then return nil end
    return ext, mime
end

function M.parse_markdown_image(alt, target)
    if type(target) ~= "string" then return nil end
    local t = trim(target)
    if t == "" then return nil end
    -- Strip optional markdown title: target "title" or target 'title'
    if t:sub(1, 1) == "<" then
        local inner = t:match("^<([^>]+)>")
        if inner then t = trim(inner) end
    else
        local head = t:match("^(%S+)%s+[\"'].*[\"']$")
        if head then t = head end
    end
    local lower = t:lower()
    if lower:match("^https?://") then return nil, "remote_url" end
    if lower:match("^data:image/") then
        local media, b64 = parse_data_uri(t)
        if media and b64 then
            return {
                kind = "base64",
                key = b64_key(media, b64),
                data = b64,
                media_type = media,
                alt = alt or "",
            }
        end
        return nil
    end
    if lower:match("^file://") then
        t = decode_percent(t:sub(8))
    elseif lower:match("^%a[%w+.-]*://") then
        return nil
    end
    local _, mime = M.is_image_path(t)
    if not mime then return nil end
    local clean = t:gsub("[?#].*$", "")
    return {
        kind = "path",
        key = "path:" .. clean,
        path = clean,
        media_type = mime,
        alt = alt or "",
    }
end

function M.extract_markdown_images(text)
    local out = {}
    if type(text) ~= "string" or not text:find("![", 1, true) then return out end
    local fence
    for line in (text .. "\n"):gmatch("(.-)\r?\n") do
        if fence then
            if line:match("^%s*" .. fence .. "+%s*$") then fence = nil end
        else
            local f = line:match("^%s*(```+)") or line:match("^%s*(~~~+)")
            if f then
                fence = f:sub(1, 3)
            else
                local pos, n = 1, #line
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
                            local desc = M.parse_markdown_image(alt, target)
                            if desc then out[#out + 1] = desc end
                            pos = b + 1
                        else
                            pos = a + 1
                        end
                    end
                end
            end
        end
    end
    return out
end

local function extract_image_block(c)
    if type(c) ~= "table" then return nil end
    local t = c.type
    if t ~= "image" and t ~= "input_image" and t ~= "image_url" then return nil end
    local alt = type(c.alt) == "string" and c.alt or ""
    -- Claude: {type="image", source={type="base64", media_type=..., data=...}}
    if type(c.source) == "table" then
        local src = c.source
        if src.type == "base64" and type(src.data) == "string" and src.data ~= "" then
            local media = type(src.media_type) == "string" and src.media_type or "image/png"
            return {
                kind = "base64",
                key = b64_key(media, src.data),
                data = src.data,
                media_type = media,
                alt = alt,
            }
        end
        local spath = src.path or src.url
        if type(spath) == "string" and spath ~= "" then
            return M.parse_markdown_image(alt, spath)
        end
    end
    -- Codex / OpenAI: {type="input_image"|"image_url", image_url="data:..." | {url="..."}}
    local iu = c.image_url or c.url
    if type(iu) == "table" then iu = iu.url end
    if type(iu) == "string" and iu ~= "" then
        local media, b64 = parse_data_uri(iu)
        if media and b64 then
            return {
                kind = "base64",
                key = b64_key(media, b64),
                data = b64,
                media_type = media,
                alt = alt,
            }
        end
        return M.parse_markdown_image(alt, iu)
    end
    -- Flat base64: {type="image", data=..., media_type=...}
    if type(c.data) == "string" and c.data ~= "" then
        local media, b64 = parse_data_uri(c.data)
        if media and b64 then
            return {
                kind = "base64",
                key = b64_key(media, b64),
                data = b64,
                media_type = media,
                alt = alt,
            }
        end
        media = type(c.media_type) == "string" and c.media_type
            or (type(c.mime_type) == "string" and c.mime_type) or "image/png"
        return {
            kind = "base64",
            key = b64_key(media, c.data),
            data = c.data,
            media_type = media,
            alt = alt,
        }
    end
    -- Flat path: {type="image", path=...}
    if type(c.path) == "string" and c.path ~= "" then
        return M.parse_markdown_image(alt, c.path)
    end
    return nil
end

local function format_timestamp(ts)
    if type(ts) == "string" and ts ~= "" then
        local hm = ts:match("T(%d%d:%d%d)") or ts:match(" (%d%d:%d%d)") or ts:match("^(%d%d:%d%d)$")
        if hm then return hm end
    elseif type(ts) == "number" and ts > 0 then
        local sec = ts > 1e12 and math.floor(ts / 1000) or math.floor(ts)
        local ok, formatted = pcall(os.date, "%H:%M", sec)
        if ok and type(formatted) == "string" then return formatted end
    end
    return nil
end
M._format_timestamp = format_timestamp

local function content_of(content)
    -- string | { {type=text|input_text|output_text|Text|image|input_image|image_url, ...}, ... }
    if type(content) == "string" then return content, nil end
    if type(content) ~= "table" then return "", nil end
    local parts, images = {}, nil
    for _, c in ipairs(content) do
        if type(c) == "table" then
            local img = extract_image_block(c)
            if img then
                images = images or {}
                images[#images + 1] = img
            elseif type(c.text) == "string" then
                parts[#parts + 1] = c.text
            elseif c.type == "image" or c.type == "input_image" or c.type == "image_url" then
                parts[#parts + 1] = "[image]"
            end
        elseif type(c) == "string" then
            parts[#parts + 1] = c
        end
    end
    return concat(parts, "\n"), images
end

local function text_of(content)
    local text = content_of(content)
    return text
end

local function first_line(s)
    s = trim(s or "")
    return (s:match("^[^\n]*") or s)
end

-- One-line summary of a tool call's input, for the collapsed card header.
function M.tool_summary(name, input)
    if type(input) == "string" then
        -- Codex `exec` wraps shell calls in JS: text(await tools.exec_command({cmd:"..."}))
        local cmd = input:match('exec_command%(%s*{%s*cmd%s*:%s*"(.-)"%s*[,}]')
            or input:match("exec_command%(%s*{%s*cmd%s*:%s*`(.-)`%s*[,}]")
        if cmd then return "$ " .. first_line((cmd:gsub('\\"', '"'):gsub("\\n", "\n"))) end
        return first_line(input)
    end
    if type(input) ~= "table" then return "" end
    for _, k in ipairs({"command", "cmd", "CommandLine", "pattern", "Pattern", "Query", "query", "file_path",
        "path", "Path", "AbsolutePath", "TargetFile", "url", "Url", "description", "prompt", "SearchPath"}) do
        local v = input[k]
        if type(v) == "table" then v = concat(v, " ") end
        if type(v) == "string" and v ~= "" then return first_line(v) end
    end
    for _, v in pairs(input) do
        if type(v) == "string" and v ~= "" then return first_line(v) end
    end
    return ""
end

local function home_dir(opts)
    return (opts and opts.home) or os.getenv("HOME") or ""
end

-- /var/home/x and /home/x are the same directory on Fedora Atomic hosts.
function M.normalize_path(p)
    p = (p or ""):gsub("^file://", ""):gsub("/+$", "")
    return (p:gsub("^/var/home/", "/home/"))
end

local function sh_quote(s)
    return "'" .. (tostring(s):gsub("'", "'\\''")) .. "'"
end

local function safe_id(id)
    return type(id) == "string" and id ~= "" and id:match("^[%w%-_.]+$") ~= nil
end

local function popen_lines(cmd, limit)
    local out = {}
    local p = io.popen(cmd .. " 2>/dev/null")
    if not p then return out end
    for line in p:lines() do
        out[#out + 1] = line
        if limit and #out >= limit then break end
    end
    p:close()
    return out
end

local function exists(path)
    local f = io.open(path, "rb")
    if f then f:close(); return true end
    return false
end

local function read_head(path, n)
    local f = io.open(path, "rb")
    if not f then return nil end
    local s = f:read(n or 4096)
    f:close()
    return s
end

local function read_tail(path, n)
    local f = io.open(path, "rb")
    if not f then return nil end
    local size = f:seek("end")
    f:seek("set", math.max(0, size - n))
    local s = f:read("*a")
    f:close()
    return s, size > n
end

---------------------------------------------------------------------------
-- Harness detection
---------------------------------------------------------------------------
local aliases = {
    claude = "claude", ["claude-code"] = "claude", claude_code = "claude",
    codex = "codex", ["codex-cli"] = "codex",
    agy = "agy", antigravity = "agy", ["antigravity-cli"] = "agy", gemini = "agy",
}
M.LABELS = {claude = "Claude Code", codex = "Codex", agy = "Antigravity"}

function M.canonical(name)
    if type(name) ~= "string" then return nil end
    return aliases[name:lower()]
end

-- node.keep.harness → agent status harness → argv[1] basename.
function M.detect_harness(node, summary)
    local keep = node and node.keep or {}
    local h = M.canonical(keep.harness)
    if h then return h end
    h = summary and (M.canonical(summary.agent_harness) or M.canonical(summary.harness))
    if h then return h end
    local argv = keep.argv
    if type(argv) == "table" and type(argv[1]) == "string" then
        return M.canonical(argv[1]:match("([^/]+)$"))
    end
    return nil
end

-- Harness from free text: agent status detail / source, terminal or tab title.
-- Shell-launched agents (template "shell", user typed `codex`) have no keep
-- harness, so these cues are what identify them. Specific phrases first.
local text_cues = {
    {"claude code", "claude"}, {"openai codex", "codex"}, {"antigravity", "agy"},
    {"%f[%a]gemini%f[%A]", "agy"}, {"%f[%a]claude%f[%A]", "claude"},
    {"%f[%a]codex%f[%A]", "codex"}, {"%f[%a]agy%f[%A]", "agy"},
    {"%f[%a]opus%f[%A]", "claude"}, {"%f[%a]sonnet%f[%A]", "claude"},
    {"%f[%a]haiku%f[%A]", "claude"}, {"%f[%a]gpt%-", "codex"},
    {"accept%-edits", "agy"},
}
function M.harness_from_text(...)
    for i = 1, select("#", ...) do
        local s = select(i, ...)
        if type(s) == "string" and s ~= "" then
            local l = s:lower()
            for _, c in ipairs(text_cues) do
                if l:find(c[1]) then return c[2] end
            end
        end
    end
    return nil
end

-- Harness from a tab / terminal title: stricter than status text, since shell
-- tabs are often named after a directory. Only the first word counts
-- ("✳ Claude Code", "codex", "agy: fix tests"), or an unambiguous product name.
function M.harness_from_title(...)
    for i = 1, select("#", ...) do
        local s = select(i, ...)
        if type(s) == "string" and s ~= "" then
            local l = s:lower()
            if l:find("claude code", 1, true) then return "claude" end
            if l:find("openai codex", 1, true) then return "codex" end
            local w = l:match("^[^%w]*(%a[%w%-_]*)")
            local h = w and aliases[w]
            if h then return h end
        end
    end
    return nil
end

---------------------------------------------------------------------------
-- Transcript path resolution
---------------------------------------------------------------------------
local function claude_dir_names(cwd)
    local names, seen = {}, {}
    for _, c in ipairs({cwd or "", M.normalize_path(cwd), ((cwd or ""):gsub("^/home/", "/var/home/"))}) do
        if c and c ~= "" then
            local enc = (c:gsub("[^%w]", "-"))
            if not seen[enc] then seen[enc] = true; names[#names + 1] = enc end
        end
    end
    return names
end

local resolvers = {}

function resolvers.claude(opts)
    local home = home_dir(opts)
    local root = home .. "/.claude/projects/"
    local id = opts.external_session_id
    if safe_id(id) then
        for _, enc in ipairs(claude_dir_names(opts.cwd)) do
            local p = root .. enc .. "/" .. id .. ".jsonl"
            if exists(p) then return p, "session_id" end
        end
        local hit = popen_lines("ls -1t " .. sh_quote(root) .. "*/" .. sh_quote(id .. ".jsonl"), 1)[1]
        if hit and hit ~= "" then return hit, "session_id" end
    end
    if opts.cwd and opts.cwd ~= "" then
        for _, enc in ipairs(claude_dir_names(opts.cwd)) do
            local hit = popen_lines("ls -1t " .. sh_quote(root .. enc) .. "/*.jsonl", 1)[1]
            if hit and hit ~= "" then return hit, "cwd" end
        end
    end
    return nil
end

local function codex_meta(path)
    local head = read_head(path, 8192) or ""
    local cwd = head:match('"cwd"%s*:%s*"([^"]*)"')
    local id = head:match('"payload"%s*:%s*{.-"id"%s*:%s*"([^"]*)"')
    return cwd, id
end

function resolvers.codex(opts)
    local home = home_dir(opts)
    local root = home .. "/.codex/sessions/"
    local id = opts.external_session_id
    if safe_id(id) then
        local hit = popen_lines("ls -1t " .. sh_quote(root) .. "*/*/*/" .. sh_quote("rollout-") .. "*" .. sh_quote(id .. ".jsonl"), 1)[1]
        if hit and hit ~= "" then return hit, "session_id" end
    end
    if opts.cwd and opts.cwd ~= "" then
        local want = M.normalize_path(opts.cwd)
        for _, p in ipairs(popen_lines("ls -1t " .. sh_quote(root) .. "*/*/*/rollout-*.jsonl", 40)) do
            local cwd = codex_meta(p)
            if cwd and M.normalize_path(cwd) == want then return p, "cwd" end
        end
    end
    return nil
end

function resolvers.agy(opts)
    local home = home_dir(opts)
    local base = home .. "/.gemini/antigravity-cli/"
    local function transcript(id) return base .. "brain/" .. id .. "/.system_generated/logs/transcript.jsonl" end
    local id = opts.external_session_id
    if safe_id(id) and exists(transcript(id)) then return transcript(id), "session_id" end
    if opts.cwd and opts.cwd ~= "" then
        -- history.jsonl records {workspace, conversationId} for every prompt.
        local want = M.normalize_path(opts.cwd)
        local tail = read_tail(base .. "history.jsonl", 256 * 1024)
        if tail then
            local lines = {}
            for line in tail:gmatch("[^\n]+") do lines[#lines + 1] = line end
            for i = #lines, 1, -1 do
                local o = M.json_decode(lines[i])
                if type(o) == "table" and type(o.workspace) == "string"
                    and M.normalize_path(o.workspace) == want and safe_id(o.conversationId)
                    and exists(transcript(o.conversationId)) then
                    return transcript(o.conversationId), "cwd"
                end
            end
        end
    end
    return nil
end

-- opts: {external_session_id, cwd, override, home}. Returns path, how.
function M.resolve_path(harness, opts)
    opts = opts or {}
    if opts.override and opts.override ~= "" then return opts.override, "override" end
    local r = resolvers[M.canonical(harness) or ""]
    if not r then return nil end
    return r(opts)
end

---------------------------------------------------------------------------
-- Normalized model
--   entry = {uid, role, text, v}
--     role: "user" | "assistant" | "thinking" | "tool" | "system" | "meta"
--     tool entries add: name, summary, input (string), output (string|nil),
--                       is_error, call_id, done
--     thinking entries may add duration_ms
--   reader.meta = {model, session_id, cwd, status_hint}
---------------------------------------------------------------------------
local Reader = {}
Reader.__index = Reader

local uid_counter = 0
local function next_uid()
    uid_counter = uid_counter + 1
    return uid_counter
end

function Reader:_push(e)
    e.uid = next_uid()
    e.v = 1
    if e.timestamp == nil and self._cur_ts then e.timestamp = self._cur_ts end
    local n = #self.entries + 1
    self.entries[n] = e
    self.changed = true
    if e.role == "tool" and e.call_id then self.by_call[e.call_id] = e end
    if n > M.MAX_ENTRIES then
        local drop = n - M.MAX_ENTRIES
        for i = 1, drop do
            local old = self.entries[i]
            if old.call_id and self.by_call[old.call_id] == old then self.by_call[old.call_id] = nil end
        end
        local keep = {}
        for i = drop + 1, n do keep[#keep + 1] = self.entries[i] end
        self.entries = keep
        self.dropped = self.dropped + drop
    end
    return e
end

function Reader:_touch(e)
    e.v = (e.v or 0) + 1
    self.changed = true
end

-- Preserve the structured edit before pretty-printing tool arguments. Each
-- replacement is a separate hunk, including Antigravity multi-edits.
local function tool_edit(name, args)
    if type(args) == "string" then
        return args:match("%*%*%* Update File: ([^\n]+)") or args:match("%*%*%* Add File: ([^\n]+)")
            or args:match("%*%*%* Delete File: ([^\n]+)")
    end
    if type(args) ~= "table" then return end
    local target = args.file_path or args.path or args.TargetFile or args.AbsolutePath or args.Path or args.filePath
    local diff = {}
    local function lines(prefix, text)
        if type(text) ~= "string" or text == "" then return end
        if text:sub(-1) ~= "\n" then text = text .. "\n" end
        for line in text:gmatch("(.-)\n") do diff[#diff + 1] = prefix .. line end
    end
    local edits = args.edits or args.ReplacementChunks
    for _, edit in ipairs(type(edits) == "table" and edits or {args}) do
        if type(edit) ~= "table" then edit = {} end
        local old = edit.old_string or edit.old_text or edit.TargetContent
        local new = edit.new_string or edit.new_text or edit.ReplacementContent
        if name == "Write" or name == "write" or name == "write_to_file" then
            new = args.content or args.CodeContent
        end
        if type(old) == "string" or type(new) == "string" then
            diff[#diff + 1] = tonumber(edit.StartLine) and ("@@ line " .. edit.StartLine .. " @@") or "@@"
            lines("-", old)
            lines("+", new)
        end
    end
    return type(target) == "string" and target or nil, #diff > 0 and concat(diff, "\n") or nil
end

function Reader:_tool(name, input, call_id)
    local input_s = type(input) == "table" and M.pretty(input) or tostring(input or "")
    local target, diff = tool_edit(name or "tool", input)
    return self:_push({
        role = "tool", name = name or "tool", summary = M.tool_summary(name, input),
        target = target, diff = diff,
        input = input_s, call_id = call_id, done = false,
    })
end

function Reader:_tool_result(call_id, output, is_error, images)
    local e = call_id and self.by_call[call_id]
    if not e then
        e = self:_push({role = "tool", name = "result", summary = "", input = "", call_id = call_id})
    end
    e.output = output or ""
    e.is_error = is_error and true or false
    e.done = true
    if type(images) == "table" and #images > 0 then
        e.images = e.images or {}
        for _, img in ipairs(images) do e.images[#e.images + 1] = img end
    end
    self:_touch(e)
    return e
end

function Reader:_text(role, text, images)
    text = trim(text)
    local has_img = type(images) == "table" and #images > 0
    if text == "" and not has_img then return nil end
    local e = {role = role, text = cap(text, 60000)}
    if has_img then e.images = images end
    return self:_push(e)
end

---------------------------------------------------------------------------
-- Claude Code
---------------------------------------------------------------------------
local claude = {}

function claude.prefilter(line)
    -- Metadata lines lead with their "type"; chat lines lead with parentUuid.
    local t = line:match('^{"type":"([^"]*)"')
    if t then return t == "user" or t == "assistant" end
    return find(line, '"type":"user"', 1, true) ~= nil or find(line, '"type":"assistant"', 1, true) ~= nil
end

local function claude_user_string(self, text, obj, images)
    local t = trim(text)
    local has_img = type(images) == "table" and #images > 0
    if t == "" and not has_img then return nil end
    if obj.isMeta then return nil end
    local cmd = t:match("<command%-name>(.-)</command%-name>")
    if cmd then
        local args = trim(t:match("<command%-args>(.-)</command%-args>") or "")
        return self:_push({role = "meta", text = trim(cmd .. " " .. args)})
    end
    local stdout = t:match("^<local%-command%-stdout>(.-)</local%-command%-stdout>")
    if stdout then
        if trim(stdout) ~= "" then return self:_push({role = "system", text = cap(trim(stdout), 4000)}) end
        return nil
    end
    if t:match("^<local%-command%-caveat>") or t:match("^<system%-reminder>") then return nil end
    if t:match("^%[Request interrupted by user") then
        return self:_push({role = "meta", text = "Interrupted by user"})
    end
    local bash_in = t:match("^<bash%-input>(.-)</bash%-input>")
    if bash_in then return self:_push({role = "user", text = "! " .. bash_in}) end
    local bash_out = t:match("^<bash%-stdout>(.-)</bash%-stdout>")
    if bash_out then
        if trim(bash_out) ~= "" then return self:_push({role = "system", text = cap(trim(bash_out), 4000)}) end
        return nil
    end
    return self:_text("user", t, images)
end

function claude.line(self, obj)
    if type(obj) ~= "table" or obj.isSidechain == true then return end
    local meta = self.meta
    if type(obj.sessionId) == "string" then meta.session_id = obj.sessionId end
    if type(obj.cwd) == "string" then meta.cwd = obj.cwd end
    local msg = obj.message
    if type(msg) ~= "table" then return end
    if obj.type == "user" then
        if type(msg.content) == "string" then
            claude_user_string(self, msg.content, obj)
            meta.status_hint = "working"
        elseif type(msg.content) == "table" then
            local user_entry, pending_imgs
            local function attach_img(img)
                if user_entry then
                    user_entry.images = user_entry.images or {}
                    user_entry.images[#user_entry.images + 1] = img
                    self:_touch(user_entry)
                else
                    pending_imgs = pending_imgs or {}
                    pending_imgs[#pending_imgs + 1] = img
                end
            end
            for _, c in ipairs(msg.content) do
                if type(c) == "table" then
                    if c.type == "tool_result" then
                        local out, tr_imgs = content_of(c.content)
                        self:_tool_result(c.tool_use_id, out, c.is_error, tr_imgs)
                    elseif c.type == "text" and not obj.isMeta then
                        local pushed = claude_user_string(self, c.text or "", obj, pending_imgs)
                        if pushed and pushed.role == "user" then
                            user_entry = pushed
                            pending_imgs = nil
                        end
                        meta.status_hint = "working"
                    elseif (c.type == "image" or c.type == "input_image" or c.type == "image_url") and not obj.isMeta then
                        local img = extract_image_block(c)
                        if img then
                            attach_img(img)
                        else
                            self:_push({role = "user", text = "[image]"})
                        end
                        meta.status_hint = "working"
                    end
                end
            end
            if pending_imgs and #pending_imgs > 0 then
                self:_text("user", "", pending_imgs)
            end
        end
    elseif obj.type == "assistant" then
        if type(msg.model) == "string" and msg.model ~= "<synthetic>" then meta.model = msg.model end
        local content = msg.content
        if type(content) == "string" then content = {{type = "text", text = content}} end
        if type(content) ~= "table" then return end
        local last_asst
        for _, c in ipairs(content) do
            if type(c) == "table" then
                if c.type == "text" then
                    last_asst = self:_text("assistant", c.text) or last_asst
                elseif c.type == "image" or c.type == "input_image" or c.type == "image_url" then
                    local img = extract_image_block(c)
                    if img then
                        if last_asst then
                            last_asst.images = last_asst.images or {}
                            last_asst.images[#last_asst.images + 1] = img
                            self:_touch(last_asst)
                        else
                            last_asst = self:_text("assistant", "", {img})
                        end
                    else
                        last_asst = self:_text("assistant", "[image]") or last_asst
                    end
                elseif c.type == "thinking" or c.type == "redacted_thinking" then
                    self:_push({role = "thinking", text = c.type == "thinking" and trim(c.thinking or "") or "", duration_ms = obj.thinkingDurationMs})
                elseif c.type == "tool_use" or c.type == "server_tool_use" then
                    self:_tool(c.name, c.input, c.id)
                end
            end
        end
        if msg.stop_reason == "end_turn" then meta.status_hint = "idle"
        elseif msg.stop_reason == "tool_use" then meta.status_hint = "working" end
    end
end

---------------------------------------------------------------------------
-- Codex
---------------------------------------------------------------------------
local codex = {}
local codex_payloads = {
    message = true, function_call = true, function_call_output = true,
    custom_tool_call = true, custom_tool_call_output = true, reasoning = true,
    web_search_call = true, local_shell_call = true, local_shell_call_output = true,
}
local codex_events = {task_started = true, task_complete = true, turn_aborted = true}

function codex.prefilter(line, self)
    local t = line:match('"type":"([%w_]+)"')
    if t == "response_item" then
        local pt = line:match('"payload":{"type":"([%w_]+)"')
        if pt == "message" and find(line, '"role":"developer"', 1, true) then return false end
        return pt == nil or codex_payloads[pt] == true
    elseif t == "event_msg" then
        local pt = line:match('"payload":{"type":"([%w_]+)"')
        return codex_events[pt] == true
    elseif t == "session_meta" then
        -- Huge (base_instructions); pull the few fields we need by pattern.
        self.meta.cwd = line:match('"cwd":"([^"]*)"') or self.meta.cwd
        self.meta.session_id = line:match('"payload":{.-"id":"([^"]*)"') or self.meta.session_id
        return false
    elseif t == "turn_context" then
        self.meta.model = line:match('"model":"([^"]*)"') or self.meta.model
        return false
    end
    return false
end

-- Context Codex injects as user-role messages: AGENTS.md, <environment_context>, ...
local function codex_injected(text)
    local t = trim(text)
    if t:match("^# AGENTS%.md instructions") then return true end
    local tag = t:match("^<([%w_%-]+)[^>]*>")
    if tag and t:match("</" .. tag:gsub("%-", "%%-") .. ">%s*$") then return true end
    return false
end
M._codex_injected = codex_injected

local function codex_output(out)
    if type(out) == "table" then
        if out.output then return codex_output(out.output) end
        return text_of(out)
    end
    out = tostring(out or "")
    if out:sub(1, 1) == "{" then
        local o = M.json_decode(out)
        if type(o) == "table" and o.output ~= nil then return codex_output(o.output) end
    end
    return out
end

function codex.line(self, obj)
    if type(obj) ~= "table" then return end
    local p = obj.payload
    if type(p) ~= "table" then return end
    if obj.type == "event_msg" then
        if p.type == "task_started" then self.meta.status_hint = "working"
        elseif p.type == "task_complete" then self.meta.status_hint = "idle"
        elseif p.type == "turn_aborted" then
            self.meta.status_hint = "idle"
            self:_push({role = "meta", text = "Turn interrupted"})
        end
        return
    end
    if obj.type ~= "response_item" then return end
    if p.type == "message" then
        local text, images = content_of(p.content)
        if p.role == "user" then
            if (images and #images > 0) or not codex_injected(text) then
                self:_text("user", codex_injected(text) and "" or text, images)
            end
        elseif p.role == "assistant" then
            self:_text("assistant", text, images)
        end
    elseif p.type == "reasoning" then
        local parts = {}
        for _, s in ipairs(type(p.summary) == "table" and p.summary or {}) do
            if type(s) == "table" and type(s.text) == "string" then parts[#parts + 1] = s.text end
        end
        self:_push({role = "thinking", text = trim(concat(parts, "\n\n"))})
    elseif p.type == "function_call" then
        local args = p.arguments
        if type(args) == "string" then args = M.json_decode(args) or args end
        local name = p.name or "function"
        self:_tool(name, args, p.call_id or p.id)
    elseif p.type == "custom_tool_call" then
        self:_tool(p.name or "tool", p.input, p.call_id or p.id)
    elseif p.type == "local_shell_call" then
        local cmd = p.action and p.action.command
        self:_tool("shell", type(cmd) == "table" and concat(cmd, " ") or cmd, p.call_id or p.id)
    elseif p.type == "web_search_call" then
        local q = p.action and (p.action.query or p.action.url)
        local e = self:_tool("web_search", q or "", p.call_id or p.id)
        e.done = true
    elseif p.type == "function_call_output" or p.type == "custom_tool_call_output"
        or p.type == "local_shell_call_output" then
        local out = codex_output(p.output)
        local is_err = false
        if type(p.output) == "table" and p.output.success == false then is_err = true end
        local code = out:match("Process exited with code (%d+)") or out:match('"exit_code":(%d+)')
        if code and code ~= "0" then is_err = true end
        self:_tool_result(p.call_id, out, is_err)
    end
end

---------------------------------------------------------------------------
-- Antigravity
---------------------------------------------------------------------------
local agy = {}
local agy_skip = {EPHEMERAL_MESSAGE = true, CONVERSATION_HISTORY = true}

function agy.prefilter(line)
    local t = line:match('"type":"([%u_]+)"')
    return not agy_skip[t or ""]
end

local function agy_args(args)
    -- Each argument value is itself JSON-encoded ("\"ls -la\"").
    if type(args) ~= "table" then return args end
    local out = {}
    for k, v in pairs(args) do
        if type(v) == "string" and (v:sub(1, 1) == '"' or v:sub(1, 1) == "[" or v:sub(1, 1) == "{") then
            local d = M.json_decode(v)
            out[k] = d ~= nil and d or v
        else
            out[k] = v
        end
    end
    return out
end

local function agy_strip_header(s)
    s = s or ""
    for _ = 1, 4 do
        local rest = s:match("^Created At: [^\n]*\n(.*)$") or s:match("^Completed At: [^\n]*\n(.*)$")
        if not rest then break end
        s = rest
    end
    return trim(s)
end

local function agy_media_images(media)
    if type(media) ~= "table" then return nil end
    local imgs
    for _, m in ipairs(media) do
        if type(m) == "table" then
            local mime = type(m.mime_type) == "string" and m.mime_type or ""
            local desc
            if type(m.data) == "string" and m.data ~= "" then
                desc = extract_image_block({type = "image", data = m.data, media_type = mime ~= "" and mime or "image/png"})
            elseif type(m.uri) == "string" and m.uri ~= "" then
                desc = M.parse_markdown_image("", m.uri)
                if not desc and mime:lower():match("^image/") and not m.uri:lower():match("^https?://") then
                    local p = m.uri:gsub("^file://", "")
                    desc = {kind = "path", key = "path:" .. p, path = p, media_type = mime, alt = ""}
                end
            end
            if desc then
                imgs = imgs or {}
                imgs[#imgs + 1] = desc
            end
        end
    end
    return imgs
end

function agy.line(self, obj)
    if type(obj) ~= "table" then return end
    local t = obj.type
    if t == "USER_INPUT" then
        local c = obj.content or ""
        c = c:match("<USER_REQUEST>%s*(.-)%s*</USER_REQUEST>") or c
        self:_text("user", c, agy_media_images(obj.media))
        self.meta.status_hint = "working"
    elseif t == "THINKING" or t == "REASONING" then
        self:_text("thinking", obj.summary or obj.content or "")
    elseif t == "PLANNER_RESPONSE" then
        if type(obj.model) == "string" then self.meta.model = obj.model end
        if type(obj.thinking) == "string" and trim(obj.thinking) ~= "" then
            self:_push({role = "thinking", text = trim(obj.thinking)})
        end
        if type(obj.content) == "string" then self:_text("assistant", obj.content) end
        -- A new planner turn closes calls that never reported output.
        for _, old in ipairs(self.agy_pending) do
            if not old.done and old.output == nil then old.done = true; self:_touch(old) end
        end
        self.agy_pending = {}
        local calls = type(obj.tool_calls) == "table" and obj.tool_calls or {}
        for i, call in ipairs(calls) do
            local e = self:_tool(call.name, agy_args(call.args), nil)
            self.agy_pending[#self.agy_pending + 1] = e
            -- Outputs of the planner step N's i-th call arrive as step N + i.
            if type(obj.step_index) == "number" then self.agy_steps[obj.step_index + i] = e end
        end
        self.meta.status_hint = #calls > 0 and "working" or "idle"
    elseif t == "SYSTEM_MESSAGE" or t == "ERROR_MESSAGE" then
        local c = obj.content or obj.error or ""
        c = c:match("<SYSTEM_MESSAGE>%s*(.-)%s*</SYSTEM_MESSAGE>") or c
        c = c:match("content=(.*)$") or c
        if t == "ERROR_MESSAGE" then c = "Error: " .. (obj.error or c) end
        self:_text("system", cap(c, 2000))
    elseif t == "CHECKPOINT" then
        self:_push({role = "meta", text = "Context compacted"})
    elseif obj.source == "MODEL" then
        -- Tool step output (GENERIC / RUN_COMMAND / VIEW_FILE / ...). Steps are
        -- reported in call order; RUNNING then DONE share a step_index.
        local idx = obj.step_index
        local e = idx and self.agy_steps[idx]
        if e then
            for i, p in ipairs(self.agy_pending) do
                if p == e then table.remove(self.agy_pending, i); break end
            end
        else
            e = table.remove(self.agy_pending, 1)
            if not e then e = self:_tool((t or "step"):lower(), "", nil) end
            if idx then self.agy_steps[idx] = e end
        end
        local out = agy_strip_header(obj.content)
        if obj.media and type(obj.media) == "table" and obj.media[1] then
            out = out .. "\n[" .. tostring(obj.media[1].mime_type or "media") .. "] " .. tostring(obj.media[1].uri or "")
        end
        local media_imgs = agy_media_images(obj.media)
        if media_imgs then
            e.images = e.images or {}
            for _, img in ipairs(media_imgs) do e.images[#e.images + 1] = img end
        end
        e.output = out
        e.is_error = obj.status == "ERROR" or obj.error ~= nil or (obj.exit_code ~= nil and obj.exit_code ~= 0)
        -- Background tasks stay RUNNING forever in the log; treat them as launched.
        e.done = obj.status ~= "RUNNING" or out:find("running as a background", 1, true) ~= nil
        if obj.status == "ERROR" and obj.error and out == "" then e.output = tostring(obj.error) end
        self:_touch(e)
    end
end

local formats = {claude = claude, codex = codex, agy = agy}

---------------------------------------------------------------------------
-- Reader
---------------------------------------------------------------------------
---------------------------------------------------------------------------
-- Tail transports: fn(path, offset, max_bytes) ->
--   {data = bytes from offset, next_offset = offset + #data,
--    file_size = current size, truncated = file shrank below offset}
-- or nil, err when the file cannot be read.
---------------------------------------------------------------------------
function M.local_tail(path, offset, max_bytes)
    local f, err = io.open(path, "rb")
    if not f then return nil, err or "cannot open" end
    local size = f:seek("end") or 0
    if size < offset then
        f:close()
        return {data = "", next_offset = 0, file_size = size, truncated = true}
    end
    local want = math.max(0, math.min(size - offset, max_bytes or M.POLL_BYTES))
    local data = ""
    if want > 0 then
        f:seek("set", offset)
        data = f:read(want) or ""
    end
    f:close()
    return {data = data, next_offset = offset + #data, file_size = size, truncated = false}
end

-- Wraps a daemon RPC with the same contract (side2.state.transcript_tail).
function M.remote_transport(fn)
    return function(path, offset, max_bytes)
        local ok, res, err = pcall(fn, path, offset, max_bytes)
        if not ok then return nil, tostring(res) end
        if type(res) ~= "table" then return nil, err or "unavailable" end
        return res
    end
end

-- opts: {transport = fn, poll_bytes = n, remote = bool}
function M.new_reader(harness, path, opts)
    opts = opts or {}
    harness = M.canonical(harness) or harness
    local self = setmetatable({
        harness = harness, path = path, offset = 0, partial = "",
        entries = {}, by_call = {}, agy_pending = {}, agy_steps = {},
        meta = {}, rev = 0, dropped = 0, truncated_head = false,
        lines = 0, bad_lines = 0, changed = false,
        transport = opts.transport, poll_bytes = opts.poll_bytes, remote = opts.remote or false,
        bytes_read = 0, calls = 0,
    }, Reader)
    self.fmt = formats[harness]
    return self
end

function Reader:reset()
    self.offset, self.partial, self.sized, self.skip_partial = 0, "", false, false
    self.entries, self.by_call, self.agy_pending, self.agy_steps = {}, {}, {}, {}
    self.dropped, self.truncated_head = 0, false
    self.rev = self.rev + 1
end

function Reader:feed_line(line)
    if line == "" or not self.fmt then return end
    if line:sub(-1) == "\r" then line = line:sub(1, -2) end
    self.lines = self.lines + 1
    if not self.fmt.prefilter(line, self) then return end
    local obj = M.json_decode(line)
    if type(obj) ~= "table" then
        self.bad_lines = self.bad_lines + 1
        return
    end
    self._cur_ts = format_timestamp(obj.timestamp or obj.created_at)
    local ok, err = pcall(self.fmt.line, self, obj)
    self._cur_ts = nil
    if not ok then
        self.bad_lines = self.bad_lines + 1
        self.last_error = tostring(err)
    end
end

-- Feed raw bytes (complete lines are parsed, a trailing partial line is kept).
function Reader:feed(data)
    local buf = self.partial .. data
    local start = 1
    if self.skip_partial then
        local nl = find(buf, "\n", 1, true)
        if not nl then self.partial = ""; return end
        start = nl + 1
        self.skip_partial = false
    end
    while true do
        local nl = find(buf, "\n", start, true)
        if not nl then break end
        self:feed_line(sub(buf, start, nl - 1))
        start = nl + 1
    end
    self.partial = sub(buf, start)
end

-- Read newly appended bytes through the transport. Returns true when entries
-- changed. The first read of a file probes its size (1 byte) so a huge
-- transcript only backfills its last BACKFILL_BYTES.
function Reader:poll(max_bytes)
    self.changed = false
    if not self.path then return false end
    local tr = self.transport or M.local_tail
    local cap = max_bytes or self.poll_bytes or M.POLL_BYTES
    for _ = 1, 3 do -- a truncation restarts at most a couple of times per poll
        if self.offset == 0 and not self.sized then
            self.calls = self.calls + 1
            local probe, err = tr(self.path, 0, 1)
            if not probe then
                self.missing, self.last_error = true, err
                return false
            end
            self.sized = true
            local size = tonumber(probe.file_size) or 0
            if size > M.BACKFILL_BYTES then
                self.offset = size - M.BACKFILL_BYTES
                self.skip_partial = true
                self.truncated_head = true
            end
        end
        self.calls = self.calls + 1
        local res, err = tr(self.path, self.offset, cap)
        if not res then
            self.missing, self.last_error = true, err
            break
        end
        self.missing = false
        local data = type(res.data) == "string" and res.data or ""
        local size = tonumber(res.file_size) or 0
        local nexto = tonumber(res.next_offset) or (self.offset + #data)
        local start = nexto - #data
        local accept = true
        if size < self.offset or (res.truncated and start < self.offset) then
            self:reset() -- truncated or replaced: start over (with the backfill window)
            self.changed = true
            -- a transport that already restarted at 0 saves a round trip
            if start == 0 and #data > 0 and size <= M.BACKFILL_BYTES then self.sized = true else accept = false end
        end
        if accept then
            if start > self.offset then
                -- the transport skipped ahead: drop the stale partial line
                self.partial, self.skip_partial, self.truncated_head = "", true, true
            end
            self.offset = nexto
            self.size = size
            self.pending_bytes = math.max(0, size - nexto)
            self.bytes_read = self.bytes_read + #data
            if #data > 0 then self:feed(data) end
            break
        end
    end
    if self.changed then self.rev = self.rev + 1 end
    return self.changed
end

function Reader:caught_up()
    return (self.pending_bytes or 0) == 0
end

-- Parse a whole JSONL string (tests / one-shot use).
function M.parse_text(harness, text)
    local r = M.new_reader(harness, nil)
    r:feed(text)
    if r.partial ~= "" then
        r:feed_line(r.partial)
        r.partial = ""
    end
    return r.entries, r.meta, r
end

M.Reader = Reader
M.formats = formats
return M
