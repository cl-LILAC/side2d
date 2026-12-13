-- Harness chat view gate: transcript parsing for the three real on-disk formats
-- (Claude Code, Codex, Antigravity), O(delta) incremental tailing, transcript
-- path resolution, the polished view (toggle pill, collapsible tool cards,
-- scrolling + "Jump to latest", composer submit / history / paste), the
-- harness.toggle_view command + Alt+V binding, and Behavior settings persistence.
-- Remote hosts: transcript_find + transcript_tail streaming through a fake
-- daemon (O(delta), partial lines, truncation, backfill window, poll cadence),
-- shell-launched agent detection, and non-silent Alt+V on non-agent terminals.
--
-- Two ways to run it:
--   luajit tests/harness_view.lua            (from the repo root; stub draw backend,
--                                             real lua/ui/runtime.lua + commands.lua)
--   desktop gate: side2 --ui tests/harness_view.lua --smoke-frames 40
--     (e.g. via tests/desktop_gate.py with SIDE2_NO_USER_CONFIG=1)
-- Nothing touches ~/.claude, ~/.codex, ~/.gemini or ~/.config/side2: resolution
-- uses a fake HOME under the gate/tmp dir and settings I/O is stubbed in memory.

local STUB = (side2 == nil)
local root = os.getenv("SIDE2_ROOT") or "."

