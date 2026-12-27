//! Unified agent status classifier, OSC 7501 streaming scanner, and harness
//! prompt detection matching C++ `daemon/agent_status.{hpp,cpp}`.

use side2_proto::{AgentReport, AgentState, AgentStatusUpdate, SessionId, TerminalFrame};

pub const QUESTION_SUFFIX: &str = "+question";

pub fn agent_state_name(s: AgentState) -> &'static str {
    match s {
        AgentState::Unknown => "unknown",
        AgentState::Idle => "idle",
        AgentState::Working => "working",
        AgentState::Blocked => "blocked",
        AgentState::Exited => "exited",
    }
}

pub fn parse_agent_state(s: &str) -> Option<AgentState> {
    match s.trim().to_ascii_lowercase().as_str() {
        "unknown" | "none" => Some(AgentState::Unknown),
        "idle" | "ready" | "waiting" | "done" => Some(AgentState::Idle),
        "working" | "busy" | "running" | "thinking" => Some(AgentState::Working),
        "blocked" | "attention" | "approval" | "needs_input" | "prompt" => {
            Some(AgentState::Blocked)
        }
        "exited" | "stopped" => Some(AgentState::Exited),
        _ => None,
    }
}

pub fn question_pending(a: &AgentStatusUpdate) -> bool {
    a.source.ends_with(QUESTION_SUFFIX) || a.source == "screen:question"
}

pub fn activity_source(a: &AgentStatusUpdate) -> &str {
    a.source.strip_suffix(QUESTION_SUFFIX).unwrap_or(&a.source)
}

pub fn matches_report(status: &AgentStatusUpdate, report: &AgentReport) -> bool {
    status.session_id == report.session_id
        && status.state == report.state
        && status.seq == report.seq
        && (report.harness.is_empty() || status.harness == report.harness)
        && (report.external_session_id.is_empty()
            || status.external_session_id == report.external_session_id)
        && (report.source.is_empty() || report.source == activity_source(status))
}

pub fn mark_question_pending(a: &mut AgentStatusUpdate) {
    if a.state == AgentState::Exited || a.state == AgentState::Blocked {
        return;
    }
    if !question_pending(a) {
        a.source.push_str(QUESTION_SUFFIX);
    }
    a.detail = "Question pending".to_string();
}

fn contains_ci(hay: &str, needle: &str) -> bool {
    hay.to_ascii_lowercase().contains(&needle.to_ascii_lowercase())
}

fn starts_with_ci(s: &str, prefix: &str) -> bool {
    let low = s.to_ascii_lowercase();
    low.starts_with(&prefix.to_ascii_lowercase())
}

fn truncate_utf8(s: &str, max_bytes: usize) -> String {
    if s.len() <= max_bytes {
        return s.to_string();
    }
    let mut n = max_bytes;
    while n > 0 && !s.is_char_boundary(n) {
        n -= 1;
    }
    s[..n].to_string()
}

fn starts_with_braille_spinner(s: &str) -> bool {
    let bytes = s.as_bytes();
    if bytes.len() < 3 {
        return false;
    }
    if bytes[0] != 0xE2 || bytes[1] < 0xA0 || bytes[1] > 0xA3 {
        return false;
    }
    bytes.len() == 3 || bytes[3] == b' ' || bytes[3] == b'\t'
}

fn is_horizontal_rule(s: &str) -> bool {
    let b = s.as_bytes();
    if b.len() < 6 {
        return false;
    }
    let mut glyphs = 0usize;
    let mut i = 0usize;
    while i < b.len() {
        let c = b[i];
        if c == b'-' || c == b'_' || c == b'=' || c == b' ' {
            if c != b' ' {
                glyphs += 1;
            }
            i += 1;
            continue;
        }
        if i + 2 < b.len() && c == 0xE2 {
            let b1 = b[i + 1];
            let b2 = b[i + 2];
            if (b1 == 0x94 && (b2 == 0x80 || b2 == 0x81 || (0x84..=0x8B).contains(&b2)))
                || (b1 == 0x95 && b2 == 0x90)
                || (b1 == 0x80 && b2 == 0xBE)
            {
                glyphs += 1;
                i += 3;
                continue;
            }
        }
        return false;
    }
    glyphs >= 4
}

fn is_numbered_option_line(line: &str) -> bool {
    let mut s = line.trim_start();
    const PREFIXES: &[&str] = &[">", "*", "❯", "›", "●", "○", "☐", "☑", "•", "▸", "▶"];
    for p in PREFIXES {
        if let Some(rest) = s.strip_prefix(p) {
            s = rest.trim_start();
            break;
        }
    }
    let digits_end = s.bytes().take_while(|b| b.is_ascii_digit()).count();
    if digits_end == 0 || digits_end >= s.len() {
        return false;
    }
    let sep = s.as_bytes()[digits_end];
    if sep != b'.' && sep != b')' {
        return false;
    }
    let after = &s[digits_end + 1..];
    after.is_empty() || after.as_bytes()[0].is_ascii_whitespace()
}

