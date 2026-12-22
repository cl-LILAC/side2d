//! JSON-RPC 2.0 MCP server, Prompt V1/V2 queue, and async `side2_terminal_read`
//! state machine matching `daemon/mcp.{hpp,cpp}`.

use std::collections::{BTreeMap, BTreeSet};
use std::os::fd::RawFd;

use serde_json::{json, Value};
use side2_core::{has_scopes, CallerContext, Scope};
use side2_proto::{
    downgrade_prompt_v1, downgrade_result_v1, upgrade_answer_v1, DaemonId, ErrorCode, McpResponse,
    Problem, PromptAnswer, PromptListing, PromptOptionSpec, PromptQuestionResult,
    PromptQuestionSpec, PromptResult, PromptV2Answer, PromptV2Listing, PromptV2Opened,
    PromptV2Result, RequestId, Row, SessionId,
};

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum McpReadStep {
    Start,
    Count,
    History,
    Blocks,
}

#[derive(Debug, Clone)]
pub struct PendingTerminalRead {
    pub owner: u64,
    pub client_fd: RawFd,
    pub client_req_id: RequestId,
    pub rpc_id: Value,
    pub deadline_ms: u64,
    pub sid: SessionId,
    pub max_rows: u32,
    pub step: McpReadStep,
    pub scrollback: Vec<Row>,
}

#[derive(Debug, Clone)]
pub struct PendingPrompt {
    pub prompt: PromptV2Opened,
    pub owner: u64,
    pub client_fd: RawFd,
    pub client_req_id: RequestId,
    pub rpc_id: Value,
}

#[derive(Debug, Clone)]
pub struct AnsweredPrompt {
    pub result: PromptV2Result,
    pub request: String,
    pub session_id: SessionId,
}

pub struct McpState {
    pub allow_terminal_read: bool,
    pub next_prompt: u64,
    pub epoch: u64,
    pub pending_prompts: BTreeMap<u64, PendingPrompt>,
    pub answered_prompts: BTreeMap<u64, AnsweredPrompt>,
    pub next_read: u64,
    pub pending_reads: BTreeMap<u64, PendingTerminalRead>,
}

impl McpState {
    pub fn new(allow_terminal_read: bool) -> Self {
        Self {
            allow_terminal_read,
            next_prompt: 0,
            epoch: 0,
            pending_prompts: BTreeMap::new(),
            answered_prompts: BTreeMap::new(),
            next_read: 0,
            pending_reads: BTreeMap::new(),
        }
    }

    pub fn prompts_v2(&self) -> PromptV2Listing {
        PromptV2Listing {
            prompts: self
                .pending_prompts
                .values()
                .map(|p| p.prompt.clone())
                .collect(),
        }
    }

    pub fn prompts_v1(&self) -> PromptListing {
        PromptListing {
            prompts: self
                .pending_prompts
                .values()
                .map(|p| downgrade_prompt_v1(&p.prompt))
                .collect(),
        }
    }

    pub fn prompt_session(&self, prompt_id: u64, prompt_epoch: u64) -> SessionId {
        if let Some(p) = self.pending_prompts.get(&prompt_id) {
            if p.prompt.prompt_epoch == prompt_epoch {
                return p.prompt.session_id;
            }
        }
        if let Some(a) = self.answered_prompts.get(&prompt_id) {
            if a.result.prompt_epoch == prompt_epoch {
                return a.session_id;
            }
        }
        SessionId(0)
    }

    pub fn answer_v1(
        &mut self,
        a: &PromptAnswer,
    ) -> Result<(PromptResult, Option<(RawFd, RequestId, McpResponse, PromptV2Result)>), Problem> {
        let (v2_res, notify) = self.answer_v2(&upgrade_answer_v1(a))?;
        Ok((downgrade_result_v1(&v2_res), notify))
    }

