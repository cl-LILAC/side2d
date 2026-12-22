//! `side2.v2` WebSocket request dispatcher, `agent.v1` API handler, and
//! reboot-recovery orchestration methods on `DaemonServer`.

use std::collections::BTreeSet;
use std::os::fd::RawFd;
use std::path::Path;

use base64::Engine;
use serde_json::{json, Value};
use side2_core::{
    allows_host, allows_session, allows_space, authorize_ws_v2_method, build_resume_argv,
    collect_reboot_recovery_candidates, enforce_resource, fetch_image, find_transcript,
    flatten_split_nodes, flatten_tab_nodes, format_scopes, has_scopes, is_agent_method,
    is_executable_command, parse_scopes, reboot_recovery_mode_str, resolve_recovery_cwd,
    sha256_hex, store_image_upload, workspace_path, AgentActor, AgentLedger, AuditEntry,
    CallerContext, OpKind, PendingSessionRecovery, RebootRecoveryMode, RebootRecoveryStatus,
    Scope, SessionRecoveryRecord, TokenIssueRequest, TokenRecord,
};
use side2_proto::{
    valid_utf8, AgentSubmit, ErrorCode, Generation, ImageFetch, ImageUpload, KeepSpec, Label,
    Message, PaneKind, Problem, PromptQuestionAnswer, SessionId, SpaceCreate, SpaceId, SpaceUpdate,
    SplitNode, TabCreate, TabId, TabSelect, TabUpdate, TerminalCreate, TerminalKeyEvent,
    TerminalLifecycleEvent, TerminalLifecycleKind, TerminalRename, TerminalResize,
    TerminalScrollbackRead, TranscriptFind, WireBytes, WorkspaceStateUpdated,
};
use side2_vt::{empty_agent_prompt, steady_now_ms, valid_agent_text, wall_now_ms};

use crate::holder::HeldTerminal;
use crate::server::DaemonServer;
use crate::ws_v2::{
    build_prompt_v2_answer_from_ws, encode_stream_frame, filter_workspace_for_caller,
    find_session_space_id, has_duplicate_top_level_json_key, json_err_response, json_ok_response,
    json_prompt_result_v2, json_prompt_v2, json_space, json_tab, json_terminal_frame,
    json_terminal_info, json_workspace, map_problem_code, parse_opt_u64_field, parse_signal_field,
    parse_strict_base64, parse_u64_field, parse_ws_key, parse_ws_mods, serialize_ws_event,
    ws_terminal_timestamps_or_default, WsV2TerminalInfo, WS_V2_TRANSCRIPT_COOKIE,
};

fn json_token_record(rec: &TokenRecord, now_ms: u64) -> Value {
    let active = rec.revoked_at_ms == 0 && (rec.expires_at_ms == 0 || now_ms < rec.expires_at_ms);
    json!({
        "token_id": rec.token_id,
        "label": rec.label,
        "scopes": format_scopes(rec.scopes),
        "v1_only": rec.v1_only,
        "allowed_hosts": rec.allowed_hosts,
        "allowed_space_ids": rec.allowed_space_ids.iter().map(|v| v.to_string()).collect::<Vec<_>>(),
        "allowed_session_ids": rec.allowed_session_ids.iter().map(|v| v.to_string()).collect::<Vec<_>>(),
        "created_at_ms": rec.created_at_ms,
        "expires_at_ms": rec.expires_at_ms,
        "revoked_at_ms": rec.revoked_at_ms,
        "last_used_at_ms": rec.last_used_at_ms,
        "active": active,
    })
}

fn lookup_param<'a>(req: &'a Value, key: &str) -> Option<&'a Value> {
    if let Some(v) = req.get(key) {
        return Some(v);
    }
    if let Some(p) = req.get("payload").and_then(|v| v.as_object()) {
        if let Some(v) = p.get(key) {
            return Some(v);
        }
    }
    if let Some(p) = req.get("params").and_then(|v| v.as_object()) {
        if let Some(v) = p.get(key) {
            return Some(v);
        }
    }
    None
}

fn req_str_opt(req: &Value, key: &str) -> Result<Option<String>, Problem> {
    let Some(v) = lookup_param(req, key) else {
        return Ok(None);
    };
    if v.is_null() {
        return Ok(None);
    }
    v.as_str()
        .map(|s| Some(s.to_string()))
        .ok_or_else(|| Problem::invalid(format!("expected string field: {key}")))
}

fn req_str(req: &Value, key: &str) -> Result<String, Problem> {
    req_str_opt(req, key)?
        .ok_or_else(|| Problem::invalid(format!("missing required string field: {key}")))
}

/// Keep the legacy field precedence for both local and forwarded writes.
/// Workbench sends printable keystrokes using the `text` spelling.
pub(crate) fn terminal_input_data(req: &Value) -> Result<String, Problem> {
    if lookup_param(req, "data").is_some() {
        req_str(req, "data")
    } else if lookup_param(req, "bytes").is_some() {
        req_str(req, "bytes")
    } else {
        req_str(req, "text")
    }
}

fn req_bool(req: &Value, key: &str, def: bool) -> Result<bool, Problem> {
    let Some(v) = lookup_param(req, key) else {
        return Ok(def);
    };
    if v.is_null() {
        return Ok(def);
    }
    v.as_bool()
        .ok_or_else(|| Problem::invalid(format!("expected boolean field: {key}")))
}

fn req_u64(req: &Value, key: &str) -> Result<u64, Problem> {
    let v = lookup_param(req, key)
        .ok_or_else(|| Problem::invalid(format!("missing required uint64 field: {key}")))?;
    parse_u64_val(v).ok_or_else(|| Problem::invalid(format!("invalid uint64 field: {key}")))
}

fn req_u64_def(req: &Value, key: &str, def: u64) -> Result<u64, Problem> {
    let Some(v) = lookup_param(req, key) else {
        return Ok(def);
    };
    if v.is_null() {
        return Ok(def);
    }
    parse_u64_val(v).ok_or_else(|| Problem::invalid(format!("invalid uint64 field: {key}")))
}

fn parse_u64_val(v: &Value) -> Option<u64> {
    if let Some(n) = v.as_u64() {
        return Some(n);
    }
    if let Some(s) = v.as_str() {
        if !s.is_empty() && s.bytes().all(|b| b.is_ascii_digit()) {
            return s.parse::<u64>().ok();
        }
    }
    None
}

fn parse_labels(req: &Value) -> Vec<Label> {
    let mut out = Vec::new();
    if let Some(arr) = lookup_param(req, "labels").and_then(|v| v.as_array()) {
        for el in arr {
            if let Some(o) = el.as_object() {
                let key = o
                    .get("key")
                    .and_then(|v| v.as_str())
                    .unwrap_or("")
                    .to_string();
                let value = o
                    .get("value")
                    .and_then(|v| v.as_str())
                    .unwrap_or("")
                    .to_string();
                out.push(Label { key, value });
            }
        }
    }
    out
}

fn row_plain_text(row: &side2_proto::Row) -> String {
    let mut out = String::new();
    for c in &row.cells {
        if c.wide == 2 {
            continue;
        }
        if c.grapheme.is_empty() {
            out.push(' ');
        } else {
            for &cp in &c.grapheme {
                if let Some(ch) = char::from_u32(cp) {
                    out.push(ch);
                }
            }
        }
    }
    out.trim_end_matches(' ').to_string()
}

fn is_valid_agent_field(s: &str, max: usize) -> bool {
    !s.is_empty()
        && s.len() <= max
        && s.bytes().all(|b| {
            b.is_ascii_alphanumeric() || matches!(b, b'-' | b'.' | b'_' | b':')
        })
}

fn parse_canonical_agent_u64(v: &Value, allow_zero: bool) -> Option<u64> {
    let n = if let Some(u) = v.as_u64() {
        u
    } else if let Some(s) = v.as_str() {
        let parsed = s.parse::<u64>().ok()?;
        if parsed.to_string() != s {
            return None;
        }
        parsed
    } else {
        return None;
    };
    if n == 0 && !allow_zero {
        None
    } else {
        Some(n)
    }
}

fn parse_agent_envelope(raw: &Value, local_host: &str) -> Result<Value, Problem> {
    let obj = raw
        .as_object()
        .ok_or_else(|| Problem::invalid("invalid agent request"))?;
    let id_ok = obj
        .get("id")
        .is_some_and(|v| v.is_string() || v.is_u64());
    if !id_ok {
        return Err(Problem::invalid("invalid agent request"));
    }
    let op = obj
        .get("type")
        .and_then(|v| v.as_str())
        .filter(|s| is_valid_agent_field(s, 32) && is_agent_method(s))
        .ok_or_else(|| Problem::invalid("invalid agent request"))?;
    let host = if let Some(hv) = obj.get("host") {
        let hs = hv
            .as_str()
            .filter(|s| is_valid_agent_field(s, 128))
            .ok_or_else(|| Problem::invalid("invalid agent request"))?;
        hs.to_string()
    } else {
        local_host.to_string()
    };

    let mut out = serde_json::Map::new();
    out.insert("type".into(), json!(op));
    out.insert("host".into(), json!(host));

    match op {
        "agent.snapshot" => {}
        "agent.watch" => {
            let epoch = obj
                .get("epoch")
                .and_then(|v| parse_canonical_agent_u64(v, false))
                .ok_or_else(|| Problem::invalid("invalid agent request"))?;
            let after = obj
                .get("after")
                .and_then(|v| parse_canonical_agent_u64(v, true))
                .ok_or_else(|| Problem::invalid("invalid agent request"))?;
            out.insert("epoch".into(), json!(epoch.to_string()));
            out.insert("after".into(), json!(after.to_string()));
        }
        "agent.request.get" => {
            let rid = obj
                .get("request_id")
                .and_then(|v| v.as_str())
                .filter(|s| is_valid_agent_field(s, 128))
                .ok_or_else(|| Problem::invalid("invalid agent request"))?;
            out.insert("request_id".into(), json!(rid));
        }
        "agent.launch" => {
            let rid = obj
                .get("request_id")
                .and_then(|v| v.as_str())
                .filter(|s| is_valid_agent_field(s, 128))
                .ok_or_else(|| Problem::invalid("invalid agent request"))?;
            let epoch = obj
                .get("epoch")
                .and_then(|v| parse_canonical_agent_u64(v, false))
                .ok_or_else(|| Problem::invalid("invalid agent request"))?;
            let space_id = obj
                .get("space_id")
                .and_then(|v| parse_canonical_agent_u64(v, false))
                .ok_or_else(|| Problem::invalid("invalid agent request"))?;
            let tab_id = obj
                .get("tab_id")
                .and_then(|v| parse_canonical_agent_u64(v, false))
                .ok_or_else(|| Problem::invalid("invalid agent request"))?;
            let profile_id = obj
                .get("profile_id")
                .and_then(|v| v.as_str())
                .filter(|s| is_valid_agent_field(s, 64))
                .ok_or_else(|| Problem::invalid("invalid agent request"))?;
            out.insert("request_id".into(), json!(rid));
            out.insert("epoch".into(), json!(epoch.to_string()));
            out.insert("space_id".into(), json!(space_id.to_string()));
            out.insert("tab_id".into(), json!(tab_id.to_string()));
            out.insert("profile_id".into(), json!(profile_id));
        }
        "agent.message" => {
            let rid = obj
                .get("request_id")
                .and_then(|v| v.as_str())
                .filter(|s| is_valid_agent_field(s, 128))
                .ok_or_else(|| Problem::invalid("invalid agent request"))?;
            let epoch = obj
                .get("epoch")
                .and_then(|v| parse_canonical_agent_u64(v, false))
                .ok_or_else(|| Problem::invalid("invalid agent request"))?;
            let session_id = obj
                .get("session_id")
                .and_then(|v| parse_canonical_agent_u64(v, false))
                .ok_or_else(|| Problem::invalid("invalid agent request"))?;
            let session_ref = obj
                .get("session_ref")
                .and_then(|v| v.as_str())
                .filter(|s| is_valid_agent_field(s, 128))
                .ok_or_else(|| Problem::invalid("invalid agent request"))?;
            let text = obj
                .get("text")
                .and_then(|v| v.as_str())
                .filter(|s| valid_agent_text(s))
                .ok_or_else(|| Problem::invalid("invalid agent request"))?;
            out.insert("request_id".into(), json!(rid));
            out.insert("epoch".into(), json!(epoch.to_string()));
            out.insert("session_id".into(), json!(session_id.to_string()));
            out.insert("session_ref".into(), json!(session_ref));
            out.insert("text".into(), json!(text));
        }
        _ => return Err(Problem::invalid("invalid agent request")),
    }

    for k in obj.keys() {
        if k != "id" && !out.contains_key(k) {
            return Err(Problem::invalid("invalid agent request"));
        }
    }
    Ok(Value::Object(out))
}

fn agent_receipt(req: &Value) -> Value {
    let mut r = json!({
        "request_id": req["request_id"],
        "host": req["host"],
        "method": req["type"],
        "epoch": req["epoch"],
        "status": "uncertain",
    });
    for key in ["space_id", "tab_id", "profile_id", "session_id", "session_ref"] {
        if let Some(v) = req.get(key) {
            r[key] = v.clone();
        }
    }
    r
}

impl DaemonServer {
    pub(crate) fn collect_ws_terminal_infos(&mut self) -> Vec<WsV2TerminalInfo> {
        let sids: Vec<SessionId> = self.terminals.keys().copied().collect();
        let mut out = Vec::with_capacity(sids.len());
        for sid in sids {
            let ag = self.resolved_status(sid).unwrap_or_default();
            if let Some(t) = self.terminals.get(&sid) {
                let ts = ws_terminal_timestamps_or_default(&self.session_timestamps, sid);
                out.push(WsV2TerminalInfo {
                    summary: t.summary.clone(),
                    created_at_ms: ts.created_at_ms,
                    last_activity_ms: ts.last_activity_ms,
                    attention: t.attention,
                    unread: t.unread,
                    agent: ag,
                });
            }
        }
        out
    }

    pub(crate) fn audit_ws(
        &self,
        caller: &CallerContext,
        host: &str,
        op: &str,
        scope: &str,
        target: &str,
        decision: &str,
        outcome: &str,
    ) {
        self.audit.record(&AuditEntry {
            ts_ms: wall_now_ms(),
            principal: if caller.principal.is_empty() {
                "anonymous".into()
            } else {
                caller.principal.clone()
            },
            token_id: caller.token_id.clone(),
            host: host.to_string(),
            op: op.to_string(),
            scope: scope.to_string(),
            target: target.to_string(),
            decision: decision.to_string(),
            outcome: outcome.to_string(),
        });
    }