fn is_question_counter_line(line: &str) -> bool {
    if !starts_with_ci(line, "question ") {
        return false;
    }
    let s = line[9..].trim_start();
    let d1 = s.bytes().take_while(|b| b.is_ascii_digit()).count();
    if d1 == 0 || d1 >= s.len() || s.as_bytes()[d1] != b'/' {
        return false;
    }
    let rest = &s[d1 + 1..];
    let d2 = rest.bytes().take_while(|b| b.is_ascii_digit()).count();
    if d2 == 0 {
        return false;
    }
    let tail = &rest[d2..];
    tail.is_empty() || tail.starts_with(':') || tail.as_bytes()[0].is_ascii_whitespace()
}

fn is_question_footer_line(line: &str, numbered_options: usize) -> bool {
    let has_nav_arrows =
        contains_ci(line, "↑/↓ navigate") || contains_ci(line, "↑/↓ to navigate");
    let has_nav_word =
        has_nav_arrows || contains_ci(line, "navigate") || contains_ci(line, "↑/↓");
    let has_select =
        contains_ci(line, "enter select") || contains_ci(line, "enter to select");
    let has_toggle =
        contains_ci(line, "space toggle") || contains_ci(line, "space to toggle");
    let has_submit = contains_ci(line, "enter submit")
        || contains_ci(line, "enter to submit")
        || contains_ci(line, "enter confirm");
    let has_skip_or_cancel = contains_ci(line, "esc skip")
        || contains_ci(line, "esc to cancel")
        || contains_ci(line, "esc to interrupt");

    if has_nav_arrows
        && (has_select
            || has_toggle
            || has_submit
            || contains_ci(line, "esc skip")
            || contains_ci(line, "→ next"))
    {
        return true;
    }
    if has_select && (has_nav_word || has_skip_or_cancel) {
        return true;
    }
    if has_toggle && (has_nav_word || has_submit || has_skip_or_cancel) {
        return true;
    }
    if has_submit
        && numbered_options >= 2
        && (has_nav_word || has_skip_or_cancel || contains_ci(line, "tab to add notes"))
    {
        return true;
    }
    false
}

fn is_live_interrupt_status_line(line: &str, above_upper_rule: bool) -> bool {
    if !contains_ci(line, "esc to interrupt") {
        return false;
    }
    if !above_upper_rule {
        return true;
    }
    let trimmed = line.trim();
    let low = trimmed.to_ascii_lowercase();
    let Some(pos) = low.rfind("esc to interrupt") else {
        return false;
    };
    if pos > 0 && matches!(low.as_bytes()[pos - 1], b'\'' | b'"' | b'`') {
        return false;
    }
    let tail = &low[pos + "esc to interrupt".len()..];
    let valid_tail = tail.is_empty()
        || tail == ")"
        || tail.starts_with(") · ")
        || tail.starts_with(") • ")
        || tail.starts_with(" · ")
        || tail.starts_with(" • ");
    if !valid_tail {
        return false;
    }
    if trimmed.ends_with('\'')
        || trimmed.ends_with('"')
        || trimmed.ends_with('`')
        || trimmed.ends_with("')")
        || trimmed.ends_with("\")")
        || trimmed.ends_with("`)")
    {
        return false;
    }
    if starts_with_braille_spinner(trimmed) {
        return true;
    }
    const PREFIXES: &[&str] = &[
        "◦ ", "• ", "· ", "* ", "✳ ", "✶ ", "✻ ", "✽ ", "✢ ", "○ ", "● ",
    ];
    PREFIXES.iter().any(|p| trimmed.starts_with(p))
}