    pub fn answer_v2(
        &mut self,
        a: &PromptV2Answer,
    ) -> Result<
        (
            PromptV2Result,
            Option<(RawFd, RequestId, McpResponse, PromptV2Result)>,
        ),
        Problem,
    > {
        if a.request_id.is_empty() || a.request_id.len() > 128 {
            return Err(Problem::invalid("invalid answer request_id"));
        }
        if let Some(ans) = self.answered_prompts.get(&a.prompt_id) {
            if ans.result.prompt_epoch == a.prompt_epoch && ans.request == a.request_id {
                return Ok((ans.result.clone(), None));
            }
        }
        let Some(p) = self.pending_prompts.get(&a.prompt_id) else {
            return Ok((
                PromptV2Result {
                    prompt_id: a.prompt_id,
                    prompt_epoch: a.prompt_epoch,
                    status: "already_resolved".into(),
                    option_index: -1,
                    answers: Vec::new(),
                },
                None,
            ));
        };
        if p.prompt.prompt_epoch != a.prompt_epoch {
            return Ok((
                PromptV2Result {
                    prompt_id: a.prompt_id,
                    prompt_epoch: a.prompt_epoch,
                    status: "already_resolved".into(),
                    option_index: -1,
                    answers: Vec::new(),
                },
                None,
            ));
        }

        if a.cancel {
            let (res, reply) = self.finish_prompt(a.prompt_id, "cancelled", -1, Vec::new(), &a.request_id);
            return Ok((res.clone(), reply.map(|(fd, rid, resp)| (fd, rid, resp, res))));
        }

        let qs = p.prompt.questions.clone();
        let n = qs.len();
        if a.answers.len() != n {
            return Err(Problem::invalid("answer count does not match questions"));
        }
        let mut matched: Vec<Option<usize>> = vec![None; n];
        for (ai, qa) in a.answers.iter().enumerate() {
            let target = if !qa.id.is_empty() {
                let Some(pos) = qs.iter().position(|q| q.id == qa.id) else {
                    return Err(Problem::invalid("unknown question id"));
                };
                if qa.question_index != 0 && qa.question_index as usize != pos {
                    return Err(Problem::invalid("question_index does not match question id"));
                }
                pos
            } else {
                if qa.question_index as usize >= n {
                    return Err(Problem::invalid("invalid question_index"));
                }
                qa.question_index as usize
            };
            if matched[target].is_some() {
                return Err(Problem::invalid("duplicate answer for question"));
            }
            matched[target] = Some(ai);
        }

        let mut results = Vec::with_capacity(n);
        for (idx, q) in qs.iter().enumerate() {
            let qa = &a.answers[matched[idx].unwrap()];
            if qa.custom_text.len() > 4096 {
                return Err(Problem::invalid("invalid custom_text"));
            }
            if !qa.custom_text.is_empty() && !q.allow_custom {
                return Err(Problem::invalid(
                    "custom text is not allowed for this question",
                ));
            }
            let mut sel = qa.selected_indices.clone();
            if sel.is_empty() && qa.option_index >= 0 {
                sel.push(qa.option_index);
            } else if sel.is_empty() && qa.option_index < -1 {
                return Err(Problem::invalid("invalid option index"));
            }
            for &oi in &sel {
                if oi < 0 || (oi as usize) >= q.options.len() {
                    return Err(Problem::invalid("invalid option index"));
                }
            }
            sel.sort_unstable();
            sel.dedup();
            if !q.multi_select && sel.len() > 1 {
                return Err(Problem::invalid(
                    "multiple selections not allowed for single-select question",
                ));
            }
            if sel.is_empty() && qa.custom_text.is_empty() {
                return Err(Problem::invalid(
                    "answer requires a selection or custom text",
                ));
            }
            let selected_labels: Vec<String> = sel
                .iter()
                .map(|&oi| q.options[oi as usize].label.clone())
                .collect();
            let joined = selected_labels.join(", ");
            let answer = if !joined.is_empty() && !qa.custom_text.is_empty() {
                format!("{joined}: {}", qa.custom_text)
            } else if !joined.is_empty() {
                joined
            } else {
                qa.custom_text.clone()
            };
            results.push(PromptQuestionResult {
                id: q.id.clone(),
                question_index: idx as u32,
                option_index: sel.first().copied().unwrap_or(-1),
                selected_indices: sel,
                selected_labels,
                custom_text: qa.custom_text.clone(),
                answer,
            });
        }
        let top_opt = results.first().map(|r| r.option_index).unwrap_or(-1);
        let (res, reply) =
            self.finish_prompt(a.prompt_id, "answered", top_opt, results, &a.request_id);
        Ok((res.clone(), reply.map(|(fd, rid, resp)| (fd, rid, resp, res))))
    }

