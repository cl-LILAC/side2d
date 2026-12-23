//! Incremental transcript reconciler for Claude Code, OpenAI Codex, Antigravity and Nanocoder.
//! Exact JSON contract parity with `daemon/transcript_parser.{hpp,cpp}`.

use std::collections::{BTreeMap, BTreeSet, HashMap, VecDeque};
use std::path::Path;

use serde_json::{json, Value};

#[derive(Debug, Clone, PartialEq, Eq)]
pub struct TranscriptImageRef {
    pub ref_id: String,
    pub mime: String,
    pub label: String,
    pub resolved_path: String,
}

#[derive(Debug, Clone, Default, PartialEq, Eq)]
pub struct TranscriptMeta {
    pub harness: String,
    pub model: String,
    pub session_id: String,
    pub cwd: String,
    pub status_hint: String,
    pub lines_processed: u64,
    pub bad_lines: u64,
    pub dropped_entries: u64,
    pub history_truncated: bool,
}

#[derive(Debug, Clone, PartialEq, Eq)]
pub struct ChatEntry {
    pub epoch: u64,
    pub change_cursor: u64,
    pub uid: String,
    pub display_pos: u64,
    pub rev: u32,
    pub role: String,
    pub subtype: String,
    pub timestamp: String,
    pub markdown: String,
    pub tool_name: String,
    pub tool_category: String,
    pub tool_call_id: String,
    pub tool_summary: String,
    pub tool_target: String,
    pub tool_diff: String,
    pub tool_args_json: String,
    pub tool_result: String,
    pub status: String,
    pub exit_code: Option<i32>,
    pub thinking_duration_ms: Option<u64>,
    pub images: Vec<TranscriptImageRef>,
    pub truncated_line: bool,
}

#[derive(Debug, Clone)]
pub struct ChatDelta {
    pub path: String,
    pub epoch: u64,
    pub change_cursor: u64,
    pub reset: bool,
    pub meta: TranscriptMeta,
    pub entries: Vec<ChatEntry>,
}

#[derive(Debug, Clone, Default)]
pub struct TranscriptSnapshot {
    pub path: String,
    pub harness: String,
    pub epoch: u64,
    pub watermark_cursor: u64,
    pub resync_required: bool,
    pub meta: TranscriptMeta,
    pub entries: Vec<ChatEntry>,
}

#[derive(Debug, Clone, Copy)]
pub struct TranscriptStreamOptions {
    pub max_entries: usize,
    pub max_change_ring: usize,
    pub max_line_bytes: usize,
    pub max_json_depth: usize,
    pub max_text_bytes: usize,
    pub max_result_bytes: usize,
    pub max_window_bytes: usize,
}

impl Default for TranscriptStreamOptions {
    fn default() -> Self {
        Self {
            max_entries: 600,
            max_change_ring: 2048,
            max_line_bytes: 2 * 1024 * 1024,
            max_json_depth: 64,
            max_text_bytes: 60_000,
            max_result_bytes: 60_000,
            max_window_bytes: 3 * 1024 * 1024,
        }
    }
}

pub fn canonical_harness(raw: &str) -> String {
    match raw.trim().to_ascii_lowercase().as_str() {
        "claude" | "claude-code" | "claudecode" => "claude".into(),
        "codex" | "openai-codex" => "codex".into(),
        "agy" | "antigravity" | "antigravity-cli" => "agy".into(),
        other => other.to_string(),
    }
}

pub fn classify_tool_category(tool_name: &str) -> &'static str {
    let low = tool_name.to_ascii_lowercase();
    if low.starts_with("mcp__") || low.starts_with("mcp_") || low.contains("mcp") {
        return "mcp";
    }
    if matches!(
        low.as_str(),
        "bash" | "shell" | "run_command" | "command" | "exec_command" | "local_shell"
    ) {
        return "bash";
    }
    if matches!(
        low.as_str(),
        "edit" | "write" | "multiedit" | "edit_file" | "write_file" | "apply_patch" | "notebookedit"
    ) {
        return "edit";
    }
    if matches!(low.as_str(), "read" | "read_file" | "view_file" | "ls" | "list_dir") {
        return "read";
    }
    if matches!(
        low.as_str(),
        "grep" | "glob" | "search" | "find_by_name" | "grep_search" | "web_search" | "search_web" | "webfetch"
    ) {
        return "search";
    }
    if matches!(
        low.as_str(),
        "task" | "agent" | "invoke_subagent" | "subagent" | "swarm"
    ) {
        return "subagent";
    }
    "generic"
}

impl TranscriptImageRef {
    pub fn to_json(&self) -> Value {
        let mut obj = json!({
            "ref_id": self.ref_id,
            "mime": self.mime,
            "label": self.label,
        });
        if !self.resolved_path.is_empty() {
            obj["path"] = json!(self.resolved_path);
        }
        obj
    }
}

impl TranscriptMeta {
    pub fn to_json(&self) -> Value {
        json!({
            "harness": self.harness,
            "model": self.model,
            "session_id": self.session_id,
            "cwd": self.cwd,
            "status_hint": self.status_hint,
            "lines_processed": self.lines_processed,
            "bad_lines": self.bad_lines,
            "dropped_entries": self.dropped_entries,
            "first_display_pos": self.dropped_entries,
            "history_truncated": self.history_truncated,
        })
    }
}

impl ChatEntry {
    pub fn to_json(&self) -> Value {
        let mut out = json!({
            "epoch": self.epoch,
            "change_cursor": self.change_cursor,
            "uid": self.uid,
            "display_pos": self.display_pos,
            "rev": self.rev,
            "role": self.role,
            "markdown": self.markdown,
            "tool_name": self.tool_name,
            "tool_category": self.tool_category,
            "tool_summary": self.tool_summary,
            "tool_args_json": self.tool_args_json,
            "tool_result": self.tool_result,
            "status": self.status,
            "images": self.images.iter().map(|i| i.to_json()).collect::<Vec<_>>(),
            "truncated_line": self.truncated_line,
            "exit_code": self.exit_code,
        });
        if !self.subtype.is_empty() {
            out["subtype"] = json!(self.subtype);
        }
        if !self.timestamp.is_empty() {
            out["timestamp"] = json!(self.timestamp);
        }
        if !self.tool_call_id.is_empty() {
            out["tool_call_id"] = json!(self.tool_call_id);
        }
        if !self.tool_target.is_empty() {
            out["tool_target"] = json!(self.tool_target);
        }
        if !self.tool_diff.is_empty() {
            out["tool_diff"] = json!(self.tool_diff);
        }
        if let Some(ms) = self.thinking_duration_ms {
            out["thinking_duration_ms"] = json!(ms);
        }
        out
    }
}