fn codex_inline_question(recent: &[String]) -> Option<AgentState> {
    let header = recent
        .iter()
        .position(|r| r == "• Queued follow-up inputs")
        .unwrap_or(recent.len());

    let hint = |part: &str, label: &str| -> bool {
        let Some(split) = part.find(' ') else {
            return false;
        };
        split != 0 && &part[split + 1..] == label
    };

    let mut compact = false;
    for (i, row) in recent.iter().take(header.min(8)).enumerate() {
        let Some(mut rest) = row.strip_prefix("? ") else {
            continue;
        };
        let dlen = rest.bytes().take_while(|b| b.is_ascii_digit()).count();
        if dlen == 0 {
            continue;
        }
        let n: u32 = rest[..dlen].parse().ok()?;
        if n == 0 {
            continue;
        }
        rest = &rest[dlen..];
        let label = if n == 1 { " question" } else { " questions" };
        let Some(after) = rest.strip_prefix(label) else {
            continue;
        };
        if !after.is_empty() && !after.starts_with(" · ") {
            continue;
        }
        if (i > 0 && hint(&recent[i - 1], "to answer")) || (header < recent.len() && header == i + 1)
        {
            compact = true;
            break;
        }
    }

    if !compact {
        let (mut submit, mut skip, mut back) = (false, false, false);
        for row in recent.iter().take(header.min(4)) {
            let mut rem = row.as_str();
            while !rem.is_empty() {
                let (part, next) = match rem.find("  ") {
                    Some(idx) => (&rem[..idx], rem[idx..].trim_start_matches(' ')),
                    None => (rem, ""),
                };
                submit |= hint(part, "submit");
                skip |= hint(part, "skip");
                back |= hint(part, "main prompt") || hint(part, "prev question");
                rem = next;
            }
        }
        if !(submit && skip && back) {
            return None;
        }
    }

    if header < recent.len()
        && header + 1 < recent.len()
        && is_live_interrupt_status_line(&recent[header + 1], true)
    {
        return Some(AgentState::Working);
    }
    if compact {
        for row in recent.iter().take(header.min(5)) {
            if row.starts_with('›') {
                return Some(AgentState::Idle);
            }
        }
    }
    Some(AgentState::Unknown)
}

pub fn visible_agent_harness(lines: &[String]) -> String {
    let mut model = "";
    let mut accept_edits = false;
    for line in lines.iter().rev() {
        let s = line.to_ascii_lowercase();
        if s.contains("claude code") {
            return "claude".into();
        }
        if s.contains("openai codex") || s.contains("ask codex") {
            return "codex".into();
        }
        if s.contains("antigravity") {
            return "agy".into();
        }
        accept_edits |= s.contains("accept-edits");
        if model.is_empty() {
            if s.contains("gemini 4") {
                model = "agy";
            } else if s.contains("gpt-6") {
                model = "codex";
            } else if s.contains("opus ") || s.contains("sonnet ") {
                model = "claude";
            }
        }
    }
    if model.is_empty() && accept_edits {
        "agy".into()
    } else {
        model.into()
    }
}

pub(crate) fn plain_row(row: &side2_proto::Row) -> String {
    let mut line = String::with_capacity(row.cells.len());
    for cell in &row.cells {
        if cell.grapheme.is_empty() {
            line.push(' ');
        } else {
            for &cp in &cell.grapheme {
                if cp != 0 {
                    if let Some(ch) = char::from_u32(cp) {
                        line.push(ch);
                    }
                }
            }
        }
    }
    while line.ends_with(' ') {
        line.pop();
    }
    line
}

pub fn frame_plain_lines(frame: &TerminalFrame) -> Vec<String> {
    frame.changed.iter().map(plain_row).collect()
}

pub fn parse_osc7501_payload(sid: SessionId, raw: &str) -> Option<AgentReport> {
    let body = raw.trim();
    if body.is_empty() || body.len() > 4096 {
        return None;
    }
    let mut r = AgentReport {
        session_id: sid,
        state: AgentState::Unknown,
        source: "osc7501".into(),
        detail: String::new(),
        harness: String::new(),
        external_session_id: String::new(),
        seq: 0,
    };

    if body.starts_with('{') {
        let obj: serde_json::Value = serde_json::from_str(body).ok()?;
        let state_str = obj.get("state")?.as_str()?;
        r.state = parse_agent_state(state_str)?;
        if let Some(d) = obj.get("detail").and_then(|v| v.as_str()) {
            r.detail = d.to_string();
        }
        if let Some(h) = obj.get("harness").and_then(|v| v.as_str()) {
            r.harness = h.to_string();
        }
        if let Some(src) = obj.get("source").and_then(|v| v.as_str()) {
            r.source = src.to_string();
        }
        if let Some(ext) = obj.get("session_id").and_then(|v| v.as_str()) {
            r.external_session_id = ext.to_string();
        }
        if let Some(seq) = obj.get("seq").and_then(|v| v.as_u64()) {
            r.seq = seq;
        }
        return Some(r);
    }

    let mut found_state = false;
    for part in body.split(';') {
        if let Some((k, v)) = part.split_once('=') {
            let k = k.trim().to_ascii_lowercase();
            let v = v.trim();
            match k.as_str() {
                "state" | "status" => {
                    if let Some(parsed) = parse_agent_state(v) {
                        r.state = parsed;
                        found_state = true;
                    }
                }
                "detail" | "msg" | "message" => r.detail = v.to_string(),
                "harness" => r.harness = v.to_string(),
                "source" => r.source = v.to_string(),
                "session_id" => r.external_session_id = v.to_string(),
                "seq" => {
                    if let Ok(seq) = v.parse::<u64>() {
                        r.seq = seq;
                    }
                }
                _ => {}
            }
        } else if !found_state {
            if let Some(parsed) = parse_agent_state(part) {
                r.state = parsed;
                found_state = true;
            }
        }
    }
    found_state.then_some(r)
}