    pub(crate) fn handle_ws_v2_message(&mut self, cfd: RawFd, text: &str) {
        let Some((client_id, caller)) = self.ws_v2.client_info(cfd) else {
            return;
        };

        let req: Value = match serde_json::from_str::<Value>(text) {
            Ok(v) if v.is_object() => v,
            _ => {
                self.ws_v2.send_client_json(
                    &self.ep,
                    cfd,
                    &json_err_response(&Value::Null, "invalid", "expected JSON object request"),
                );
                return;
            }
        };

        let req_id = req.get("id").cloned().unwrap_or(Value::Null);
        if !req_id.is_null() && !req_id.is_string() && !req_id.is_u64() {
            self.ws_v2.send_client_json(
                &self.ep,
                cfd,
                &json_err_response(&Value::Null, "invalid", "invalid request id"),
            );
            return;
        }
        let Some(method) = req.get("type").and_then(|v| v.as_str()) else {
            self.ws_v2.send_client_json(
                &self.ep,
                cfd,
                &json_err_response(&req_id, "invalid", "missing string 'type' field"),
            );
            return;
        };
        let method = method.to_string();

        if let Some(hv) = req.get("host") {
            if !hv.is_string() {
                self.ws_v2.send_client_json(
                    &self.ep,
                    cfd,
                    &json_err_response(&req_id, "invalid", "invalid host field"),
                );
                return;
            }
        }
        let target_host = req
            .get("host")
            .and_then(|v| v.as_str())
            .unwrap_or("")
            .to_string();
        let is_agent = is_agent_method(&method);
        if is_agent {
            if has_duplicate_top_level_json_key(text)
                || text.len() > 16384
                || (req.get("host").is_some() && target_host.is_empty())
            {
                self.ws_v2.send_client_json(
                    &self.ep,
                    cfd,
                    &json_err_response(&req_id, "invalid", "invalid agent envelope"),
                );
                return;
            }
        }
        let remote_host = !target_host.is_empty() && target_host != self.local_host;
        let eff_host = if remote_host {
            target_host.clone()
        } else {
            self.local_host.clone()
        };

        let op_spec = match authorize_ws_v2_method(&caller, &method, remote_host) {
            Ok(spec) => spec,
            Err(e) => {
                self.audit_ws(&caller, &eff_host, &method, "scope", &method, "deny", "permission_denied");
                self.ws_v2.send_client_json(
                    &self.ep,
                    cfd,
                    &json_err_response(&req_id, map_problem_code(&e), &e.message),
                );
                return;
            }
        };

        if (method.starts_with("token.") || method.starts_with("mesh."))
            && (remote_host
                || caller.resource_scoped()
                || !allows_host(&caller, &self.local_host))
        {
            self.audit_ws(&caller, &eff_host, &method, "scope", &method, "deny", "permission_denied");
            self.ws_v2.send_client_json(
                &self.ep,
                cfd,
                &json_err_response(
                    &req_id,
                    "permission_denied",
                    "permission_denied: administration requires local host grant",
                ),
            );
            return;
        }

        if is_agent {
            self.handle_agent_v1_ws(
                cfd,
                client_id,
                &req_id,
                &req,
                &caller,
                &format_scopes(op_spec.required_scopes),
            );
            return;
        }

        if method == "image.upload" && req.get("host").is_some() {
            let valid_host = !target_host.is_empty()
                && target_host
                    .bytes()
                    .all(|b| b.is_ascii_alphanumeric() || matches!(b, b'-' | b'_' | b'.'));
            if !valid_host {
                self.ws_v2.send_client_json(
                    &self.ep,
                    cfd,
                    &json_err_response(&req_id, "invalid", "expected a canonical image destination"),
                );
                return;
            }
        }

        let scope_text = format_scopes(op_spec.required_scopes);
        let should_audit = op_spec.kind != OpKind::Read
            || matches!(
                method.as_str(),
                "terminal.attach"
                    | "terminal.scrollback"
                    | "transcript.subscribe"
                    | "image.fetch"
                    | "token.list"
                    | "mesh.list"
                    | "mesh.identity"
            );

        if remote_host {
            self.dispatch_remote_ws_v2(
                cfd,
                client_id,
                &req_id,
                &method,
                &req,
                &target_host,
                &caller,
                &scope_text,
                should_audit,
            );
            return;
        }

        let mut audit_target = method.clone();
        let res = if method.starts_with("mesh.") {
            self.dispatch_mesh_ws_v2(
                cfd,
                client_id,
                &req_id,
                &method,
                &req,
                &caller,
                &scope_text,
                &mut audit_target,
            )
        } else {
            self.dispatch_local_ws_v2(
                cfd,
                client_id,
                &req_id,
                &method,
                &req,
                &caller,
                &mut audit_target,
            )
        };
        match res {
            Ok(Some(payload)) => {
                if should_audit {
                    self.audit_ws(&caller, &eff_host, &method, &scope_text, &audit_target, "allow", "ok");
                }
                self.ws_v2
                    .send_client_json(&self.ep, cfd, &json_ok_response(&req_id, payload));
            }
            Ok(None) => {
                // Response already sent or deferred (e.g. attach + frame, async transcript lookup)
            }
            Err(e) => {
                let code = map_problem_code(&e);
                if code == "permission_denied" || method == "mesh.config_publish" {
                    self.audit_ws(
                        &caller,
                        &eff_host,
                        &method,
                        &scope_text,
                        &audit_target,
                        "deny",
                        code,
                    );
                } else if should_audit {
                    self.audit_ws(&caller, &eff_host, &method, &scope_text, &audit_target, "allow", code);
                }
                self.ws_v2
                    .send_client_json(&self.ep, cfd, &json_err_response(&req_id, code, &e.message));
            }
        }
    }