impl ChatDelta {
    pub fn to_json(&self) -> Value {
        json!({
            "path": self.path,
            "epoch": self.epoch,
            "change_cursor": self.change_cursor,
            "reset": self.reset,
            "meta": self.meta.to_json(),
            "entries": self.entries.iter().map(|e| e.to_json()).collect::<Vec<_>>(),
        })
    }
}

impl TranscriptSnapshot {
    pub fn to_json(&self) -> Value {
        json!({
            "path": self.path,
            "harness": self.harness,
            "epoch": self.epoch,
            "watermark_cursor": self.watermark_cursor,
            "resync_required": self.resync_required,
            "meta": self.meta.to_json(),
            "entries": self.entries.iter().map(|e| e.to_json()).collect::<Vec<_>>(),
        })
    }
}

fn cap_utf8(s: &str, max_bytes: usize) -> String {
    if s.len() <= max_bytes {
        return s.to_string();
    }
    let mut cut = max_bytes;
    while cut > 0 && !s.is_char_boundary(cut) {
        cut -= 1;
    }
    let omitted = s.len() - cut;
    format!("{}\n\u{2026} ({omitted} more bytes)", &s[..cut])
}

fn first_line(s: &str) -> String {
    let t = s.trim();
    let line = t.split('\n').next().unwrap_or(t).trim_end_matches('\r');
    line.to_string()
}

fn format_timestamp(v: &Value) -> String {
    if let Some(s) = v.as_str() {
        let match_hm = |slice: &str| -> Option<String> {
            let b = slice.as_bytes();
            if b.len() >= 5
                && b[0].is_ascii_digit()
                && b[1].is_ascii_digit()
                && b[2] == b':'
                && b[3].is_ascii_digit()
                && b[4].is_ascii_digit()
            {
                Some(slice[..5].to_string())
            } else {
                None
            }
        };
        if s.len() == 5 {
            if let Some(hm) = match_hm(s) {
                return hm;
            }
        }
        for (i, b) in s.bytes().enumerate() {
            if (b == b'T' || b == b' ') && i + 6 <= s.len() {
                if let Some(hm) = match_hm(&s[i + 1..]) {
                    return hm;
                }
            }
        }
    } else if let Some(raw) = v.as_f64() {
        if raw > 0.0 {
            let sec = if raw > 1e12 {
                (raw / 1000.0) as i64
            } else {
                raw as i64
            };
            let mins = ((sec.rem_euclid(86400)) / 60) as u32;
            return format!("{:02}:{:02}", mins / 60, mins % 60);
        }
    }
    String::new()
}

fn extract_tag_inner<'a>(text: &'a str, tag: &str) -> Option<&'a str> {
    let open = format!("<{tag}>");
    let close = format!("</{tag}>");
    let b = text.find(&close)?;
    let a = text[..b].rfind(&open)?;
    Some(&text[a + open.len()..b])
}

fn is_codex_injected(text: &str) -> bool {
    let t = text.trim();
    if t.starts_with("# AGENTS.md instructions") {
        return true;
    }
    if t.starts_with('<') && t.len() >= 4 {
        let bytes = t.as_bytes();
        let mut i = 1;
        while i < bytes.len()
            && (bytes[i].is_ascii_alphanumeric() || bytes[i] == b'_' || bytes[i] == b'-')
        {
            i += 1;
        }
        if i > 1 {
            let tag = &t[1..i];
            if t[i..].contains('>') && t.ends_with(&format!("</{tag}>")) {
                return true;
            }
        }
    }
    false
}

fn extract_exit_code(text: &str) -> Option<i32> {
    for needle in [
        "Process exited with code ",
        "Command exited with code ",
        "\"exit_code\":",
    ] {
        if let Some(pos) = text.find(needle) {
            let rest = text[pos + needle.len()..].trim_start_matches(' ');
            let num_end = rest
                .bytes()
                .enumerate()
                .take_while(|&(i, b)| (i == 0 && b == b'-') || b.is_ascii_digit())
                .count();
            if num_end > 0 {
                if let Ok(v) = rest[..num_end].parse::<i32>() {
                    return Some(v);
                }
            }
        }
    }
    None
}

fn tool_summary_for(name: &str, input: &Value) -> String {
    if let Some(s) = input.as_str() {
        return cap_utf8(&first_line(s), 160);
    }
    if let Some(obj) = input.as_object() {
        for key in [
            "command",
            "CommandLine",
            "cmd",
            "file_path",
            "path",
            "Path",
            "TargetFile",
            "pattern",
            "query",
            "url",
            "description",
            "toolSummary",
        ] {
            if let Some(v) = obj.get(key).and_then(|x| x.as_str()) {
                if !v.is_empty() {
                    return cap_utf8(&first_line(v), 160);
                }
            }
        }
    }
    name.to_string()
}

fn check_json_depth(raw: &str, max_depth: usize) -> bool {
    let mut depth = 0usize;
    let mut in_str = false;
    let mut esc = false;
    for b in raw.bytes() {
        if in_str {
            if esc {
                esc = false;
            } else if b == b'\\' {
                esc = true;
            } else if b == b'"' {
                in_str = false;
            }
        } else {
            match b {
                b'"' => in_str = true,
                b'{' | b'[' => {
                    depth += 1;
                    if depth > max_depth {
                        return false;
                    }
                }
                b'}' | b']' => {
                    depth = depth.saturating_sub(1);
                }
                _ => {}
            }
        }
    }
    true
}

pub struct TranscriptStream {
    harness: String,
    path: String,
    opts: TranscriptStreamOptions,
    epoch: u64,
    next_change_cursor: u64,
    oldest_retained_cursor: u64,
    next_display_pos: u64,
    next_uid_seq: u64,
    next_image_seq: u64,
    meta: TranscriptMeta,
    entries: VecDeque<ChatEntry>,
    by_call: HashMap<String, u64>,
    agy_steps: HashMap<i64, u64>,
    agy_pending: VecDeque<u64>,
    partial_line: Vec<u8>,
    discarding_oversized: bool,
    cur_timestamp: String,
    batch_start_cursor: u64,
}