#[derive(Debug, Default, Clone)]
pub struct Osc7501Scanner {
    phase: OscPhase,
    num_buf: String,
    payload: String,
}

#[derive(Debug, Default, Clone, Copy, PartialEq, Eq)]
enum OscPhase {
    #[default]
    Ground,
    Esc,
    OscNum,
    Payload,
    PayloadEsc,
}

impl Osc7501Scanner {
    pub fn feed(&mut self, sid: SessionId, bytes: &[u8]) -> Vec<AgentReport> {
        let mut out = Vec::new();
        for &b in bytes {
            match self.phase {
                OscPhase::Ground => {
                    if b == 0x1B {
                        self.phase = OscPhase::Esc;
                    }
                }
                OscPhase::Esc => {
                    if b == b']' {
                        self.phase = OscPhase::OscNum;
                        self.num_buf.clear();
                    } else {
                        self.phase = if b == 0x1B {
                            OscPhase::Esc
                        } else {
                            OscPhase::Ground
                        };
                    }
                }
                OscPhase::OscNum => {
                    if b.is_ascii_digit() && self.num_buf.len() < 8 {
                        self.num_buf.push(b as char);
                    } else if b == b';' && self.num_buf == "7501" {
                        self.phase = OscPhase::Payload;
                        self.payload.clear();
                    } else {
                        self.phase = if b == 0x1B {
                            OscPhase::Esc
                        } else {
                            OscPhase::Ground
                        };
                    }
                }
                OscPhase::Payload => {
                    if b == 0x07 {
                        if let Some(rep) = parse_osc7501_payload(sid, &self.payload) {
                            out.push(rep);
                        }
                        self.payload.clear();
                        self.phase = OscPhase::Ground;
                    } else if b == 0x1B {
                        self.phase = OscPhase::PayloadEsc;
                    } else if self.payload.len() < 4096 {
                        self.payload.push(b as char);
                    } else {
                        self.payload.clear();
                        self.phase = OscPhase::Ground;
                    }
                }
                OscPhase::PayloadEsc => {
                    if b == b'\\' {
                        if let Some(rep) = parse_osc7501_payload(sid, &self.payload) {
                            out.push(rep);
                        }
                        self.payload.clear();
                        self.phase = OscPhase::Ground;
                    } else {
                        self.payload.clear();
                        self.phase = if b == b']' {
                            OscPhase::OscNum
                        } else {
                            OscPhase::Ground
                        };
                        self.num_buf.clear();
                    }
                }
            }
        }
        out
    }
}

#[derive(Debug, Clone)]
pub struct AgentStatusTracker {
    sid: SessionId,
    alive: bool,
    harness: String,
    external_session_id: String,
    explicit_report: Option<AgentReport>,
    hook_report: Option<AgentReport>,
    registered: bool,
    screen_state: AgentState,
    screen_source: String,
    screen_detail: String,
    screen_is_approval: bool,
    screen_question_pending: bool,
    resolved: AgentStatusUpdate,
    dirty: bool,
}

impl AgentStatusTracker {
    pub fn new(sid: SessionId) -> Self {
        Self {
            sid,
            alive: true,
            harness: String::new(),
            external_session_id: String::new(),
            explicit_report: None,
            hook_report: None,
            registered: false,
            screen_state: AgentState::Unknown,
            screen_source: String::new(),
            screen_detail: String::new(),
            screen_is_approval: false,
            screen_question_pending: false,
            resolved: AgentStatusUpdate {
                session_id: sid,
                state: AgentState::Unknown,
                source: "unknown".into(),
                detail: String::new(),
                harness: String::new(),
                external_session_id: String::new(),
                seq: 0,
            },
            dirty: false,
        }
    }

    pub fn set_identity(&mut self, harness: &str, ext_id: &str) {
        if self.harness != harness || self.external_session_id != ext_id {
            let alive = self.alive;
            *self = Self::new(self.sid);
            self.alive = alive;
            self.harness = harness.to_owned();
            self.external_session_id = ext_id.to_owned();
            self.registered = !harness.is_empty();
        }
        self.recompute();
    }

    pub fn set_alive(&mut self, is_alive: bool) {
        self.alive = is_alive;
        self.recompute();
    }