    pub fn finish_prompt(
        &mut self,
        prompt_id: u64,
        status: &str,
        option_index: i32,
        results: Vec<PromptQuestionResult>,
        request_id: &str,
    ) -> (PromptV2Result, Option<(RawFd, RequestId, McpResponse)>) {
        let Some(p) = self.pending_prompts.remove(&prompt_id) else {
            return (
                PromptV2Result {
                    prompt_id,
                    prompt_epoch: 0,
                    status: status.to_string(),
                    option_index,
                    answers: results,
                },
                None,
            );
        };
        let r = PromptV2Result {
            prompt_id,
            prompt_epoch: p.prompt.prompt_epoch,
            status: status.to_string(),
            option_index,
            answers: results.clone(),
        };
        self.answered_prompts.insert(
            prompt_id,
            AnsweredPrompt {
                result: r.clone(),
                request: request_id.to_string(),
                session_id: p.prompt.session_id,
            },
        );

        let top_answer = results
            .first()
            .map(|x| x.answer.clone())
            .unwrap_or_default();
        let top_selected_indices = results
            .first()
            .map(|x| x.selected_indices.clone())
            .unwrap_or_default();
        let top_selected_labels = results
            .first()
            .map(|x| x.selected_labels.clone())
            .unwrap_or_default();
        let top_custom_text = results
            .first()
            .map(|x| x.custom_text.clone())
            .unwrap_or_default();
        let answers_json: Vec<Value> = results
            .iter()
            .map(|qr| {
                json!({
                    "id": qr.id,
                    "question_index": qr.question_index,
                    "option_index": qr.option_index,
                    "selected_indices": qr.selected_indices,
                    "selected_labels": qr.selected_labels,
                    "custom_text": qr.custom_text,
                    "answer": qr.answer,
                })
            })
            .collect();
        let data = json!({
            "schema_version": 2,
            "prompt_id": prompt_id,
            "prompt_epoch": r.prompt_epoch,
            "session_id": p.prompt.session_id.0,
            "title": p.prompt.title,
            "status": r.status,
            "option_index": r.option_index,
            "selected_indices": top_selected_indices,
            "selected_labels": top_selected_labels,
            "custom_text": top_custom_text,
            "answer": top_answer,
            "answers": answers_json,
        });
        let resp = mcp_response(&p.rpc_id, mcp_tool_result(data, r.status != "answered"));
        (r, Some((p.client_fd, p.client_req_id, resp)))
    }

    pub fn cancel_request(
        &mut self,
        owner: u64,
        rpc_id: &Value,
    ) -> (
        Option<(RawFd, RequestId, McpResponse)>,
        Option<(PromptV2Result, RawFd, RequestId, McpResponse)>,
    ) {
        let mut cancelled_read = None;
        let read_key = self
            .pending_reads
            .iter()
            .find(|(_, r)| r.owner == owner && &r.rpc_id == rpc_id)
            .map(|(&k, _)| k);
        if let Some(k) = read_key {
            if let Some(r) = self.pending_reads.remove(&k) {
                let resp = mcp_response(
                    &r.rpc_id,
                    mcp_tool_result(
                        json!({"error": "cancelled", "message": "terminal read cancelled"}),
                        true,
                    ),
                );
                cancelled_read = Some((r.client_fd, r.client_req_id, resp));
            }
        }

        let mut cancelled_prompt = None;
        let prompt_key = self
            .pending_prompts
            .iter()
            .find(|(_, p)| p.owner == owner && &p.rpc_id == rpc_id)
            .map(|(&k, _)| k);
        if let Some(pk) = prompt_key {
            let (res, reply) = self.finish_prompt(pk, "cancelled", -1, Vec::new(), "");
            if let Some((fd, rid, resp)) = reply {
                cancelled_prompt = Some((res, fd, rid, resp));
            }
        }
        (cancelled_read, cancelled_prompt)
    }

    pub fn disconnected(&mut self, owner: u64) -> Vec<PromptV2Result> {
        self.pending_reads.retain(|_, r| r.owner != owner);
        let pids: Vec<u64> = self
            .pending_prompts
            .iter()
            .filter(|(_, p)| p.owner == owner)
            .map(|(&id, _)| id)
            .collect();
        let mut results = Vec::new();
        for id in pids {
            let (res, _) = self.finish_prompt(id, "disconnected", -1, Vec::new(), "");
            results.push(res);
        }
        results
    }
}

pub fn row_text(row: &Row) -> String {
    let mut s = String::new();
    for cell in &row.cells {
        if cell.wide == 2 {
            continue;
        }
        if cell.grapheme.is_empty() {
            s.push(' ');
        } else {
            for &cp in &cell.grapheme {
                if let Some(ch) = char::from_u32(cp) {
                    s.push(ch);
                }
            }
        }
    }
    s.trim_end().to_string()
}