impl TranscriptStream {
    pub fn new(harness: impl AsRef<str>, path: impl Into<String>, opts: TranscriptStreamOptions) -> Self {
        let h = canonical_harness(harness.as_ref());
        let mut meta = TranscriptMeta::default();
        meta.harness = h.clone();
        Self {
            harness: h,
            path: path.into(),
            opts,
            epoch: 1,
            next_change_cursor: 1,
            oldest_retained_cursor: 1,
            next_display_pos: 0,
            next_uid_seq: 1,
            next_image_seq: 1,
            meta,
            entries: VecDeque::new(),
            by_call: HashMap::new(),
            agy_steps: HashMap::new(),
            agy_pending: VecDeque::new(),
            partial_line: Vec::new(),
            discarding_oversized: false,
            cur_timestamp: String::new(),
            batch_start_cursor: 1,
        }
    }

    pub fn epoch(&self) -> u64 {
        self.epoch
    }

    pub fn watermark_cursor(&self) -> u64 {
        self.next_change_cursor.saturating_sub(1)
    }

    pub fn harness(&self) -> &str {
        &self.harness
    }

    pub fn path(&self) -> &str {
        &self.path
    }

    pub fn meta(&self) -> &TranscriptMeta {
        &self.meta
    }

    pub fn entries(&self) -> &VecDeque<ChatEntry> {
        &self.entries
    }

    fn reset_epoch(&mut self) {
        self.epoch += 1;
        self.next_change_cursor = 1;
        self.oldest_retained_cursor = 1;
        self.next_display_pos = 0;
        self.next_uid_seq = 1;
        self.next_image_seq = 1;
        self.entries.clear();
        self.by_call.clear();
        self.agy_steps.clear();
        self.agy_pending.clear();
        self.partial_line.clear();
        self.discarding_oversized = false;
        self.cur_timestamp.clear();
        self.batch_start_cursor = 1;
        self.meta = TranscriptMeta {
            harness: self.harness.clone(),
            ..Default::default()
        };
    }

    fn find_entry_mut(&mut self, display_pos: u64) -> Option<&mut ChatEntry> {
        let base = self.entries.front()?.display_pos;
        if display_pos < base {
            return None;
        }
        let idx = (display_pos - base) as usize;
        self.entries.get_mut(idx)
    }

    fn push_entry(&mut self, mut entry: ChatEntry) -> u64 {
        let pos = self.next_display_pos;
        self.next_display_pos += 1;
        entry.epoch = self.epoch;
        entry.display_pos = pos;
        entry.rev = 1;
        entry.uid = format!("e{}-{}", self.epoch, self.next_uid_seq);
        self.next_uid_seq += 1;
        entry.change_cursor = self.next_change_cursor;
        self.next_change_cursor += 1;
        if entry.timestamp.is_empty() && !self.cur_timestamp.is_empty() {
            entry.timestamp = self.cur_timestamp.clone();
        }
        if entry.status.is_empty() {
            entry.status = "complete".into();
        }
        if entry.role == "tool" && !entry.tool_call_id.is_empty() {
            self.by_call.insert(entry.tool_call_id.clone(), pos);
        }
        self.entries.push_back(entry);
        while self.entries.len() > 1 && self.entries.len() > self.opts.max_entries {
            if let Some(old) = self.entries.pop_front() {
                if !old.tool_call_id.is_empty()
                    && self.by_call.get(&old.tool_call_id) == Some(&old.display_pos)
                {
                    self.by_call.remove(&old.tool_call_id);
                }
                self.meta.dropped_entries += 1;
            }
        }
        if let Some(first) = self.entries.front() {
            self.oldest_retained_cursor = self.oldest_retained_cursor.max(first.change_cursor);
        }
        pos
    }

    fn touch_entry(&mut self, pos: u64) {
        let cursor = self.next_change_cursor;
        if let Some(e) = self.find_entry_mut(pos) {
            e.rev += 1;
            e.change_cursor = cursor;
            self.next_change_cursor += 1;
        }
    }

    fn push_text(
        &mut self,
        role: &str,
        text: &str,
        images: Vec<TranscriptImageRef>,
        subtype: &str,
        status: &str,
    ) -> Option<u64> {
        let trimmed = text.trim();
        if trimmed.is_empty() && images.is_empty() {
            return None;
        }
        let pos = self.push_entry(ChatEntry {
            epoch: self.epoch,
            change_cursor: 0,
            uid: String::new(),
            display_pos: 0,
            rev: 1,
            role: role.to_string(),
            subtype: subtype.to_string(),
            timestamp: String::new(),
            markdown: cap_utf8(trimmed, self.opts.max_text_bytes),
            tool_name: String::new(),
            tool_category: String::new(),
            tool_call_id: String::new(),
            tool_summary: String::new(),
            tool_target: String::new(),
            tool_diff: String::new(),
            tool_args_json: String::new(),
            tool_result: String::new(),
            status: status.to_string(),
            exit_code: None,
            thinking_duration_ms: None,
            images,
            truncated_line: false,
        });
        Some(pos)
    }

    fn push_tool(&mut self, name: &str, input: &Value, call_id: &str) -> u64 {
        let tname = if name.is_empty() { "tool" } else { name };
        let summary = tool_summary_for(tname, input);
        let args_json = if input.is_null() {
            String::new()
        } else {
            cap_utf8(&input.to_string(), self.opts.max_text_bytes)
        };
        let target = input
            .as_object()
            .and_then(|o| {
                o.get("file_path")
                    .or_else(|| o.get("path"))
                    .or_else(|| o.get("Path"))
                    .or_else(|| o.get("TargetFile"))
            })
            .and_then(|v| v.as_str())
            .unwrap_or("")
            .to_string();
        self.push_entry(ChatEntry {
            epoch: self.epoch,
            change_cursor: 0,
            uid: String::new(),
            display_pos: 0,
            rev: 1,
            role: "tool".into(),
            subtype: String::new(),
            timestamp: String::new(),
            markdown: String::new(),
            tool_name: tname.to_string(),
            tool_category: classify_tool_category(tname).to_string(),
            tool_call_id: call_id.to_string(),
            tool_summary: summary,
            tool_target: target,
            tool_diff: String::new(),
            tool_args_json: args_json,
            tool_result: String::new(),
            status: "running".into(),
            exit_code: None,
            thinking_duration_ms: None,
            images: Vec::new(),
            truncated_line: false,
        })
    }