    #[allow(clippy::too_many_arguments)]
    fn dispatch_local_ws_v2(
        &mut self,
        cfd: RawFd,
        client_id: u64,
        req_id: &Value,
        method: &str,
        req: &Value,
        caller: &CallerContext,
        audit_target: &mut String,
    ) -> Result<Option<Value>, Problem> {
        let local_host = self.local_host.clone();
        let check_session = |srv: &Self, sid: SessionId, target: &mut String| -> Result<(), Problem> {
            let owning_sp = find_session_space_id(srv.store.workspace(), sid);
            enforce_resource(caller, &srv.local_host, owning_sp, Some(sid.0))?;
            *target = format!("session:{}", sid.0);
            Ok(())
        };

        match method {
            "ping" => {
                let nonce = lookup_param(req, "nonce").cloned().unwrap_or(Value::Null);
                Ok(Some(json!({
                    "nonce": nonce,
                    "server_ms": steady_now_ms(),
                    "epoch": self.ws_v2.epoch.to_string(),
                    "cursor": self.ws_v2.cursor.to_string(),
                })))
            }
            "resume" => {
                let req_epoch = req_u64(req, "epoch")?;
                let req_cursor = req_u64(req, "cursor")?;
                let (resync, items) = self.ws_v2.resume_ring(req_epoch, req_cursor);
                let mut events = Vec::new();
                if !resync {
                    for (seq, ev) in items {
                        if let Some(mut env) =
                            serialize_ws_event(&ev, seq, self.ws_v2.epoch, &local_host)
                        {
                            let allowed = match &ev {
                                Message::WorkspaceStateUpdated(w) => {
                                    if has_scopes(caller, Scope::WORKSPACE_READ)
                                        && allows_host(caller, &local_host)
                                    {
                                        if caller.resource_scoped() {
                                            env["payload"] = json_workspace(
                                                &filter_workspace_for_caller(&w.state, caller),
                                            );
                                        }
                                        true
                                    } else {
                                        false
                                    }
                                }
                                Message::TerminalLifecycleEvent(e) => {
                                    has_scopes(caller, Scope::TERM_META)
                                        && allows_host(caller, &local_host)
                                        && allows_session(
                                            caller,
                                            e.session_id.0,
                                            find_session_space_id(self.store.workspace(), e.session_id),
                                        )
                                }
                                Message::TerminalStatusUpdate(t) => {
                                    has_scopes(caller, Scope::TERM_META)
                                        && allows_host(caller, &local_host)
                                        && allows_session(
                                            caller,
                                            t.session_id.0,
                                            find_session_space_id(self.store.workspace(), t.session_id),
                                        )
                                }
                                Message::AgentStatusUpdate(a) => {
                                    has_scopes(caller, Scope::TERM_META)
                                        && allows_host(caller, &local_host)
                                        && allows_session(
                                            caller,
                                            a.session_id.0,
                                            find_session_space_id(self.store.workspace(), a.session_id),
                                        )
                                }
                                Message::PromptV2Opened(p) => {
                                    has_scopes(caller, Scope::PROMPT_READ)
                                        && allows_host(caller, &local_host)
                                        && (!caller.resource_scoped()
                                            || (p.session_id.0 != 0
                                                && allows_session(
                                                    caller,
                                                    p.session_id.0,
                                                    find_session_space_id(
                                                        self.store.workspace(),
                                                        p.session_id,
                                                    ),
                                                )))
                                }
                                Message::PromptV2Result(r) => {
                                    let psid = self.mcp.prompt_session(r.prompt_id, r.prompt_epoch);
                                    has_scopes(caller, Scope::PROMPT_READ)
                                        && allows_host(caller, &local_host)
                                        && (!caller.resource_scoped()
                                            || (psid.0 != 0
                                                && allows_session(
                                                    caller,
                                                    psid.0,
                                                    find_session_space_id(
                                                        self.store.workspace(),
                                                        psid,
                                                    ),
                                                )))
                                }
                                _ => false,
                            };
                            if allowed {
                                events.push(env);
                            }
                        }
                    }
                }
                Ok(Some(json!({
                    "resync_required": resync,
                    "epoch": self.ws_v2.epoch.to_string(),
                    "cursor": self.ws_v2.cursor.to_string(),
                    "events": events,
                })))
            }
            "workspace.get" => {
                enforce_resource(caller, &local_host, None, None)?;
                let mut ws = json_workspace(&filter_workspace_for_caller(self.store.workspace(), caller));
                ws["host"] = json!(local_host);
                Ok(Some(ws))
            }
            "workspace.recover_sessions" => {
                let target_sid = if let Some(sv) = lookup_param(req, "session_id").filter(|v| !v.is_null()) {
                    let raw = parse_u64_val(sv)
                        .filter(|&v| v > 0)
                        .ok_or_else(|| Problem::invalid("session_id must be non-zero"))?;
                    let sid = SessionId(raw);
                    check_session(self, sid, audit_target)?;
                    Some(sid)
                } else {
                    enforce_resource(caller, &local_host, None, None)?;
                    None
                };
                let dry_run = req_bool(req, "dry_run", false)?;
                if target_sid.is_none() && !dry_run && caller.resource_scoped() {
                    return Err(Problem::invalid(
                        "permission_denied: constrained token must specify session_id for workspace.recover_sessions",
                    ));
                }
                let st = self.run_recover_sessions(target_sid, dry_run);
                let filter_sid = |sid: SessionId, spid: SpaceId| {
                    allows_session(caller, sid.0, if spid.0 != 0 { Some(spid.0) } else { None })
                };
                let mut pending = Vec::new();
                for p in st.pending {
                    if !filter_sid(p.session_id, p.space_id) {
                        continue;
                    }
                    let mut item = json!({
                        "session_id": p.session_id.0.to_string(),
                        "space_id": p.space_id.0.to_string(),
                        "tab_id": p.tab_id.0.to_string(),
                        "pane_name": p.pane_name,
                        "template_name": p.template_name,
                        "harness": p.harness,
                        "external_session_id": p.external_session_id,
                        "cwd": p.cwd,
                    });
                    if !p.holder_error.is_empty() {
                        item["kind"] = json!("holder");
                        item["error"] = json!(p.holder_error);
                    }
                    pending.push(item);
                }
                let mut recovered = Vec::new();
                for r in st.recovered {
                    if !filter_sid(r.session_id, r.space_id) {
                        continue;
                    }
                    recovered.push(json!({
                        "session_id": r.session_id.0.to_string(),
                        "space_id": r.space_id.0.to_string(),
                        "tab_id": r.tab_id.0.to_string(),
                        "pane_name": r.pane_name,
                        "template_name": r.template_name,
                        "harness": r.harness,
                        "external_session_id": r.external_session_id,
                        "cwd": r.cwd,
                    }));
                }
                let mut failed = Vec::new();
                for f in st.failed {
                    if !filter_sid(f.session_id, f.space_id) {
                        continue;
                    }
                    failed.push(json!({
                        "session_id": f.session_id.0.to_string(),
                        "space_id": f.space_id.0.to_string(),
                        "tab_id": f.tab_id.0.to_string(),
                        "pane_name": f.pane_name,
                        "template_name": f.template_name,
                        "harness": f.harness,
                        "external_session_id": f.external_session_id,
                        "cwd": f.cwd,
                        "error": f.error,
                    }));
                }
                Ok(Some(json!({
                    "mode": reboot_recovery_mode_str(st.mode),
                    "pending": pending,
                    "recovered": recovered,
                    "failed": failed,
                })))
            }
            "space.select" | "tab.select" | "tab.update" | "agent.list"
            | "buffer.list" | "buffer.open" | "buffer.get" | "buffer.proposals"
            | "buffer.highlights" | "buffer.diagnostics" | "buffer.annotations"
            | "buffer.resolve" | "fleet.peer.upsert" | "fleet.peer.remove"
            | "fleet.peer.reconnect" => {
                if caller.auth_kind != "uds_peercred" || caller.resource_scoped() {
                    return Err(Problem::invalid("permission_denied: local desktop required"));
                }
                enforce_resource(caller, &local_host, None, None)?;
                match method {
                    "space.select" => {
                        let spid = SpaceId(req_u64(req, "space_id")?);
                        let ws = self.store.space_select(spid)?;
                        self.emit(
                            Message::WorkspaceStateUpdated(WorkspaceStateUpdated { state: ws }),
                            None,
                        );
                        Ok(Some(json!({"applied": true})))
                    }
                    "tab.select" => {
                        let spid = SpaceId(req_u64(req, "space_id")?);
                        let tid = TabId(req_u64(req, "tab_id")?);
                        let _ = self.store.tab_select(&TabSelect {
                            space_id: spid,
                            tab_id: tid,
                        })?;
                        let ws = self.store.workspace().clone();
                        self.emit(
                            Message::WorkspaceStateUpdated(WorkspaceStateUpdated { state: ws }),
                            None,
                        );
                        self.recover_pending_for_tab(tid);
                        Ok(Some(json!({"applied": true})))
                    }
                    "tab.update" => {
                        let tid = TabId(req_u64(req, "tab_id")?);
                        let rev = req_u64(req, "workspace_rev")?;
                        let active = req_u64(req, "active_leaf")?;
                        let nodes_arr = lookup_param(req, "nodes")
                            .and_then(|v| v.as_array())
                            .filter(|a| !a.is_empty() && a.len() <= 64 && (active as usize) < a.len())
                            .ok_or_else(|| Problem::invalid("invalid flat tab"))?;
                        if self.store.workspace().workspace_rev != rev {
                            return Err(Problem::new(
                                ErrorCode::RevisionConflict,
                                "workspace changed",
                            ));
                        }
                        let mut tab = self
                            .store
                            .workspace()
                            .tabs
                            .iter()
                            .find(|t| t.tab_id == tid)
                            .cloned()
                            .ok_or_else(|| Problem::missing("unknown tab"))?;
                        flatten_tab_nodes(&mut tab);
                        let mut next = Vec::with_capacity(nodes_arr.len());
                        for node in nodes_arr {
                            if node.get("origin").is_some() {
                                let idx = parse_u64_field(node, "origin")? as usize;
                                if idx >= tab.nodes.len() {
                                    return Err(Problem::invalid("invalid shell origin"));
                                }
                                next.push(tab.nodes[idx].clone());
                            } else {
                                let kind = match node.get("kind").and_then(|v| v.as_str()) {
                                    Some("editor") => PaneKind::Editor,
                                    Some("custom") => PaneKind::Custom,
                                    _ => PaneKind::Terminal,
                                };
                                next.push(SplitNode {
                                    is_split: false,
                                    vertical: false,
                                    ratio_milli: 500,
                                    first: 0,
                                    second: 0,
                                    kind,
                                    session_id: SessionId(
                                        parse_opt_u64_field(node, "session_id")?.unwrap_or(0),
                                    ),
                                    buffer_id: side2_proto::BufferId(
                                        parse_opt_u64_field(node, "buffer_id")?.unwrap_or(0),
                                    ),
                                    pane_name: node
                                        .get("pane_name")
                                        .and_then(|v| v.as_str())
                                        .unwrap_or("")
                                        .to_string(),
                                    keep: KeepSpec::default(),
                                });
                            }
                        }
                        let title = req_str_opt(req, "title")?.unwrap_or(tab.title);
                        let pinned = req_bool(req, "pinned", tab.pinned)?;
                        let before = self.store.referenced_sessions();
                        let updated = self.store.tab_update(&TabUpdate {
                            tab_id: tid,
                            title,
                            pinned,
                            active_leaf: active as u32,
                            nodes: next,
                            labels: tab.labels,
                            meta_json: tab.meta_json,
                        })?;
                        let ws = self.store.workspace().clone();
                        self.emit(
                            Message::WorkspaceStateUpdated(WorkspaceStateUpdated { state: ws }),
                            None,
                        );
                        self.emit_detached_terminals(&before, "pane_detached");
                        Ok(Some(json_tab(&updated)))
                    }
                    "agent.list" => {
                        let sids: Vec<SessionId> = self.terminals.keys().copied().collect();
                        let mut agents = Vec::new();
                        for sid in sids {
                            if let Some(a) = self.resolved_status(sid) {
                                let ts = ws_terminal_timestamps_or_default(&self.session_timestamps, sid);
                                let mut item = json!({
                                    "session_id": a.session_id.0.to_string(),
                                    "agent_state": crate::ws_v2::agent_state_str(a.state),
                                    "source": a.source.strip_suffix("+question").unwrap_or(&a.source),
                                    "question_pending": a.source.ends_with("+question") || a.source == "screen:question",
                                    "detail": a.detail,
                                    "harness": a.harness,
                                    "external_session_id": a.external_session_id,
                                    "seq": a.seq.to_string(),
                                });
                                if ts.created_at_ms > 0 {
                                    item["created_at_ms"] = json!(ts.created_at_ms);
                                }
                                if ts.last_activity_ms > 0 {
                                    item["last_activity_ms"] = json!(ts.last_activity_ms);
                                }
                                agents.push(item);
                            }
                        }
                        Ok(Some(json!({"agents": agents})))
                    }
                    "buffer.list" => Ok(Some(json!({"buffers": []}))),
                    "buffer.highlights" | "buffer.diagnostics" | "buffer.proposals"
                    | "buffer.annotations" => Ok(Some(json!({"items": []}))),
                    "fleet.peer.upsert" => {
                        let spec = side2_proto::FleetPeerSpec {
                            id: req_str(req, "id")?,
                            label: req_str_opt(req, "label")?.unwrap_or_default(),
                            ssh: req_str_opt(req, "ssh")?.unwrap_or_default(),
                            ssh_fallbacks: lookup_param(req, "ssh_fallbacks")
                                .and_then(|v| v.as_array())
                                .map(|a| {
                                    a.iter()
                                        .filter_map(|e| e.as_str().map(String::from))
                                        .collect()
                                })
                                .unwrap_or_default(),
                            cmd: lookup_param(req, "cmd")
                                .and_then(|v| v.as_array())
                                .map(|a| {
                                    a.iter()
                                        .filter_map(|e| e.as_str().map(String::from))
                                        .collect()
                                })
                                .unwrap_or_default(),
                            auto_connect: req_bool(req, "auto_connect", true)?,
                        };
                        let info = self.fleet.upsert_peer(&self.ep, spec)?;
                        self.drain_fleet_actions();
                        Ok(Some(crate::ws_v2_mesh::json_fleet_peer_host(&info)))
                    }
                    "fleet.peer.remove" => {
                        let id = req_str(req, "id")?;
                        self.fleet.remove_peer(&self.ep, &id)?;
                        self.drain_fleet_actions();
                        Ok(Some(json!({"id": id, "removed": true})))
                    }
                    "fleet.peer.reconnect" => {
                        let id = req_str(req, "id")?;
                        self.fleet.reconnect_peer(&self.ep, &id)?;
                        self.drain_fleet_actions();
                        Ok(Some(json!({"id": id, "reconnecting": true})))
                    }
                    _ => Err(Problem::invalid("editor operation unsupported in this build")),
                }
            }
            "space.create" => {
                enforce_resource(caller, &local_host, None, None)?;
                if !caller.allowed_space_ids.is_empty() {
                    return Err(Problem::invalid(
                        "permission_denied: space-constrained token cannot create spaces",
                    ));
                }
                let sc = SpaceCreate {
                    name: req_str(req, "name")?,
                    cwd: req_str_opt(req, "cwd")?.unwrap_or_default(),
                    labels: parse_labels(req),
                    meta_json: req_str_opt(req, "meta_json")?.unwrap_or_default(),
                };
                *audit_target = "space:new".into();
                let s = self.store.space_create(&sc, true)?;
                let ws = self.store.workspace().clone();
                self.emit(
                    Message::WorkspaceStateUpdated(WorkspaceStateUpdated { state: ws }),
                    None,
                );
                Ok(Some(json_space(&s)))
            }
            "space.rename" => {
                let spid = SpaceId(req_u64(req, "space_id")?);
                enforce_resource(caller, &local_host, Some(spid.0), None)?;
                *audit_target = format!("space:{}", spid.0);
                let name = req_str(req, "name")?;
                let existing = self
                    .store
                    .workspace()
                    .spaces
                    .iter()
                    .find(|s| s.space_id == spid)
                    .cloned()
                    .ok_or_else(|| Problem::missing("unknown space"))?;
                let updated = self.store.space_update(&SpaceUpdate {
                    space_id: spid,
                    name,
                    cwd: existing.cwd,
                    active_tab_id: existing.active_tab_id,
                    labels: existing.labels,
                    meta_json: existing.meta_json,
                })?;
                let ws = self.store.workspace().clone();
                self.emit(
                    Message::WorkspaceStateUpdated(WorkspaceStateUpdated { state: ws }),
                    None,
                );
                Ok(Some(json_space(&updated)))
            }
            "space.delete" => {
                let spid = SpaceId(req_u64(req, "space_id")?);
                enforce_resource(caller, &local_host, Some(spid.0), None)?;
                *audit_target = format!("space:{}", spid.0);
                let before = self.store.referenced_sessions();
                self.store.space_delete(spid)?;
                let ws = self.store.workspace().clone();
                self.emit(
                    Message::WorkspaceStateUpdated(WorkspaceStateUpdated { state: ws }),
                    None,
                );
                self.emit_detached_terminals(&before, "space_deleted");
                Ok(Some(json!({"deleted": true, "space_id": spid.0.to_string()})))
            }
            "tab.create" => {
                let spid = SpaceId(req_u64(req, "space_id")?);
                enforce_resource(caller, &local_host, Some(spid.0), None)?;
                *audit_target = format!("space:{}", spid.0);
                let title = req_str(req, "title")?;
                let pinned = req_bool(req, "pinned", false)?;
                let labels = parse_labels(req);
                let meta_json = req_str_opt(req, "meta_json")?.unwrap_or_default();
                let mut nodes = Vec::new();
                if let Some(arr) = lookup_param(req, "nodes").and_then(|v| v.as_array()) {
                    for el in arr {
                        let Some(o) = el.as_object() else {
                            continue;
                        };
                        let is_split = o.get("is_split").and_then(|v| v.as_bool()).unwrap_or(false);
                        let kind = match o.get("kind").and_then(|v| v.as_str()) {
                            Some("editor") => PaneKind::Editor,
                            Some("custom") => PaneKind::Custom,
                            _ => PaneKind::Terminal,
                        };
                        let sid = SessionId(
                            o.get("session_id").and_then(parse_u64_val).unwrap_or(0),
                        );
                        if !is_split && kind == PaneKind::Terminal && sid.0 != 0 {
                            check_session(self, sid, audit_target)?;
                        }
                        nodes.push(SplitNode {
                            is_split,
                            vertical: o.get("vertical").and_then(|v| v.as_bool()).unwrap_or(false),
                            ratio_milli: o
                                .get("ratio_milli")
                                .and_then(|v| v.as_u64())
                                .unwrap_or(500) as u32,
                            first: o.get("first").and_then(|v| v.as_u64()).unwrap_or(0) as u32,
                            second: o.get("second").and_then(|v| v.as_u64()).unwrap_or(0) as u32,
                            kind,
                            session_id: sid,
                            buffer_id: side2_proto::BufferId(
                                o.get("buffer_id").and_then(parse_u64_val).unwrap_or(0),
                            ),
                            pane_name: o
                                .get("pane_name")
                                .and_then(|v| v.as_str())
                                .unwrap_or("")
                                .to_string(),
                            keep: KeepSpec::default(),
                        });
                    }
                }
                if nodes.is_empty() {
                    let sid = SessionId(req_u64_def(req, "session_id", 0)?);
                    if sid.0 != 0 {
                        check_session(self, sid, audit_target)?;
                    }
                    nodes.push(SplitNode {
                        is_split: false,
                        vertical: false,
                        ratio_milli: 500,
                        first: 0,
                        second: 0,
                        kind: PaneKind::Terminal,
                        session_id: sid,
                        buffer_id: Default::default(),
                        pane_name: req_str_opt(req, "pane_name")?.unwrap_or_default(),
                        keep: KeepSpec::default(),
                    });
                }
                let mut dummy = 0u32;
                flatten_split_nodes(&mut nodes, &mut dummy);
                let tab = self.store.tab_create(
                    &TabCreate {
                        space_id: spid,
                        title,
                        pinned,
                        nodes,
                        labels,
                        meta_json,
                    },
                    true,
                )?;
                let ws = self.store.workspace().clone();
                self.emit(
                    Message::WorkspaceStateUpdated(WorkspaceStateUpdated { state: ws }),
                    None,
                );
                Ok(Some(json_tab(&tab)))
            }
            "tab.rename" => {
                let tid = TabId(req_u64(req, "tab_id")?);
                let title = req_str(req, "title")?;
                let existing = self
                    .store
                    .workspace()
                    .tabs
                    .iter()
                    .find(|t| t.tab_id == tid)
                    .cloned();
                let Some(existing) = existing else {
                    if !caller.allowed_space_ids.is_empty() {
                        return Err(Problem::invalid("permission_denied: tab not permitted"));
                    }
                    return Err(Problem::missing("unknown tab"));
                };
                enforce_resource(caller, &local_host, Some(existing.space_id.0), None)?;
                *audit_target = format!("tab:{}", tid.0);
                let updated = self.store.tab_update(&TabUpdate {
                    tab_id: tid,
                    title,
                    pinned: existing.pinned,
                    active_leaf: existing.active_leaf,
                    nodes: existing.nodes,
                    labels: existing.labels,
                    meta_json: existing.meta_json,
                })?;
                let ws = self.store.workspace().clone();
                self.emit(
                    Message::WorkspaceStateUpdated(WorkspaceStateUpdated { state: ws }),
                    None,
                );
                Ok(Some(json_tab(&updated)))
            }
            "tab.close" => {
                let tid = TabId(req_u64(req, "tab_id")?);
                let tab_sp = self
                    .store
                    .workspace()
                    .tabs
                    .iter()
                    .find(|t| t.tab_id == tid)
                    .map(|t| t.space_id.0);
                if tab_sp.is_none() && !caller.allowed_space_ids.is_empty() {
                    return Err(Problem::invalid("permission_denied: tab not permitted"));
                }
                enforce_resource(caller, &local_host, tab_sp, None)?;
                *audit_target = format!("tab:{}", tid.0);
                let before = self.store.referenced_sessions();
                self.store.tab_close(tid)?;
                let ws = self.store.workspace().clone();
                self.emit(
                    Message::WorkspaceStateUpdated(WorkspaceStateUpdated { state: ws }),
                    None,
                );
                self.emit_detached_terminals(&before, "tab_closed");
                Ok(Some(json!({"closed": true, "tab_id": tid.0.to_string()})))
            }
            "tab.add_shell" => {
                let tid = TabId(req_u64(req, "tab_id")?);
                if !caller.allowed_session_ids.is_empty() {
                    return Err(Problem::invalid(
                        "permission_denied: session-constrained token cannot create shells",
                    ));
                }
                let mut pane_name = req_str_opt(req, "name")?.unwrap_or_default();
                if pane_name.is_empty() {
                    pane_name = req_str_opt(req, "pane_name")?.unwrap_or_default();
                }
                if pane_name.len() > 256 || !valid_utf8(pane_name.as_bytes()) {
                    return Err(Problem::invalid("invalid shell name"));
                }
                let req_cwd = req_str_opt(req, "cwd")?.unwrap_or_default();
                if req_cwd.len() > 4096 || req_cwd.as_bytes().contains(&0) {
                    return Err(Problem::invalid("invalid cwd"));
                }
                let cmd_str = req_str_opt(req, "command")?.unwrap_or_default();
                if cmd_str.len() > 8192 || cmd_str.as_bytes().contains(&0) {
                    return Err(Problem::invalid("invalid command"));
                }
                let mut argv = Vec::new();
                if let Some(av) = lookup_param(req, "argv").and_then(|v| v.as_array()) {
                    if !cmd_str.is_empty() {
                        return Err(Problem::invalid("argv and command are mutually exclusive"));
                    }
                    for el in av {
                        let s = el
                            .as_str()
                            .ok_or_else(|| Problem::invalid("argv entries must be strings"))?;
                        argv.push(s.to_string());
                    }
                } else if !cmd_str.is_empty() {
                    let sh = if Path::new("/bin/bash").exists() {
                        "/bin/bash"
                    } else {
                        "/bin/sh"
                    };
                    argv = vec![sh.into(), "-lc".into(), cmd_str];
                }
                let cols = req_u64_def(req, "cols", 80)?.clamp(1, 1000) as u16;
                let rows = req_u64_def(req, "rows", 24)?.clamp(1, 500) as u16;
                *audit_target = format!("tab:{}", tid.0);

                let existing = self
                    .store
                    .workspace()
                    .tabs
                    .iter()
                    .find(|t| t.tab_id == tid)
                    .cloned();
                let Some(mut flat) = existing else {
                    if !caller.allowed_space_ids.is_empty() {
                        return Err(Problem::invalid("permission_denied: tab not permitted"));
                    }
                    return Err(Problem::missing("unknown tab"));
                };
                enforce_resource(caller, &local_host, Some(flat.space_id.0), None)?;
                flatten_tab_nodes(&mut flat);
                if flat.nodes.len() >= 64 {
                    return Err(Problem::limit("tab shell limit reached"));
                }
                let cwd = if !req_cwd.is_empty() {
                    req_cwd
                } else {
                    self.store
                        .workspace()
                        .spaces
                        .iter()
                        .find(|s| s.space_id == flat.space_id && !s.cwd.is_empty())
                        .map(|s| s.cwd.clone())
                        .or_else(|| std::env::var("HOME").ok().filter(|s| !s.is_empty()))
                        .unwrap_or_else(|| "/".into())
                };
                let created = self.create_terminal(
                    &TerminalCreate {
                        cols,
                        rows,
                        cwd: cwd.clone(),
                        argv: argv.clone(),
                    },
                    None,
                )?;
                let new_idx = flat.nodes.len() as u32;
                flat.nodes.push(SplitNode {
                    is_split: false,
                    vertical: false,
                    ratio_milli: 500,
                    first: 0,
                    second: 0,
                    kind: PaneKind::Terminal,
                    session_id: created.session_id,
                    buffer_id: Default::default(),
                    pane_name: pane_name.clone(),
                    keep: KeepSpec {
                        enabled: argv.is_empty(),
                        template_name: if argv.is_empty() {
                            "shell".into()
                        } else {
                            String::new()
                        },
                        cwd,
                        argv,
                        harness: String::new(),
                        external_session_id: String::new(),
                    },
                });
                let updated = self.store.tab_update(&TabUpdate {
                    tab_id: flat.tab_id,
                    title: flat.title,
                    pinned: flat.pinned,
                    active_leaf: new_idx,
                    nodes: flat.nodes,
                    labels: flat.labels,
                    meta_json: flat.meta_json,
                })?;
                let ws = self.store.workspace().clone();
                self.emit(
                    Message::WorkspaceStateUpdated(WorkspaceStateUpdated { state: ws }),
                    None,
                );
                let ts = ws_terminal_timestamps_or_default(&self.session_timestamps, created.session_id);
                let mut payload = json!({
                    "tab_id": updated.tab_id.0.to_string(),
                    "session_id": created.session_id.0.to_string(),
                    "pane_name": pane_name,
                    "active_leaf": updated.active_leaf,
                    "active_shell_index": updated.active_leaf,
                });
                if ts.created_at_ms > 0 {
                    payload["created_at_ms"] = json!(ts.created_at_ms);
                }
                if ts.last_activity_ms > 0 {
                    payload["last_activity_ms"] = json!(ts.last_activity_ms);
                }
                Ok(Some(payload))
            }
            "tab.select_shell" => {
                let tid = TabId(req_u64(req, "tab_id")?);
                let req_sid = lookup_param(req, "session_id")
                    .filter(|v| !v.is_null())
                    .map(|v| {
                        parse_u64_val(v)
                            .filter(|&n| n > 0)
                            .ok_or_else(|| Problem::invalid("invalid session_id"))
                    })
                    .transpose()?;
                let req_idx = lookup_param(req, "index")
                    .filter(|v| !v.is_null())
                    .map(|v| {
                        v.as_u64()
                            .filter(|&n| n <= 64)
                            .map(|n| n as u32)
                            .ok_or_else(|| Problem::invalid("shell index out of range"))
                    })
                    .transpose()?;
                if req_sid.is_none() && req_idx.is_none() {
                    return Err(Problem::invalid(
                        "tab.select_shell requires session_id or index",
                    ));
                }
                *audit_target = format!("tab:{}", tid.0);
                let existing = self
                    .store
                    .workspace()
                    .tabs
                    .iter()
                    .find(|t| t.tab_id == tid)
                    .cloned();
                let Some(mut flat) = existing else {
                    if !caller.allowed_space_ids.is_empty() {
                        return Err(Problem::invalid("permission_denied: tab not permitted"));
                    }
                    return Err(Problem::missing("unknown tab"));
                };
                flatten_tab_nodes(&mut flat);
                let target_idx = if let Some(rs) = req_sid {
                    flat.nodes
                        .iter()
                        .position(|n| n.kind == PaneKind::Terminal && n.session_id.0 == rs)
                        .map(|i| i as u32)
                        .ok_or_else(|| Problem::missing("session not in tab"))?
                } else {
                    let idx = req_idx.unwrap();
                    if (idx as usize) >= flat.nodes.len() {
                        return Err(Problem::invalid("shell index out of range"));
                    }
                    idx
                };
                let sel_sid = {
                    let n = &flat.nodes[target_idx as usize];
                    if n.kind == PaneKind::Terminal && n.session_id.0 != 0 {
                        Some(n.session_id.0)
                    } else {
                        None
                    }
                };
                enforce_resource(caller, &local_host, Some(flat.space_id.0), sel_sid)?;
                let updated = self.store.tab_update(&TabUpdate {
                    tab_id: flat.tab_id,
                    title: flat.title,
                    pinned: flat.pinned,
                    active_leaf: target_idx,
                    nodes: flat.nodes,
                    labels: flat.labels,
                    meta_json: flat.meta_json,
                })?;
                let ws = self.store.workspace().clone();
                self.emit(
                    Message::WorkspaceStateUpdated(WorkspaceStateUpdated { state: ws }),
                    None,
                );
                Ok(Some(json!({
                    "tab_id": updated.tab_id.0.to_string(),
                    "active_leaf": updated.active_leaf,
                    "active_shell_index": updated.active_leaf,
                    "session_id": sel_sid.map(|v| json!(v.to_string())).unwrap_or(Value::Null),
                })))
            }
            "terminal.list" => {
                enforce_resource(caller, &local_host, None, None)?;
                let infos = self.collect_ws_terminal_infos();
                let ws = self.store.workspace();
                let mut arr = Vec::new();
                for ti in &infos {
                    let sp = find_session_space_id(ws, ti.summary.session_id);
                    if !allows_session(caller, ti.summary.session_id.0, sp) {
                        continue;
                    }
                    let mut entry = json_terminal_info(ti);
                    entry["host"] = json!(local_host);
                    arr.push(entry);
                }
                Ok(Some(json!({
                    "host": local_host,
                    "terminals": arr,
                })))
            }
            "terminal.create" => {
                enforce_resource(caller, &local_host, None, None)?;
                if !caller.allowed_session_ids.is_empty() {
                    return Err(Problem::invalid(
                        "permission_denied: session-constrained token cannot create terminals",
                    ));
                }
                let cols = req_u64_def(req, "cols", 80)?.clamp(1, 1000) as u16;
                let rows = req_u64_def(req, "rows", 24)?.clamp(1, 500) as u16;
                let cwd = req_str_opt(req, "cwd")?.unwrap_or_default();
                let mut argv = Vec::new();
                if let Some(av) = lookup_param(req, "argv").and_then(|v| v.as_array()) {
                    for el in av {
                        let s = el
                            .as_str()
                            .ok_or_else(|| Problem::invalid("argv entries must be strings"))?;
                        argv.push(s.to_string());
                    }
                }
                *audit_target = "terminal:new".into();
                let created = self.create_terminal(
                    &TerminalCreate {
                        cols,
                        rows,
                        cwd,
                        argv,
                    },
                    None,
                )?;
                let ts = ws_terminal_timestamps_or_default(&self.session_timestamps, created.session_id);
                let mut payload = json!({
                    "session_id": created.session_id.0.to_string(),
                    "cols": created.frame.cols,
                    "rows": created.frame.rows,
                    "generation": created.frame.generation.0.to_string(),
                    "alive": true,
                    "exit_status": -1,
                });
                if ts.created_at_ms > 0 {
                    payload["created_at_ms"] = json!(ts.created_at_ms);
                }
                if ts.last_activity_ms > 0 {
                    payload["last_activity_ms"] = json!(ts.last_activity_ms);
                }
                Ok(Some(payload))
            }
            "terminal.attach" => {
                let sid = SessionId(req_u64(req, "session_id")?);
                check_session(self, sid, audit_target)?;
                let binary_frames = req_bool(req, "binary_frames", false)?;
                let stream_id = if binary_frames {
                    req_u64_def(req, "stream_id", 0)?
                } else {
                    0
                };
                let has_cols = lookup_param(req, "cols").is_some_and(|v| !v.is_null());
                let has_rows = lookup_param(req, "rows").is_some_and(|v| !v.is_null());
                self.ensure_session_recovered(sid);
                if has_cols && has_rows {
                    if !has_scopes(caller, Scope::TERM_WRITE) {
                        return Err(Problem::invalid(
                            "permission_denied: missing scope [term:write] for resize in terminal.attach",
                        ));
                    }
                    let cols = req_u64(req, "cols")?.clamp(1, 1000) as u16;
                    let rows = req_u64(req, "rows")?.clamp(1, 500) as u16;
                    let _ = self.with_holder_write(sid, |t| {
                        t.resize(&TerminalResize {
                            session_id: sid,
                            cols,
                            rows,
                            cell_w_px: 0,
                            cell_h_px: 0,
                        })
                    });
                }
                let (summary, frame) = {
                    let t = self
                        .terminals
                        .get(&sid)
                        .ok_or_else(|| Problem::missing("unknown terminal"))?;
                    (t.summary.clone(), t.attach(Generation(0)))
                };
                self.ws_v2
                    .attach_client_terminal(cfd, sid, frame.generation, binary_frames, stream_id);
                let ts = ws_terminal_timestamps_or_default(&self.session_timestamps, sid);
                let mut payload = json!({
                    "session_id": sid.0.to_string(),
                    "host": local_host,
                    "attached": true,
                    "cols": frame.cols,
                    "rows": frame.rows,
                    "generation": frame.generation.0.to_string(),
                    "binary_frames": binary_frames,
                    "alive": summary.alive,
                    "exit_status": summary.exit_status,
                });
                if ts.created_at_ms > 0 {
                    payload["created_at_ms"] = json!(ts.created_at_ms);
                }
                if ts.last_activity_ms > 0 {
                    payload["last_activity_ms"] = json!(ts.last_activity_ms);
                }
                self.audit_ws(
                    caller,
                    &local_host,
                    "terminal.attach",
                    "term:read",
                    audit_target,
                    "allow",
                    "ok",
                );
                self.ws_v2
                    .send_client_json(&self.ep, cfd, &json_ok_response(req_id, payload));
                if binary_frames {
                    if let Ok(blob) = encode_stream_frame(&frame, stream_id) {
                        self.ws_v2.send_client_binary(&self.ep, cfd, &blob);
                    }
                } else {
                    let ev = json!({
                        "type": "event",
                        "event": "terminal.frame",
                        "cursor": self.ws_v2.cursor.to_string(),
                        "epoch": self.ws_v2.epoch.to_string(),
                        "host": local_host,
                        "payload": json_terminal_frame(&frame),
                    });
                    self.ws_v2.send_client_json(&self.ep, cfd, &ev);
                }
                Ok(None)
            }
            "terminal.detach" => {
                let sid = SessionId(req_u64(req, "session_id")?);
                self.ws_v2.detach_client_terminal(cfd, sid);
                Ok(Some(json!({
                    "session_id": sid.0.to_string(),
                    "host": local_host,
                    "detached": true,
                })))
            }
            "terminal.input" => {
                let sid = SessionId(req_u64(req, "session_id")?);
                check_session(self, sid, audit_target)?;
                let data = terminal_input_data(req)?;
                self.with_holder_write(sid, |t| t.queue(data.as_bytes()))?;
                self.note_terminal_activity(sid);
                Ok(Some(json!({"session_id": sid.0.to_string()})))
            }
            "terminal.key" => {
                let sid = SessionId(req_u64(req, "session_id")?);
                check_session(self, sid, audit_target)?;
                let action = req_u64_def(req, "action", 1)? as u8;
                let mods = parse_ws_mods(lookup_param(req, "mods"))?;
                let mut utf8 = req_str_opt(req, "utf8")?.unwrap_or_default();
                let key = match lookup_param(req, "key") {
                    None | Some(Value::Null) => 0u32,
                    Some(v) if v.is_u64() => v.as_u64().unwrap() as u32,
                    Some(Value::String(s)) => {
                        if let Ok((k, u)) = parse_ws_key(s, (mods & 1) != 0) {
                            if utf8.is_empty() {
                                utf8 = u;
                            }
                            k
                        } else if let Ok(n) = s.parse::<u32>() {
                            n
                        } else {
                            return Err(Problem::invalid(format!("unknown key: {s}")));
                        }
                    }
                    _ => return Err(Problem::invalid("invalid key field")),
                };
                let ke = TerminalKeyEvent {
                    session_id: sid,
                    key,
                    action,
                    mods,
                    utf8: side2_proto::WireBytes(utf8.into_bytes()),
                };
                self.with_holder_write(sid, |t| t.key(&ke))?;
                self.note_terminal_activity(sid);
                Ok(Some(json!({"session_id": sid.0.to_string()})))
            }
            "terminal.paste" => {
                let sid = SessionId(req_u64(req, "session_id")?);
                check_session(self, sid, audit_target)?;
                let utf8 = if lookup_param(req, "text").is_some() {
                    req_str(req, "text")?
                } else {
                    req_str(req, "utf8")?
                };
                self.with_holder_write(sid, |t| t.paste(utf8.as_bytes()))?;
                self.note_terminal_activity(sid);
                Ok(Some(json!({"session_id": sid.0.to_string()})))
            }
            "terminal.resize" => {
                let sid = SessionId(req_u64(req, "session_id")?);
                check_session(self, sid, audit_target)?;
                let tr = TerminalResize {
                    session_id: sid,
                    cols: req_u64(req, "cols")?.clamp(1, 1000) as u16,
                    rows: req_u64(req, "rows")?.clamp(1, 500) as u16,
                    cell_w_px: req_u64_def(req, "cell_w_px", 0)? as u16,
                    cell_h_px: req_u64_def(req, "cell_h_px", 0)? as u16,
                };
                let changed = self.with_holder_write(sid, |t| t.resize(&tr))?;
                if changed {
                    self.notify_frame(sid);
                }
                Ok(Some(json!({"session_id": sid.0.to_string()})))
            }
            "terminal.signal" => {
                let sid = SessionId(req_u64(req, "session_id")?);
                check_session(self, sid, audit_target)?;
                let sig = parse_signal_field(req, None)?;
                let alive = self
                    .terminals
                    .get(&sid)
                    .ok_or_else(|| Problem::missing("unknown terminal"))?
                    .summary
                    .alive;
                if !alive {
                    return Err(Problem::invalid("terminal has already exited"));
                }
                self.with_holder_write(sid, |t| t.send_signal(sig))?;
                Ok(Some(json!({"session_id": sid.0.to_string(), "signal": sig})))
            }
            "terminal.rename" => {
                let sid = SessionId(req_u64(req, "session_id")?);
                check_session(self, sid, audit_target)?;
                let name = req_str(req, "name")?;
                if self.store.terminal_rename(&TerminalRename {
                    session_id: sid,
                    name: name.clone(),
                })? {
                    let ws = self.store.workspace().clone();
                    self.emit(
                        Message::WorkspaceStateUpdated(WorkspaceStateUpdated { state: ws }),
                        None,
                    );
                }
                Ok(Some(json!({"session_id": sid.0.to_string(), "name": name})))
            }
            "terminal.close" => {
                let sid = SessionId(req_u64(req, "session_id")?);
                check_session(self, sid, audit_target)?;
                let sig = parse_signal_field(req, Some(0))?;
                let alive = self
                    .terminals
                    .get(&sid)
                    .ok_or_else(|| Problem::missing("unknown terminal"))?
                    .summary
                    .alive;
                if alive {
                    let s = if sig != 0 { sig } else { libc::SIGHUP };
                    if let Err(e) = self.with_holder_write(sid, |t| t.send_signal(s)) {
                        if self.terminals.get(&sid).is_some_and(|t| !t.summary.alive) {
                            self.destroy_terminal(sid, side2_core::ReapPaneAction::None, "closed");
                        } else {
                            return Err(e);
                        }
                    }
                } else {
                    self.destroy_terminal(sid, side2_core::ReapPaneAction::None, "closed");
                }
                Ok(Some(json!({"session_id": sid.0.to_string(), "closed": true})))
            }
            "terminal.clear_flags" => {
                let sid = SessionId(req_u64(req, "session_id")?);
                check_session(self, sid, audit_target)?;
                let changed = {
                    let t = self
                        .terminals
                        .get_mut(&sid)
                        .ok_or_else(|| Problem::missing("unknown terminal"))?;
                    if t.attention || t.unread {
                        t.attention = false;
                        t.unread = false;
                        Some((t.summary.alive, t.summary.exit_status))
                    } else {
                        None
                    }
                };
                if let Some((alive, exit_status)) = changed {
                    self.emit(
                        Message::TerminalStatusUpdate(side2_proto::TerminalStatusUpdate {
                            session_id: sid,
                            attention: false,
                            unread: false,
                            alive,
                            exit_status,
                        }),
                        None,
                    );
                }
                Ok(Some(json!({"session_id": sid.0.to_string()})))
            }
            "terminal.scrollback" => {
                let sid = SessionId(req_u64(req, "session_id")?);
                check_session(self, sid, audit_target)?;
                let start_row = req_u64_def(req, "start_row", 0)? as u32;
                let max_rows = req_u64_def(req, "max_rows", 200)?.clamp(1, 10000) as u32;
                let rows = self.with_holder_rpc(sid, |t| {
                    t.history(&TerminalScrollbackRead {
                        session_id: sid,
                        start_row,
                        max_rows,
                    })
                })?;
                let out_rows: Vec<Value> = rows
                    .rows
                    .iter()
                    .map(|r| json!({"y": r.y, "text": row_plain_text(r)}))
                    .collect();
                Ok(Some(json!({
                    "session_id": sid.0.to_string(),
                    "start_row": start_row,
                    "total": rows.total.to_string(),
                    "rows": out_rows,
                })))
            }
            "prompt.list" => {
                enforce_resource(caller, &local_host, None, None)?;
                let mut arr = Vec::new();
                for p in self.mcp.prompts_v2().prompts {
                    if caller.resource_scoped()
                        && (p.session_id.0 == 0
                            || !allows_session(
                                caller,
                                p.session_id.0,
                                find_session_space_id(self.store.workspace(), p.session_id),
                            ))
                    {
                        continue;
                    }
                    arr.push(json_prompt_v2(&p));
                }
                Ok(Some(json!({"prompts": arr})))
            }
            "prompt.answer" => {
                enforce_resource(caller, &local_host, None, None)?;
                let mut pa = build_prompt_v2_answer_from_ws(req)?;
                if caller.resource_scoped() {
                    let psid = self.mcp.prompt_session(pa.prompt_id, pa.prompt_epoch);
                    if psid.0 == 0
                        || !allows_session(
                            caller,
                            psid.0,
                            find_session_space_id(self.store.workspace(), psid),
                        )
                    {
                        return Err(Problem::invalid(
                            "permission_denied: prompt session outside grant",
                        ));
                    }
                }
                if req.get("selected_indices").is_some()
                    && req.get("answers").is_none()
                    && !pa.cancel
                {
                    let sel: Vec<i32> = req
                        .get("selected_indices")
                        .and_then(|v| v.as_array())
                        .ok_or_else(|| Problem::invalid("expected array field: selected_indices"))?
                        .iter()
                        .filter_map(|x| x.as_i64().map(|v| v as i32))
                        .collect();
                    let custom = req
                        .get("custom_text")
                        .and_then(|v| v.as_str())
                        .unwrap_or("")
                        .to_string();
                    pa.answers = vec![PromptQuestionAnswer {
                        id: String::new(),
                        question_index: 0,
                        option_index: sel.first().copied().unwrap_or(-1),
                        selected_indices: sel,
                        custom_text: custom,
                    }];
                }
                *audit_target = format!("prompt:{}", pa.prompt_id);
                let (res, notify) = self.mcp.answer_v2(&pa)?;
                if let Some((mfd, mrid, resp, v2res)) = notify {
                    self.emit_prompt_result(v2res);
                    if let Ok(raw) = side2_proto::encode(&side2_proto::Packet {
                        request_id: mrid,
                        message: Message::McpResponse(resp),
                    }) {
                        self.enqueue_to(mfd, std::rc::Rc::new(raw));
                    }
                }
                Ok(Some(json_prompt_result_v2(&res)))
            }
            "image.upload" => {
                let obj = req
                    .as_object()
                    .ok_or_else(|| Problem::invalid("invalid image upload"))?;
                for key in obj.keys() {
                    if !matches!(
                        key.as_str(),
                        "id" | "type" | "host" | "session_id" | "mime_type" | "data_base64"
                    ) {
                        return Err(Problem::invalid("unexpected image upload field"));
                    }
                }
                let sid = SessionId(req_u64(req, "session_id")?);
                if sid.0 == 0
                    || (obj.contains_key("host")
                        && obj.get("host").and_then(|v| v.as_str()) != Some(local_host.as_str()))
                {
                    return Err(Problem::invalid("expected a canonical image destination"));
                }
                check_session(self, sid, audit_target)?;
                if req_str(req, "mime_type")? != "image/png" {
                    return Err(Problem::invalid("expected image/png"));
                }
                let bytes = parse_strict_base64(&req_str(req, "data_base64")?)?;
                let alive = self
                    .terminals
                    .get(&sid)
                    .is_some_and(|t| t.summary.alive);
                if !alive {
                    return Err(Problem::missing("unknown or exited terminal"));
                }
                let uploaded = store_image_upload(
                    &self.state_dir,
                    &ImageUpload {
                        session_id: sid,
                        png: WireBytes(bytes),
                    },
                )?;
                Ok(Some(json!({
                    "session_id": sid.0.to_string(),
                    "host": local_host,
                    "mime_type": "image/png",
                    "path": uploaded.path,
                    "size_bytes": uploaded.size_bytes,
                })))
            }
            "image.fetch" => {
                if caller.resource_scoped() {
                    return Err(Problem::invalid(
                        "permission_denied: path has no session ownership",
                    ));
                }
                enforce_resource(caller, &local_host, None, None)?;
                let im = ImageFetch {
                    path: req_str(req, "path")?,
                    cwd: req_str_opt(req, "cwd")?.unwrap_or_default(),
                    max_bytes: req_u64_def(req, "max_bytes", 2 * 1024 * 1024)? as u32,
                };
                *audit_target = "image:fetch".into();
                let data = fetch_image(&im)?;
                Ok(Some(json!({
                    "path": data.path,
                    "mime_type": data.mime_type,
                    "data_base64": base64::engine::general_purpose::STANDARD.encode(&data.bytes.0),
                    "mtime_ms": data.mtime_ms.to_string(),
                })))
            }
            "fleet.status" => {
                let mut hosts = Vec::new();
                if has_scopes(caller, Scope::FLEET_READ) {
                    if allows_host(caller, &local_host) {
                        hosts.push(json!({
                            "id": local_host,
                            "label": local_host,
                            "local": true,
                            "state": "connected",
                            "daemon_id": self.id.0.to_string(),
                            "transport": "local",
                            "active_target": self.socket_path.to_string_lossy(),
                            "rtt_ms": 0,
                            "error": "",
                        }));
                    }
                    for p in self.fleet.list_peers() {
                        if allows_host(caller, &p.id) {
                            hosts.push(crate::ws_v2_mesh::json_fleet_peer_host(&p));
                        }
                    }
                }
                Ok(Some(json!({
                    "local": local_host,
                    "hosts": hosts,
                })))
            }
            "transcript.subscribe" => {
                let sid = req_u64_def(req, "session_id", 0)?;
                let req_path = req_str_opt(req, "path")?.unwrap_or_default();
                let harness = req_str_opt(req, "harness")?.unwrap_or_default();
                let from_epoch = req_u64_def(req, "epoch", 0)?;
                let from_cursor = req_u64_def(req, "cursor", 0)?;
                let limit = req_u64_def(req, "limit", 0)? as usize;

                if caller.resource_scoped() && (!req_path.is_empty() || !harness.is_empty()) {
                    return Err(Problem::invalid(
                        "permission_denied: transcript must be resolved by session",
                    ));
                }
                if sid != 0 {
                    check_session(self, SessionId(sid), audit_target)?;
                } else {
                    enforce_resource(caller, &local_host, None, None)?;
                    if caller.resource_scoped() {
                        return Err(Problem::invalid(
                            "permission_denied: constrained token requires session_id for transcript.subscribe",
                        ));
                    }
                }

                if !req_path.is_empty() {
                    if sid != 0 {
                        self.cancel_pending_ws_transcript_lookups(client_id, sid);
                    }
                    let h = if harness.is_empty() {
                        "claude".to_string()
                    } else {
                        harness
                    };
                    let payload = self.install_ws_local_transcript(
                        client_id,
                        sid,
                        h,
                        req_path,
                        from_epoch,
                        from_cursor,
                        limit,
                    )?;
                    return Ok(Some(payload));
                }

                if sid == 0 {
                    return Err(Problem::invalid(
                        "transcript.subscribe requires path or session_id",
                    ));
                }

                // Queue an async-capable lookup so a pipelined `transcript.unsubscribe`
                // in the same recv batch can cancel it cleanly (`test_local_transcript_pending`).
                self.pending_ws_transcript_lookups.push(crate::server::PendingWsTranscriptLookup {
                    client_fd: cfd,
                    client_id,
                    req_id: req_id.clone(),
                    sid: SessionId(sid),
                    harness,
                    from_epoch,
                    from_cursor,
                    limit,
                });
                Ok(None)
            }
            "transcript.unsubscribe" => {
                let sub_id = req_u64_def(req, "subscription_id", 0)?;
                let sid = req_u64_def(req, "session_id", 0)?;
                let req_path = req_str_opt(req, "path")?.unwrap_or_default();
                if sub_id == 0 && sid != 0 {
                    self.cancel_pending_ws_transcript_lookups(client_id, sid);
                }
                let canon = if !req_path.is_empty() {
                    std::fs::canonicalize(&req_path)
                        .map(|p| p.to_string_lossy().into_owned())
                        .unwrap_or(req_path)
                } else {
                    String::new()
                };
                let (removed, unwatches) =
                    self.ws_v2
                        .unsubscribe_client_transcripts(client_id, sub_id, sid, &canon);
                for p in unwatches {
                    self.transcript_watcher.unwatch(WS_V2_TRANSCRIPT_COOKIE, &p);
                }
                Ok(Some(json!({"removed": removed})))
            }
            "token.issue" => {
                let label = req_str(req, "label")?;
                let scopes = match lookup_param(req, "scopes") {
                    Some(Value::String(s)) => {
                        let mask = parse_scopes(s);
                        if mask == Scope::NONE
                            && !s.trim().is_empty()
                            && !s.trim().eq_ignore_ascii_case("none")
                        {
                            return Err(Problem::invalid(format!("no valid scopes in: {s}")));
                        }
                        mask
                    }
                    Some(Value::Array(arr)) => {
                        let mut mask = 0u64;
                        for el in arr {
                            let s = el.as_str().ok_or_else(|| {
                                Problem::invalid("scopes array elements must be strings")
                            })?;
                            mask |= parse_scopes(s);
                        }
                        mask
                    }
                    _ => return Err(Problem::invalid("missing or invalid scopes")),
                };
                let v1_only = req_bool(req, "v1_only", false)?;
                let ttl_ms = req_u64_def(req, "ttl_ms", 0)?;

                let mut space_set = BTreeSet::new();
                if let Some(arr) = lookup_param(req, "spaces").and_then(|v| v.as_array()) {
                    let ws = self.store.workspace();
                    for el in arr {
                        let name_or_id = el
                            .as_str()
                            .ok_or_else(|| Problem::invalid("spaces entries must be strings"))?;
                        let found = ws
                            .spaces
                            .iter()
                            .find(|s| s.name == name_or_id)
                            .or_else(|| {
                                name_or_id
                                    .parse::<u64>()
                                    .ok()
                                    .and_then(|id| ws.spaces.iter().find(|s| s.space_id.0 == id))
                            })
                            .map(|s| s.space_id.0)
                            .ok_or_else(|| Problem::missing(format!("unknown space: {name_or_id}")))?;
                        space_set.insert(found);
                    }
                }
                if let Some(arr) = lookup_param(req, "space_ids").and_then(|v| v.as_array()) {
                    for el in arr {
                        let id = parse_u64_val(el)
                            .filter(|&v| v > 0)
                            .ok_or_else(|| Problem::invalid("invalid space_id"))?;
                        space_set.insert(id);
                    }
                }
                let mut session_set = BTreeSet::new();
                if let Some(arr) = lookup_param(req, "session_ids").and_then(|v| v.as_array()) {
                    for el in arr {
                        let id = parse_u64_val(el)
                            .filter(|&v| v > 0)
                            .ok_or_else(|| Problem::invalid("invalid session_id"))?;
                        session_set.insert(id);
                    }
                }
                let mut host_set = BTreeSet::new();
                if let Some(arr) = lookup_param(req, "hosts").and_then(|v| v.as_array()) {
                    for el in arr {
                        let h = el
                            .as_str()
                            .ok_or_else(|| Problem::invalid("hosts entries must be strings"))?
                            .trim();
                        if !h.is_empty() {
                            host_set.insert(h.to_string());
                        }
                    }
                }
                let wall = wall_now_ms();
                if caller.resource_scoped()
                    || !caller.allowed_hosts.is_empty()
                    || !has_scopes(caller, scopes)
                    || (caller.expires_at_ms != 0
                        && (ttl_ms == 0
                            || wall >= caller.expires_at_ms
                            || ttl_ms > caller.expires_at_ms - wall))
                {
                    return Err(Problem::invalid(
                        "permission_denied: would expand token grant",
                    ));
                }
                let treq = TokenIssueRequest {
                    label,
                    scopes,
                    v1_only,
                    allowed_hosts: host_set.into_iter().collect(),
                    allowed_space_ids: space_set.into_iter().collect(),
                    allowed_session_ids: session_set.into_iter().collect(),
                    expires_at_ms: 0,
                    ttl_ms,
                };
                let issued = self.auth.issue_token(&treq, wall)?;
                *audit_target = format!("token:{}", issued.record.token_id);
                let mut payload = json_token_record(&issued.record, wall);
                payload["token"] = json!(issued.secret);
                Ok(Some(payload))
            }
            "token.list" => {
                let wall = wall_now_ms();
                let tokens: Vec<Value> = self
                    .auth
                    .list_tokens()
                    .iter()
                    .map(|r| json_token_record(r, wall))
                    .collect();
                *audit_target = "tokens".into();
                Ok(Some(json!({"tokens": tokens})))
            }
            "token.revoke" => {
                let token_id = req_str(req, "token_id")?;
                let wall = wall_now_ms();
                let revoked = self.auth.revoke_token(&token_id, wall)?;
                *audit_target = format!("token:{token_id}");
                self.ws_v2.revoke_token(&self.ep, &token_id);
                self.drop_ipc_clients_for_token(&token_id);
                Ok(Some(json!({
                    "token_id": token_id,
                    "revoked": revoked,
                })))
            }
            _ => Err(Problem::invalid(format!("unsupported method: {method}"))),
        }
    }