---------------------------------------------------------------------------
-- stub backend (plain LuaJIT)
---------------------------------------------------------------------------
local stub = {timers = {}, info = {focus = "editor", session = 0, host = "local"}, drawn = {}}
if STUB then
    local function ulen(s) local _, n = tostring(s):gsub("[^\128-\191]", ""); return n end
    local clips = {{0, 0, 100000, 100000}}
    _G.SIDE2_UI_DIR = root .. "/lua/ui"
    _G.SIDE2_UI_PATH = root .. "/tests/harness_view.lua"
    _G.side2 = {
        draw = {
            rect = function() end, border = function() end, circle = function() end,
            line = function() end, shadow = function() end, gradient = function() end,
            text = function(x, y, s) stub.drawn[#stub.drawn + 1] = tostring(s) end,
            mono_text = function(x, y, s) stub.drawn[#stub.drawn + 1] = tostring(s) end,
            measure_text = function(s) return ulen(s) * 7, 16 end,
            measure_mono = function(s) return ulen(s) * 8, 16 end,
            clip = function() local c = clips[#clips]; return c[1], c[2], c[3], c[4], #clips end,
            push_clip = function(x, y, w, h) clips[#clips + 1] = {x, y, w, h} end,
            pop_clip = function() if #clips > 1 then clips[#clips] = nil end end,
            restore_clip = function(depth) while #clips > depth do clips[#clips] = nil end end,
            shader_scope = function() return 0 end, pop_shader = function() end, push_shader = function() end,
            request_animation_frame = function() end,
            terminal = function() end, editor = function() end,
        },
        system = {
            after = function(ms, fn) stub.timers[#stub.timers + 1] = fn end,
            set_cursor = function() end,
            cwd = function() return "/work/proj" end,
            get_font = function() return {family = "monospace", size = 14, ui_family = "sans-serif", ui_size = 13, ui_scale = 1.0} end,
            set_font = function() end,
        },
        window = {list = function() return {1} end},
        state = {
            info = function() return stub.info end,
            focus = function(f) if f then stub.info.focus = f end; return stub.info.focus end,
            terminal = function(id) stub.info.session = id; return id end,
            terminal_create = function() return 7 end,
        },
        spaces = {
            state = function() return {spaces = {}, tabs = {}} end,
            status = function() return {agent_state = "unknown"} end,
            tab_update = function() end,
        },
        terminal = {send = function() end},
        editor = {},
        clipboard = {get = function() return "" end, set = function(s) stub.clip = s end},
    }
    dofile(root .. "/lua/ui/runtime.lua")
end

local ui = side2.ui
local HT = ui.load("harness_transcript.lua")
local HV = ui.load("panes/harness_view.lua")

local tmp = os.getenv("SIDE2_GATE_DIR")
if not tmp or tmp == "" then tmp = os.tmpname() .. "_hv"; os.remove(tmp:sub(1, -4)) end
tmp = tmp .. "/hv"
local function sh(cmd) local rc = os.execute(cmd); assert(rc == 0 or rc == true, cmd) end
sh("rm -rf '" .. tmp .. "' && mkdir -p '" .. tmp .. "'")

local function write_file(p, s, mode)
    local f = assert(io.open(p, mode or "wb")); f:write(s); f:close()
end
local function mkdir(p) sh("mkdir -p '" .. p .. "'") end

---------------------------------------------------------------------------
-- real-format fixtures (field layout copied from live transcripts, synthetic content)
---------------------------------------------------------------------------
local CLAUDE = table.concat({
    [[{"type":"permission-mode","permissionMode":"auto","sessionId":"S1"}]],
    [[{"type":"api-request-blob","sessionId":"S1","hash":"h","message":{"role":"user","content":[{"type":"text","text":"SYSTEM PROMPT \"type\":\"user\""}]}}]],
    [[{"parentUuid":null,"isSidechain":false,"promptId":"p1","type":"user","message":{"role":"user","content":"Fix the build please"},"uuid":"u1","timestamp":"2026-12-10T04:12:04.137Z","permissionMode":"auto","userType":"external","entrypoint":"cli","cwd":"/work/proj","sessionId":"S1","version":"2.1.341","gitBranch":"main"}]],
    [[{"parentUuid":"u1","isSidechain":false,"promptId":"p1","type":"user","message":{"role":"user","content":[{"type":"text","text":"Base directory for this skill: /x"}]},"isMeta":true,"uuid":"u2","cwd":"/work/proj","sessionId":"S1"}]],
    [[{"parentUuid":"u2","isSidechain":false,"message":{"model":"claude-opus-5-5","id":"msg_1","type":"message","role":"assistant","content":[{"type":"thinking","thinking":"Look at the Makefile first.","signature":"sig"}],"stop_reason":null,"usage":{"input_tokens":2}},"thinkingDurationMs":1500,"type":"assistant","uuid":"a1","timestamp":"2026-12-10T04:12:05Z","cwd":"/work/proj","sessionId":"S1"}]],
    [[{"parentUuid":"a1","isSidechain":false,"message":{"model":"claude-opus-5-5","id":"msg_1","type":"message","role":"assistant","content":[{"type":"text","text":"I'll run the build:\n```sh\nmake -j8\n```\nDone — ok 👋"}],"stop_reason":null},"type":"assistant","uuid":"a2","cwd":"/work/proj","sessionId":"S1"}]],
    [[{"parentUuid":"a2","isSidechain":false,"message":{"model":"claude-opus-5-5","id":"msg_1","type":"message","role":"assistant","content":[{"type":"tool_use","id":"toolu_1","name":"Bash","input":{"command":"make -j8","description":"Build"},"caller":{"type":"direct"}}],"stop_reason":"tool_use"},"type":"assistant","uuid":"a3","cwd":"/work/proj","sessionId":"S1"}]],
    [[{"parentUuid":"a3","isSidechain":false,"promptId":"p1","type":"user","message":{"role":"user","content":[{"tool_use_id":"toolu_1","type":"tool_result","content":"main.c:3: error: expected ';'","is_error":true}]},"uuid":"u3","toolUseResult":{"stdout":""},"sourceToolAssistantUUID":"a3","cwd":"/work/proj","sessionId":"S1"}]],
    [[{"parentUuid":"a3","isSidechain":true,"message":{"model":"claude-haiku-5-5","role":"assistant","content":[{"type":"text","text":"SIDECHAIN SHOULD NOT SHOW"}]},"type":"assistant","uuid":"sc1","sessionId":"S1"}]],
    [[{"parentUuid":"u3","isSidechain":false,"message":{"model":"claude-opus-5-5","id":"msg_2","type":"message","role":"assistant","content":[{"type":"tool_use","id":"toolu_2","name":"Read","input":{"file_path":"/work/proj/main.c"}}],"stop_reason":"tool_use"},"type":"assistant","uuid":"a4","cwd":"/work/proj","sessionId":"S1"}]],
    [[{"parentUuid":"a4","isSidechain":false,"type":"user","message":{"role":"user","content":[{"tool_use_id":"toolu_2","type":"tool_result","content":[{"type":"text","text":"1\tint main(void) {"}]}]},"uuid":"u4","cwd":"/work/proj","sessionId":"S1"}]],
    [[{"parentUuid":"u4","isSidechain":false,"message":{"model":"claude-opus-5-5","id":"msg_3","type":"message","role":"assistant","content":[{"type":"text","text":"Fixed the missing semicolon."}],"stop_reason":"end_turn"},"type":"assistant","uuid":"a5","cwd":"/work/proj","sessionId":"S1"}]],
    [[{"parentUuid":"a5","isSidechain":false,"type":"user","message":{"role":"user","content":"<command-name>/clear</command-name>\n            <command-message>clear</command-message>\n            <command-args></command-args>"},"uuid":"u5","cwd":"/work/proj","sessionId":"S1"}]],
    [[{"parentUuid":"u5","isSidechain":false,"type":"user","message":{"role":"user","content":"<local-command-caveat>Caveat: ignore</local-command-caveat>"},"uuid":"u6","sessionId":"S1"}]],
    [[{"type":"system","subtype":"stop_hook_summary","hookCount":1,"sessionId":"S1"}]],
    [[{"type":"last-prompt","lastPrompt":"Fix the build please","sessionId":"S1"}]],
}, "\n") .. "\n"

local CODEX = table.concat({
    [[{"timestamp":"2026-12-10T04:33:14.565Z","ordinal":0,"type":"session_meta","payload":{"account_scoped":true,"creator_user_id":"user-x","session_id":"019a-c0de","id":"019a-c0de","timestamp":"2026-12-10T04:32:39.867Z","cwd":"/work/proj","originator":"codex-tui","cli_version":"0.175.0","base_instructions":{"text":"You are Codex. \"type\":\"message\""}}}]],
    [[{"timestamp":"2026-12-10T04:33:14.566Z","ordinal":1,"type":"event_msg","payload":{"type":"task_started","turn_id":"t1","model_context_window":475000}}]],
    [[{"timestamp":"2026-12-10T04:33:14.821Z","ordinal":3,"type":"response_item","payload":{"type":"message","id":"msg_d","role":"developer","content":[{"type":"input_text","text":"DEVELOPER INSTRUCTIONS"}]}}]],
    [[{"timestamp":"2026-12-10T04:33:14.821Z","ordinal":7,"type":"response_item","payload":{"type":"message","id":"msg_a","role":"user","content":[{"type":"input_text","text":"# AGENTS.md instructions\n\n<INSTRUCTIONS>\nbe nice\n</INSTRUCTIONS>"}]}}]],
    [[{"timestamp":"2026-12-10T04:33:14.821Z","ordinal":8,"type":"response_item","payload":{"type":"message","id":"msg_e","role":"user","content":[{"type":"input_text","text":"<environment_context>\n  <cwd>/work/proj</cwd>\n</environment_context>"}]}}]],
    [[{"timestamp":"2026-12-10T04:33:14.826Z","ordinal":9,"type":"turn_context","payload":{"turn_id":"t1","cwd":"/work/proj","approval_policy":"never","model":"gpt-6.2-sol","summary":"none"}}]],
    [[{"timestamp":"2026-12-10T04:33:14.935Z","ordinal":12,"type":"event_msg","payload":{"type":"item_completed","thread_id":"th","turn_id":"t1","item":{"type":"UserMessage","id":"um","content":[{"type":"text","text":"Add a test","text_elements":[]}]}}}]],
    [[{"timestamp":"2026-12-10T04:33:14.936Z","ordinal":13,"type":"response_item","payload":{"type":"message","id":"msg_u","role":"user","content":[{"type":"input_text","text":"Add a test"}]}}]],
    [[{"timestamp":"2026-12-10T04:33:15.000Z","ordinal":14,"type":"response_item","payload":{"type":"reasoning","id":"rs_1","summary":[],"encrypted_content":"gAAAA"}}]],
    [[{"timestamp":"2026-12-10T04:33:16.787Z","ordinal":15,"type":"response_item","payload":{"type":"message","status":"completed","id":"msg_c","role":"assistant","content":[{"type":"output_text","text":"Looking at the tests.","annotations":[],"logprobs":[]}],"phase":"commentary"}}]],
    [[{"timestamp":"2026-12-10T04:33:18.193Z","ordinal":16,"type":"response_item","payload":{"type":"function_call","id":"fc_1","name":"exec_command","arguments":"{\"cmd\":\"ls tests\",\"workdir\":\"/work/proj\"}","call_id":"call_A"}}]],
    [[{"timestamp":"2026-12-10T04:33:18.208Z","ordinal":17,"type":"token_usage_record","payload":{"thread_id":"th","usage":{"input_tokens":1}}}]],
    [[{"timestamp":"2026-12-10T04:33:18.381Z","ordinal":18,"type":"response_item","payload":{"type":"function_call_output","id":"fco_1","call_id":"call_A","output":"Chunk ID: c1\nWall time: 0.1 seconds\nProcess exited with code 0\nOutput:\na_test.lua\n"}}]],
    [[{"timestamp":"2026-12-10T04:33:19.000Z","ordinal":19,"type":"response_item","payload":{"type":"custom_tool_call","id":"ctc_1","status":"completed","call_id":"call_B","name":"apply_patch","input":"*** Begin Patch\n*** Add File: tests/b_test.lua\n+assert(true)\n*** End Patch\n"}}]],
    [[{"timestamp":"2026-12-10T04:33:19.100Z","ordinal":20,"type":"response_item","payload":{"type":"custom_tool_call_output","id":"ctco_1","call_id":"call_B","output":[{"type":"input_text","text":"Success. Updated the following files:\nA tests/b_test.lua\n"}]}}]],
    [[{"timestamp":"2026-12-10T04:33:20.000Z","ordinal":21,"type":"response_item","payload":{"type":"function_call","id":"fc_2","name":"exec_command","arguments":"{\"cmd\":\"luajit tests/b_test.lua\"}","call_id":"call_C"}}]],
    [[{"timestamp":"2026-12-10T04:33:20.500Z","ordinal":22,"type":"response_item","payload":{"type":"function_call_output","id":"fco_2","call_id":"call_C","output":"Process exited with code 1\nOutput:\nassertion failed\n"}}]],
    [[{"timestamp":"2026-12-10T04:33:21.000Z","ordinal":23,"type":"response_item","payload":{"type":"reasoning","id":"rs_2","summary":[{"type":"summary_text","text":"**Checking** the failure"}],"encrypted_content":"gAAAA"}}]],
    [[{"timestamp":"2026-12-10T04:33:22.000Z","ordinal":24,"type":"response_item","payload":{"type":"message","id":"msg_f","role":"assistant","content":[{"type":"output_text","text":"Added tests/b_test.lua."}],"phase":"final_answer"}}]],
    [[{"timestamp":"2026-12-10T04:33:22.100Z","ordinal":25,"type":"event_msg","payload":{"type":"token_count","info":{"total_token_usage":{"input_tokens":1}}}}]],
    [[{"timestamp":"2026-12-10T04:33:22.200Z","ordinal":26,"type":"event_msg","payload":{"type":"task_complete","turn_id":"t1","last_agent_message":"Added tests/b_test.lua."}}]],
}, "\n") .. "\n"

local AGY = table.concat({
    [[{"step_index":0,"source":"USER_EXPLICIT","type":"USER_INPUT","status":"DONE","created_at":"2026-12-10T04:06:01Z","content":"<USER_REQUEST>\nPlease list the files\n</USER_REQUEST>\n<ADDITIONAL_METADATA>\nThe current local time is: 2026-12-09T23:06:01-05:00.\n</ADDITIONAL_METADATA>"}]],
    [[{"step_index":1,"source":"SYSTEM","type":"CONVERSATION_HISTORY","status":"DONE","created_at":"2026-12-10T04:06:01Z"}]],
    [[{"step_index":2,"source":"SYSTEM","type":"EPHEMERAL_MESSAGE","status":"DONE","created_at":"2026-12-10T04:06:01Z","content":"<EPHEMERAL_MESSAGE>reminders</EPHEMERAL_MESSAGE>"}]],
    [[{"step_index":3,"source":"MODEL","type":"PLANNER_RESPONSE","status":"DONE","created_at":"2026-12-10T04:06:01Z","model":"gemini-4-neon-high","input_tokens":22675,"cache_read_tokens":0,"output_tokens":451,"thinking":"Listing the directory first.\n\n","tool_calls":[{"name":"run_command","args":{"CommandLine":"\"ls -la\"","Cwd":"\"/work/proj\"","WaitMsBeforeAsync":"5000","toolSummary":"\"List files\""}},{"name":"read_file","args":{"Path":"\"/work/proj/README.md\""}}]}]],
    [[{"step_index":5,"source":"MODEL","type":"GENERIC","status":"DONE","created_at":"2026-12-10T04:06:06Z","content":"Created At: 2026-12-09T23:06:06-05:00\nCompleted At: 2026-12-09T23:06:07-05:00\nShowing lines 1-1 of 1\n1: # Readme"}]],
    [[{"step_index":4,"source":"MODEL","type":"GENERIC","status":"DONE","created_at":"2026-12-10T04:06:06Z","content":"Created At: 2026-12-09T23:06:06-05:00\nCompleted At: 2026-12-09T23:06:07-05:00\nCommand exited with code 0.\n\nCommand output:\nREADME.md\r\nmain.c\r\n"}]],
    [[{"step_index":6,"source":"MODEL","type":"PLANNER_RESPONSE","status":"DONE","created_at":"2026-12-10T04:06:08Z","model":"gemini-4-neon-high","tool_calls":[{"name":"schedule","args":{"DurationSeconds":"180"}}]}]],
    [[{"step_index":7,"source":"MODEL","type":"GENERIC","status":"RUNNING","created_at":"2026-12-10T04:06:09Z","content":"Created At: 2026-12-09T23:06:09-05:00\nTool is running as a background task"}]],
    [[{"step_index":8,"source":"SYSTEM","type":"SYSTEM_MESSAGE","status":"DONE","created_at":"2026-12-10T04:08:55Z","content":"The following is a <SYSTEM_MESSAGE> not actually sent by the user.\n\n<SYSTEM_MESSAGE>\n[Message] timestamp=2026-12-10T04:08:55Z sender=system priority=MESSAGE_PRIORITY_LOW content=[Notice] Subagents were stopped.\n</SYSTEM_MESSAGE>"}]],
    [[{"step_index":9,"source":"MODEL","type":"PLANNER_RESPONSE","status":"DONE","created_at":"2026-12-10T04:09:20Z","model":"gemini-4-neon-high","tool_calls":[{"name":"call_mcp_tool","args":{"ServerName":"\"side2\"","ToolName":"\"side2_terminal_read\""}}]}]],
    [[{"step_index":10,"source":"MODEL","type":"GENERIC","status":"ERROR","error":"{\"error\":\"permission_denied\",\"message\":\"permission_denied\"}","created_at":"2026-12-10T04:09:22Z","content":"Created At: 2026-12-09T23:09:22-05:00\nCompleted At: 2026-12-09T23:09:26-05:00\nEncountered error in step execution: permission_denied"}]],
    [[{"step_index":11,"source":"MODEL","type":"PLANNER_RESPONSE","status":"DONE","created_at":"2026-12-10T04:09:30Z","model":"gemini-4-neon-high","input_tokens":6772,"output_tokens":1187,"content":"There are two files: `README.md` and `main.c`.","thinking":"Summarize."}]],
    [[{"step_index":12,"source":"SYSTEM","type":"CHECKPOINT","status":"DONE","created_at":"2026-12-11T03:40:24Z","content":"# Resuming from a compaction"}]],
}, "\n") .. "\n"

local function roles(entries)
    local out = {}
    for _, e in ipairs(entries) do out[#out + 1] = e.role .. (e.name and (":" .. e.name) or "") end
    return table.concat(out, ",")
end

---------------------------------------------------------------------------
-- pure checks
---------------------------------------------------------------------------
local function check_json()
    local v = assert(HT.json_decode('{"ok":true,"n":-42.5e1,"u":"a\\u0042\\n\\"x\\"\\ud83d\\udc4b","arr":[1,null,false,[]],"obj":{"k":"v"},"e":{}}'))
    assert(v.ok == true and v.n == -425 and v.u == 'aB\n"x"\240\159\145\139', "json scalars/escapes/surrogates")
    assert(v.arr[1] == 1 and v.arr[2] == nil and v.arr[3] == false and type(v.arr[4]) == "table", "json arrays")
    assert(v.obj.k == "v" and next(v.e) == nil, "json objects")
    assert(HT.json_decode('{"a":1') == nil and HT.json_decode('{"a":1} x') == nil and HT.json_decode("") == nil, "json errors")
end

local function check_claude()
    local entries, meta = HT.parse_text("claude", CLAUDE)
    assert(roles(entries) == "user,thinking,assistant,tool:Bash,tool:Read,assistant,meta", "claude roles: " .. roles(entries))
    assert(entries[1].text == "Fix the build please", "claude user text")
    assert(entries[2].text == "Look at the Makefile first." and entries[2].duration_ms == 1500, "claude thinking")
    assert(entries[3].text:find("```sh\nmake %-j8\n```", 1) and entries[3].text:find("Done \226\128\148 ok \240\159\145\139", 1, true), "claude assistant text + unicode")
    local bash = entries[4]
    assert(bash.summary == "make -j8" and bash.done and bash.is_error and bash.output:find("expected ';'", 1, true), "claude tool_use + error tool_result")
    assert(bash.input:find("command: make %-j8") and bash.input:find("description: Build"), "claude tool input pretty: " .. bash.input)
    assert(entries[5].summary == "/work/proj/main.c" and entries[5].output == "1\tint main(void) {" and not entries[5].is_error, "claude list tool_result")
    assert(entries[7].text == "/clear", "claude slash command meta: " .. tostring(entries[7].text))
    assert(meta.model == "claude-opus-5-5" and meta.session_id == "S1" and meta.cwd == "/work/proj" and meta.status_hint == "working", "claude meta")
    for _, e in ipairs(entries) do assert(not (e.text or ""):find("SIDECHAIN"), "sidechain hidden") end
end

local function check_codex()
    local entries, meta = HT.parse_text("codex", CODEX)
    assert(roles(entries) == "user,thinking,assistant,tool:exec_command,tool:apply_patch,tool:exec_command,thinking,assistant",
        "codex roles: " .. roles(entries))
    assert(entries[1].text == "Add a test", "codex real user prompt only (AGENTS.md/environment_context/developer filtered)")
    assert(entries[2].text == "", "codex encrypted reasoning is an empty thinking stub")
    local ls = entries[4]
    assert(ls.summary == "ls tests" and ls.done and not ls.is_error and ls.output:find("a_test.lua", 1, true), "codex function_call + output")
    assert(entries[5].summary == "*** Begin Patch" and entries[5].output:find("Success", 1, true), "codex custom_tool_call + list output")
    assert(entries[6].is_error, "codex non-zero exit marks error")
    assert(entries[7].text == "**Checking** the failure", "codex reasoning summary")
    assert(meta.model == "gpt-6.2-sol" and meta.cwd == "/work/proj" and meta.session_id == "019a-c0de" and meta.status_hint == "idle", "codex meta")
    assert(HT.tool_summary("exec", 'text(await tools.exec_command({cmd:"ps -p \\"$(cat x)\\" -o pid; tail -1 y",max_output_tokens:10}))')
        == '$ ps -p "$(cat x)" -o pid; tail -1 y', "codex exec JS wrapper summarized as its shell command")
    assert(HT._codex_injected("<user_instructions>\nx\n</user_instructions>") and not HT._codex_injected("<b>bold</b> is html"), "codex injected-context filter")
end

local function check_agy()
    local entries, meta = HT.parse_text("agy", AGY)
    assert(roles(entries) == "user,thinking,tool:run_command,tool:read_file,tool:schedule,system,tool:call_mcp_tool,thinking,assistant,meta",
        "agy roles: " .. roles(entries))
    assert(entries[1].text == "Please list the files", "agy USER_REQUEST unwrapped")
    local run, read = entries[3], entries[4]
    assert(run.summary == "ls -la" and run.output:find("main.c", 1, true) and run.output:sub(1, 7) == "Command", "agy step N+1 output (header stripped): " .. tostring(run.output))
    assert(read.summary == "/work/proj/README.md" and read.output == "Showing lines 1-1 of 1\n1: # Readme", "agy out-of-order step N+2 output")
    assert(entries[5].done and entries[5].output:find("background", 1, true), "agy background task counts as launched")
    assert(entries[6].text:find("Subagents were stopped", 1, true), "agy system message content")
    assert(entries[7].is_error and entries[7].done, "agy ERROR step")
    assert(entries[9].text:find("two files", 1, true), "agy planner content")
    assert(meta.model == "gemini-4-neon-high" and meta.status_hint == "idle", "agy meta")
end

local function check_tailing()
    local p = tmp .. "/tail.jsonl"
    local lines = {}
    for l in CLAUDE:gmatch("[^\n]+") do lines[#lines + 1] = l end
    write_file(p, table.concat(lines, "\n", 1, 3) .. "\n")
    local r = HT.new_reader("claude", p)
    assert(r:poll() and #r.entries == 1, "first poll")
    local off = r.offset
    assert(not r:poll() and r.offset == off, "no change, no work")
    -- append half a line: nothing parsed until the newline lands
    local l5 = lines[5]
    write_file(p, l5:sub(1, 40), "ab")
    assert(not r:poll() and #r.entries == 1 and r.partial == l5:sub(1, 40), "partial line buffered")
    write_file(p, l5:sub(41) .. "\n" .. lines[6] .. "\n", "ab")
    assert(r:poll() and #r.entries == 3 and r.entries[2].role == "thinking", "completed line parsed")
    -- O(delta): offsets only move forward by the appended bytes
    local before = r.offset
    write_file(p, lines[7] .. "\n" .. lines[8] .. "\n", "ab")
    r:poll()
    assert(r.offset - before == #lines[7] + #lines[8] + 2, "reads only appended bytes")
    assert(r.entries[4].role == "tool" and r.entries[4].done, "tool_result attached across polls")
    -- truncation / replacement resets
    write_file(p, lines[3] .. "\n")
    assert(r:poll() and #r.entries == 1 and r.entries[1].role == "user", "truncation resets reader")
    -- huge file: first open reads only the tail and drops the cut line
    local saved = HT.BACKFILL_BYTES
    HT.BACKFILL_BYTES = 600
    local big = {}
    for i = 1, 40 do big[#big + 1] = lines[3]:gsub("Fix the build please", "prompt " .. i) end
    write_file(p, table.concat(big, "\n") .. "\n")
    local r2 = HT.new_reader("claude", p)
    r2:poll()
    HT.BACKFILL_BYTES = saved
    assert(r2.truncated_head and #r2.entries >= 1 and #r2.entries < 40 and r2.entries[#r2.entries].text == "prompt 40", "backfill tail only")
    for _, e in ipairs(r2.entries) do assert(e.text:match("^prompt %d+$"), "no torn first line") end
    -- per-poll cap: a large backlog is consumed across polls
    local r3 = HT.new_reader("claude", p)
    r3:poll(500)
    assert(not r3:caught_up(), "poll cap leaves backlog")
    for _ = 1, 100 do if r3:caught_up() then break end; r3:poll(500) end
    assert(r3:caught_up() and #r3.entries == 40, "backlog drained over several polls")
    -- entry cap
    local saved_max = HT.MAX_ENTRIES
    HT.MAX_ENTRIES = 10
    local r4 = HT.new_reader("claude", p); r4:poll()
    HT.MAX_ENTRIES = saved_max
    assert(#r4.entries == 10 and r4.dropped == 30 and r4.entries[10].text == "prompt 40", "MAX_ENTRIES drops oldest")
end

local function check_resolution()
    local home = tmp .. "/home"
    local cdir = home .. "/.claude/projects/-work-proj"
    mkdir(cdir)
    write_file(cdir .. "/S1.jsonl", CLAUDE)
    write_file(cdir .. "/S2.jsonl", CLAUDE)
    sh("touch -d '2026-01-01 00:00' '" .. cdir .. "/S1.jsonl'")
    local xdir = home .. "/.codex/sessions/2026/12/11"
    mkdir(xdir)
    write_file(xdir .. "/rollout-2026-12-11T10-00-00-019a-c0de.jsonl", CODEX)
    write_file(xdir .. "/rollout-2026-12-11T11-00-00-019b-0the.jsonl", (CODEX:gsub('"cwd":"/work/proj"', '"cwd":"/elsewhere"')))
    sh("touch -d '2026-01-01 00:00' '" .. xdir .. "/rollout-2026-12-11T10-00-00-019a-c0de.jsonl'")
    local adir = home .. "/.gemini/antigravity-cli"
    mkdir(adir .. "/brain/abc-123/.system_generated/logs")
    mkdir(adir .. "/brain/zzz-999/.system_generated/logs")
    write_file(adir .. "/brain/abc-123/.system_generated/logs/transcript.jsonl", AGY)
    write_file(adir .. "/brain/zzz-999/.system_generated/logs/transcript.jsonl", AGY)
    write_file(adir .. "/history.jsonl",
        '{"display":"hi","timestamp":1,"workspace":"/var/home/me/proj","conversationId":"abc-123"}\n' ..
        '{"display":"other","timestamp":2,"workspace":"/elsewhere","conversationId":"zzz-999"}\n')

    local function res(h, o) o.home = home; return HT.resolve_path(h, o) end
    local p, how = res("claude", {external_session_id = "S1", cwd = "/work/proj"})
    assert(p == cdir .. "/S1.jsonl" and how == "session_id", "claude by session id: " .. tostring(p))
    p, how = res("claude", {external_session_id = "S1", cwd = "/nowhere"})
    assert(p == cdir .. "/S1.jsonl", "claude by session id in another project dir")
    p, how = res("claude", {cwd = "/work/proj"})
    assert(p == cdir .. "/S2.jsonl" and how == "cwd", "claude newest transcript for cwd: " .. tostring(p))
    assert(res("claude", {cwd = "/no/such"}) == nil, "claude no match")
    assert(res("claude", {external_session_id = "x'; rm -rf /; '", cwd = "/no/such"}) == nil, "unsafe ids are never shelled")
    p = res("codex", {external_session_id = "019a-c0de"})
    assert(p and p:find("019a%-c0de%.jsonl$"), "codex by session id: " .. tostring(p))
    p, how = res("codex", {cwd = "/work/proj/"})
    assert(p and p:find("019a%-c0de%.jsonl$") and how == "cwd", "codex cwd match beats newer other-cwd rollout: " .. tostring(p))
    p = res("agy", {external_session_id = "zzz-999"})
    assert(p and p:find("/brain/zzz%-999/"), "agy by id")
    p, how = res("agy", {cwd = "/home/me/proj"})
    assert(p and p:find("/brain/abc%-123/") and how == "cwd", "agy via history.jsonl workspace (/var/home normalized): " .. tostring(p))
    p, how = res("claude", {override = "/explicit.jsonl", external_session_id = "S1"})
    assert(p == "/explicit.jsonl" and how == "override", "explicit override wins")
    assert(HT.normalize_path("/var/home/a/b/") == "/home/a/b" and HT.normalize_path("file:///x") == "/x", "normalize_path")

    assert(HT.detect_harness({keep = {harness = "claude"}}) == "claude", "detect keep.harness")
    assert(HT.detect_harness({keep = {argv = {"/usr/bin/codex", "resume"}}}) == "codex", "detect argv")
    assert(HT.detect_harness({keep = {}}, {agent_harness = "antigravity"}) == "agy", "detect agent status harness")
    assert(HT.detect_harness({keep = {argv = {"bash"}}}) == nil, "plain shell is not a harness")
end

local stored = {}
local chord_calls = {}
local function with_fake_config(fn)
    local getenv, read, write = os.getenv, side2.system.config_read, side2.system.config_write
    os.getenv = function(k) if k == "SIDE2_NO_USER_CONFIG" then return nil end return getenv(k) end
    side2.system.config_read = function(name) return stored[name] end
    side2.system.config_write = function(name, src) stored[name] = src; return true end
    local ok, err = pcall(fn)
    os.getenv, side2.system.config_read, side2.system.config_write = getenv, read, write
    assert(ok, err)
end

local function check_settings()
    local real_chord = side2.system.set_space_chord
    side2.system.set_space_chord = function(opts)
        chord_calls[#chord_calls + 1] = {threshold_ms = opts.threshold_ms, instant_prefix = opts.instant_prefix}
        if real_chord then return real_chord(opts) end
    end
    local settings = ui.load("panes/settings.lua")
    local S = side2._settings
    assert(S.focus_follows_mouse == false and S.space_chord_ms == 85 and S.space_chord_instant == true, "behavior defaults")
    assert(S.auto_dim_unfocused == false and S.show_herdr_sidebar == true and S.harness_ui_default == false, "behavior defaults 2")
    with_fake_config(function()
        assert(settings.set_behavior("space_chord_ms", 120) == 120 and S.space_chord_ms == 120, "set_behavior number")
        assert(settings.set_behavior("focus_follows_mouse", "yes") == false, "bad types rejected")
        settings.set_behavior("focus_follows_mouse", true)
        settings.set_behavior("space_chord_instant", false)
        assert(chord_calls[#chord_calls].threshold_ms == 120 and chord_calls[#chord_calls].instant_prefix == false, "set_space_chord applied live")
        settings.save_settings()
    end)
    local src = stored["settings.lua"]
    assert(src and src:find("space_chord_ms = 120,", 1, true) and src:find("focus_follows_mouse = true,", 1, true)
        and src:find("space_chord_instant = false,", 1, true) and src:find("harness_ui_default = false,", 1, true), "persisted: " .. tostring(src))
    local tbl = assert(loadstring(src))()
    assert(tbl.family and tbl.theme and tbl.show_herdr_sidebar == true, "fonts/theme kept alongside behavior")
    -- startup: load_settings reads the file back into side2._settings and applies chord timing
    stored["settings.lua"] = src:gsub("space_chord_ms = 120", "space_chord_ms = 60"):gsub("harness_ui_default = false", "harness_ui_default = true")
        :gsub("auto_dim_unfocused = false", "auto_dim_unfocused = 1")
    local n = #chord_calls
    with_fake_config(function() settings.load_settings() end)
    assert(S.space_chord_ms == 60 and S.harness_ui_default == true and S.focus_follows_mouse == true, "load_settings applies behavior")
    assert(S.auto_dim_unfocused == false, "invalid persisted value falls back to default")
    assert(#chord_calls > n and chord_calls[#chord_calls].threshold_ms == 60, "load_settings calls set_space_chord")
    assert(side2._settings == S, "shared table identity kept")
    assert(side2.commands.get("settings.behavior"), "settings.behavior command")
    -- harness_ui_default makes new harness leaves start in Chat view
    assert(HV.mode(4242) == "chat", "harness_ui_default=true -> chat")
    stored["settings.lua"] = src
    with_fake_config(function() settings.load_settings() end)
    assert(S.harness_ui_default == false and HV.mode(4243) == "raw", "default raw")
    side2.system.set_space_chord = real_chord
    S.focus_follows_mouse, S.space_chord_ms, S.space_chord_instant = false, 85, true
end

local function check_wrap()
    local rows = HV._wrap("alpha beta gamma delta epsilon", 7 * 12)
    for _, r in ipairs(rows) do assert(side2.draw.measure_text(r) <= 7 * 12 or not r:find(" "), "wrapped row fits: " .. r) end
    assert(table.concat(rows, " ") == "alpha beta gamma delta epsilon", "wrap keeps words: " .. table.concat(rows, "|"))
    local long = HV._wrap(("x"):rep(50), 7 * 10)
    assert(#long == 5 and #long[1] == 10, "hard-breaks long words")
    local b = HV._md_blocks("# Title\nSome **bold** `code`\n- item\n```lua\nlocal x = 1\n```\n| a | b |")
    assert(b[1].kind == "heading" and b[2].kind == "para" and b[2].text == "Some bold code" and b[3].kind == "bullet"
        and b[4].kind == "code" and b[4].lang == "lua" and b[4].lines[1] == "local x = 1" and b[5].kind == "table", "markdown blocks")

    -- Rich inline span parsing (bold, italic, snake_case safety, inline code, strike, web link)
    local plain, refs, spans = HV._parse_inline("Use **bold**, *italic*, `my_code`, ~~old~~, snake_case_var, and [docs](https://example.com/a).")
    assert(plain == "Use bold, italic, my_code, old, snake_case_var, and docs.", "rich inline plain: " .. plain)
    assert(#refs == 0, "no false file refs in rich inline")
    local has_bold, has_italic, has_code, has_strike, has_url = false, false, false, false, false
    for _, sp in ipairs(spans) do
        local sub = plain:sub(sp.first, sp.last)
        if sp.bold and sub == "bold" then has_bold = true end
        if sp.italic and sub == "italic" then has_italic = true end
        if sp.code and sub == "my_code" then has_code = true end
        if sp.strike and sub == "old" then has_strike = true end
        if sp.url == "https://example.com/a" and sub == "docs" then has_url = true end
    end
    assert(has_bold and has_italic and has_code and has_strike and has_url, "all rich inline spans parsed")

    -- Rich block types: hr, blockquote, task list, nested list, structured markdown table
    local rich = table.concat({
        "## Overview",
        "> Quoted **note**",
        "> Second line",
        "---",
        "- [x] Done item",
        "  - Nested child",
        "- [ ] Open item",
        "| Name | Status |",
        "| :--- | ---: |",
        "| `foo` | **ok** |",
        "| bar | ~~old~~ |",
    }, "\n")
    local rb = HV._md_blocks(rich)
    assert(rb[1].kind == "heading" and rb[1].level == 2, "h2")
    assert(rb[2].kind == "quote" and rb[2].text == "Quoted note\nSecond line", "blockquote merged")
    assert(rb[3].kind == "hr", "horizontal rule")
    assert(rb[4].kind == "bullet" and rb[4].checked == true and rb[4].mark:find("☑", 1, true), "checked task")
    assert(rb[5].kind == "bullet" and rb[5].depth == 1, "nested bullet depth")
    assert(rb[6].kind == "bullet" and rb[6].checked == false and rb[6].mark:find("☐", 1, true), "unchecked task")
    assert(rb[7].kind == "table" and #rb[7].headers == 2 and rb[7].headers[1] == "Name"
        and rb[7].aligns[2] == "right" and #rb[7].rows == 2 and rb[7].rows[1][1] == "`foo`", "structured table")
end

local function check_chat_v2()
    -- 1. Clickable file link extraction (markdown file://, path:line:col, backticks, ignores https)
    local disp, links = HV.file_links("See [panes.cpp](file:///work/client/panes.cpp#L42-L50), `lua/ui/init.lua:12:3` and https://example.com/a.lua")
    assert(disp == "See panes.cpp, lua/ui/init.lua:12:3 and https://example.com/a.lua", "displayed text: " .. disp)
    assert(#links == 2, "two file links (https ignored): " .. tostring(#links))
    assert(links[1].path == "/work/client/panes.cpp" and links[1].line == 42, "file:// #L42 parsed")
    assert(links[2].path == "lua/ui/init.lua" and links[2].line == 12 and links[2].col == 3, "backtick path:line:col parsed")

    -- 2. Structured edit diffs & agy THINKING parsing in transcript reader
    local r = HT.new_reader("claude", "/tmp/unused.jsonl")
    r:_tool("Edit", {file_path = "/work/foo.lua", old_string = "local a = 1", new_string = "local a = 2\nlocal b = 3"}, "t1")
    local e = r.entries[#r.entries]
    assert(e.target == "/work/foo.lua", "edit target extracted")
    assert(e.diff and e.diff:find("-local a = 1", 1, true) and e.diff:find("+local a = 2", 1, true), "structured diff extracted: " .. tostring(e.diff))
    local ra = HT.new_reader("agy", "/tmp/unused_agy.jsonl")
    ra:feed('{"type":"THINKING","summary":"Inspecting layout"}\n')
    assert(#ra.entries == 1 and ra.entries[1].role == "thinking" and ra.entries[1].text == "Inspecting layout", "agy THINKING parsed")

    -- 3. open_ref resolves relative paths against cwd and calls side2.editor.jump
    local real_is_file, real_jump = side2.editor.is_file, side2.editor.jump
    local jumped
    side2.editor.is_file = function(p) return p == "/proj/src/app.lua" end
    side2.editor.jump = function(p, l, c) jumped = {p = p, l = l, c = c}; return nil end
    HV.open_ref({path = "src/app.lua", line = 19, col = 4}, {cwd = "/proj", sid = 9999})
    side2.editor.is_file, side2.editor.jump = real_is_file, real_jump
    assert(jumped and jumped.p == "/proj/src/app.lua" and jumped.l == 19 and jumped.c == 4, "open_ref jumped")
end

---------------------------------------------------------------------------
-- fake daemon: side2.state.transcript_find / transcript_tail over in-memory
-- "remote" files (paths that do not exist on this machine)
---------------------------------------------------------------------------
local function fake_daemon()
    local D = {files = {}, calls = {}, finds = {}, found = {}}
    function D.tail(path, offset, max_bytes)
        local c = {path = path, offset = offset, max = max_bytes, bytes = 0}
        D.calls[#D.calls + 1] = c
        local data = D.files[path]
        if not data then return nil, "ENOENT" end
        local size = #data
        if offset > size then
            if D.restart_on_truncate then -- daemon variant: re-reads from 0 itself
                local chunk = data:sub(1, max_bytes)
                c.bytes = #chunk
                return {data = chunk, next_offset = #chunk, file_size = size, truncated = true}
            end
            return {data = "", next_offset = 0, file_size = size, truncated = true}
        end
        local chunk = data:sub(offset + 1, offset + max_bytes)
        c.bytes = #chunk
        -- `truncated` here means "capped by max_bytes": contiguous data must still be accepted
        return {data = chunk, next_offset = offset + #chunk, file_size = size, truncated = offset + #chunk < size}
    end
    function D.find(sid, harness, cwd, ext)
        D.finds[#D.finds + 1] = {sid = sid, harness = harness, cwd = cwd, ext = ext}
        return D.found[sid]
    end
    function D.bytes_since(n)
        local b, k = 0, 0
        for i = n + 1, #D.calls do b = b + D.calls[i].bytes; k = k + 1 end
        return b, k
    end
    return D
end

local function check_remote_tail()
    local D = fake_daemon()
    local P = "/remote/home/.claude/projects/-work-proj/R1.jsonl"
    local lines = {}
    for l in CLAUDE:gmatch("[^\n]+") do lines[#lines + 1] = l end
    D.files[P] = table.concat(lines, "\n", 1, 3) .. "\n"
    local r = HT.new_reader("claude", P, {transport = HT.remote_transport(D.tail), poll_bytes = HT.REMOTE_POLL_BYTES, remote = true})
    assert(r:poll() and #r.entries == 1 and r.remote, "remote first poll")
    assert(D.calls[1].offset == 0 and D.calls[1].max == 1, "first poll probes the size with 1 byte")
    assert(D.calls[2].max == HT.REMOTE_POLL_BYTES, "remote polls use the smaller RPC cap")
    local n = #D.calls
    assert(not r:poll(), "no change")
    local b, k = D.bytes_since(n)
    assert(b == 0 and k == 1, "idle poll = one empty RPC, no probe")
    -- partial line: held until its newline arrives
    local l5 = lines[5]
    D.files[P] = D.files[P] .. l5:sub(1, 40)
    assert(not r:poll() and r.partial == l5:sub(1, 40), "remote partial line buffered")
    n = #D.calls
    local add = l5:sub(41) .. "\n" .. lines[6] .. "\n"
    D.files[P] = D.files[P] .. add
    assert(r:poll() and #r.entries == 3 and r.entries[2].role == "thinking", "remote completed line parsed")
    b = D.bytes_since(n)
    assert(b == #add, "O(delta): only appended bytes cross the wire (" .. b .. " vs " .. #add .. ")")
    n = #D.calls
    add = lines[7] .. "\n" .. lines[8] .. "\n"
    D.files[P] = D.files[P] .. add
    r:poll()
    assert(D.bytes_since(n) == #add and r.entries[4].role == "tool" and r.entries[4].done, "tool_result attached over RPC")
    -- truncation, both daemon behaviours
    D.files[P] = lines[3] .. "\n"
    assert(r:poll() and #r.entries == 1 and r.entries[1].role == "user", "remote truncation resets (empty restart)")
    D.files[P] = D.files[P] .. lines[5] .. "\n" .. lines[6] .. "\n"
    r:poll()
    D.restart_on_truncate = true
    D.files[P] = lines[3] .. "\n"
    n = #D.calls
    assert(r:poll() and #r.entries == 1 and r.offset == #lines[3] + 1, "remote truncation resets (daemon restarted at 0)")
    assert(select(2, D.bytes_since(n)) == 1, "restart data reused, no extra round trip")
    D.restart_on_truncate = false
    -- RPC cap: a backlog drains over several polls; "truncated = capped" is not a reset
    local big = {}
    for i = 1, 40 do big[#big + 1] = (lines[3]:gsub("Fix the build please", "prompt " .. i)) end
    local Q = "/remote/big.jsonl"
    D.files[Q] = table.concat(big, "\n") .. "\n"
    local r3 = HT.new_reader("claude", Q, {transport = HT.remote_transport(D.tail), poll_bytes = 700})
    r3:poll()
    assert(not r3:caught_up() and #r3.entries < 40, "capped RPC leaves a backlog")
    for _ = 1, 100 do if r3:caught_up() then break end; r3:poll() end
    assert(r3:caught_up() and #r3.entries == 40 and r3.bytes_read == #D.files[Q], "backlog drained, every byte read once")
    -- backfill window: a huge remote transcript only streams its tail
    local saved = HT.BACKFILL_BYTES
    HT.BACKFILL_BYTES = 600
    n = #D.calls
    local r2 = HT.new_reader("claude", Q, {transport = HT.remote_transport(D.tail)})
    r2:poll()
    HT.BACKFILL_BYTES = saved
    b = D.bytes_since(n)
    assert(b <= 601 and r2.truncated_head and r2.entries[#r2.entries].text == "prompt 40", "remote backfill tail only (" .. b .. " bytes)")
    for _, e in ipairs(r2.entries) do assert(e.text:match("^prompt %d+$"), "no torn first line over RPC") end
    -- missing file / RPC error
    local r4 = HT.new_reader("codex", "/remote/nope.jsonl", {transport = HT.remote_transport(D.tail)})
    assert(not r4:poll() and r4.missing and r4.last_error == "ENOENT", "missing remote file reported")
    local r5 = HT.new_reader("codex", "/x", {transport = HT.remote_transport(function() error("rpc down") end)})
    assert(not r5:poll() and r5.missing and tostring(r5.last_error):find("rpc down", 1, true), "RPC errors are contained")
end

-- Shell-launched agents (template "shell": the user typed `codex` in a shell).
local function check_shell_detection()
    local statuses = {}
    local real_status = side2.spaces.status
    side2.spaces.status = function(sid) return statuses[sid] or {agent_state = "unknown"} end
    local function shell(sid) return {is_split = false, kind = "terminal", session_id = sid,
        keep = {enabled = false, template = "shell", harness = "", cwd = "/work/proj", external_session_id = "", argv = {"bash"}}} end
    local cases = {
        {"Gemini 4 Neon", "agy"}, {"accept-edits · Gemini", "agy"}, {"OpenAI Codex v0.175", "codex"},
        {"GPT-6.2 high", "codex"}, {"Claude Code 2.1", "claude"}, {"Opus 5.5 · thinking", "claude"},
        {"Sonnet 5.5", "claude"},
    }
    for i, c in ipairs(cases) do
        local sid = 900 + i
        statuses[sid] = {agent_state = "working", agent_detail = c[1]}
        assert(HV.harness_of(shell(sid), {alive = true}, statuses[sid]) == c[2], "detail cue '" .. c[1] .. "' -> " .. c[2])
        assert(HV.should_offer(shell(sid), {alive = true}), "shell-launched " .. c[2] .. " offered")
    end
    statuses[920] = {agent_state = "idle", agent_harness = "codex"}
    assert(HV.harness_of(shell(920), nil, statuses[920]) == "codex", "daemon auto-detected agent_harness")
    statuses[921] = {agent_state = "idle", agent_source = "claude-hooks"}
    assert(HV.harness_of(shell(921), nil, statuses[921]) == "claude", "agent_source cue")
    assert(HV.harness_of(shell(922), nil, {}) == nil and not HV.should_offer(shell(922), {alive = true}), "plain shell still not offered")
    -- titles: first word only, so directory-named tabs do not count
    assert(HT.harness_from_title("✳ Claude Code") == "claude" and HT.harness_from_title("codex") == "codex"
        and HT.harness_from_title("agy: fix tests") == "agy", "title cues")
    assert(HT.harness_from_title("side2-codex2") == nil and HT.harness_from_title("~/Repos/claude-notes") == nil, "dir-like titles ignored")
    local real_state = side2.spaces.state
    side2.spaces.state = function() return {active_space_id = 1, spaces = {{id = 1, active_tab_id = 5}},
        tabs = {{id = 5, title = "codex", nodes = {shell(923)}}}} end
    HV.shared.titles_at = nil
    assert(HV.harness_of(shell(923), nil, {}) == "codex", "tab title cue")
    side2.spaces.state = real_state
    HV.shared.titles_at = nil
    side2.spaces.status = real_status
end

-- Remote host: transcript_find + transcript_tail drive the whole view.
local function check_remote_view()
    local D = fake_daemon()
    local real_info, real_status = side2.state.info, side2.spaces.status
    local had_find, had_tail = side2.state.transcript_find, side2.state.transcript_tail
    local statuses = {}
    side2.state.info = function() local i = {}; for k, v in pairs(real_info()) do i[k] = v end; i.host = "steam-machine1"; return i end
    side2.spaces.status = function(sid) return statuses[sid] or {agent_state = "unknown"} end
    local sid = 950
    local node = {is_split = false, kind = "terminal", session_id = sid,
        keep = {enabled = false, template = "shell", harness = "", cwd = "/home/me/proj", external_session_id = "", argv = {"bash"}}}
    statuses[sid] = {agent_state = "idle", agent_detail = "Gemini 4 Neon"}
    side2.state.transcript_find, side2.state.transcript_tail = nil, nil
    assert(HV.is_remote() and not HV.should_offer(node, {alive = true}), "remote without transcript_tail: not offered")
    local msg = HV.notice_text(sid, "agy", nil)
    assert(msg:find("not available on steam%-machine1"), "remote without daemon support explains why: " .. msg)
    side2.state.transcript_find, side2.state.transcript_tail = D.find, D.tail
    assert(HV.should_offer(node, {alive = true}), "remote + transcript_tail: offered")
    -- nothing found yet: waiting notice names the host
    local rs = HV.reader_for(sid, node, {alive = true})
    assert(rs and not rs.reader and #D.finds == 1, "transcript_find queried once")
    local f = D.finds[1]
    assert(f.sid == sid and f.harness == "agy" and f.cwd == "/home/me/proj" and f.ext == "", "find args (sid, harness, cwd, ext)")
    assert(HV.notice_text(sid, "agy", rs):find("Waiting for Antigravity transcript on steam%-machine1"), "remote waiting notice")
    assert(HV.reader_for(sid, node, {alive = true}) == rs and #D.finds == 1, "find throttled between frames")
    -- the daemon finds it: streamed through transcript_tail, never the local disk
    local RP = "/home/me/.gemini/antigravity-cli/brain/abc/.system_generated/logs/transcript.jsonl"
    D.files[RP] = AGY
    D.found[sid] = {path = RP, harness = "agy", external_session_id = "abc"}
    HV.shared.readers[sid] = nil
    rs = HV.reader_for(sid, node, {alive = true})
    assert(rs.reader and rs.reader.remote and rs.how == "find" and rs.ext == "abc", "remote reader via find")
    assert(#rs.reader.entries == 10 and rs.reader.entries[1].text == "Please list the files", "agy transcript streamed from the daemon")
    -- cadence: gentle when idle, faster while working
    assert(HV._interval(rs, sid) == 350, "remote idle poll interval")
    statuses[sid].agent_state = "working"
    assert(HV._interval(rs, sid) == 150, "remote working poll interval")
    HV.shared.seen = {[sid] = {node, {alive = true}}}
    local n = #D.calls
    local delay = HV.poll_all(150)
    assert(delay == 150 and #D.calls == n + 1 and D.calls[#D.calls].offset == #AGY, "poll loop speeds up while working; one O(1) RPC")
    -- appended step streams O(delta)
    local add = [[{"step_index":13,"source":"MODEL","type":"PLANNER_RESPONSE","status":"DONE","created_at":"2026-12-11T03:41:00Z","model":"gemini-4-neon-high","content":"Remote reply."}]] .. "\n"
    D.files[RP] = D.files[RP] .. add
    n = #D.calls
    HV.shared.seen = {[sid] = {node, {alive = true}}}
    HV.poll_all(150)
    assert(D.bytes_since(n) == #add and rs.reader.entries[#rs.reader.entries].text == "Remote reply.", "remote append O(delta)")
    -- idle again: the next tick waits 350 ms and skips a too-early poll
    statuses[sid].agent_state = "idle"
    HV.shared.seen = {[sid] = {node, {alive = true}}}
    n = #D.calls
    assert(HV.poll_all(100) == 350 and #D.calls == n, "not polled before its interval")
    -- shell-launched + undetected: harness comes from transcript_find
    local sid2 = 951
    local node2 = {is_split = false, kind = "terminal", session_id = sid2,
        keep = {enabled = false, template = "shell", harness = "", cwd = "/home/me/other", external_session_id = "", argv = {"bash"}}}
    D.files["/home/me/.codex/sessions/r.jsonl"] = CODEX
    D.found[sid2] = {path = "/home/me/.codex/sessions/r.jsonl", harness = "codex", external_session_id = "019a-c0de"}
    assert(not HV.should_offer(node2, {alive = true}), "no cue yet")
    HV.set_mode(sid2, "chat"); HV.shared.forced[sid2] = true
    rs = HV.reader_for(sid2, node2, {alive = true})
    assert(rs.harness == "codex" and rs.reader and rs.reader.remote and #rs.reader.entries == 8, "find with empty harness detects codex")
    assert(D.finds[#D.finds].harness == "", "queried with harness ''")
    assert(HV.should_offer(node2, {alive = true}), "found harness is remembered")
    HV.set_mode(sid2, "raw"); HV.shared.forced[sid2] = nil
    -- local host: an unreadable local path falls back to transcript_tail
    side2.state.info = real_info
    local sid3 = 952
    HV.set_override(sid3, nil)
    D.files["/root-only/t.jsonl"] = CLAUDE
    D.found[sid3] = {path = "/root-only/t.jsonl", harness = "claude", external_session_id = "S1"}
    local node3 = {is_split = false, kind = "terminal", session_id = sid3,
        keep = {enabled = true, template = "claude", harness = "claude", cwd = tmp .. "/none", external_session_id = "", argv = {"claude"}}}
    local saved_home = HV.shared.home
    HV.shared.home = tmp .. "/emptyhome"
    rs = HV.reader_for(sid3, node3, {alive = true})
    HV.shared.home = saved_home
    assert(rs.reader and rs.reader.remote and #rs.reader.entries == 7, "local miss -> find -> tail fallback")
    for _, k in ipairs({sid, sid2, sid3}) do HV.shared.readers[k] = nil; HV.shared.found[k] = nil end
    HV.shared.seen = {}
    side2.state.transcript_find, side2.state.transcript_tail = had_find, had_tail
    side2.spaces.status = real_status
end

---------------------------------------------------------------------------
-- view fixture (long enough to scroll) + staged UI checks
---------------------------------------------------------------------------
local VIEW_PATH = tmp .. "/view.jsonl"
local function claude_line(kind, i)
    if kind == "user" then
        return ('{"parentUuid":null,"isSidechain":false,"type":"user","message":{"role":"user","content":"Question number %d about the parser"},"uuid":"vu%d","cwd":"/work/proj","sessionId":"V1"}'):format(i, i)
    elseif kind == "text" then
        return ('{"parentUuid":"vu%d","isSidechain":false,"message":{"model":"claude-opus-5-5","id":"vm%d","role":"assistant","content":[{"type":"text","text":"Answer %d: the parser reads only appended bytes, so even very large transcripts stay smooth while the agent keeps working in the background."}],"stop_reason":"end_turn"},"type":"assistant","uuid":"va%d","sessionId":"V1"}'):format(i, i, i, i)
    elseif kind == "tool" then
        return ('{"parentUuid":"vu%d","isSidechain":false,"message":{"model":"claude-opus-5-5","id":"vt%d","role":"assistant","content":[{"type":"tool_use","id":"vtool_%d","name":"Bash","input":{"command":"grep -n parser src/%d.lua"}}],"stop_reason":"tool_use"},"type":"assistant","uuid":"vt%d","sessionId":"V1"}'):format(i, i, i, i, i)
    elseif kind == "result" then
        return ('{"parentUuid":"vt%d","isSidechain":false,"type":"user","message":{"role":"user","content":[{"tool_use_id":"vtool_%d","type":"tool_result","content":"src/%d.lua:1: local parser = {}"}]},"uuid":"vr%d","sessionId":"V1"}'):format(i, i, i, i)
    end
end
local view_lines = {}
for i = 1, 12 do
    for _, k in ipairs({"user", "tool", "result", "text"}) do view_lines[#view_lines + 1] = claude_line(k, i) end
end
write_file(VIEW_PATH, table.concat(view_lines, "\n") .. "\n")

local SID, SID2
local sent = {}
local function node_for(sid)
    return {is_split = false, kind = "terminal", session_id = sid,
        keep = {enabled = true, harness = "claude", cwd = tmp .. "/no-project", external_session_id = "", argv = {"claude"}}}
end

local app = {}
local LEAF = {x = 20, y = 10, w = 760, h = 420}
local queue = {}
local function inject(evs)
    for _, ev in ipairs(evs) do queue[#queue + 1] = ev end
    if not STUB then
        side2.system.after(1, function()
            local q = queue; queue = {}
            for _, ev in ipairs(q) do app.on_event(app._s, ev) end
        end)
    end
end
local function click(r)
    local x, y = math.floor(r.x + r.w / 2), math.floor(r.y + r.h / 2)
    return {{kind = "move", window = app._win, x = x, y = y}, {kind = "down", window = app._win, x = x, y = y, button = 1, clicks = 1},
        {kind = "up", window = app._win, x = x, y = y, button = 1, clicks = 1}}
end
local function key(k, mods)
    local ev = {kind = "key", window = app._win, key = k}
    for m in (mods or ""):gmatch("%a+") do ev[m] = true end
    return ev
end
local function text(s) return {kind = "text", window = app._win, key = s} end

local function view_state() return ui.state("harness_view_" .. tostring(SID)) end

-- A second, small transcript exercises the real layout and click handlers.
-- Keep filesystem lookup and tab updates observable without opening a real file.
local function check_chat_cards()
    local sid, st = 9898, {}
    local entries, _, reader = HT.parse_text("claude", [=[
{"type":"assistant","message":{"content":[{"type":"thinking","thinking":"Fixture progress\nSecond line"},{"type":"text","text":"See [notes](file:///work/My%20Notes.md#L10-L20) and `client/panes.cpp:120:3`."},{"type":"tool_use","name":"Edit","id":"edit1","input":{"file_path":"src/main.c","old_string":"before","new_string":"after"}}]}}
{"type":"user","message":{"content":[{"type":"tool_result","tool_use_id":"edit1","content":"updated"}]}}
]=])
    local think, tool = entries[1], entries[3]
    assert(tool.target == "src/main.c" and tool.diff == "@@\n-before\n+after")
    local agy = HT.parse_text("agy", '{"type":"REASONING","summary":"Fixture status"}')
    assert(agy[1].role == "thinking" and agy[1].text == "Fixture status")
    local displayed, refs = HV.file_links("See [notes](file:///work/My%20Notes.md#L10-L20) and `client/panes.cpp:120:3`.")
    assert(displayed == "See notes and client/panes.cpp:120:3.")
    assert(#refs == 2 and refs[1].path == "/work/My Notes.md" and refs[1].line == 10)
    assert(refs[2].path == "client/panes.cpp" and refs[2].line == 120 and refs[2].col == 3)
    assert(displayed:sub(refs[1].first, refs[1].last) == "notes")

    local args = {steps = {}, deep = {a = {b = {c = {d = {e = "deep-value"}}}}}}
    for i = 1, 60 do args.steps[i] = "step-" .. i end
    local long = HT.new_reader("claude"):_tool("fixture", args, "long")
    assert(long.input:find("deep-value", 1, true) and long.input:find("step-60", 1, true),
        "expanded input retains all arguments")
    local old_hit, old_reader, old_info = ui.hit, HV.reader_for, side2.state.info
    local old_file, old_jump, old_search = side2.editor.is_file, side2.editor.jump, side2.state.search
    local old_spaces, old_update = side2.spaces.state, side2.spaces.tab_update
    local host, action, jumped, layout = "local"
    local tab = {id=913, space_id=914, active_leaf=1, nodes={{kind="terminal", session_id=sid}}}
    side2.spaces.state = function()
        return {active_space_id=914, spaces={{id=914, active_tab_id=913}}, tabs={tab}}
    end
    side2.spaces.tab_update = function(_, v) layout = v end
    side2.state.info = function() return {host=host, focus="terminal", session=sid} end
    side2.editor.is_file = function(path) assert(host == "local"); return path == "/work/src/main.c" end
    side2.editor.jump = function(path, line, col) jumped = {path, line, col}; return 31 end
    side2.state.search = function(kind, name, dir)
        assert(host == "peer" and kind == "files" and name == "My Notes.md" and dir == "/work")
        return {{label="other/My Notes.md", path="/wrong"}, {label=name, path="/work/My Notes.md"}}
    end
    HV.reader_for = function() return {reader=reader, harness="claude", cwd="/work"} end
    ui.hit = function(id, ...)
        local hit = old_hit(id, ...)
        if id == action then hit.clicked = true; action = nil end
        return hit
    end
    local function draw(click_id)
        action = click_id
        HV.draw(st, side2.draw, LEAF, sid, node_for(sid), {alive=true}, side2.state.info())
        assert(not action, "click target must be visible: " .. tostring(action))
    end
    HV.set_mode(sid, "chat")
    draw()
    assert(not st.expanded[think.uid] and not st.expanded[tool.uid], "thinking and edit start collapsed")
    draw("think_" .. think.uid); draw()
    assert(st.expanded[think.uid], "thinking header opens")
    draw("think_" .. think.uid)
    draw("target_" .. tool.uid)
    assert(jumped[1] == "/work/src/main.c" and jumped[2] == 1 and not st.expanded[tool.uid])
    assert(layout.nodes[layout.active_leaf].buffer_id == 31 and layout.nodes[2].session_id == sid,
        "file target opens beside chat")
    local header_y = st.hit_rects["tool_" .. tool.uid].y
    draw("tool_" .. tool.uid); draw()
    assert(st.hit_rects["tool_" .. tool.uid].y == header_y, "opening a diff keeps its header in place")
    local tints = {}
    for _, op in ipairs(st.cache.items[tool.uid].ops) do
        if op.k == "tint" then tints[#tints+1] = op.c end
    end
    assert(table.concat(tints,",") == "accent,exited,running", "hunk, removal and addition colors")
    draw("tool_" .. tool.uid); draw()
    assert(not st.expanded[tool.uid])
    HV.on_event(st, text("draft"))
    HV.on_event(st, key("J", "ctrl"))
    HV.on_event(st, text("two\nthree\nfour\nfive\nsix\nseven"))
    draw()
    local _, lh = side2.draw.measure_text("M")
    assert(st.comp.text == "draft\ntwo\nthree\nfour\nfive\nsix\nseven" and st.comp_r.h == 6*lh+18,
        "Ctrl+J and six visible composer rows")
    HV.set_mode(sid, "raw"); HV.set_mode(sid, "chat")
    local draft = st.comp.text
    st = {}; draw()
    assert(st.comp.text == draft and st.comp.cursor == #draft, "remounted session keeps draft and caret")
    host = "peer"; draw()
    assert(st.comp.text == "", "same numeric PTY on another host has its own draft")
    local link
    for _, op in ipairs(st.cache.items[entries[2].uid].ops) do
        if op.ref and op.ref.line == 10 then link = op.id end
    end
    tab.nodes = {{kind="terminal", session_id=sid}, {kind="editor", buffer_id=30}}
    draw(assert(link))
    assert(jumped[1] == "/work/My Notes.md" and jumped[2] == 10 and layout.active_leaf == 2
        and #layout.nodes == 2, "remote lookup and reuse of existing editor")
    host = "local"; draw()
    assert(st.comp.text == draft, "switch back restores the local draft")

    -- Rich markdown draw ops check (inline bold/italic/code/strike/url, quote, hr, table, syntax-colored code block)
    local md_entries, _, md_reader = HT.parse_text("claude", [=[
{"type":"assistant","message":{"content":[{"type":"text","text":"# Heading\n\nUse **bold**, *italic*, `inline_fn`, ~~gone~~, and [site](https://example.com).\n\n> Quoted line\n\n---\n\n- [x] Done\n  - Sub\n\n| Key | Value |\n| --- | ---: |\n| `a` | **1** |\n| b | 2 |\n\n```lua\n-- comment\nlocal x = \"hi\"\nreturn 42\n```"}]}}
]=])
    HV.reader_for = function() return {reader = md_reader, harness = "claude", cwd = "/work"} end
    st = {}
    draw()
    local md_ops = st.cache.items[md_entries[1].uid].ops
    local seen_bold, seen_code_pill, seen_url, seen_quote, seen_hdr, seen_kw, seen_str, seen_num, seen_comment, seen_stripe =
        false, false, false, false, false, false, false, false, false, false
    for _, op in ipairs(md_ops) do
        if op.k == "text" and op.bold and op.s == "bold" then seen_bold = true end
        if op.k == "rect" and op.c == "code_bg" then seen_code_pill = true end
        if op.k == "url_link" and op.url == "https://example.com" then seen_url = true end
        if op.k == "rect" and op.c == "quote_bg" then seen_quote = true end
        if op.k == "rect" and op.c == "code_hdr" then seen_hdr = true end
        if op.k == "mono" and op.c == "code_kw" and op.s == "local" then seen_kw = true end
        if op.k == "mono" and op.c == "code_str" then seen_str = true end
        if op.k == "mono" and op.c == "code_num" and op.s == "42" then seen_num = true end
        if op.k == "mono" and op.c == "code_comment" then seen_comment = true end
        if op.k == "rect" and op.c == "table_stripe" then seen_stripe = true end
    end
    assert(seen_bold and seen_code_pill and seen_url and seen_quote and seen_hdr
        and seen_kw and seen_str and seen_num and seen_comment and seen_stripe,
        "rich markdown draw ops emitted cleanly")
    HV.shared.seen[sid] = nil
    ui.hit, HV.reader_for, side2.state.info = old_hit, old_reader, old_info
    side2.editor.is_file, side2.editor.jump, side2.state.search = old_file, old_jump, old_search
    side2.spaces.state, side2.spaces.tab_update = old_spaces, old_update
end

-- Step the delay manually to catch interleaving and host changes between writes.
local function check_submit_queue()
    local old_info, old_send, old_after = side2.state.info, side2.terminal.send, ui.after
    local host, writes, timers = "local", {}, {}
    side2.state.info = function() return {host = host} end
    side2.terminal.send = function(sid, data)
        writes[#writes + 1] = host .. "/" .. sid .. "/" .. data
    end
    ui.after = function(ms, fn) assert(ms == 60); timers[#timers + 1] = fn end
    local function tick() table.remove(timers, 1)() end
    assert(HV.submit(901, "one") and HV.submit(901, "two"))
    assert(#writes == 1 and #timers == 1)
    assert(HV.submit(902, "other"))
    tick()
    assert(table.concat(writes, "|") == "local/901/one|local/902/other|local/901/\r|local/901/two")
    tick()
    tick()
    assert(writes[5] == "local/902/\r" and writes[6] == "local/901/\r")
    assert(HV.submit(901, "local draft") and HV.submit(901, "queued"))
    host = "peer"
    assert(HV.submit(901, "peer draft"))
    tick()
    assert(#writes == 8 and writes[8] == "peer/901/peer draft", "wrong host must not get Enter or queued text")
    tick()
    assert(writes[9] == "peer/901/\r" and #timers == 0)
    host = "local"
    assert(HV.submit(901, "fresh"))
    tick()
    assert(writes[10] == "local/901/fresh" and writes[11] == "local/901/\r")
    side2.state.info, side2.terminal.send, ui.after = old_info, old_send, old_after
end

local stages
local stage, wait = 1, 0
local done = false

app.init = function(s)
    app._s = s
    if STUB then
        SID = 7
    else
        SID = side2.state.terminal_create(tmp, {"/bin/sh", "-c", "read answer"})
    end
    -- record PTY writes instead of typing into the agent
    side2.terminal.send = function(sid, data) sent[#sent + 1] = {sid = sid, data = data} end
    side2.spaces.send = nil
    check_submit_queue()
    side2.editor.clipboard_get = function() return "pasted text" end
    HV.register(s)
    HV.set_override(SID, VIEW_PATH)
    HV.set_mode(SID, "raw")
end

app.draw = function(s, w, h, id)
    app._win = id
    side2.draw.rect(0, 0, w, h, 0x101418ff)
    local sid = app.leaf_sid or SID
    local node = app.leaf_node or node_for(SID)
    local summary = {id = sid, alive = true}
    local info = side2.state.info()
    if HV.is_active(sid, node, summary) then
        HV.draw_leaf(s, side2.draw, LEAF, sid, node, summary, info)
    else
        side2.draw.terminal(sid, LEAF.x, LEAF.y, LEAF.w, LEAF.h)
        HV.draw_leaf(s, side2.draw, LEAF, sid, node, summary, info) -- pill on top of the PTY
    end
    if done then return end
    wait = wait + 1
    local st = stages[stage]
    if st and st() then stage = stage + 1; wait = 0 end
    assert(wait < 30, "stage " .. stage .. " timed out")
    if not stages[stage] then
        done = true
        print(("harness_view parsing (claude/codex/agy), O(delta) tailing (local + remote transcript_tail), resolution, shell-launched detection, chat view, tool cards, scrolling, composer, toggle + non-silent Alt+V notices and Behavior settings verified (%s)")
            :format(STUB and "luajit stub backend" or "desktop client"))
    end
end

app.on_event = function(s, ev) return false end

local function check_images_and_timestamps()
    -- 1. Claude base64 image + text combined, image-only, empty-image fallback, flat data, tool_result image, timestamps
    local claude_img = table.concat({
        [[{"type":"user","timestamp":"2026-12-10T04:12:04.137Z","message":{"role":"user","content":[{"type":"image","source":{"type":"base64","media_type":"image/png","data":"iVBORw0KGgoAAAANSUhEUg=="}},{"type":"text","text":"Check this screenshot"}]}}]],
        [[{"type":"user","timestamp":"2026-12-10T04:13:00Z","message":{"role":"user","content":[{"type":"image","source":{"type":"base64","media_type":"image/png","data":"iVBORw0KGgoAAAANSUhEUg=="}}]}}]],
        [[{"type":"user","message":{"role":"user","content":[{"type":"image"}]}}]],
        [[{"type":"assistant","timestamp":"2026-12-10T04:14:22Z","message":{"role":"assistant","content":[{"type":"image","data":"UklGRg==","media_type":"image/webp"},{"type":"tool_use","id":"ti1","name":"Shot","input":{}}]}}]],
        [[{"type":"user","message":{"role":"user","content":[{"type":"tool_result","tool_use_id":"ti1","content":[{"type":"text","text":"Captured"},{"type":"image","source":{"type":"base64","media_type":"image/jpeg","data":"/9j/4AAQ"}}]}]}}]],
    }, "\n") .. "\n"
    local ce = HT.parse_text("claude", claude_img)
    assert(#ce == 5, "claude image entries: " .. #ce)
    assert(ce[1].role == "user" and ce[1].text == "Check this screenshot" and ce[1].timestamp == "04:12", "claude user text + timestamp")
    assert(ce[1].images and #ce[1].images == 1 and ce[1].images[1].kind == "base64"
        and ce[1].images[1].media_type == "image/png" and ce[1].images[1].data == "iVBORw0KGgoAAAANSUhEUg==", "claude base64 attachment")
    assert(ce[2].role == "user" and ce[2].text == "" and ce[2].timestamp == "04:13"
        and ce[2].images and #ce[2].images == 1 and ce[2].images[1].key == ce[1].images[1].key, "image-only user entry has clean text and stable key")
    assert(ce[3].role == "user" and ce[3].text == "[image]" and ce[3].images == nil, "placeholder image block keeps [image] fallback")
    assert(ce[4].role == "assistant" and ce[4].timestamp == "04:14" and ce[4].images and ce[4].images[1].media_type == "image/webp", "flat image block")
    assert(ce[5].role == "tool" and ce[5].output == "Captured" and ce[5].images and ce[5].images[1].media_type == "image/jpeg", "tool_result image attached")

    -- 2. Codex / OpenAI input_image + image_url (string and object) + timestamps
    local codex_img = table.concat({
        [[{"timestamp":"2026-12-10T09:05:11.000Z","type":"response_item","payload":{"type":"message","role":"user","content":[{"type":"input_text","text":"Inspect UI"},{"type":"input_image","image_url":"data:image/jpeg;base64,/9j/4AAQSkZJRg=="}]}}]],
        [[{"timestamp":"2026-12-10T09:06:00.000Z","type":"response_item","payload":{"type":"message","role":"assistant","content":[{"type":"image_url","image_url":{"url":"data:image/png;base64,iVBORw0KGgo="}}]}}]],
    }, "\n") .. "\n"
    local xe = HT.parse_text("codex", codex_img)
    assert(#xe == 2, "codex image entries")
    assert(xe[1].text == "Inspect UI" and xe[1].timestamp == "09:05"
        and xe[1].images and xe[1].images[1].kind == "base64" and xe[1].images[1].media_type == "image/jpeg", "codex input_image")
    assert(xe[2].role == "assistant" and xe[2].text == "" and xe[2].timestamp == "09:06"
        and xe[2].images and xe[2].images[1].media_type == "image/png", "codex image_url object")

    -- 3. Antigravity timestamp extraction
    local ae = HT.parse_text("agy", AGY)
    assert(ae[1].timestamp == "04:06", "agy created_at timestamp: " .. tostring(ae[1].timestamp))

    -- 4. Markdown image link extraction + inline md_blocks placement + http/non-image/code safety
    local md = table.concat({
        "Intro paragraph",
        "![Architecture](file:///work/my%20shots/arch.PNG)",
        "![Relative](./assets/ui.webp)",
        "![Plain](shots/demo.jpeg)",
        "![Remote](https://example.com/evil.png)",
        "![NotImage](./notes.md)",
        "`![InlineCode](/tmp/ignored.png)`",
        "```md",
        "![Fenced](/tmp/fenced.png)",
        "```",
        "Outro paragraph",
    }, "\n")
    local imgs = HT.extract_markdown_images(md)
    assert(#imgs == 3, "only 3 local image links extracted (http/non-image/code ignored): " .. #imgs)
    assert(imgs[1].kind == "path" and imgs[1].path == "/work/my shots/arch.PNG" and imgs[1].alt == "Architecture" and imgs[1].media_type == "image/png", "file:// decoded + case-insensitive PNG")
    assert(imgs[2].path == "./assets/ui.webp" and imgs[2].media_type == "image/webp", "relative webp")
    assert(imgs[3].path == "shots/demo.jpeg" and imgs[3].media_type == "image/jpeg", "plain jpeg")

    local blocks = HV._md_blocks("First para\n\n![Shot](/tmp/shot.png)\n\nSecond para")
    assert(blocks[1].kind == "para" and blocks[1].text == "First para", "para before image")
    assert(blocks[2].kind == "gap" and blocks[3].kind == "image" and blocks[3].img.path == "/tmp/shot.png" and blocks[3].img.alt == "Shot", "inline image block in place")
    assert(blocks[4].kind == "gap" and blocks[5].kind == "para" and blocks[5].text == "Second para", "para after image")

    -- Remote HTTP markdown image renders as a safe URL link badge, never an image block
    local rblocks = HV._md_blocks("![Logo](https://example.com/logo.png)")
    assert(#rblocks == 1 and rblocks[1].kind == "para", "remote http image stays para")
    local rplain, _, rspans = HV._parse_inline("![Logo](https://example.com/logo.png)")
    assert(rplain == "[image: Logo]" and rspans[1] and rspans[1].url == "https://example.com/logo.png", "remote http image becomes URL link badge: " .. rplain)
end

local function check_inline_images_and_lightbox()
    local d = side2.draw
    local S = side2._settings or {}
    side2._settings = S
    local saved_s = {}
    for k, v in pairs(S) do saved_s[k] = v end

    local old_hit, old_reader, old_info = ui.hit, HV.reader_for, side2.state.info
    local old_load_file, old_load_b64, old_load_bytes = d.image_load_file, d.image_load_base64, d.image_load_bytes
    local old_img_info, old_image, old_raf = d.image_info, d.image, d.request_animation_frame
    local old_ui_raf, old_fetch = ui.request_animation_frame, side2.state.image_fetch
    local old_clip_set = side2.clipboard and side2.clipboard.set
    local copied_clip
    if side2.clipboard then
        side2.clipboard.set = function(s) copied_clip = s end
    end

    local host = "local"
    local action
    local calls = {file = 0, b64 = 0, bytes = 0, fetch = 0, draw = {}, raf = 0}
    local next_tex = 100
    d.image_load_file = function(path)
        calls.file = calls.file + 1
        if path:find("broken", 1, true) then return {ok = false, err = "ENOENT"} end
        next_tex = next_tex + 1
        return {ok = true, id = next_tex, w = 1600, h = 1200}
    end
    d.image_load_base64 = function(key, b64)
        calls.b64 = calls.b64 + 1
        next_tex = next_tex + 1
        return {ok = true, id = next_tex, w = 800, h = 400}
    end
    d.image_load_bytes = function(key, bytes)
        calls.bytes = calls.bytes + 1
        next_tex = next_tex + 1
        return {ok = true, id = next_tex, w = 640, h = 480}
    end
    d.image_info = nil
    d.image = function(id, x, y, w, h, r)
        calls.draw[#calls.draw + 1] = {id = id, x = x, y = y, w = w, h = h, r = r}
    end
    local function bump_raf() calls.raf = calls.raf + 1 end
    d.request_animation_frame = bump_raf
    ui.request_animation_frame = bump_raf
    side2.state.image_fetch = function(path, cwd)
        calls.fetch = calls.fetch + 1
        return {path = "/remote/work/" .. path, mime_type = "image/png", bytes = "PNGDATA", mtime_ms = 1234}
    end
    side2.state.info = function() return {host = host, focus = "terminal", session = 9901} end
    ui.hit = function(id, ...)
        local hit = old_hit(id, ...)
        if id == action then hit.clicked = true; action = nil end
        return hit
    end

    local sid = 9901
    HV.set_mode(sid, "chat")
    HV.shared.lightbox = nil
    HV.clear_image_cache()

    local entries, _, reader = HT.parse_text("claude", table.concat({
        [[{"type":"user","message":{"role":"user","content":[{"type":"image","source":{"type":"base64","media_type":"image/png","data":"iVBORw0KGgo="}},{"type":"text","text":"Look"}]}}]],
        [[{"type":"assistant","message":{"role":"assistant","content":[{"type":"text","text":"Before\n\n![Shot](./shots/frame.png)\n\n![Missing](/tmp/broken.png)\n\nAfter"}]}}]],
    }, "\n") .. "\n")
    HV.reader_for = function() return {reader = reader, harness = "claude", cwd = "/work"} end

    local st = {}
    local function draw(click_id)
        calls.draw = {}
        action = click_id
        HV.draw(st, d, {x = 0, y = 0, w = 800, h = 700}, sid, node_for(sid), {alive = true}, side2.state.info())
        assert(not action, "expected hit target: " .. tostring(action))
    end

    -- Frame 1: decode budget = 2 (decodes base64 + frame.png; broken.png deferred -> raf requested)
    S.chat_inline_images = true
    S.chat_image_paths = "all"
    S.chat_image_max_height = 200
    draw()
    assert(calls.b64 == 1 and calls.file == 1 and calls.raf >= 1, "per-frame decode budget caps at 2 and schedules RAF")
    -- Frame 2: decodes the 3rd (broken.png) which fails and caches error
    local raf_before = calls.raf
    draw()
    assert(calls.b64 == 1 and calls.file == 2, "frame 2 decodes remaining image once")
    -- Verify aspect ratio clamped to chat_image_max_height = 200 (1600x1200 -> 267x200)
    local found_4_3 = false
    for _, dr in ipairs(calls.draw) do
        if dr.h == 200 and math.abs(dr.w - 267) <= 1 then found_4_3 = true end
    end
    assert(found_4_3, "1600x1200 image aspect-fit to max_height=200")
    -- Frame 3: everything cached (including failed broken.png) -> 0 new loads!
    draw()
    assert(calls.b64 == 1 and calls.file == 2, "cached ok & failed images are never re-fetched/re-decoded")

    -- Click-to-lightbox: open on inline image click, copy path, Escape closes, outside click closes
    local img_hit_id
    for id in pairs(st.hit_rects) do
        if id:match("^img_" .. entries[2].uid .. "_") then img_hit_id = id; break end
    end
    assert(img_hit_id, "inline image hit rect registered")
    draw(img_hit_id)
    assert(HV.shared.lightbox and HV.shared.lightbox.w == 1600 and HV.shared.lightbox.h == 1200
        and HV.shared.lightbox.path == "/work/shots/frame.png" and HV.shared.lightbox.title == "Shot", "click opens lightbox")
    draw() -- draws lightbox overlay
    local saw_large = false
    for _, dr in ipairs(calls.draw) do
        if dr.id == HV.shared.lightbox.id and dr.h > 200 then saw_large = true end
    end
    assert(saw_large, "lightbox draws aspect-fit large image")
    assert(st.lightbox_card_r and st.lightbox_close_r and st.lightbox_copy_r, "lightbox card, close, and copy rects set")
    copied_clip = nil
    draw("hv_lb_copy")
    if side2.clipboard then
        assert(copied_clip == "/work/shots/frame.png", "lightbox Copy Path copies resolved path")
    end
    assert(HV.on_event(st, key("Escape")) == true and HV.shared.lightbox == nil, "Escape closes lightbox")
    -- Re-open and close via close button
    draw(img_hit_id)
    assert(HV.shared.lightbox ~= nil, "lightbox re-opened")
    draw("hv_lb_close")
    assert(HV.shared.lightbox == nil, "close button closes lightbox")
    -- Re-open and close via clicking outside modal card
    draw(img_hit_id); draw()
    assert(HV.shared.lightbox ~= nil, "lightbox re-opened for outside click")
    assert(HV.on_event(st, {kind = "down", button = 1, x = 2, y = 2}) == true and HV.shared.lightbox == nil, "clicking outside card closes lightbox")

    -- Policy: chat_inline_images = false -> 0 loads, 0 d.image draws
    HV.clear_image_cache()
    calls.file, calls.b64, calls.bytes, calls.fetch = 0, 0, 0, 0
    S.chat_inline_images = false
    draw()
    assert(calls.b64 == 0 and calls.file == 0 and #calls.draw == 0, "chat_inline_images=false disables all image loads & draws")

    -- Policy: chat_image_paths = "off" -> base64 loads, path does NOT
    HV.clear_image_cache()
    calls.file, calls.b64, calls.bytes, calls.fetch = 0, 0, 0, 0
    S.chat_inline_images = true
    S.chat_image_paths = "off"
    draw()
    assert(calls.b64 == 1 and calls.file == 0 and calls.fetch == 0, "chat_image_paths=off allows base64 only")

    -- Policy: chat_image_paths = "local" on remote host -> does NOT call image_fetch
    HV.clear_image_cache()
    calls.file, calls.b64, calls.bytes, calls.fetch = 0, 0, 0, 0
    host = "peer"
    S.chat_image_paths = "local"
    draw()
    assert(calls.b64 == 1 and calls.fetch == 0 and calls.bytes == 0, "chat_image_paths=local skips remote image_fetch")

    -- Policy: chat_image_paths = "all" on remote host -> calls image_fetch + image_load_bytes!
    HV.clear_image_cache()
    calls.file, calls.b64, calls.bytes, calls.fetch = 0, 0, 0, 0
    S.chat_image_paths = "all"
    draw()
    assert(calls.b64 == 1 and calls.fetch == 1 and calls.bytes == 1, "chat_image_paths=all fetches remote image via image_fetch + image_load_bytes")

    -- Restore everything cleanly
    HV.shared.lightbox = nil
    HV.shared.seen[sid] = nil
    HV.clear_image_cache()
    for k in pairs(S) do S[k] = nil end
    for k, v in pairs(saved_s) do S[k] = v end
    ui.hit, HV.reader_for, side2.state.info = old_hit, old_reader, old_info
    d.image_load_file, d.image_load_base64, d.image_load_bytes = old_load_file, old_load_b64, old_load_bytes
    d.image_info, d.image, d.request_animation_frame = old_img_info, old_image, old_raf
    ui.request_animation_frame, side2.state.image_fetch = old_ui_raf, old_fetch
    if side2.clipboard then side2.clipboard.set = old_clip_set end
end

local function check_chat_settings_and_font()
    local d = side2.draw
    local S = side2._settings or {}
    side2._settings = S
    local saved_s = {}
    for k, v in pairs(S) do saved_s[k] = v end

    local old_hit, old_reader, old_info = ui.hit, HV.reader_for, side2.state.info
    local old_chat_text, old_measure_chat = d.chat_text, d.measure_chat

    local sid = 9902
    local action
    local chat_text_calls = {}
    local chat_lh = 16
    d.chat_text = function(x, y, s, c, bold, italic)
        chat_text_calls[#chat_text_calls + 1] = {s = tostring(s), bold = bold, italic = italic}
        return #tostring(s) * 7
    end
    d.measure_chat = function(s)
        local _, n = tostring(s):gsub("[^\128-\191]", "")
        return n * (chat_lh == 16 and 7 or 10), chat_lh
    end
    side2.state.info = function() return {host = "local", focus = "terminal", session = sid} end
    ui.hit = function(id, ...)
        local hit = old_hit(id, ...)
        if id == action then hit.clicked = true; action = nil end
        return hit
    end

    local long_code_lines = {}
    for i = 1, 40 do long_code_lines[i] = ("local v%d = %d"):format(i, i) end
    local code_block = "```lua\\n" .. table.concat(long_code_lines, "\\n") .. "\\n```"
    local entries, _, reader = HT.parse_text("claude", table.concat({
        [[{"type":"user","timestamp":"2026-12-10T11:22:00Z","message":{"role":"user","content":"Hello agent"}}]],
        [[{"type":"assistant","timestamp":"2026-12-10T11:23:00Z","message":{"role":"assistant","content":[{"type":"thinking","thinking":"Deep thought\nLine 2"},{"type":"tool_use","id":"tc1","name":"Bash","input":{"command":"echo hi"}},{"type":"text","text":"Reply with *italic* text.\n\n]] .. code_block .. [["}]}}]],
        [[{"type":"user","message":{"role":"user","content":[{"type":"tool_result","tool_use_id":"tc1","content":"hi"}]}}]],
    }, "\n") .. "\n")
    local user_e, think_e, tool_e, asst_e = entries[1], entries[2], entries[3], entries[4]
    HV.reader_for = function() return {reader = reader, harness = "claude", cwd = "/work"} end
    HV.set_mode(sid, "chat")

    local st = {}
    local function draw(rect, click_id)
        chat_text_calls = {}
        action = click_id
        HV.draw(st, d, rect or {x = 0, y = 0, w = 800, h = 900}, sid, node_for(sid), {alive = true}, side2.state.info())
        assert(not action, "expected hit target: " .. tostring(action))
    end

    -- 1. Independent chat font (d.chat_text / d.measure_chat) + italic pass-through
    draw()
    local saw_reply, saw_italic = false, false
    for _, call in ipairs(chat_text_calls) do
        if call.s:find("Reply", 1, true) then saw_reply = true end
        if call.s == "italic" and call.italic then saw_italic = true end
    end
    assert(saw_reply and saw_italic, "d.chat_text used for chat prose with italic flag")
    local h_small_font = st.content_h
    chat_lh = 24
    draw()
    assert(st.content_h > h_small_font + 60, "larger chat font immediately updates chat layout height")
    chat_lh = 16

    -- 2. chat_density: compact < comfortable < spacious
    S.chat_density = "compact"; draw(); local h_compact = st.content_h
    S.chat_density = "comfortable"; draw(); local h_comfort = st.content_h
    S.chat_density = "spacious"; draw(); local h_spacious = st.content_h
    assert(h_compact < h_comfort and h_comfort < h_spacious,
        ("chat_density scales spacing (%d < %d < %d)"):format(h_compact, h_comfort, h_spacious))
    S.chat_density = "comfortable"

    -- 3. chat_max_width: narrow (680), medium (860), wide (1120), full
    local wide = {x = 0, y = 0, w = 1400, h = 900}
    S.chat_max_width = "narrow"; draw(wide)
    assert(st.content_w == 680 and st.content_x > 300, "narrow=680 centered: " .. tostring(st.content_w) .. "@" .. tostring(st.content_x))
    S.chat_max_width = "medium"; draw(wide)
    assert(st.content_w == 860, "medium=860")
    S.chat_max_width = "wide"; draw(wide)
    assert(st.content_w == 1120, "wide=1120")
    S.chat_max_width = "full"; draw(wide)
    assert(st.content_w > 1300, "full uses pane width: " .. tostring(st.content_w))
    S.chat_max_width = "medium"

    -- 4. chat_style: bubbles, cards, flat
    S.chat_style = "bubbles"; draw()
    local bub_ops = st.cache.items[user_e.uid].ops
    assert(bub_ops[1].k == "border" and bub_ops[1].bg == "active_bg", "bubbles style user bubble")
    S.chat_style = "cards"; draw()
    local card_u_ops = st.cache.items[user_e.uid].ops
    local card_a_ops = st.cache.items[asst_e.uid].ops
    assert(card_u_ops[1].k == "border" and card_u_ops[1].bg == "panel_bg"
        and card_a_ops[1].k == "border" and card_a_ops[1].bg == "panel_bg", "cards style borders")
    S.chat_style = "flat"; draw()
    local flat_u_ops = st.cache.items[user_e.uid].ops
    local flat_a_ops = st.cache.items[asst_e.uid].ops
    assert(flat_u_ops[1].k == "rect" and flat_u_ops[1].w == 3 and flat_a_ops[1].k == "rect" and flat_a_ops[1].w == 2, "flat style accent bars without fill boxes")
    S.chat_style = "bubbles"

    -- 5. chat_show_timestamps
    S.chat_show_timestamps = false; draw()
    local saw_ts = false
    for _, call in ipairs(chat_text_calls) do if call.s == "11:22" or call.s == "11:23" then saw_ts = true end end
    assert(not saw_ts, "timestamps hidden when chat_show_timestamps=false")
    S.chat_show_timestamps = true; draw()
    local saw_u_ts, saw_a_ts = false, false
    for _, call in ipairs(chat_text_calls) do
        if call.s == "11:22" then saw_u_ts = true end
        if call.s == "11:23" then saw_a_ts = true end
    end
    assert(saw_u_ts and saw_a_ts, "timestamps shown on user and agent headers when enabled")
    S.chat_show_timestamps = false

    -- 6. chat_thinking_mode: collapsed / expanded (with click override) / hidden
    st.expanded = {}
    S.chat_thinking_mode = "expanded"; draw()
    assert(st.cache.items[think_e.uid].h > 20, "thinking_mode=expanded opens thinking by default")
    draw(nil, "think_" .. think_e.uid); draw()
    assert(st.expanded[think_e.uid] == false and st.cache.items[think_e.uid].h == 16, "user click overrides expanded default")
    S.chat_thinking_mode = "hidden"; draw()
    assert(st.hit_rects["think_" .. think_e.uid] == nil, "thinking_mode=hidden omits thinking cards")
    S.chat_thinking_mode = "collapsed"

    -- 7. chat_tool_mode: collapsed / expanded / compact
    st.expanded = {}
    S.chat_tool_mode = "collapsed"; draw()
    local h_tool_collapsed = st.cache.items[tool_e.uid].h
    S.chat_tool_mode = "expanded"; draw()
    local h_tool_expanded = st.cache.items[tool_e.uid].h
    assert(h_tool_expanded > h_tool_collapsed + 40, "tool_mode=expanded opens tool cards by default")
    S.chat_tool_mode = "compact"; draw()
    local h_tool_compact = st.cache.items[tool_e.uid].h
    assert(h_tool_compact < h_tool_collapsed and st.cache.items[tool_e.uid].ops[1].bg == "chip_bg", "tool_mode=compact renders slim pill")
    S.chat_tool_mode = "collapsed"

    -- 8. chat_code_max_lines: truncation + clickable "Show all N lines" toggle + 0 = unlimited
    S.chat_code_max_lines = 10; draw()
    local h_code_trunc = st.cache.items[asst_e.uid].h
    local toggle_id = "code_toggle_" .. asst_e.uid .. "_1"
    local saw_show_all = false
    for _, op in ipairs(st.cache.items[asst_e.uid].ops) do
        if op.k == "text" and op.s == "▾ Show all 40 lines" then saw_show_all = true end
    end
    assert(saw_show_all and st.hit_rects[toggle_id], "code block truncated at 10 lines with Show all toggle")
    draw(nil, toggle_id); draw()
    local h_code_full = st.cache.items[asst_e.uid].h
    local mlh = 16
    if d.measure_mono then local _, h = d.measure_mono("M"); if h then mlh = h end end
    assert(h_code_full > h_code_trunc + 20 * mlh, "clicking Show all expands all 40 lines")
    S.chat_code_max_lines = 0; st.code_expanded = {}; draw()
    assert(st.hit_rects[toggle_id] == nil and st.cache.items[asst_e.uid].h >= h_code_full - 30, "chat_code_max_lines=0 renders unlimited without toggle")

    -- Restore cleanly
    HV.shared.seen[sid] = nil
    for k in pairs(S) do S[k] = nil end
    for k, v in pairs(saved_s) do S[k] = v end
    ui.hit, HV.reader_for, side2.state.info = old_hit, old_reader, old_info
    d.chat_text, d.measure_chat = old_chat_text, old_measure_chat
end

local tool_uid
stages = {
    function() check_chat_cards(); return true end,
    function() -- pure checks
        check_json(); check_claude(); check_codex(); check_agy(); check_tailing(); check_resolution(); check_wrap(); check_chat_v2()
        check_images_and_timestamps(); check_inline_images_and_lightbox(); check_chat_settings_and_font()
        check_settings(); check_remote_tail(); check_shell_detection(); check_remote_view()
        assert(not HV.is_active(SID, node_for(SID), {alive = true}), "starts in raw mode")
        assert(HV.should_offer(node_for(SID), {alive = true}), "harness leaf offers chat")
        assert(not HV.should_offer({kind = "terminal", session_id = 3, keep = {argv = {"bash"}}}, {alive = true}), "plain shell not offered")
        assert(not HV.should_offer(node_for(SID), {alive = false}), "dead session not offered")
        local cmd = side2.commands.get("harness.toggle_view")
        assert(cmd and cmd.shortcut == "Alt+V" and #cmd.chords == 2, "harness.toggle_view registered with Alt+V + chords")
        return true
    end,
    function() -- raw mode: the Chat/Terminal pill is drawn over the PTY; click it
        local r = HV.shared.pill_rects[SID]
        assert(r and r.x + r.w <= LEAF.x + LEAF.w and r.y >= LEAF.y, "pill in leaf top-right")
        inject(click({x = r.x + 4, y = r.y, w = 10, h = r.h}))
        return true
    end,
    function() return HV.mode(SID) == "chat" end, -- pill click switched to chat
    function() -- chat view mounted with transcript content
        local st = view_state()
        if not st or not st.content_h then return false end
        local rs = HV.shared.readers[SID]
        assert(rs and rs.how == "override" and rs.reader and #rs.reader.entries == 36, "view reader loaded fixture: " .. tostring(rs and rs.how) .. " " .. tostring(rs and rs.reader and #rs.reader.entries) .. " " .. tostring(rs and rs.path))
        assert(st.follow and st.scroll == st.max_scroll and st.max_scroll > 0, "auto-scrolled to bottom")
        for _, e in ipairs(rs.reader.entries) do if e.role == "tool" then tool_uid = e.uid end end
        local r = st.hit_rects["tool_" .. tool_uid]
        assert(r, "last tool card header visible")
        assert(not st.expanded[tool_uid], "tool cards start collapsed")
        st._h_before = st.content_h
        inject(click(r))
        return true
    end,
    function()
        local st = view_state()
        if not st.expanded[tool_uid] then return false end
        return true
    end,
    function() -- expanded card is taller (Input + Output sections)
        local st = view_state()
        assert(st.content_h > st._h_before + 40, "expanded tool card grows content")
        -- scroll up: following pauses, Jump to latest appears
        local sr = st.stream_r
        inject({{kind = "move", window = app._win, x = sr.x + 50, y = sr.y + 50},
            {kind = "wheel", window = app._win, x = sr.x + 50, y = sr.y + 50, delta = 5}})
        return true
    end,
    function()
        local st = view_state()
        if st.follow then return false end
        return st.jump_r ~= nil
    end,
    function() -- new transcript lines while scrolled up -> "New messages"
        local st = view_state()
        st._parked = st.scroll
        write_file(VIEW_PATH, claude_line("user", 13) .. "\n" .. claude_line("text", 13) .. "\n" .. claude_line("user", 14):sub(1, 30), "ab")
        HV.poll_all()
        HV.shared.seen[SID] = {node_for(SID), {alive = true}}
        HV.poll_all()
        return true
    end,
    function()
        local st = view_state()
        local rs = HV.shared.readers[SID]
        assert(#rs.reader.entries == 38, "appended entries parsed, partial line held: " .. #rs.reader.entries)
        if not st.unseen then return false end
        assert(st.jump_r.x > st.stream_r.x + st.stream_r.w/2 and st.scroll == st._parked,
            "new messages pill is on the right and preserves reading position")
        inject(click(st.jump_r))
        return true
    end,
    function() local st = view_state(); return st.follow and not st.unseen end, -- pill resumes following
    function() -- focus the leaf by clicking the stream, then type in the composer
        local st = view_state()
        inject(click({x = st.stream_r.x + 5, y = st.stream_r.y + 5, w = 4, h = 4}))
        return true
    end,
    function()
        local info = side2.state.info()
        return info.focus == "terminal" and info.session == SID
    end,
    function()
        inject({text("hello"), key("Return", "shift"), text("world"), key("Left"), key("Backspace"), text("D"), key("Return")})
        return true
    end,
    function()
        local st = view_state()
        if #sent < 2 then return false end
        assert(sent[1].sid == SID and sent[1].data == "\27[200~hello\nworDd\27[201~", "multi-line prompt sent as bracketed paste: " .. sent[1].data)
        assert(sent[2].data == "\r", "Enter follows separately")
        assert(st.comp.text == "" and st.pending and st.pending.text == "hello\nworDd", "composer cleared, optimistic bubble pending")
        sent = {}
        inject({text("one line"), key("Return")})
        return true
    end,
    function()
        if #sent < 2 then return false end
        assert(sent[1].data == "one line" and sent[2].data == "\r", "single-line prompt sent raw then CR")
        local st = view_state()
        inject({key("Up")})
        return true
    end,
    function()
        local st = view_state()
        if st.comp.text ~= "one line" then return false end
        inject({key("Up")})
        return true
    end,
    function()
        local st = view_state()
        if st.comp.text ~= "hello\nworDd" then return false end
        inject({key("Down"), key("Down")})
        return true
    end,
    function()
        local st = view_state()
        if st.comp.text ~= "" then return false end -- back to the empty draft
        inject({key("V", "ctrl"), key("Escape")})
        return true
    end,
    function()
        local st = view_state()
        assert(st.comp.text == "", "Escape clears a non-empty composer")
        inject({key("V", "ctrl")})
        return true
    end,
    function()
        local st = view_state()
        if st.comp.text ~= "pasted text" then return false end
        -- Escape on a non-empty composer clears it; on an empty one it reaches the PTY
        inject({key("Escape")})
        return true
    end,
    function()
        local st = view_state()
        if st.comp.text ~= "" then return false end
        local handled = HV.on_event(st, key("Escape"))
        assert(handled == false, "Escape passes through to the agent when composer is empty")
        assert(HV.on_event(st, key("C", "ctrl")) == false, "Ctrl+C reaches the agent")
        assert(HV.on_event(st, key("T", "alt")) == false, "Alt chords stay global")
        assert(HV.on_event(st, key("Q")) == true, "plain keys never leak into the PTY")
        -- command + Alt+V binding toggle back to the raw PTY
        assert(side2.commands.run("harness.toggle_view", app._s), "toggle command ran")
        assert(HV.mode(SID) == "raw", "command toggled to raw")
        assert(side2.keys.dispatch(key("V", "alt"), app._s), "Alt+V dispatched")
        assert(HV.mode(SID) == "chat", "Alt+V toggled back to chat")
        return true
    end,
    function() -- header Raw PTY button
        local st = view_state()
        assert(st and st.rect, "view still mounted")
        local _, lh = side2.draw.measure_text("M")
        local label = "Raw PTY (Alt+V)"
        local rw = side2.draw.measure_text(label) + 20
        inject(click({x = LEAF.x + LEAF.w - rw - 8, y = LEAF.y + 5, w = rw, h = lh + 8}))
        return true
    end,
    function() return HV.mode(SID) == "raw" end,
    -- Alt+V on a plain shell (no agent detected, nothing found): never silent
    function()
        SID2 = STUB and 8 or side2.state.terminal_create(tmp, {"/bin/sh", "-c", "read answer"})
        app.leaf_sid = SID2
        app.leaf_node = {is_split = false, kind = "terminal", session_id = SID2,
            keep = {enabled = false, template = "shell", harness = "", cwd = tmp, external_session_id = "", argv = {"bash"}}}
        HV.shared.nodes[SID2] = app.leaf_node
        side2.state.transcript_find = function() return nil end
        side2.state.terminal(SID2); side2.state.focus("terminal")
        return true
    end,
    function()
        local info = side2.state.info()
        if not (info.focus == "terminal" and info.session == SID2) then return false end
        assert(not HV.should_offer(app.leaf_node, {alive = true}), "plain shell not detected")
        HV.shared.last_notice = nil
        assert(side2.keys.dispatch(key("V", "alt"), app._s), "Alt+V handled on a non-agent terminal")
        assert(HV.mode(SID2) == "chat" and HV.shared.forced[SID2], "still toggles into the chat view")
        assert(HV.shared.last_notice and HV.shared.last_notice:find("No Claude / Codex / Antigravity session detected", 1, true),
            "status notice explains why: " .. tostring(HV.shared.last_notice))
        return true
    end,
    function() -- inline notice card with agent picker + Raw PTY
        local st = ui.state("harness_view_" .. tostring(SID2))
        if not (st and st.notice_buttons) then return false end
        assert(st.notice == "No Claude / Codex / Antigravity session detected in this pane", "inline notice: " .. tostring(st.notice))
        assert(st.notice_buttons.claude and st.notice_buttons.codex and st.notice_buttons.agy and st.notice_buttons.raw, "picker buttons")
        if STUB then
            local seen = false
            for _, t in ipairs(stub.drawn) do if t == st.notice then seen = true end end
            assert(seen, "notice text drawn")
        end
        inject(click(st.notice_buttons.codex))
        return true
    end,
    function()
        if HV.shared.picked[SID2] ~= "codex" then return false end
        assert(HV.should_offer(app.leaf_node, {alive = true}) and not HV.shared.forced[SID2], "picked agent sticks")
        local st = ui.state("harness_view_" .. tostring(SID2))
        if not st or st.notice ~= "Waiting for Codex transcript…" then return false end
        return true
    end,
    function() -- notice Raw PTY button returns to the terminal
        local st = ui.state("harness_view_" .. tostring(SID2))
        if not st.notice_buttons or not st.notice_buttons.raw then return false end
        inject(click(st.notice_buttons.raw))
        return true
    end,
    function()
        if HV.mode(SID2) ~= "raw" then return false end
        -- no terminal focused at all: the command still answers
        HV.shared.picked[SID2] = nil
        side2.state.focus("editor")
        local real_state = side2.spaces.state
        side2.spaces.state = function() return {spaces = {}, tabs = {}} end
        HV.shared.last_notice = nil
        local res = HV.toggle_focused()
        side2.spaces.state = real_state
        assert(res == "notice" and HV.shared.last_notice:find("focus an agent terminal", 1, true), "editor focus -> notice")
        -- transcript_find answers on demand: Alt+V goes straight to the found session
        side2.state.transcript_find = function(sid, h, cwd, ext)
            if sid == SID2 then return {path = VIEW_PATH, harness = "claude", external_session_id = "V1"} end
        end
        HV.shared.seen, HV.shared.found[SID2], HV.shared.readers[SID2] = {}, nil, nil -- only the toggle may ask
        side2.state.terminal(SID2); side2.state.focus("terminal")
        return true
    end,
    function()
        local info = side2.state.info()
        if not (info.focus == "terminal" and info.session == SID2) then return false end
        assert(not HV.shared.found[SID2], "nothing found before the toggle")
        assert(side2.commands.run("harness.toggle_view", app._s), "Space f v / command handled")
        assert(HV.mode(SID2) == "chat" and not HV.shared.forced[SID2] and HV.shared.found[SID2].harness == "claude",
            "found on demand: " .. tostring(HV.shared.last_notice))
        assert(HV.shared.last_notice:find("found Claude Code session", 1, true), "found notice: " .. tostring(HV.shared.last_notice))
        return true
    end,
    function()
        local st = ui.state("harness_view_" .. tostring(SID2))
        local rs = HV.shared.readers[SID2]
        if not (st and st.content_h and rs and rs.reader) then return false end
        assert(rs.how == "find" and #rs.reader.entries >= 36, "on-demand transcript shown")
        side2.state.transcript_find = nil
        return true
    end,
}

-- stub driver: real runtime wrap, timers + injected events between frames
if STUB then
    side2_wrap(app)
    local s = {}
    app.init(s)
    for frame = 1, 400 do
        local q = queue; queue = {}
        for _, ev in ipairs(q) do app.on_event(s, ev) end
        local t = stub.timers; stub.timers = {}
        for _, fn in ipairs(t) do fn() end
        stub.drawn = {}
        app.draw(s, 800, 460, 1)
        if done then break end
    end
    assert(done, "stub run did not finish (stage " .. stage .. ")")
    os.execute("rm -rf '" .. tmp .. "'")
    return
end

return app