    fn apply_tool_result(
        &mut self,
        call_id: &str,
        output: &str,
        is_error: bool,
        exit_code: Option<i32>,
        images: Vec<TranscriptImageRef>,
    ) {
        let pos = if !call_id.is_empty() {
            self.by_call.get(call_id).copied()
        } else {
            None
        };
        let target_pos = match pos {
            Some(p) if self.find_entry_mut(p).is_some() => p,
            _ => self.push_tool("result", &Value::Null, call_id),
        };
        let capped = cap_utf8(output, self.opts.max_result_bytes);
        let failed = is_error || exit_code.is_some_and(|c| c != 0);
        if let Some(e) = self.find_entry_mut(target_pos) {
            e.tool_result = capped;
            if exit_code.is_some() {
                e.exit_code = exit_code;
            }
            e.status = if failed {
                "failed".into()
            } else {
                "complete".into()
            };
            e.images.extend(images);
        }
        self.touch_entry(target_pos);
    }

    fn register_image_block(&mut self, c: &Value) -> Option<TranscriptImageRef> {
        let t = c.get("type").and_then(|v| v.as_str())?;
        if !matches!(t, "image" | "input_image" | "image_url") {
            return None;
        }
        let alt = c.get("alt").and_then(|v| v.as_str()).unwrap_or("");
        if let Some(src) = c.get("source").and_then(|v| v.as_object()) {
            if src.get("type").and_then(|v| v.as_str()) == Some("base64") {
                let mime = src
                    .get("media_type")
                    .and_then(|v| v.as_str())
                    .unwrap_or("image/png");
                let id = format!("img-{}-{}", self.epoch, self.next_image_seq);
                self.next_image_seq += 1;
                return Some(TranscriptImageRef {
                    ref_id: id,
                    mime: mime.to_ascii_lowercase(),
                    label: if alt.is_empty() {
                        "inline-image".into()
                    } else {
                        alt.to_string()
                    },
                    resolved_path: String::new(),
                });
            }
            if let Some(p) = src
                .get("path")
                .or_else(|| src.get("url"))
                .and_then(|v| v.as_str())
            {
                let id = format!("img-{}-{}", self.epoch, self.next_image_seq);
                self.next_image_seq += 1;
                return Some(TranscriptImageRef {
                    ref_id: id,
                    mime: "image/png".into(),
                    label: Path::new(p)
                        .file_name()
                        .map(|n| n.to_string_lossy().into_owned())
                        .unwrap_or_else(|| "image".into()),
                    resolved_path: p.to_string(),
                });
            }
        }
        None
    }

    fn parse_nanocoder(&mut self, obj: &Value) {
        let field = |k: &str| obj.get(k).and_then(Value::as_str).unwrap_or_default();
        match field("role") {
            "meta" => self.meta.history_truncated |= obj["truncated"] == true,
            role @ ("user" | "assistant") => {
                self.push_text(role, field("text"), Vec::new(), "", "complete");
            }
            "call" if !field("name").is_empty() && !field("id").is_empty() => {
                self.push_tool(field("name"), &Value::Null, field("id"));
            }
            "tool" if self.by_call.contains_key(field("id")) => {
                self.apply_tool_result(field("id"), "", obj["failed"] == true, None, Vec::new());
            }
            _ => {}
        }
    }