    pub(crate) fn install_ws_local_transcript(
        &mut self,
        client_id: u64,
        sid: u64,
        harness: String,
        req_path: String,
        from_epoch: u64,
        from_cursor: u64,
        limit: usize,
    ) -> Result<Value, Problem> {
        let canon = std::fs::canonicalize(&req_path)
            .map(|p| p.to_string_lossy().into_owned())
            .unwrap_or(req_path);
        let already_watched = self.ws_v2.transcript_path_refs.contains_key(&canon);
        let initial = if already_watched {
            None
        } else {
            Some(self.transcript_watcher.watch(
                WS_V2_TRANSCRIPT_COOKIE,
                &canon,
                side2_core::RECENT_OFFSET,
                side2_core::MAX_CHUNK_BYTES,
            )?)
        };
        let (payload, unwatch_prev) = self.ws_v2.install_transcript_sub(
            client_id,
            sid,
            harness,
            canon,
            initial.as_ref(),
            from_epoch,
            from_cursor,
            limit,
            &self.local_host,
        )?;
        if let Some(prev) = unwatch_prev {
            self.transcript_watcher
                .unwatch(WS_V2_TRANSCRIPT_COOKIE, &prev);
        }
        Ok(payload)
    }

    pub(crate) fn cancel_pending_ws_transcript_lookups(&mut self, client_id: u64, sid: u64) {
        let mut kept = Vec::new();
        let pending = std::mem::take(&mut self.pending_ws_transcript_lookups);
        for item in pending {
            if item.client_id == client_id && item.sid.0 == sid {
                self.ws_v2.send_client_json(
                    &self.ep,
                    item.client_fd,
                    &json_err_response(&item.req_id, "cancelled", "subscription cancelled"),
                );
            } else {
                kept.push(item);
            }
        }
        self.pending_ws_transcript_lookups = kept;
    }