    pub fn apply_report(&mut self, mut r: AgentReport) {
        if r.source == "exec-shell"
            && r.detail == "returned_to_shell"
            && r.state == AgentState::Unknown
            && r.harness.is_empty()
            && r.external_session_id.is_empty()
        {
            let alive = self.alive;
            let had_identity = !self.harness.is_empty()
                || !self.external_session_id.is_empty()
                || !self.resolved.harness.is_empty()
                || !self.resolved.external_session_id.is_empty();
            let prev = self.resolved.clone();
            *self = Self::new(self.sid);
            self.alive = alive;
            self.resolved.source = "exec-shell".into();
            self.resolved.detail = "returned_to_shell".into();
            self.dirty = had_identity || self.resolved != prev;
            return;
        }
        let is_hook = r.source.eq_ignore_ascii_case("hook");
        if is_hook {
            if self.registered && !r.harness.is_empty() && r.harness != self.harness {
                return;
            }
            if let Some(prev) = &self.hook_report {
                if r.seq > 0 && prev.seq > 0 && r.seq < prev.seq {
                    return;
                }
            }
            if !self.external_session_id.is_empty()
                && !r.external_session_id.is_empty()
                && self.external_session_id != r.external_session_id
            {
                return;
            }
            if !r.harness.is_empty() {
                self.harness = r.harness.clone();
            }
            if !r.external_session_id.is_empty() {
                self.external_session_id = r.external_session_id.clone();
            }
            self.hook_report = Some(r);
        } else {
            if let Some(prev) = &self.explicit_report {
                if r.seq > 0 && prev.seq > 0 && r.seq < prev.seq {
                    return;
                }
            }
            if !r.harness.is_empty() {
                self.harness = r.harness.clone();
            }
            if !r.external_session_id.is_empty() {
                self.external_session_id = r.external_session_id.clone();
            }
            if r.source.is_empty() {
                r.source = "report".into();
            }
            self.explicit_report = Some(r);
        }
        self.recompute();
    }

    pub fn observe_frame(&mut self, frame: &TerminalFrame) {
        let lines = frame_plain_lines(frame);
        self.observe_screen(&lines);
    }