    fn parse_claude(&mut self, obj: &Value) {
        if let Some(cwd) = obj.get("cwd").and_then(|v| v.as_str()) {
            if !cwd.is_empty() {
                self.meta.cwd = cwd.to_string();
            }
        }
        if let Some(sid) = obj.get("sessionId").and_then(|v| v.as_str()) {
            if !sid.is_empty() {
                self.meta.session_id = sid.to_string();
            }
        }
        let typ = obj.get("type").and_then(|v| v.as_str()).unwrap_or("");
        let Some(msg) = obj.get("message") else {
            return;
        };
        if typ == "user" {
            let is_meta = obj.get("isMeta").and_then(|v| v.as_bool()).unwrap_or(false);
            if let Some(content) = msg.get("content") {
                if let Some(s) = content.as_str() {
                    if !is_meta {
                        self.push_text("user", s, Vec::new(), "", "complete");
                        self.meta.status_hint = "working".into();
                    }
                } else if let Some(arr) = content.as_array() {
                    let mut user_pos: Option<u64> = None;
                    let mut pending_imgs = Vec::new();
                    for item in arr {
                        let ct = item.get("type").and_then(|v| v.as_str()).unwrap_or("");
                        if ct == "tool_result" {
                            let mut out_text = String::new();
                            let mut imgs = Vec::new();
                            if let Some(trc) = item.get("content") {
                                if let Some(s) = trc.as_str() {
                                    out_text = s.to_string();
                                } else if let Some(a) = trc.as_array() {
                                    for part in a {
                                        if let Some(s) = part.as_str() {
                                            if !out_text.is_empty() {
                                                out_text.push('\n');
                                            }
                                            out_text.push_str(s);
                                        } else if let Some(img) = self.register_image_block(part) {
                                            imgs.push(img);
                                        } else if let Some(t) =
                                            part.get("text").and_then(|v| v.as_str())
                                        {
                                            if !out_text.is_empty() {
                                                out_text.push('\n');
                                            }
                                            out_text.push_str(t);
                                        }
                                    }
                                }
                            }
                            let is_err =
                                item.get("is_error").and_then(|v| v.as_bool()).unwrap_or(false);
                            let cid = item
                                .get("tool_use_id")
                                .and_then(|v| v.as_str())
                                .unwrap_or("");
                            let ec = extract_exit_code(&out_text);
                            self.apply_tool_result(cid, &out_text, is_err, ec, imgs);
                        } else if ct == "text" && !is_meta {
                            let txt = item.get("text").and_then(|v| v.as_str()).unwrap_or("");
                            let imgs = std::mem::take(&mut pending_imgs);
                            if let Some(p) = self.push_text("user", txt, imgs, "", "complete") {
                                user_pos = Some(p);
                            }
                            self.meta.status_hint = "working".into();
                        } else if matches!(ct, "image" | "input_image" | "image_url") && !is_meta {
                            if let Some(img) = self.register_image_block(item) {
                                if let Some(p) = user_pos {
                                    if let Some(e) = self.find_entry_mut(p) {
                                        e.images.push(img);
                                    }
                                    self.touch_entry(p);
                                } else {
                                    pending_imgs.push(img);
                                }
                            }
                            self.meta.status_hint = "working".into();
                        }
                    }
                    if !pending_imgs.is_empty() {
                        self.push_text("user", "", pending_imgs, "", "complete");
                    }
                }
            }
        } else if typ == "assistant" {
            if let Some(model) = msg.get("model").and_then(|v| v.as_str()) {
                if !model.is_empty() && model != "<synthetic>" {
                    self.meta.model = model.to_string();
                }
            }
            if let Some(content) = msg.get("content") {
                let items: Vec<Value> = if let Some(s) = content.as_str() {
                    vec![json!({"type": "text", "text": s})]
                } else if let Some(a) = content.as_array() {
                    a.clone()
                } else {
                    Vec::new()
                };
                for c in &items {
                    let ct = c.get("type").and_then(|v| v.as_str()).unwrap_or("");
                    match ct {
                        "text" => {
                            let txt = c.get("text").and_then(|v| v.as_str()).unwrap_or("");
                            self.push_text("assistant", txt, Vec::new(), "", "complete");
                        }
                        "thinking" | "redacted_thinking" => {
                            let md = if ct == "thinking" {
                                cap_utf8(
                                    c.get("thinking").and_then(|v| v.as_str()).unwrap_or("").trim(),
                                    self.opts.max_text_bytes,
                                )
                            } else {
                                String::new()
                            };
                            let dur = obj
                                .get("thinkingDurationMs")
                                .and_then(|v| v.as_u64());
                            self.push_entry(ChatEntry {
                                epoch: self.epoch,
                                change_cursor: 0,
                                uid: String::new(),
                                display_pos: 0,
                                rev: 1,
                                role: "thinking".into(),
                                subtype: String::new(),
                                timestamp: String::new(),
                                markdown: md,
                                tool_name: String::new(),
                                tool_category: String::new(),
                                tool_call_id: String::new(),
                                tool_summary: String::new(),
                                tool_target: String::new(),
                                tool_diff: String::new(),
                                tool_args_json: String::new(),
                                tool_result: String::new(),
                                status: "complete".into(),
                                exit_code: None,
                                thinking_duration_ms: dur,
                                images: Vec::new(),
                                truncated_line: false,
                            });
                        }
                        "tool_use" | "server_tool_use" => {
                            let name = c.get("name").and_then(|v| v.as_str()).unwrap_or("");
                            let id = c.get("id").and_then(|v| v.as_str()).unwrap_or("");
                            let input = c.get("input").unwrap_or(&Value::Null);
                            self.push_tool(name, input, id);
                        }
                        _ => {}
                    }
                }
            }
            match msg.get("stop_reason").and_then(|v| v.as_str()) {
                Some("end_turn") => self.meta.status_hint = "idle".into(),
                Some("tool_use") => self.meta.status_hint = "working".into(),
                _ => {}
            }
        }
    }