    pub(crate) fn drain_pending_ws_transcript_lookups(&mut self) {
        let pending = std::mem::take(&mut self.pending_ws_transcript_lookups);
        for item in pending {
            if self.ws_v2.client_fd_by_id(item.client_id) != Some(item.client_fd) {
                continue;
            }
            let found = self.resolve_transcript_find(&TranscriptFind {
                session_id: item.sid,
                harness: item.harness.clone(),
                cwd: String::new(),
                external_session_id: String::new(),
            });
            match found {
                Ok(tp) if !tp.path.is_empty() => {
                    let h = if !item.harness.is_empty() {
                        item.harness
                    } else if !tp.harness.is_empty() {
                        tp.harness
                    } else {
                        "claude".into()
                    };
                    match self.install_ws_local_transcript(
                        item.client_id,
                        item.sid.0,
                        h,
                        tp.path,
                        item.from_epoch,
                        item.from_cursor,
                        item.limit,
                    ) {
                        Ok(payload) => {
                            self.ws_v2.send_client_json(
                                &self.ep,
                                item.client_fd,
                                &json_ok_response(&item.req_id, payload),
                            );
                        }
                        Err(e) => {
                            self.ws_v2.send_client_json(
                                &self.ep,
                                item.client_fd,
                                &json_err_response(&item.req_id, map_problem_code(&e), &e.message),
                            );
                        }
                    }
                }
                Ok(_) => {
                    self.ws_v2.send_client_json(
                        &self.ep,
                        item.client_fd,
                        &json_err_response(
                            &item.req_id,
                            "not_found",
                            "no transcript found for session",
                        ),
                    );
                }
                Err(e) => {
                    self.ws_v2.send_client_json(
                        &self.ep,
                        item.client_fd,
                        &json_err_response(&item.req_id, map_problem_code(&e), &e.message),
                    );
                }
            }
        }
    }