    pub fn observe_screen(&mut self, lines: &[String]) {
        self.screen_state = AgentState::Unknown;
        self.screen_source.clear();
        self.screen_detail.clear();
        self.screen_is_approval = false;
        self.screen_question_pending = false;

        let mut recent = Vec::new();
        for line in lines.iter().rev() {
            let t = line.trim();
            if !t.is_empty() {
                recent.push(t.to_string());
                if recent.len() >= 16 {
                    break;
                }
            }
        }

        if self.harness == "codex" {
            if let Some(activity) = codex_inline_question(&recent) {
                self.screen_question_pending = true;
                self.screen_state = activity;
                if activity != AgentState::Unknown {
                    self.screen_source = if activity == AgentState::Working {
                        "screen:working".into()
                    } else {
                        "screen:prompt".into()
                    };
                }
                self.recompute();
                return;
            }
        }

        const APPROVAL_MARKERS: &[&str] = &[
            "do you want to proceed",
            "allow once",
            "allow for this session",
            "allow always",
            "approve this",
            "approve tool",
            "permission requested",
            "waiting for approval",
            "waiting for confirmation",
            "yes, allow",
            "[y/n]",
            "[y/n/a]",
        ];
        for line in &recent {
            let low = line.to_ascii_lowercase();
            if APPROVAL_MARKERS.iter().any(|pat| low.contains(pat)) {
                self.screen_state = AgentState::Blocked;
                self.screen_source = "screen:approval".into();
                self.screen_detail = truncate_utf8(line, 96);
                self.screen_is_approval = true;
                self.recompute();
                return;
            }
        }

        // 1b. Interactive multi-choice question TUI detection
        {
            let footer_n = recent.len().min(4);
            let has_idle_shortcuts_footer = recent.iter().take(3).any(|l| {
                contains_ci(l, "? for shortcuts")
                    || contains_ci(l, "shift+tab")
                    || contains_ci(l, "ctrl+c to exit")
            });
            let numbered_options = recent.iter().filter(|l| is_numbered_option_line(l)).count();
            let mut is_question_tui = false;
            if !has_idle_shortcuts_footer {
                is_question_tui = recent
                    .iter()
                    .take(footer_n)
                    .any(|l| is_question_footer_line(l, numbered_options));
                if !is_question_tui && recent.len() >= 3 {
                    let chrono: Vec<&str> = recent.iter().rev().map(String::as_str).collect();
                    let mut saw_header_rule = false;
                    let mut saw_counter = false;
                    for k in 0..chrono.len() {
                        let low = chrono[k].to_ascii_lowercase();
                        if (low == "question" || low == "questions")
                            && k + 1 < chrono.len()
                            && is_horizontal_rule(chrono[k + 1])
                        {
                            saw_header_rule = true;
                        } else if saw_header_rule && is_question_counter_line(chrono[k]) {
                            saw_counter = true;
                        }
                    }
                    let has_cancel_footer = recent
                        .iter()
                        .take(2)
                        .any(|l| contains_ci(l, "esc to cancel") || contains_ci(l, "esc skip"));
                    if saw_counter && (numbered_options >= 2 || has_cancel_footer) {
                        is_question_tui = true;
                    }
                }
            }
            if is_question_tui {
                let chrono: Vec<&str> = recent.iter().rev().map(String::as_str).collect();
                let mut detail = String::new();
                for k in 0..chrono.len() {
                    if !is_question_counter_line(chrono[k]) {
                        continue;
                    }
                    if let Some((_, after)) = chrono[k].split_once(':') {
                        if !after.trim().is_empty() {
                            detail = truncate_utf8(chrono[k], 96);
                            break;
                        }
                    }
                    if k + 1 < chrono.len()
                        && !is_horizontal_rule(chrono[k + 1])
                        && !is_numbered_option_line(chrono[k + 1])
                        && !is_question_footer_line(chrono[k + 1], numbered_options)
                    {
                        detail = truncate_utf8(&format!("{}: {}", chrono[k], chrono[k + 1]), 96);
                    } else {
                        detail = truncate_utf8(chrono[k], 96);
                    }
                    break;
                }
                if detail.is_empty() {
                    if let Some(first_opt) =
                        chrono.iter().position(|l| is_numbered_option_line(l))
                    {
                        let mut fallback = String::new();
                        for k in (0..first_opt).rev() {
                            let line = chrono[k];
                            if is_horizontal_rule(line) {
                                break;
                            }
                            let low = line.to_ascii_lowercase();
                            if low == "question" || low == "questions" {
                                break;
                            }
                            if line.ends_with('?') {
                                detail = truncate_utf8(line, 96);
                                break;
                            }
                            if fallback.is_empty()
                                && !line.starts_with('☐')
                                && !line.starts_with('☑')
                            {
                                fallback = truncate_utf8(line, 96);
                            }
                        }
                        if detail.is_empty() && !fallback.is_empty() {
                            detail = fallback;
                        }
                    }
                }
                if detail.is_empty() {
                    detail = "Waiting for answer".into();
                }
                self.screen_state = AgentState::Blocked;
                self.screen_source = "screen:question".into();
                self.screen_detail = detail;
                self.screen_is_approval = true;
                self.recompute();
                return;
            }
        }

        // 2. Harness-aware screen classifier
        let detected_harness = visible_agent_harness(&recent);
        let mut known_harness = !self.harness.is_empty() || !detected_harness.is_empty();
        if !known_harness {
            known_harness = recent.iter().any(|l| {
                contains_ci(l, "claude code")
                    || contains_ci(l, "codex")
                    || contains_ci(l, "antigravity")
                    || contains_ci(l, "esc to interrupt")
                    || contains_ci(l, "esc to cancel")
            });
        }

        if known_harness {
            let chrome_n = recent.len().min(6);
            let has_rule = recent.iter().take(chrome_n).any(|l| is_horizontal_rule(l));
            let has_shortcuts_footer = recent.iter().take(4).any(|l| {
                contains_ci(l, "? for shortcuts")
                    || contains_ci(l, "shift+tab")
                    || contains_ci(l, "ctrl+c to exit")
            });

            let is_idle_prompt_line = |line: &str| -> bool {
                if line.starts_with('❯')
                    || line.starts_with('›')
                    || line.starts_with("codex>")
                    || line.starts_with("agy>")
                    || contains_ci(line, "try \"")
                {
                    return true;
                }
                (line == ">" || line.starts_with("> ")) && (has_rule || has_shortcuts_footer)
            };

            let prompt_idx = recent.iter().take(5).position(|l| is_idle_prompt_line(l));
            let upper_rule_idx = prompt_idx.and_then(|p| {
                recent
                    .iter()
                    .enumerate()
                    .skip(p + 1)
                    .take(8usize.saturating_sub(p + 1))
                    .find(|(_, l)| is_horizontal_rule(l))
                    .map(|(i, _)| i)
            });

            let mut work_scan_n = recent.len().min(chrome_n);
            if let Some(ur) = upper_rule_idx {
                let mut detail_top = ur + 1;
                let cap = recent.len().min(ur + 8);
                while detail_top < cap
                    && (recent[detail_top].starts_with('└')
                        || recent[detail_top].starts_with('├')
                        || recent[detail_top].starts_with('│'))
                {
                    detail_top += 1;
                }
                work_scan_n = recent.len().min((ur + 4).max(detail_top + 2).min(14));
            }

            let has_cancel_footer = recent
                .iter()
                .take(3)
                .enumerate()
                .take_while(|(i, _)| upper_rule_idx.map_or(true, |ur| *i < ur))
                .any(|(_, l)| contains_ci(l, "esc to cancel"));

            if has_cancel_footer {
                let mut detail = "Working".to_string();
                for line in recent.iter().take(10) {
                    if starts_with_braille_spinner(line)
                        || starts_with_ci(line, "thinking…")
                        || starts_with_ci(line, "thinking...")
                        || starts_with_ci(line, "working…")
                        || starts_with_ci(line, "working...")
                    {
                        detail = truncate_utf8(line, 96);
                        break;
                    }
                }
                self.screen_state = AgentState::Working;
                self.screen_source = "screen:working".into();
                self.screen_detail = detail;
                self.recompute();
                return;
            }

            for (i, line) in recent.iter().take(work_scan_n).enumerate() {
                let above_rule = upper_rule_idx.is_some_and(|ur| i > ur);
                let explicit_interrupt = is_live_interrupt_status_line(line, above_rule);
                if above_rule && !explicit_interrupt {
                    continue;
                }
                if starts_with_braille_spinner(line)
                    || explicit_interrupt
                    || starts_with_ci(line, "thinking…")
                    || starts_with_ci(line, "thinking...")
                    || starts_with_ci(line, "working…")
                    || starts_with_ci(line, "working...")
                {
                    self.screen_state = AgentState::Working;
                    self.screen_source = "screen:working".into();
                    self.screen_detail = truncate_utf8(line, 96);
                    self.recompute();
                    return;
                }
            }

            if prompt_idx.is_some() {
                self.screen_state = AgentState::Idle;
                self.screen_source = "screen:prompt".into();
                self.screen_detail = "Ready for input".into();
                self.recompute();
                return;
            }
        }

        self.recompute();
    }