    fn parse_codex(&mut self, obj: &Value) {
        let typ = obj.get("type").and_then(|v| v.as_str()).unwrap_or("");
        let Some(p) = obj.get("payload") else {
            return;
        };
        match typ {
            "session_meta" => {
                if let Some(cwd) = p.get("cwd").and_then(|v| v.as_str()) {
                    if !cwd.is_empty() {
                        self.meta.cwd = cwd.to_string();
                    }
                }
                if let Some(sid) = p
                    .get("id")
                    .or_else(|| p.get("session_id"))
                    .and_then(|v| v.as_str())
                {
                    if !sid.is_empty() {
                        self.meta.session_id = sid.to_string();
                    }
                }
            }
            "turn_context" => {
                if let Some(m) = p.get("model").and_then(|v| v.as_str()) {
                    if !m.is_empty() {
                        self.meta.model = m.to_string();
                    }
                }
                if let Some(cwd) = p.get("cwd").and_then(|v| v.as_str()) {
                    if !cwd.is_empty() {
                        self.meta.cwd = cwd.to_string();
                    }
                }
            }
            "event_msg" => match p.get("type").and_then(|v| v.as_str()) {
                Some("task_started") => self.meta.status_hint = "working".into(),
                Some("task_complete") => self.meta.status_hint = "idle".into(),
                Some("turn_aborted") => {
                    self.meta.status_hint = "idle".into();
                    self.push_text("system", "Turn interrupted", Vec::new(), "interrupted", "interrupted");
                }
                _ => {}
            },
            "response_item" => {
                let pt = p.get("type").and_then(|v| v.as_str()).unwrap_or("");
                match pt {
                    "message" => {
                        let role = p.get("role").and_then(|v| v.as_str()).unwrap_or("");
                        if role == "developer" {
                            return;
                        }
                        let mut text = String::new();
                        let mut imgs = Vec::new();
                        if let Some(c) = p.get("content") {
                            if let Some(s) = c.as_str() {
                                text = s.to_string();
                            } else if let Some(arr) = c.as_array() {
                                for el in arr {
                                    if let Some(s) = el.as_str() {
                                        if !text.is_empty() {
                                            text.push('\n');
                                        }
                                        text.push_str(s);
                                    } else if let Some(img) = self.register_image_block(el) {
                                        imgs.push(img);
                                    } else if let Some(s) = el.get("text").and_then(|v| v.as_str()) {
                                        if !text.is_empty() {
                                            text.push('\n');
                                        }
                                        text.push_str(s);
                                    }
                                }
                            }
                        }
                        if role == "user" {
                            let injected = is_codex_injected(&text);
                            if !imgs.is_empty() || !injected {
                                self.push_text(
                                    "user",
                                    if injected { "" } else { &text },
                                    imgs,
                                    "",
                                    "complete",
                                );
                            }
                        } else if role == "assistant" {
                            self.push_text("assistant", &text, imgs, "", "complete");
                        }
                    }
                    "reasoning" => {
                        let mut joined = String::new();
                        if let Some(arr) = p.get("summary").and_then(|v| v.as_array()) {
                            for s in arr {
                                if let Some(t) = s.get("text").and_then(|v| v.as_str()) {
                                    if !t.is_empty() {
                                        if !joined.is_empty() {
                                            joined.push_str("\n\n");
                                        }
                                        joined.push_str(t);
                                    }
                                }
                            }
                        }
                        if !joined.trim().is_empty() {
                            self.push_text("thinking", &joined, Vec::new(), "", "complete");
                        }
                    }
                    "function_call" => {
                        let args = match p.get("arguments") {
                            Some(Value::String(s)) => {
                                serde_json::from_str(s).unwrap_or_else(|_| Value::String(s.clone()))
                            }
                            Some(v) => v.clone(),
                            None => Value::Null,
                        };
                        let name = p
                            .get("name")
                            .and_then(|v| v.as_str())
                            .filter(|s| !s.is_empty())
                            .unwrap_or("function");
                        let cid = p
                            .get("call_id")
                            .or_else(|| p.get("id"))
                            .and_then(|v| v.as_str())
                            .unwrap_or("");
                        self.push_tool(name, &args, cid);
                    }
                    "custom_tool_call" => {
                        let name = p
                            .get("name")
                            .and_then(|v| v.as_str())
                            .filter(|s| !s.is_empty())
                            .unwrap_or("tool");
                        let cid = p
                            .get("call_id")
                            .or_else(|| p.get("id"))
                            .and_then(|v| v.as_str())
                            .unwrap_or("");
                        let input = p.get("input").unwrap_or(&Value::Null);
                        self.push_tool(name, input, cid);
                    }
                    "local_shell_call" => {
                        let cmd = p
                            .get("action")
                            .and_then(|a| a.get("command"))
                            .map(|c| {
                                if let Some(s) = c.as_str() {
                                    s.to_string()
                                } else if let Some(arr) = c.as_array() {
                                    arr.iter()
                                        .filter_map(|v| v.as_str())
                                        .collect::<Vec<_>>()
                                        .join(" ")
                                } else {
                                    String::new()
                                }
                            })
                            .unwrap_or_default();
                        let cid = p
                            .get("call_id")
                            .or_else(|| p.get("id"))
                            .and_then(|v| v.as_str())
                            .unwrap_or("");
                        self.push_tool("shell", &Value::String(cmd), cid);
                    }
                    "function_call_output" | "custom_tool_call_output" | "local_shell_call_output" => {
                        let out = match p.get("output") {
                            Some(Value::String(s)) => s.clone(),
                            Some(v) => v.to_string(),
                            None => String::new(),
                        };
                        let is_err = p
                            .get("output")
                            .and_then(|o| o.get("success"))
                            .and_then(|v| v.as_bool())
                            == Some(false);
                        let ec = extract_exit_code(&out);
                        let cid = p.get("call_id").and_then(|v| v.as_str()).unwrap_or("");
                        self.apply_tool_result(cid, &out, is_err, ec, Vec::new());
                    }
                    _ => {}
                }
            }
            _ => {}
        }
    }

    fn parse_agy(&mut self, obj: &Value) {
        let typ = obj.get("type").and_then(|v| v.as_str()).unwrap_or("");
        if matches!(typ, "CONVERSATION_HISTORY" | "EPHEMERAL_MESSAGE") {
            return;
        }
        match typ {
            "USER_INPUT" => {
                let raw = obj.get("content").and_then(|v| v.as_str()).unwrap_or("");
                let c = extract_tag_inner(raw, "USER_REQUEST").unwrap_or(raw);
                self.push_text("user", c, Vec::new(), "", "complete");
                self.meta.status_hint = "working".into();
            }
            "THINKING" | "REASONING" => {
                let txt = obj
                    .get("summary")
                    .or_else(|| obj.get("content"))
                    .and_then(|v| v.as_str())
                    .unwrap_or("");
                self.push_text("thinking", txt, Vec::new(), "", "complete");
            }
            "PLANNER_RESPONSE" => {
                if let Some(m) = obj.get("model").and_then(|v| v.as_str()) {
                    if !m.is_empty() {
                        self.meta.model = m.to_string();
                    }
                }
                if let Some(th) = obj.get("thinking").and_then(|v| v.as_str()) {
                    if !th.trim().is_empty() {
                        self.push_text("thinking", th, Vec::new(), "", "complete");
                    }
                }
                if let Some(c) = obj.get("content").and_then(|v| v.as_str()) {
                    if !c.is_empty() {
                        self.push_text("assistant", c, Vec::new(), "", "complete");
                    }
                }
                let pending: Vec<u64> = self.agy_pending.drain(..).collect();
                for pos in pending {
                    let close = self
                        .find_entry_mut(pos)
                        .is_some_and(|e| e.status == "running" && e.tool_result.is_empty());
                    if close {
                        if let Some(e) = self.find_entry_mut(pos) {
                            e.status = "complete".into();
                        }
                        self.touch_entry(pos);
                    }
                }
                let step_idx = obj.get("step_index").and_then(|v| v.as_i64());
                let mut call_count = 0usize;
                if let Some(calls) = obj.get("tool_calls").and_then(|v| v.as_array()) {
                    call_count = calls.len();
                    for (idx, call) in calls.iter().enumerate() {
                        let name = call.get("name").and_then(|v| v.as_str()).unwrap_or("");
                        let args = call.get("args").unwrap_or(&Value::Null);
                        let pos = self.push_tool(name, args, "");
                        self.agy_pending.push_back(pos);
                        if let Some(si) = step_idx {
                            self.agy_steps.insert(si + (idx as i64) + 1, pos);
                        }
                    }
                }
                self.meta.status_hint = if call_count > 0 {
                    "working".into()
                } else {
                    "idle".into()
                };
            }
            "CHECKPOINT" => {
                self.push_text("system", "Context compacted", Vec::new(), "meta", "complete");
            }
            "SYSTEM_MESSAGE" | "ERROR_MESSAGE" => {
                let mut c = obj
                    .get("content")
                    .or_else(|| obj.get("error"))
                    .and_then(|v| v.as_str())
                    .unwrap_or("")
                    .to_string();
                if let Some(inner) = extract_tag_inner(&c, "SYSTEM_MESSAGE") {
                    c = inner.to_string();
                }
                if typ == "ERROR_MESSAGE" {
                    let err = obj.get("error").and_then(|v| v.as_str()).unwrap_or("");
                    c = format!("Error: {}", if err.is_empty() { &c } else { err });
                }
                self.push_text("system", &cap_utf8(c.trim(), 2000), Vec::new(), "", "complete");
            }
            _ if obj.get("source").and_then(|v| v.as_str()) == Some("MODEL") => {
                let step_idx = obj.get("step_index").and_then(|v| v.as_i64());
                let mut target_pos = step_idx.and_then(|si| self.agy_steps.get(&si).copied());
                if let Some(p) = target_pos {
                    self.agy_pending.retain(|&x| x != p);
                } else {
                    while let Some(p) = self.agy_pending.pop_front() {
                        if self.find_entry_mut(p).is_some() {
                            target_pos = Some(p);
                            break;
                        }
                    }
                }
                let pos = match target_pos {
                    Some(p) => p,
                    None => {
                        let fallback = if typ.is_empty() {
                            "step".to_string()
                        } else {
                            typ.to_ascii_lowercase()
                        };
                        let p = self.push_tool(&fallback, &Value::Null, "");
                        if let Some(si) = step_idx {
                            self.agy_steps.insert(si, p);
                        }
                        p
                    }
                };
                let out = obj
                    .get("content")
                    .and_then(|v| v.as_str())
                    .unwrap_or("")
                    .to_string();
                let step_status = obj.get("status").and_then(|v| v.as_str()).unwrap_or("");
                let ec = obj
                    .get("exit_code")
                    .and_then(|v| v.as_i64())
                    .map(|v| v as i32)
                    .or_else(|| extract_exit_code(&out));
                let is_err = step_status == "ERROR" || ec.is_some_and(|c| c != 0);
                let is_done =
                    step_status != "RUNNING" || out.contains("running as a background");
                let capped = cap_utf8(&out, self.opts.max_result_bytes);
                if let Some(e) = self.find_entry_mut(pos) {
                    e.tool_result = capped;
                    if ec.is_some() {
                        e.exit_code = ec;
                    }
                    e.status = if is_err {
                        "failed".into()
                    } else if is_done {
                        "complete".into()
                    } else {
                        "running".into()
                    };
                }
                self.touch_entry(pos);
            }
            _ => {}
        }
    }