    // ---------- `agent.v1` API Handler ----------

    fn handle_agent_v1_ws(
        &mut self,
        cfd: RawFd,
        client_id: u64,
        req_id: &Value,
        raw_req: &Value,
        caller: &CallerContext,
        scope_text: &str,
    ) {
        let local_host = self.local_host.clone();
        let reply_err = |srv: &mut Self, code: &str| {
            srv.audit_ws(
                caller,
                &local_host,
                raw_req.get("type").and_then(|v| v.as_str()).unwrap_or("agent"),
                scope_text,
                raw_req.get("type").and_then(|v| v.as_str()).unwrap_or("agent"),
                if code == "permission_denied" { "deny" } else { "allow" },
                code,
            );
            srv.ws_v2.send_client_json(
                &srv.ep,
                cfd,
                &json_err_response(req_id, code, "agent request failed"),
            );
        };

        let req = match parse_agent_envelope(raw_req, &local_host) {
            Ok(v) => v,
            Err(_) => {
                reply_err(self, "invalid");
                return;
            }
        };
        let host = req["host"].as_str().unwrap_or("");
        if !allows_host(caller, host) {
            reply_err(self, "permission_denied");
            return;
        }
        if caller.expires_at_ms != 0 && wall_now_ms() >= caller.expires_at_ms {
            reply_err(self, "permission_denied");
            return;
        }
        let identity = if !caller.token_id.is_empty() {
            caller.token_id.clone()
        } else if caller.auth_kind == "uds_peercred" && !caller.principal.is_empty() {
            caller.principal.clone()
        } else {
            reply_err(self, "permission_denied");
            return;
        };
        let subject = sha256_hex(
            json!([self.agent_issuer, caller.auth_kind, identity])
                .to_string()
                .as_bytes(),
        );
        if host != local_host {
            self.dispatch_remote_agent_v1_ws(
                cfd,
                client_id,
                req_id,
                &req,
                host,
                caller,
                scope_text,
                subject,
            );
            return;
        }
        let op = req["type"].as_str().unwrap_or("");
        let actor = AgentActor {
            grants: caller.clone(),
            subject,
        };

        if op == "agent.snapshot" || op == "agent.watch" {
            let mut out = if op == "agent.snapshot" {
                self.agent_dir.snapshot(&actor)
            } else {
                let epoch = req["epoch"].as_str().and_then(|s| s.parse().ok()).unwrap_or(0);
                let after = req["after"].as_str().and_then(|s| s.parse().ok()).unwrap_or(0);
                self.agent_dir.watch(&actor, epoch, after)
            };
            out["host"] = json!(host);
            out["daemon_id"] = json!(self.id.0.to_string());
            if op == "agent.snapshot" {
                let mut profiles_arr = Vec::new();
                if self.agent_ledger.is_some()
                    && has_scopes(caller, Scope::AGENT_LAUNCH)
                    && caller.allowed_session_ids.is_empty()
                {
                    let visible_spaces: BTreeSet<u64> = out["spaces"]
                        .as_array()
                        .map(|a| {
                            a.iter()
                                .filter_map(|sp| sp["space_id"].as_str()?.parse::<u64>().ok())
                                .collect()
                        })
                        .unwrap_or_default();
                    for (pid, p) in &self.agent_profiles {
                        let spaces: Vec<String> = visible_spaces
                            .iter()
                            .filter(|sp| p.spaces.contains(sp))
                            .map(|sp| sp.to_string())
                            .collect();
                        if !spaces.is_empty() {
                            profiles_arr.push(json!({
                                "profile_id": pid,
                                "label": p.label,
                                "harness": p.harness,
                                "space_ids": spaces,
                            }));
                        }
                    }
                }
                out["profiles"] = Value::Array(profiles_arr);
            }
            self.ws_v2
                .send_client_json(&self.ep, cfd, &json_ok_response(req_id, out));
            return;
        }

        // Ledger-backed operations: agent.request.get, agent.launch, agent.message
        let lookup = op == "agent.request.get";
        let request_id = req["request_id"].as_str().unwrap_or("");
        let key = AgentLedger::key(&actor, request_id);
        let fingerprint = sha256_hex(req.to_string().as_bytes());

        let existing = match self.agent_ledger.as_ref() {
            Some(l) => match l.lookup(&key) {
                Ok(v) => v,
                Err(_) => {
                    reply_err(self, "ledger_unavailable");
                    return;
                }
            },
            None => {
                reply_err(self, "ledger_unavailable");
                return;
            }
        };

        if let Some(old) = existing {
            let r = old.get("receipt").cloned().unwrap_or(Value::Null);
            if r.get("host").and_then(|v| v.as_str()) != Some(host)
                || (!lookup && old.get("digest").and_then(|v| v.as_str()) != Some(&fingerprint))
            {
                reply_err(self, "request_conflict");
                return;
            }
            if let Some(orig_method) = r.get("method").and_then(|v| v.as_str()) {
                if authorize_ws_v2_method(caller, orig_method, false).is_err() {
                    reply_err(self, "permission_denied");
                    return;
                }
            }
            if !lookup {
                if let Some(err) = r.get("error").and_then(|v| v.as_str()) {
                    reply_err(self, err);
                    return;
                }
            }
            self.ws_v2
                .send_client_json(&self.ep, cfd, &json_ok_response(req_id, r));
            return;
        }

        if lookup {
            reply_err(self, "request_unknown");
            return;
        }

        let initial = agent_receipt(&req);
        if let Some(l) = self.agent_ledger.as_mut() {
            if l.reserve(&key, &json!({"digest": fingerprint, "receipt": initial}))
                .is_err()
            {
                reply_err(self, "ledger_unavailable");
                return;
            }
        }

        let action_res: Result<Value, &'static str> = (|| {
            let epoch: u64 = req["epoch"].as_str().and_then(|s| s.parse().ok()).unwrap_or(0);
            if epoch != self.agent_dir.generation() {
                return Err("stale_target");
            }
            let mut r = initial.clone();
            if op == "agent.launch" {
                let space_id: u64 = req["space_id"].as_str().and_then(|s| s.parse().ok()).unwrap_or(0);
                let tab_id: u64 = req["tab_id"].as_str().and_then(|s| s.parse().ok()).unwrap_or(0);
                let profile_id = req["profile_id"].as_str().unwrap_or("");
                let Some(profile) = self.agent_profiles.get(profile_id).cloned() else {
                    return Err("permission_denied");
                };
                if !caller.allowed_session_ids.is_empty()
                    || !allows_space(caller, space_id)
                    || !profile.spaces.contains(&space_id)
                {
                    return Err("permission_denied");
                }
                if !self.agent_dir.target(space_id, tab_id) {
                    return Err("stale_target");
                }
                if !is_executable_command(&profile.executable) || !Path::new(&profile.cwd).is_dir() {
                    return Err("profile_unavailable");
                }
                let created = self
                    .create_terminal(
                        &TerminalCreate {
                            cols: 100,
                            rows: 30,
                            cwd: profile.cwd.clone(),
                            argv: vec![profile.executable.clone()],
                        },
                        None,
                    )
                    .map_err(|_| "unavailable")?;
                let sid = created.session_id;
                let attach_res = (|| -> Result<(), Problem> {
                    let mut tab = self
                        .store
                        .workspace()
                        .tabs
                        .iter()
                        .find(|t| t.tab_id == TabId(tab_id) && t.space_id == SpaceId(space_id))
                        .cloned()
                        .ok_or_else(|| Problem::missing("unknown tab"))?;
                    flatten_tab_nodes(&mut tab);
                    tab.nodes.push(SplitNode {
                        is_split: false,
                        vertical: false,
                        ratio_milli: 500,
                        first: 0,
                        second: 0,
                        kind: PaneKind::Terminal,
                        session_id: sid,
                        buffer_id: Default::default(),
                        pane_name: profile.label.clone(),
                        keep: KeepSpec {
                            enabled: false,
                            template_name: String::new(),
                            cwd: profile.cwd.clone(),
                            argv: Vec::new(),
                            harness: profile.harness.clone(),
                            external_session_id: String::new(),
                        },
                    });
                    self.store.tab_update(&TabUpdate {
                        tab_id: tab.tab_id,
                        title: tab.title,
                        pinned: tab.pinned,
                        active_leaf: tab.active_leaf,
                        nodes: tab.nodes,
                        labels: tab.labels,
                        meta_json: tab.meta_json,
                    })?;
                    let ws = self.store.workspace().clone();
                    self.emit(
                        Message::WorkspaceStateUpdated(WorkspaceStateUpdated { state: ws }),
                        None,
                    );
                    Ok(())
                })();
                if attach_res.is_err() {
                    if !self.store.referenced_sessions().contains(&sid) {
                        self.destroy_terminal(
                            sid,
                            side2_core::ReapPaneAction::None,
                            "agent_add_failed",
                        );
                    }
                    return Ok(r);
                }
                self.agent_dir.owned(sid.0, &actor.subject, &profile.harness);
                if let Some(s) = self.agent_dir.find(sid.0) {
                    r["session_id"] = json!(sid.0.to_string());
                    r["session_ref"] = json!(s.session_ref.clone());
                    if s.owner == actor.subject && s.alive {
                        r["status"] = json!("launched");
                    }
                }
                Ok(r)
            } else {
                // agent.message
                let sid_u64: u64 = req["session_id"].as_str().and_then(|s| s.parse().ok()).unwrap_or(0);
                let session_ref = req["session_ref"].as_str().unwrap_or("");
                let text = req["text"].as_str().unwrap_or("");
                let Some(s) = self.agent_dir.find(sid_u64).cloned() else {
                    return Err("permission_denied");
                };
                if !s.may_message(&actor) {
                    return Err("permission_denied");
                }
                if s.session_ref != session_ref {
                    return Err("stale_target");
                }
                if !s.can_message(&actor) {
                    return Err("not_ready");
                }
                let sid = SessionId(sid_u64);
                let (alive, supports_sub, supports_v2, has_pending, wants_w, gen, screen) = {
                    let Some(t) = self.terminals.get(&sid) else {
                        return Err("not_ready");
                    };
                    (
                        t.summary.alive && t.raw_fd().is_some(),
                        t.supports_submit(),
                        t.supports_prompt_v2(),
                        t.has_pending_rpcs(),
                        t.wants_write(),
                        t.summary.generation,
                        t.current_screen().clone(),
                    )
                };
                if !alive || !supports_sub || has_pending || wants_w {
                    return Err("not_ready");
                }
                let status = self.resolved_status(sid).unwrap_or_default();
                if status.state != side2_proto::AgentState::Idle
                    || status.harness != s.harness
                    || status.external_session_id != s.external
                    || side2_vt::question_pending(&status)
                    || !empty_agent_prompt(&screen, &s.harness, supports_v2)
                {
                    return Err("not_ready");
                }
                let submit_req = AgentSubmit {
                    session_id: sid,
                    generation: gen,
                    harness: s.harness.clone(),
                    external_session_id: s.external.clone(),
                    text: text.to_string(),
                };
                let submit_res = self
                    .terminals
                    .get_mut(&sid)
                    .ok_or("not_ready")?
                    .submit_held_agent(&submit_req);
                match submit_res {
                    Ok(()) => {
                        r["status"] = json!("submitted");
                        Ok(r)
                    }
                    Err(e) if e.code == ErrorCode::Invalid => Err("not_ready"),
                    Err(_) => Ok(r), // uncertain
                }
            }
        })();

        let final_receipt = match &action_res {
            Ok(r) => r.clone(),
            Err(code) => {
                let mut f = initial.clone();
                f["status"] = json!("rejected");
                f["error"] = json!(code);
                f
            }
        };
        if let Some(l) = self.agent_ledger.as_ref() {
            if final_receipt != initial {
                let _ = l.finish(&key, &json!({"digest": fingerprint, "receipt": final_receipt}));
            }
        }
        match action_res {
            Ok(r) => {
                let outcome = r.get("status").and_then(|v| v.as_str()).unwrap_or("ok");
                self.audit_ws(caller, &local_host, op, scope_text, op, "allow", outcome);
                self.ws_v2
                    .send_client_json(&self.ep, cfd, &json_ok_response(req_id, r));
            }
            Err(code) => {
                reply_err(self, code);
            }
        }
    }

    pub(crate) fn execute_local_agent_rpc(
        &mut self,
        rpc: &side2_proto::AgentRpc,
    ) -> side2_proto::AgentRpcResult {
        let mk_err = |code: &str| side2_proto::AgentRpcResult {
            error: code.to_string(),
            payload: "{}".to_string(),
        };
        if rpc.expires_at_ms != 0 && wall_now_ms() >= rpc.expires_at_ms {
            return mk_err("permission_denied");
        }
        let mut raw_req: Value = match serde_json::from_str(&rpc.request) {
            Ok(v) => v,
            Err(_) => return mk_err("invalid"),
        };
        if let Some(obj) = raw_req.as_object_mut() {
            if !obj.contains_key("id") {
                obj.insert("id".into(), json!("rpc"));
            }
        }
        let local_host = self.local_host.clone();
        let mut req = match parse_agent_envelope(&raw_req, &local_host) {
            Ok(v) => v,
            Err(_) => return mk_err("invalid"),
        };
        let op = req["type"].as_str().unwrap_or("").to_string();
        let caller = CallerContext {
            principal: format!("agent:{}", rpc.subject),
            token_id: String::new(),
            auth_kind: "fleet_rpc".into(),
            scopes: rpc.scopes,
            v1_only: false,
            expires_at_ms: rpc.expires_at_ms,
            allowed_hosts: Vec::new(),
            allowed_space_ids: rpc.spaces.iter().copied().collect(),
            allowed_session_ids: rpc.sessions.iter().copied().collect(),
            ..CallerContext::default()
        };
        if authorize_ws_v2_method(&caller, &op, false).is_err() {
            return mk_err("permission_denied");
        }
        let actor = AgentActor {
            grants: caller.clone(),
            subject: rpc.subject.clone(),
        };
        let host_label = if rpc.host.is_empty() {
            local_host.clone()
        } else {
            rpc.host.clone()
        };
        if op == "agent.snapshot" || op == "agent.watch" {
            let mut out = if op == "agent.snapshot" {
                self.agent_dir.snapshot(&actor)
            } else {
                let epoch = req["epoch"].as_str().and_then(|s| s.parse().ok()).unwrap_or(0);
                let after = req["after"].as_str().and_then(|s| s.parse().ok()).unwrap_or(0);
                self.agent_dir.watch(&actor, epoch, after)
            };
            out["host"] = json!(host_label);
            out["daemon_id"] = json!(self.id.0.to_string());
            if op == "agent.snapshot" {
                let mut profiles_arr = Vec::new();
                if self.agent_ledger.is_some()
                    && has_scopes(&caller, Scope::AGENT_LAUNCH)
                    && caller.allowed_session_ids.is_empty()
                {
                    let visible_spaces: BTreeSet<u64> = out["spaces"]
                        .as_array()
                        .map(|a| {
                            a.iter()
                                .filter_map(|sp| sp["space_id"].as_str()?.parse::<u64>().ok())
                                .collect()
                        })
                        .unwrap_or_default();
                    for (pid, p) in &self.agent_profiles {
                        let spaces: Vec<String> = visible_spaces
                            .iter()
                            .filter(|sp| p.spaces.contains(sp))
                            .map(|sp| sp.to_string())
                            .collect();
                        if !spaces.is_empty() {
                            profiles_arr.push(json!({
                                "profile_id": pid,
                                "label": p.label,
                                "harness": p.harness,
                                "space_ids": spaces,
                            }));
                        }
                    }
                }
                out["profiles"] = Value::Array(profiles_arr);
            }
            return side2_proto::AgentRpcResult {
                error: String::new(),
                payload: out.to_string(),
            };
        }

        // Ledger-backed operations: agent.request.get, agent.launch, agent.message
        req["host"] = json!(host_label);
        let lookup = op == "agent.request.get";
        let request_id = req["request_id"].as_str().unwrap_or("");
        let key = AgentLedger::key(&actor, request_id);
        let fingerprint = sha256_hex(req.to_string().as_bytes());
        let Some(existing_res) = self.agent_ledger.as_ref().map(|l| l.lookup(&key)) else {
            return mk_err("ledger_unavailable");
        };
        let existing = match existing_res {
            Ok(v) => v,
            Err(_) => return mk_err("ledger_unavailable"),
        };
        if let Some(old) = existing {
            let r = old.get("receipt").cloned().unwrap_or(Value::Null);
            if r.get("host").and_then(|v| v.as_str()) != Some(&host_label)
                || (!lookup && old.get("digest").and_then(|v| v.as_str()) != Some(&fingerprint))
            {
                return mk_err("request_conflict");
            }
            if let Some(orig_method) = r.get("method").and_then(|v| v.as_str()) {
                if authorize_ws_v2_method(&caller, orig_method, false).is_err() {
                    return mk_err("permission_denied");
                }
            }
            if !lookup {
                if let Some(err) = r.get("error").and_then(|v| v.as_str()) {
                    return mk_err(err);
                }
            }
            return side2_proto::AgentRpcResult {
                error: String::new(),
                payload: r.to_string(),
            };
        }
        if lookup {
            return mk_err("request_unknown");
        }
        let initial = agent_receipt(&req);
        if let Some(l) = self.agent_ledger.as_mut() {
            if l.reserve(&key, &json!({"digest": fingerprint, "receipt": initial}))
                .is_err()
            {
                return mk_err("ledger_unavailable");
            }
        }
        let action_res: Result<Value, &'static str> = (|| {
            let epoch: u64 = req["epoch"].as_str().and_then(|s| s.parse().ok()).unwrap_or(0);
            if epoch != self.agent_dir.generation() {
                return Err("stale_target");
            }
            let mut r = initial.clone();
            if op == "agent.launch" {
                let space_id: u64 = req["space_id"].as_str().and_then(|s| s.parse().ok()).unwrap_or(0);
                let tab_id: u64 = req["tab_id"].as_str().and_then(|s| s.parse().ok()).unwrap_or(0);
                let profile_id = req["profile_id"].as_str().unwrap_or("");
                let Some(profile) = self.agent_profiles.get(profile_id).cloned() else {
                    return Err("permission_denied");
                };
                if !caller.allowed_session_ids.is_empty()
                    || !allows_space(&caller, space_id)
                    || !profile.spaces.contains(&space_id)
                {
                    return Err("permission_denied");
                }
                if !self.agent_dir.target(space_id, tab_id) {
                    return Err("stale_target");
                }
                if !is_executable_command(&profile.executable) || !Path::new(&profile.cwd).is_dir()
                {
                    return Err("profile_unavailable");
                }
                let created = self
                    .create_terminal(
                        &TerminalCreate {
                            cols: 100,
                            rows: 30,
                            cwd: profile.cwd.clone(),
                            argv: vec![profile.executable.clone()],
                        },
                        None,
                    )
                    .map_err(|_| "unavailable")?;
                let sid = created.session_id;
                let attach_res = (|| -> Result<(), Problem> {
                    let mut tab = self
                        .store
                        .workspace()
                        .tabs
                        .iter()
                        .find(|t| t.tab_id == TabId(tab_id) && t.space_id == SpaceId(space_id))
                        .cloned()
                        .ok_or_else(|| Problem::missing("unknown tab"))?;
                    flatten_tab_nodes(&mut tab);
                    tab.nodes.push(SplitNode {
                        is_split: false,
                        vertical: false,
                        ratio_milli: 500,
                        first: 0,
                        second: 0,
                        kind: PaneKind::Terminal,
                        session_id: sid,
                        buffer_id: Default::default(),
                        pane_name: profile.label.clone(),
                        keep: KeepSpec {
                            enabled: false,
                            template_name: String::new(),
                            cwd: profile.cwd.clone(),
                            argv: Vec::new(),
                            harness: profile.harness.clone(),
                            external_session_id: String::new(),
                        },
                    });
                    self.store.tab_update(&TabUpdate {
                        tab_id: tab.tab_id,
                        title: tab.title,
                        pinned: tab.pinned,
                        active_leaf: tab.active_leaf,
                        nodes: tab.nodes,
                        labels: tab.labels,
                        meta_json: tab.meta_json,
                    })?;
                    let ws = self.store.workspace().clone();
                    self.emit(
                        Message::WorkspaceStateUpdated(WorkspaceStateUpdated { state: ws }),
                        None,
                    );
                    Ok(())
                })();
                if attach_res.is_err() {
                    if !self.store.referenced_sessions().contains(&sid) {
                        self.destroy_terminal(
                            sid,
                            side2_core::ReapPaneAction::None,
                            "agent_add_failed",
                        );
                    }
                    return Ok(r);
                }
                self.agent_dir.owned(sid.0, &actor.subject, &profile.harness);
                if let Some(s) = self.agent_dir.find(sid.0) {
                    r["session_id"] = json!(sid.0.to_string());
                    r["session_ref"] = json!(s.session_ref.clone());
                    if s.owner == actor.subject && s.alive {
                        r["status"] = json!("launched");
                    }
                }
                Ok(r)
            } else {
                // agent.message
                let sid_u64: u64 = req["session_id"].as_str().and_then(|s| s.parse().ok()).unwrap_or(0);
                let session_ref = req["session_ref"].as_str().unwrap_or("");
                let text = req["text"].as_str().unwrap_or("");
                let Some(s) = self.agent_dir.find(sid_u64).cloned() else {
                    return Err("permission_denied");
                };
                if !s.may_message(&actor) {
                    return Err("permission_denied");
                }
                if s.session_ref != session_ref {
                    return Err("stale_target");
                }
                if !s.can_message(&actor) {
                    return Err("not_ready");
                }
                let sid = SessionId(sid_u64);
                let (alive, supports_sub, supports_v2, has_pending, wants_w, gen, screen) = {
                    let Some(t) = self.terminals.get(&sid) else {
                        return Err("not_ready");
                    };
                    (
                        t.summary.alive && t.raw_fd().is_some(),
                        t.supports_submit(),
                        t.supports_prompt_v2(),
                        t.has_pending_rpcs(),
                        t.wants_write(),
                        t.summary.generation,
                        t.current_screen().clone(),
                    )
                };
                if !alive || !supports_sub || has_pending || wants_w {
                    return Err("not_ready");
                }
                let status = self.resolved_status(sid).unwrap_or_default();
                if status.state != side2_proto::AgentState::Idle
                    || status.harness != s.harness
                    || status.external_session_id != s.external
                    || side2_vt::question_pending(&status)
                    || !empty_agent_prompt(&screen, &s.harness, supports_v2)
                {
                    return Err("not_ready");
                }
                let submit_req = AgentSubmit {
                    session_id: sid,
                    generation: gen,
                    harness: s.harness.clone(),
                    external_session_id: s.external.clone(),
                    text: text.to_string(),
                };
                let submit_res = self
                    .terminals
                    .get_mut(&sid)
                    .ok_or("not_ready")?
                    .submit_held_agent(&submit_req);
                match submit_res {
                    Ok(()) => {
                        r["status"] = json!("submitted");
                        Ok(r)
                    }
                    Err(e) if e.code == ErrorCode::Invalid => Err("not_ready"),
                    Err(_) => Ok(r), // uncertain
                }
            }
        })();
        let final_receipt = match &action_res {
            Ok(r) => r.clone(),
            Err(code) => {
                let mut f = initial.clone();
                f["status"] = json!("rejected");
                f["error"] = json!(code);
                f
            }
        };
        if let Some(l) = self.agent_ledger.as_ref() {
            if final_receipt != initial {
                let _ = l.finish(&key, &json!({"digest": fingerprint, "receipt": final_receipt}));
            }
        }
        match action_res {
            Ok(r) => side2_proto::AgentRpcResult {
                error: String::new(),
                payload: r.to_string(),
            },
            Err(code) => mk_err(code),
        }
    }

    // ---------- Reboot Recovery ----------

    pub(crate) fn init_reboot_recovery(&mut self) {
        if self.reboot_cfg.mode == RebootRecoveryMode::Off {
            return;
        }
        let active: BTreeSet<SessionId> = self.terminals.keys().copied().collect();
        let hdir = if self.use_holders {
            Some(self.holders_dir())
        } else {
            None
        };
        self.pending_recoveries = collect_reboot_recovery_candidates(
            self.store.workspace(),
            &active,
            hdir.as_deref(),
        );
        self.next_recovery_ms = steady_now_ms();
    }

    fn recover_one_candidate(&mut self, cand: PendingSessionRecovery) -> bool {
        let Some(argv) = build_resume_argv(&cand.harness, &cand.external_session_id) else {
            self.failed_recoveries.push(SessionRecoveryRecord {
                session_id: cand.session_id,
                space_id: cand.space_id,
                tab_id: cand.tab_id,
                pane_name: cand.pane_name,
                template_name: cand.template_name,
                harness: cand.harness,
                external_session_id: cand.external_session_id,
                cwd: cand.cwd,
                error: "invalid resume spec".into(),
            });
            return false;
        };
        let Some(cwd) = resolve_recovery_cwd(&cand.cwd) else {
            self.failed_recoveries.push(SessionRecoveryRecord {
                session_id: cand.session_id,
                space_id: cand.space_id,
                tab_id: cand.tab_id,
                pane_name: cand.pane_name,
                template_name: cand.template_name,
                harness: cand.harness,
                external_session_id: cand.external_session_id,
                cwd: cand.cwd,
                error: "working directory unavailable".into(),
            });
            return false;
        };
        if !is_executable_command(&argv[0]) {
            self.failed_recoveries.push(SessionRecoveryRecord {
                session_id: cand.session_id,
                space_id: cand.space_id,
                tab_id: cand.tab_id,
                pane_name: cand.pane_name,
                template_name: cand.template_name,
                harness: cand.harness,
                external_session_id: cand.external_session_id,
                cwd,
                error: format!("resume binary not executable: {}", argv[0]),
            });
            return false;
        }
        let tc = TerminalCreate {
            cols: cand.cols,
            rows: cand.rows,
            cwd: cwd.clone(),
            argv,
        };
        let res = self.create_terminal_with_id(cand.session_id, &tc, &cand.harness, &cand.external_session_id);
        match res {
            Ok(()) => {
                self.recovered_sessions.push(SessionRecoveryRecord {
                    session_id: cand.session_id,
                    space_id: cand.space_id,
                    tab_id: cand.tab_id,
                    pane_name: cand.pane_name,
                    template_name: cand.template_name,
                    harness: cand.harness,
                    external_session_id: cand.external_session_id,
                    cwd,
                    error: String::new(),
                });
                true
            }
            Err(e) => {
                self.failed_recoveries.push(SessionRecoveryRecord {
                    session_id: cand.session_id,
                    space_id: cand.space_id,
                    tab_id: cand.tab_id,
                    pane_name: cand.pane_name,
                    template_name: cand.template_name,
                    harness: cand.harness,
                    external_session_id: cand.external_session_id,
                    cwd,
                    error: e.message,
                });
                false
            }
        }
    }

    pub(crate) fn tick_reboot_recovery(&mut self) {
        if self.reboot_cfg.mode != RebootRecoveryMode::Eager || self.pending_recoveries.is_empty() {
            return;
        }
        if self.auto_recovered_count >= self.reboot_cfg.max_auto {
            return;
        }
        let now = steady_now_ms();
        if now < self.next_recovery_ms {
            return;
        }
        let cand = self.pending_recoveries.remove(0);
        if !self.terminals.contains_key(&cand.session_id)
            && !self.late_holders.contains_key(&cand.session_id)
        {
            self.recover_one_candidate(cand);
            self.auto_recovered_count += 1;
            self.next_recovery_ms = steady_now_ms() + self.reboot_cfg.stagger_ms;
        }
    }

    pub(crate) fn ensure_session_recovered(&mut self, sid: SessionId) -> bool {
        if self.terminals.contains_key(&sid) || self.late_holders.contains_key(&sid) {
            return false;
        }
        let Some(pos) = self.pending_recoveries.iter().position(|c| c.session_id == sid) else {
            return false;
        };
        let cand = self.pending_recoveries.remove(pos);
        self.recover_one_candidate(cand)
    }

    pub(crate) fn recover_pending_for_tab(&mut self, tid: TabId) {
        if self.reboot_cfg.mode != RebootRecoveryMode::Lazy {
            return;
        }
        let sids: Vec<SessionId> = self
            .pending_recoveries
            .iter()
            .filter(|c| c.tab_id == tid)
            .map(|c| c.session_id)
            .collect();
        for sid in sids {
            self.ensure_session_recovered(sid);
        }
    }

    pub(crate) fn run_recover_sessions(
        &mut self,
        target_sid: Option<SessionId>,
        dry_run: bool,
    ) -> RebootRecoveryStatus {
        if !dry_run {
            if let Some(sid) = target_sid {
                self.ensure_session_recovered(sid);
            } else {
                let all = std::mem::take(&mut self.pending_recoveries);
                for cand in all {
                    if !self.terminals.contains_key(&cand.session_id)
                        && !self.late_holders.contains_key(&cand.session_id)
                    {
                        self.recover_one_candidate(cand);
                    }
                }
            }
        }
        let mut pending = self.pending_recoveries.clone();
        // Include temporarily unreachable live holders (`kind: "holder"`)
        for (&sid, lh) in &self.late_holders {
            let (sp_id, tab_id, pane_name, keep) = self
                .store
                .workspace()
                .tabs
                .iter()
                .find_map(|t| {
                    t.nodes.iter().find_map(|n| {
                        if !n.is_split && n.kind == PaneKind::Terminal && n.session_id == sid {
                            Some((t.space_id, t.tab_id, n.pane_name.clone(), n.keep.clone()))
                        } else {
                            None
                        }
                    })
                })
                .unwrap_or((SpaceId(0), TabId(0), String::new(), KeepSpec::default()));
            pending.push(PendingSessionRecovery {
                session_id: sid,
                space_id: sp_id,
                tab_id,
                pane_name,
                template_name: keep.template_name,
                harness: keep.harness,
                external_session_id: keep.external_session_id,
                cwd: keep.cwd,
                cols: 120,
                rows: 32,
                holder_error: if lh.error.is_empty() {
                    "holder reconnect pending".into()
                } else {
                    lh.error.clone()
                },
            });
        }
        RebootRecoveryStatus {
            mode: self.reboot_cfg.mode,
            pending,
            recovered: self.recovered_sessions.clone(),
            failed: self.failed_recoveries.clone(),
        }
    }

    pub(crate) fn create_terminal_with_id(
        &mut self,
        sid: SessionId,
        req: &TerminalCreate,
        harness: &str,
        external_session_id: &str,
    ) -> Result<(), Problem> {
        self.store.reserve_session_id(sid.0);
        let obj = if self.use_holders {
            HeldTerminal::spawn_held(sid, req, self.id, &self.socket_path, &self.holders_dir())?
        } else {
            HeldTerminal::from_local(side2_vt::Terminal::spawn(
                sid,
                req,
                self.id,
                &self.socket_path.to_string_lossy(),
            )?)
        };
        let created_ms = wall_now_ms();
        self.adopt_holder(sid, obj);
        if !harness.is_empty() || !external_session_id.is_empty() {
            let _ = self.with_holder_write(sid, |t| {
                t.set_agent_identity(harness, external_session_id)
            });
        }
        {
            let probe = self.probes.entry(sid).or_default();
            probe.launch_cwd = req.cwd.clone();
            probe.created_ms = created_ms;
        }
        let mut ts = side2_core::TerminalTimestamps::default();
        ts.touch(created_ms as i64);
        self.session_timestamps.insert(sid, ts);
        side2_core::save_terminal_timestamps(&self.state_dir, &self.session_timestamps);
        let ws_rev = self.store.workspace().workspace_rev;
        self.emit(
            Message::TerminalLifecycleEvent(TerminalLifecycleEvent {
                session_id: sid,
                kind: TerminalLifecycleKind::Created,
                exit_status: -1,
                workspace_rev: ws_rev,
                cause: "recovered".into(),
            }),
            None,
        );
        self.publish_agent(sid, false);
        Ok(())
    }

    pub(crate) fn resolve_transcript_find(
        &mut self,
        req: &TranscriptFind,
    ) -> Result<side2_proto::TranscriptPath, Problem> {
        let mut q = req.clone();
        if q.session_id.0 != 0 {
            if let Some(st) = self.resolved_status(q.session_id) {
                if q.harness.is_empty() {
                    q.harness = st.harness;
                }
                if q.external_session_id.is_empty() {
                    q.external_session_id = st.external_session_id;
                }
            }
            if q.cwd.is_empty() {
                if let Some(p) = self.probes.get(&q.session_id) {
                    q.cwd = if !p.process.cwd.is_empty() {
                        p.process.cwd.clone()
                    } else {
                        p.launch_cwd.clone()
                    };
                }
            }
        }
        let min_mtime = if q.external_session_id.is_empty() {
            self.probes
                .get(&q.session_id)
                .map(|p| p.created_ms.saturating_sub(5000))
                .unwrap_or(0)
        } else {
            0
        };
        let found = find_transcript(&q, min_mtime);
        if q.external_session_id.is_empty()
            && !found.external_session_id.is_empty()
            && self.transcript_conflicts(q.session_id, &found.harness, &found.external_session_id, &q.cwd)
        {
            return Ok(side2_proto::TranscriptPath::default());
        }
        Ok(found)
    }

    pub(crate) fn transcript_conflicts(
        &mut self,
        sid: SessionId,
        harness: &str,
        external_id: &str,
        matched_cwd: &str,
    ) -> bool {
        for tab in &self.store.workspace().tabs {
            for n in &tab.nodes {
                if !n.is_split
                    && n.kind == PaneKind::Terminal
                    && n.session_id != sid
                    && n.keep.external_session_id == external_id
                {
                    return true;
                }
            }
        }
        let other_sids: Vec<SessionId> = self
            .terminals
            .iter()
            .filter(|(&other, t)| other != sid && t.summary.alive)
            .map(|(&other, _)| other)
            .collect();
        let target_norm = workspace_path(matched_cwd);
        for other in other_sids {
            let ag = self.resolved_status(other).unwrap_or_default();
            if ag.external_session_id == external_id {
                return true;
            }
            let other_cwd = self
                .probes
                .get(&other)
                .map(|p| {
                    if !p.process.cwd.is_empty() {
                        p.process.cwd.clone()
                    } else {
                        p.launch_cwd.clone()
                    }
                })
                .unwrap_or_default();
            if !matched_cwd.is_empty()
                && ag.harness == harness
                && ag.external_session_id.is_empty()
                && workspace_path(&other_cwd) == target_norm
            {
                return true;
            }
        }
        false
    }
}