    fn recompute(&mut self) {
        let mut next = AgentStatusUpdate {
            session_id: self.sid,
            state: AgentState::Unknown,
            source: "unknown".into(),
            detail: String::new(),
            harness: self.harness.clone(),
            external_session_id: self.external_session_id.clone(),
            seq: 0,
        };

        if !self.alive {
            next.state = AgentState::Exited;
            next.source = "process".into();
            next.detail = "Process exited".into();
        } else if let Some(rep) = self
            .explicit_report
            .as_ref()
            .filter(|r| r.state != AgentState::Unknown)
        {
            next.state = rep.state;
            next.source = rep.source.clone();
            next.detail = rep.detail.clone();
            next.seq = rep.seq;
        } else if self.screen_is_approval {
            next.state = AgentState::Blocked;
            next.source = self.screen_source.clone();
            next.detail = self.screen_detail.clone();
        } else if let Some(rep) = self
            .hook_report
            .as_ref()
            .filter(|r| r.state != AgentState::Unknown)
        {
            next.state = rep.state;
            next.source = rep.source.clone();
            next.detail = rep.detail.clone();
            next.seq = rep.seq;
        } else if self.screen_state != AgentState::Unknown {
            next.state = self.screen_state;
            next.source = self.screen_source.clone();
            next.detail = self.screen_detail.clone();
        }

        if self.screen_question_pending && self.harness == "codex" {
            mark_question_pending(&mut next);
        }

        if next != self.resolved {
            self.resolved = next;
            self.dirty = true;
        }
    }

    pub fn status(&self) -> &AgentStatusUpdate {
        &self.resolved
    }

    pub fn take_changed(&mut self) -> bool {
        std::mem::replace(&mut self.dirty, false)
    }
}

/// One literal line. No terminal controls, command prefixes, keyboard escapes,
/// directional overrides, or secondary lines inside a submit operation.
pub fn valid_agent_text(text: &str) -> bool {
    if text.is_empty() || text.len() > 2048 {
        return false;
    }
    let first = text.as_bytes()[0];
    if first < 128 && !first.is_ascii_alphanumeric() {
        return false;
    }
    for ch in text.chars() {
        let cp = ch as u32;
        if cp < 32
            || (0x7f..=0xa0).contains(&cp)
            || cp == 0x1680
            || (0x2000..=0x200f).contains(&cp)
            || (0x2028..=0x202f).contains(&cp)
            || (0x205f..=0x206f).contains(&cp)
            || cp == 0x3000
            || cp == 0xfeff
        {
            return false;
        }
    }
    true
}