    fn emit_truncated_marker(&mut self, msg: &str) {
        self.meta.bad_lines += 1;
        let pos = self.push_entry(ChatEntry {
            epoch: self.epoch,
            change_cursor: 0,
            uid: String::new(),
            display_pos: 0,
            rev: 1,
            role: "system".into(),
            subtype: "truncated".into(),
            timestamp: String::new(),
            markdown: msg.to_string(),
            tool_name: String::new(),
            tool_category: String::new(),
            tool_call_id: String::new(),
            tool_summary: String::new(),
            tool_target: String::new(),
            tool_diff: String::new(),
            tool_args_json: String::new(),
            tool_result: String::new(),
            status: "complete".into(),
            exit_code: None,
            thinking_duration_ms: None,
            images: Vec::new(),
            truncated_line: true,
        });
        let _ = pos;
    }

    fn process_line(&mut self, raw_line: &str) {
        let line = raw_line.trim_end_matches('\r');
        if line.trim().is_empty() {
            return;
        }
        self.meta.lines_processed += 1;
        if !check_json_depth(line, self.opts.max_json_depth) {
            self.emit_truncated_marker("[Transcript line omitted: exceeded max JSON nesting depth]");
            return;
        }
        let Ok(obj) = serde_json::from_str::<Value>(line) else {
            self.emit_truncated_marker("[Malformed transcript line omitted]");
            return;
        };
        if !obj.is_object() {
            self.emit_truncated_marker("[Malformed transcript line omitted]");
            return;
        }
        self.cur_timestamp = obj
            .get("timestamp")
            .or_else(|| obj.get("created_at"))
            .map(format_timestamp)
            .unwrap_or_default();
        match self.harness.as_str() {
            "claude" => self.parse_claude(&obj),
            "codex" => self.parse_codex(&obj),
            "agy" => self.parse_agy(&obj),
            "nanocoder" => self.parse_nanocoder(&obj),
            _ => {}
        }
        self.cur_timestamp.clear();
    }

    fn build_batch_delta(&self, reset: bool) -> ChatDelta {
        let entries: Vec<ChatEntry> = self
            .entries
            .iter()
            .filter(|e| reset || e.change_cursor >= self.batch_start_cursor)
            .cloned()
            .collect();
        ChatDelta {
            path: self.path.clone(),
            epoch: self.epoch,
            change_cursor: self.watermark_cursor(),
            reset,
            meta: self.meta.clone(),
            entries,
        }
    }

    pub fn ingest_bytes(
        &mut self,
        bytes: &[u8],
        truncated_or_reset: bool,
        history_truncated: bool,
    ) -> ChatDelta {
        if truncated_or_reset {
            self.reset_epoch();
        }
        if history_truncated {
            self.meta.history_truncated = true;
        }
        self.batch_start_cursor = self.next_change_cursor;

        for &b in bytes {
            if b == b'\n' {
                if self.discarding_oversized {
                    self.discarding_oversized = false;
                    self.emit_truncated_marker("[Transcript line omitted: exceeded max line bytes]");
                } else if !self.partial_line.is_empty() {
                    let raw = std::mem::take(&mut self.partial_line);
                    let s = String::from_utf8_lossy(&raw);
                    self.process_line(&s);
                }
            } else if !self.discarding_oversized {
                if self.partial_line.len() >= self.opts.max_line_bytes {
                    self.partial_line.clear();
                    self.discarding_oversized = true;
                } else {
                    self.partial_line.push(b);
                }
            }
        }
        self.build_batch_delta(truncated_or_reset)
    }