pub fn mcp_response(id: &Value, body: Value) -> McpResponse {
    let doc = json!({
        "jsonrpc": "2.0",
        "id": id,
        "result": body,
    });
    McpResponse {
        json: doc.to_string(),
    }
}

pub fn mcp_error(id: &Value, code: i32, message: &str) -> McpResponse {
    let doc = json!({
        "jsonrpc": "2.0",
        "id": id,
        "error": {
            "code": code,
            "message": message,
        }
    });
    McpResponse {
        json: doc.to_string(),
    }
}

pub fn mcp_tool_result(data: Value, is_error: bool) -> Value {
    let text = data.to_string();
    json!({
        "content": [{"type": "text", "text": text}],
        "structuredContent": data,
        "isError": is_error,
    })
}

pub fn mcp_tool_error(id: &Value, err: &Problem) -> McpResponse {
    let tag = if err.message.starts_with("permission_denied") {
        "permission_denied"
    } else {
        match err.code {
            ErrorCode::Missing => "missing",
            ErrorCode::Limit => "limit",
            ErrorCode::Io => "io",
            ErrorCode::RevisionConflict => "revision_conflict",
            _ => "invalid",
        }
    };
    mcp_response(
        id,
        mcp_tool_result(json!({"error": tag, "message": err.message}), true),
    )
}

pub fn parse_prompt_v2_opened(
    daemon: DaemonId,
    sid: SessionId,
    prompt_id: u64,
    epoch: u64,
    args: &Value,
    caller: &CallerContext,
) -> Result<PromptV2Opened, Problem> {
    if !has_scopes(caller, Scope::PROMPT_READ)
        && !has_scopes(caller, Scope::PROMPT_ANSWER)
        && !has_scopes(caller, Scope::TERM_WRITE)
    {
        return Err(Problem::invalid(
            "permission_denied: side2_ask_user requires prompt:read, prompt:answer, or term:write",
        ));
    }
    let Some(obj) = args.as_object() else {
        return Err(Problem::invalid("arguments must be an object"));
    };
    let title = obj
        .get("title")
        .and_then(|v| v.as_str())
        .unwrap_or("")
        .to_string();
    if title.len() > 160 {
        return Err(Problem::invalid("title exceeds 160 bytes"));
    }
    let has_q = obj.get("question").is_some_and(|v| !v.is_null());
    let has_qs = obj.get("questions").is_some_and(|v| !v.is_null());
    if has_q == has_qs {
        return Err(Problem::invalid(
            "provide either 'question' or 'questions'",
        ));
    }

    let parse_one = |qobj: &Value, idx: usize| -> Result<PromptQuestionSpec, Problem> {
        let Some(qo) = qobj.as_object() else {
            return Err(Problem::invalid("question must be an object"));
        };
        let prompt = qo
            .get("question")
            .or_else(|| qo.get("prompt"))
            .and_then(|v| v.as_str())
            .unwrap_or("")
            .to_string();
        if prompt.is_empty() || prompt.len() > 4096 {
            return Err(Problem::invalid("question text required"));
        }
        let id = qo
            .get("id")
            .and_then(|v| v.as_str())
            .filter(|s| !s.is_empty())
            .map(str::to_string)
            .unwrap_or_else(|| format!("q{}", idx + 1));
        let header = qo
            .get("header")
            .and_then(|v| v.as_str())
            .unwrap_or("")
            .to_string();
        let multi_select = qo
            .get("multi_select")
            .and_then(|v| v.as_bool())
            .unwrap_or(false);
        let allow_custom = qo
            .get("allow_custom")
            .and_then(|v| v.as_bool())
            .unwrap_or(true);
        let custom_placeholder = qo
            .get("custom_placeholder")
            .and_then(|v| v.as_str())
            .unwrap_or("")
            .to_string();
        let recommended_index = qo
            .get("recommended_index")
            .and_then(|v| v.as_i64())
            .map(|v| v as i32)
            .unwrap_or(-1);
        let mut options = Vec::new();
        if let Some(arr) = qo.get("options").and_then(|v| v.as_array()) {
            if arr.len() > 16 {
                return Err(Problem::invalid("too many options"));
            }
            for (oi, item) in arr.iter().enumerate() {
                if let Some(s) = item.as_str() {
                    options.push(PromptOptionSpec {
                        label: s.to_string(),
                        description: String::new(),
                        recommended: recommended_index == oi as i32,
                    });
                } else if let Some(io) = item.as_object() {
                    let label = io
                        .get("label")
                        .and_then(|v| v.as_str())
                        .unwrap_or("")
                        .to_string();
                    let description = io
                        .get("description")
                        .and_then(|v| v.as_str())
                        .unwrap_or("")
                        .to_string();
                    let recommended = io
                        .get("recommended")
                        .and_then(|v| v.as_bool())
                        .unwrap_or(recommended_index == oi as i32);
                    options.push(PromptOptionSpec {
                        label,
                        description,
                        recommended,
                    });
                } else {
                    return Err(Problem::invalid("invalid option entry"));
                }
            }
        }
        if options.is_empty() && !allow_custom {
            return Err(Problem::invalid("options required unless allow_custom"));
        }
        Ok(PromptQuestionSpec {
            id,
            header,
            question: prompt,
            options,
            multi_select,
            allow_custom,
            custom_placeholder,
        })
    };

    let mut questions = Vec::new();
    if has_q {
        questions.push(parse_one(args, 0)?);
    } else {
        for forbidden in ["options", "multi_select", "allow_custom", "custom_placeholder"] {
            if obj.get(forbidden).is_some_and(|v| !v.is_null()) {
                return Err(Problem::invalid(
                    "cannot mix top-level single-question fields with 'questions'",
                ));
            }
        }
        let Some(qarr) = obj.get("questions").and_then(|v| v.as_array()) else {
            return Err(Problem::invalid("questions must be an array"));
        };
        if qarr.is_empty() || qarr.len() > 8 {
            return Err(Problem::invalid(
                "questions must be an array of 1..8 items",
            ));
        }
        let mut seen = BTreeSet::new();
        for (i, item) in qarr.iter().enumerate() {
            let q = parse_one(item, i)?;
            if !seen.insert(q.id.clone()) {
                return Err(Problem::invalid(format!("duplicate question id: {}", q.id)));
            }
            questions.push(q);
        }
    }

    Ok(PromptV2Opened {
        daemon_id: daemon,
        session_id: sid,
        prompt_id,
        prompt_epoch: epoch,
        title,
        questions,
    })
}