fn is_empty_agy_prompt(prompt: &str, cursor_x: u16) -> bool {
    if prompt == ">" {
        return true;
    }
    if cursor_x != 2 {
        return false;
    }
    matches!(
        prompt,
        "> Accept-edits mode: file edits auto-approved (shift+tab to cycle)"
            | "> Auto mode: edits & safe commands auto-approved (shift+tab to cycle)"
            | "> Best-of-N mode: parallel arms, /model to pick models (shift+tab to cycle)"
            | "> Plan mode: research & plan only (shift+tab to cycle)"
    )
}

pub fn empty_agent_prompt(frame: &TerminalFrame, harness: &str, prompt_v2: bool) -> bool {
    if !frame.is_full_snapshot
        || !frame.cursor.visible
        || frame.changed.len() != frame.rows as usize
        || frame.cursor.y >= frame.rows
        || frame.cursor.x > 2
        || frame.cursor.x >= frame.cols
    {
        return false;
    }
    for (i, row) in frame.changed.iter().enumerate() {
        if row.y as usize != i || row.cells.len() != frame.cols as usize {
            return false;
        }
    }
    let lines = frame_plain_lines(frame);
    let y = frame.cursor.y as usize;
    let padded = lines.len().saturating_sub(y) > 6;
    let nbsp = harness == "claude" && lines[y] == "❯\u{00a0}";
    if padded || nbsp {
        if !prompt_v2
            || frame.cursor.x != 2
            || y == 0
            || y + 1 >= lines.len()
            || !is_horizontal_rule(&lines[y - 1])
            || !is_horizontal_rule(&lines[y + 1])
        {
            return false;
        }
        if padded {
            let footer = &lines[y + 2];
            let line_y = lines[y].trim_matches(|c| matches!(c, ' ' | '\t' | '\r' | '\n'));
            if harness != "agy"
                || !is_empty_agy_prompt(line_y, frame.cursor.x)
                || !(footer == "? for shortcuts" || footer.starts_with("? for shortcuts  "))
                || lines[y + 3..].iter().any(|r| !r.is_empty())
            {
                return false;
            }
        }
        let mut visible = AgentStatusTracker::new(frame.session_id);
        visible.set_identity(harness, "");
        visible.observe_screen(&lines);
        if visible.status().state != AgentState::Idle {
            return false;
        }
    }
    let prompt = lines[y].trim_matches(|c| matches!(c, ' ' | '\t' | '\r' | '\n'));
    let empty = (harness == "codex"
        && (prompt == "›" || prompt == "› Ask Codex to do anything"))
        || (harness == "claude" && (prompt == "❯" || nbsp))
        || (harness == "agy" && is_empty_agy_prompt(prompt, frame.cursor.x));
    if !empty {
        return false;
    }
    let mut upper_rule = false;
    for i in y.saturating_sub(6)..lines.len() {
        let line = lines[i].trim_matches(|c| matches!(c, ' ' | '\t' | '\r' | '\n'));
        if i < y && is_horizontal_rule(line) {
            upper_rule = true;
        }
        if contains_ci(line, "esc to interrupt")
            || contains_ci(line, "esc to cancel")
            || contains_ci(line, "tab to queue")
            || contains_ci(line, "pasted content")
            || contains_ci(line, "queued follow-up")
        {
            return false;
        }
    }
    if !upper_rule
        || y == 0
        || !is_horizontal_rule(lines[y - 1].trim_matches(|c| matches!(c, ' ' | '\t' | '\r' | '\n')))
    {
        return false;
    }
    for i in (y + 1)..lines.len() {
        let line = lines[i].trim_matches(|c| matches!(c, ' ' | '\t' | '\r' | '\n'));
        if !line.is_empty() {
            return is_horizontal_rule(line);
        }
    }
    false
}

#[cfg(test)]
mod tests {
    use super::*;

    #[test]
    fn exec_shell_return_osc_clears_identity() {
        let mut tracker = AgentStatusTracker::new(SessionId(7));
        tracker.set_identity("codex", "ext-1");
        let _ = tracker.take_changed();
        let mut osc = Osc7501Scanner::default();
        let reps = osc.feed(
            SessionId(7),
            b"\x1b]7501;state=unknown;source=exec-shell;detail=returned_to_shell\x07",
        );
        assert_eq!(reps.len(), 1);
        tracker.apply_report(reps.into_iter().next().unwrap());
        assert!(tracker.take_changed());
        assert!(tracker.status().harness.is_empty());
        assert!(tracker.status().external_session_id.is_empty());
        assert_eq!(tracker.status().source, "exec-shell");
        assert_eq!(tracker.status().detail, "returned_to_shell");
    }
}