    pub fn flush_partial(&mut self) -> ChatDelta {
        self.batch_start_cursor = self.next_change_cursor;
        if self.discarding_oversized {
            self.discarding_oversized = false;
            self.emit_truncated_marker("[Transcript line omitted: exceeded max line bytes]");
        } else if !self.partial_line.is_empty() {
            let raw = std::mem::take(&mut self.partial_line);
            let s = String::from_utf8_lossy(&raw);
            self.process_line(&s);
        }
        self.build_batch_delta(false)
    }

    pub fn snapshot(&self, from_epoch: u64, from_cursor: u64, limit: usize) -> TranscriptSnapshot {
        let watermark = self.watermark_cursor();
        let resync_required = from_epoch != 0
            && (from_epoch != self.epoch
                || from_cursor > watermark
                || (from_cursor > 0
                    && self.oldest_retained_cursor > 1
                    && from_cursor < self.oldest_retained_cursor - 1));
        let mut entries: Vec<ChatEntry> = if from_epoch == 0 || resync_required || from_cursor == 0
        {
            self.entries.iter().cloned().collect()
        } else {
            self.entries
                .iter()
                .filter(|e| e.change_cursor > from_cursor)
                .cloned()
                .collect()
        };
        if limit > 0 && entries.len() > limit {
            entries.drain(..entries.len() - limit);
        }
        TranscriptSnapshot {
            path: self.path.clone(),
            harness: self.harness.clone(),
            epoch: self.epoch,
            watermark_cursor: watermark,
            resync_required,
            meta: self.meta.clone(),
            entries,
        }
    }
}

pub struct SubscriberDelta {
    pub sub_id: u64,
    pub client_id: u64,
    pub delta: ChatDelta,
}

struct StreamSub {
    sub_id: u64,
    client_id: u64,
    path: String,
    last_epoch: u64,
    last_cursor: u64,
}

pub struct TranscriptStreamManager {
    default_opts: TranscriptStreamOptions,
    streams: BTreeMap<String, TranscriptStream>,
    subs: BTreeMap<u64, StreamSub>,
    path_subs: BTreeMap<String, BTreeSet<u64>>,
    client_subs: BTreeMap<u64, BTreeSet<u64>>,
}

impl TranscriptStreamManager {
    pub fn new(default_opts: TranscriptStreamOptions) -> Self {
        Self {
            default_opts,
            streams: BTreeMap::new(),
            subs: BTreeMap::new(),
            path_subs: BTreeMap::new(),
            client_subs: BTreeMap::new(),
        }
    }

    pub fn subscribe(
        &mut self,
        sub_id: u64,
        harness: &str,
        path: &str,
        from_epoch: u64,
        from_cursor: u64,
        limit: usize,
        client_id: u64,
    ) -> TranscriptSnapshot {
        self.unsubscribe(sub_id);
        let stream = self
            .streams
            .entry(path.to_string())
            .or_insert_with(|| TranscriptStream::new(harness, path, self.default_opts));
        let snap = stream.snapshot(from_epoch, from_cursor, limit);
        self.subs.insert(
            sub_id,
            StreamSub {
                sub_id,
                client_id,
                path: path.to_string(),
                last_epoch: snap.epoch,
                last_cursor: snap.watermark_cursor,
            },
        );
        self.path_subs
            .entry(path.to_string())
            .or_default()
            .insert(sub_id);
        self.client_subs
            .entry(client_id)
            .or_default()
            .insert(sub_id);
        snap
    }

    pub fn ingest_bytes(
        &mut self,
        path: &str,
        bytes: &[u8],
        truncated_or_reset: bool,
        history_truncated: bool,
    ) -> Vec<SubscriberDelta> {
        let Some(stream) = self.streams.get_mut(path) else {
            return Vec::new();
        };
        let delta = stream.ingest_bytes(bytes, truncated_or_reset, history_truncated);
        if delta.entries.is_empty() && !delta.reset {
            return Vec::new();
        }
        let mut out = Vec::new();
        if let Some(sids) = self.path_subs.get(path) {
            for &sid in sids {
                if let Some(sub) = self.subs.get_mut(&sid) {
                    sub.last_epoch = delta.epoch;
                    sub.last_cursor = delta.change_cursor;
                    out.push(SubscriberDelta {
                        sub_id: sub.sub_id,
                        client_id: sub.client_id,
                        delta: delta.clone(),
                    });
                }
            }
        }
        out
    }

    pub fn unsubscribe(&mut self, sub_id: u64) {
        let Some(sub) = self.subs.remove(&sub_id) else {
            return;
        };
        if let Some(set) = self.client_subs.get_mut(&sub.client_id) {
            set.remove(&sub_id);
            if set.is_empty() {
                self.client_subs.remove(&sub.client_id);
            }
        }
        if let Some(set) = self.path_subs.get_mut(&sub.path) {
            set.remove(&sub_id);
            if set.is_empty() {
                self.path_subs.remove(&sub.path);
                self.streams.remove(&sub.path);
            }
        }
    }

    pub fn remove_client(&mut self, client_id: u64) {
        let sids: Vec<u64> = self
            .client_subs
            .get(&client_id)
            .map(|s| s.iter().copied().collect())
            .unwrap_or_default();
        for sid in sids {
            self.unsubscribe(sid);
        }
    }

    pub fn find_stream(&self, path: &str) -> Option<&TranscriptStream> {
        self.streams.get(path)
    }

    pub fn resume(
        &mut self,
        sub_id: u64,
        from_epoch: u64,
        from_cursor: u64,
        limit: usize,
    ) -> TranscriptSnapshot {
        let Some(path) = self.subs.get(&sub_id).map(|s| s.path.clone()) else {
            return TranscriptSnapshot::default();
        };
        let Some(stream) = self.streams.get(&path) else {
            return TranscriptSnapshot::default();
        };
        let snap = stream.snapshot(from_epoch, from_cursor, limit);
        if let Some(sub) = self.subs.get_mut(&sub_id) {
            sub.last_epoch = snap.epoch;
            sub.last_cursor = snap.watermark_cursor;
        }
        snap
    }

    pub fn empty(&self) -> bool {
        self.subs.is_empty()
    }
}

impl Default for TranscriptStreamManager {
    fn default() -> Self {
        Self::new(TranscriptStreamOptions::default())
    }
}