pub fn mcp_tools_list() -> Value {
    let schema = |name: &str, desc: &str, props: Value, required: Vec<&str>| {
        json!({
            "name": name,
            "description": desc,
            "inputSchema": {
                "type": "object",
                "properties": props,
                "required": required,
            }
        })
    };
    json!([
        schema("side2_workspace_context", "Get workspace context", json!({}), vec![]),
        schema("list_buffers", "List open buffers (empty on a headless daemon)", json!({}), vec![]),
        schema(
            "side2_ask_user",
            "Ask the user one or more structured questions (Prompt V1/V2). When running under a shared app-server daemon with multiple sessions, pass external_session_id/thread_id or session_id so the prompt routes to the calling session.",
            json!({
                "title": {"type": "string"},
                "question": {"type": "string"},
                "options": {"type": "array"},
                "questions": {"type": "array"},
                "session_id": {"type": "integer", "description": "Optional SIDE2 numeric session_id to target"},
                "external_session_id": {"type": "string", "description": "Optional agent conversation/thread UUID for routing prompts when sharing an app-server"},
                "thread_id": {"type": "string", "description": "Alias for external_session_id"},
                "harness": {"type": "string"},
                "allow_custom": {"type": "boolean"},
                "multi_select": {"type": "boolean"}
            }),
            vec![],
        ),
        schema(
            "side2_terminal_read",
            "Read visible screen, scrollback tail, and command blocks of a terminal",
            json!({
                "session_id": {"type": "integer"},
                "max_rows": {"type": "integer"},
                "host": {"type": "string"}
            }),
            vec!["session_id"],
        ),
        schema(
            "side2_list_terminals",
            "List terminal sessions and agent status",
            json!({"host": {"type": "string"}}),
            vec![],
        ),
        schema(
            "side2_terminal_send",
            "Queue input (up to 65536 bytes). Submit adds Enter. Safe refuses unknown, blocked or exited agents unless forced.",
            json!({
                "session_id": {"type": "integer"},
                "text": {"type": "string"},
                "submit": {"type": "boolean"},
                "safe": {"type": "boolean"},
                "force": {"type": "boolean"},
                "host": {"type": "string"}
            }),
            vec!["session_id", "text"],
        ),
        schema(
            "side2_register_session",
            "Register agent identity for auto-resume. Omit session_id only from a bound local terminal.",
            json!({
                "host": {"type": "string"},
                "session_id": {"type": "integer"},
                "harness": {"type": "string"},
                "external_session_id": {"type": "string"},
                "cwd": {"type": "string"}
            }),
            vec!["harness", "external_session_id"],
        ),
        schema(
            "side2_list_spaces",
            "List spaces, tabs, and shells",
            json!({"host": {"type": "string"}}),
            vec![],
        ),
        schema(
            "side2_create_space",
            "Create a space with an initial terminal. Set template to none for an empty space.",
            json!({
                "name": {"type": "string"},
                "title": {"type": "string"},
                "cwd": {"type": "string"},
                "template": {"enum": ["none", "shell", "claude", "codex", "agy", "nanocoder"], "type": "string"},
                "command": {"type": "string"},
                "argv": {"type": "array", "items": {"type": "string"}},
                "keep": {"type": "boolean"},
                "focus": {"type": "boolean"},
                "host": {"type": "string"}
            }),
            vec!["name"],
        ),
        schema(
            "side2_create_tab",
            "Create a terminal tab. Choose at most one of template, command or argv.",
            json!({
                "space_id": {"type": "integer"},
                "space_name": {"type": "string"},
                "title": {"type": "string"},
                "cwd": {"type": "string"},
                "template": {"type": "string"},
                "command": {"type": "string"},
                "argv": {"type": "array", "items": {"type": "string"}},
                "keep": {"type": "boolean"},
                "focus": {"type": "boolean"},
                "host": {"type": "string"}
            }),
            vec![],
        ),
        schema(
            "side2_add_shell",
            "Append a flat shell to a tab. Defaults to the caller's tab.",
            json!({
                "tab_id": {"type": "integer"},
                "session_id": {"type": "integer"},
                "name": {"type": "string"},
                "title": {"type": "string"},
                "cwd": {"type": "string"},
                "template": {"type": "string"},
                "command": {"type": "string"},
                "argv": {"type": "array", "items": {"type": "string"}},
                "keep": {"type": "boolean"},
                "focus": {"type": "boolean"},
                "host": {"type": "string"}
            }),
            vec![],
        ),
        schema(
            "side2_split_pane",
            "Append a flat shell. Keeps the active shell unless focus is true.",
            json!({
                "session_id": {"type": "integer"},
                "tab_id": {"type": "integer"},
                "leaf_index": {"type": "integer"},
                "direction": {"type": "string"},
                "ratio": {"type": "number"},
                "name": {"type": "string"},
                "title": {"type": "string"},
                "cwd": {"type": "string"},
                "template": {"type": "string"},
                "command": {"type": "string"},
                "argv": {"type": "array", "items": {"type": "string"}},
                "keep": {"type": "boolean"},
                "focus": {"type": "boolean"},
                "host": {"type": "string"}
            }),
            vec![],
        ),
        schema(
            "side2_close_tab",
            "Close a tab and its terminals. Set terminate_terminals to false to keep sessions running.",
            json!({
                "tab_id": {"type": "integer"},
                "terminate_terminals": {"type": "boolean"},
                "host": {"type": "string"}
            }),
            vec!["tab_id"],
        ),
        schema(
            "side2_close_pane",
            "Close a shell by session or tab and optional index. Set terminate_terminal to false to detach.",
            json!({
                "session_id": {"type": "integer"},
                "tab_id": {"type": "integer"},
                "leaf_index": {"type": "integer"},
                "terminate_terminal": {"type": "boolean"},
                "host": {"type": "string"}
            }),
            vec![],
        ),
        schema(
            "side2_rename_terminal",
            "Rename a terminal pane",
            json!({
                "session_id": {"type": "integer"},
                "name": {"type": "string"},
                "host": {"type": "string"}
            }),
            vec!["session_id", "name"],
        ),
        schema(
            "side2_fleet_status",
            "List local host and fleet peers",
            json!({"host": {"type": "string"}}),
            vec![],
        ),
    ])
}

pub fn mcp_resources_list() -> Value {
    json!([
        {
            "uri": "side2://workspace/buffers",
            "name": "Workspace Buffers",
            "mimeType": "application/json"
        },
        {
            "uri": "side2://fleet/mcp-directory",
            "name": "Fleet MCP Directory",
            "mimeType": "application/json"
        }
    ])
}
