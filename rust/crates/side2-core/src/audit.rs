//! Append-only rotated redacted JSONL audit log (`<state_dir>/audit.jsonl`, mode 0600).
//!
//! Each file is kept open and a record costs one `write`. Terminal input is
//! not recorded per message: the messages one caller sends to one terminal
//! are folded into a single entry with counts, written when the input stops.
//! Denials and token, mesh and peer changes are also copied to
//! `security.jsonl`, which ordinary activity cannot rotate away.

use std::cell::RefCell;
use std::collections::BTreeMap;
use std::ffi::CString;
use std::fs;
use std::os::unix::fs::MetadataExt;
use std::os::fd::{AsRawFd, FromRawFd, OwnedFd};
use std::path::{Path, PathBuf};
use std::time::{SystemTime, UNIX_EPOCH};

use crate::fs_util::private_directory;

pub const DEFAULT_AUDIT_MAX_BYTES: usize = 4 * 1024 * 1024;
pub const MAX_AUDIT_FIELD_LEN: usize = 160;
/// Input from one caller to one terminal is written out once it has been
/// quiet for this long.
pub const INPUT_IDLE_FLUSH_MS: u64 = 60_000;
/// Most input summaries held in memory before all are written out.
const MAX_OPEN_INPUT_SUMMARIES: usize = 1024;

#[derive(Debug, Clone, Default)]
pub struct AuditEntry {
    pub ts_ms: u64,
    pub principal: String,
    pub token_id: String,
    pub host: String,
    pub op: String,
    pub scope: String,
    pub target: String,
    pub decision: String,
    pub outcome: String,
    /// Payload size of a terminal input message, when known.
    pub bytes: u64,
}

fn now_utc_ms() -> u64 {
    SystemTime::now()
        .duration_since(UNIX_EPOCH)
        .map(|d| d.as_millis() as u64)
        .unwrap_or(0)
}

fn is_value_delim(b: u8) -> bool {
    matches!(
        b,
        b' ' | b'\t' | b'\r' | b'\n' | b'&' | b';' | b',' | b'}' | b']' | b')' | b'"' | b'\''
    )
}

pub fn redact_secrets(input: &str) -> String {
    let bytes = input.as_bytes();
    let mut out = String::with_capacity(input.len());
    let mut i = 0;
    while i < bytes.len() {
        // Redact "Bearer <val>"
        if i + 7 <= bytes.len() && bytes[i..i + 7].eq_ignore_ascii_case(b"bearer ") {
            out.push_str(&input[i..i + 7]);
            i += 7;
            while i < bytes.len() && !is_value_delim(bytes[i]) {
                i += 1;
            }
            out.push_str("[REDACTED]");
            continue;
        }
        // Redact bare s2t_<8+ hex>_<16+ hex>
        if i + 4 < bytes.len() && &bytes[i..i + 4] == b"s2t_" {
            let mut p = i + 4;
            while p < bytes.len() && bytes[p].is_ascii_hexdigit() {
                p += 1;
            }
            if p - (i + 4) >= 8 && p < bytes.len() && bytes[p] == b'_' {
                let mut q = p + 1;
                while q < bytes.len() && bytes[q].is_ascii_hexdigit() {
                    q += 1;
                }
                if q - (p + 1) >= 16 {
                    out.push_str("[REDACTED]");
                    i = q;
                    continue;
                }
            }
        }
        // Redact key=value / "key":"value" for token / secret / phone_token
        let mut matched_key = None;
        for kw in [b"phone_token".as_slice(), b"token".as_slice(), b"secret".as_slice()] {
            if i + kw.len() < bytes.len() && bytes[i..i + kw.len()].eq_ignore_ascii_case(kw) {
                let prev_word = i > 0 && (bytes[i - 1].is_ascii_alphanumeric() || bytes[i - 1] == b'_');
                if !prev_word {
                    matched_key = Some(kw.len());
                    break;
                }
            }
        }
        if let Some(klen) = matched_key {
            let after = i + klen;
            if after < bytes.len() && bytes[after] == b'=' {
                out.push_str(&input[i..after + 1]);
                i = after + 1;
                while i < bytes.len() && !is_value_delim(bytes[i]) {
                    i += 1;
                }
                out.push_str("[REDACTED]");
                continue;
            }
        }
        let ch = input[i..].chars().next().unwrap();
        out.push(ch);
        i += ch.len_utf8();
    }
    out
}

fn truncate_utf8(s: &str, max_bytes: usize) -> String {
    if s.len() <= max_bytes {
        return s.to_string();
    }
    if max_bytes <= 3 {
        let mut cut = max_bytes;
        while cut > 0 && !s.is_char_boundary(cut) {
            cut -= 1;
        }
        return s[..cut].to_string();
    }
    let mut cut = max_bytes - 3;
    while cut > 0 && !s.is_char_boundary(cut) {
        cut -= 1;
    }
    let mut out = s[..cut].to_string();
    out.push_str("...");
    out
}

/// Terminal input operations, by their IPC and `side2.v2` names.
pub fn is_input_op(op: &str) -> bool {
    matches!(
        op,
        "terminal.input"
            | "terminal.key"
            | "terminal.paste"
            | "TerminalInputBytes"
            | "TerminalKeyEvent"
            | "TerminalPaste"
    )
}

/// Entries that must outlive ordinary activity: every denial, and changes to
/// who may connect.
fn is_security_event(decision: &str, op: &str) -> bool {
    decision != "allow"
        || op == "AuthenticateToken"
        || ["token.", "mesh.", "fleet.peer.", "Token", "Mesh"]
            .iter()
            .any(|prefix| op.starts_with(prefix))
}

/// One append-only file, kept open between records.
struct AuditFile {
    path: PathBuf,
    rotated_path: PathBuf,
    max_bytes: usize,
    fd: Option<OwnedFd>,
    size: usize,
    inode: u64,
    /// When the open file was last compared with the path.
    checked_ms: u64,
}

impl AuditFile {
    fn new(dir: &Path, name: &str, max_bytes: usize) -> Self {
        Self {
            path: dir.join(name),
            rotated_path: dir.join(format!("{name}.1")),
            max_bytes,
            fd: None,
            size: 0,
            inode: 0,
            checked_ms: 0,
        }
    }

    fn open(&mut self, state_dir: &Path) -> bool {
        self.fd = None;
        if private_directory(state_dir).is_err() {
            return false;
        }
        let Ok(cpath) = CString::new(self.path.as_os_str().as_encoded_bytes()) else {
            return false;
        };
        let raw_fd = unsafe {
            libc::open(
                cpath.as_ptr(),
                libc::O_CREAT | libc::O_APPEND | libc::O_WRONLY | libc::O_CLOEXEC | libc::O_NOFOLLOW,
                0o600,
            )
        };
        if raw_fd < 0 {
            return false;
        }
        let fd = unsafe { OwnedFd::from_raw_fd(raw_fd) };
        let mut st: libc::stat = unsafe { std::mem::zeroed() };
        if unsafe { libc::fchmod(fd.as_raw_fd(), 0o600) } != 0
            || unsafe { libc::fstat(fd.as_raw_fd(), &mut st) } != 0
        {
            return false;
        }
        self.size = st.st_size as usize;
        self.inode = st.st_ino as u64;
        self.fd = Some(fd);
        true
    }

    /// The path still names the file that is open. An operator may have
    /// moved or removed it.
    fn still_current(&self) -> bool {
        fs::symlink_metadata(&self.path).is_ok_and(|m| m.file_type().is_file() && m.ino() == self.inode)
    }

    fn append(&mut self, state_dir: &Path, line: &str, now_ms: u64) -> bool {
        if self.fd.is_some() && now_ms.abs_diff(self.checked_ms) >= 1_000 {
            self.checked_ms = now_ms;
            if !self.still_current() {
                self.fd = None;
            }
        }
        if self.fd.is_none() {
            self.checked_ms = now_ms;
            if !self.open(state_dir) {
                return false;
            }
        }
        if self.size > 0 && self.size + line.len() > self.max_bytes {
            let _ = fs::rename(&self.path, &self.rotated_path);
            if !self.open(state_dir) {
                return false;
            }
        }
        let Some(fd) = &self.fd else {
            return false;
        };
        let bytes = line.as_bytes();
        let mut pos = 0;
        while pos < bytes.len() {
            let n = unsafe {
                libc::write(
                    fd.as_raw_fd(),
                    bytes[pos..].as_ptr().cast::<libc::c_void>(),
                    bytes.len() - pos,
                )
            };
            if n < 0 {
                if std::io::Error::last_os_error().raw_os_error() == Some(libc::EINTR) {
                    continue;
                }
                self.fd = None;
                return false;
            }
            if n == 0 {
                self.fd = None;
                return false;
            }
            pos += n as usize;
        }
        self.size += bytes.len();
        true
    }
}

/// Input one caller has sent to one terminal since the last entry for it.
struct InputSummary {
    first: AuditEntry,
    last_ms: u64,
    messages: u64,
    bytes: u64,
}

type InputKey = (String, String, String, String);

pub struct AuditLog {
    state_dir: PathBuf,
    path: PathBuf,
    main: RefCell<AuditFile>,
    security: RefCell<AuditFile>,
    input: RefCell<BTreeMap<InputKey, InputSummary>>,
}

impl AuditLog {
    pub fn new(state_dir: impl AsRef<Path>, max_bytes: usize) -> Self {
        let dir = state_dir.as_ref().to_path_buf();
        let max_bytes = if max_bytes > 0 {
            max_bytes
        } else {
            DEFAULT_AUDIT_MAX_BYTES
        };
        Self {
            path: dir.join("audit.jsonl"),
            main: RefCell::new(AuditFile::new(&dir, "audit.jsonl", max_bytes)),
            security: RefCell::new(AuditFile::new(&dir, "security.jsonl", max_bytes)),
            input: RefCell::new(BTreeMap::new()),
            state_dir: dir,
        }
    }

    pub fn sanitize_field(raw: &str, max_len: usize) -> String {
        let redacted = redact_secrets(raw);
        truncate_utf8(&redacted, max_len)
    }

    pub fn path(&self) -> &Path {
        &self.path
    }

    /// Record an operation. Successful terminal input is counted and written
    /// later as one entry; see `flush_idle_input`.
    pub fn record(&self, entry: &AuditEntry) -> bool {
        let ts_ms = if entry.ts_ms > 0 {
            entry.ts_ms
        } else {
            now_utc_ms()
        };
        if is_input_op(&entry.op) && entry.decision == "allow" && entry.outcome == "ok" {
            self.count_input(entry, ts_ms);
            return true;
        }
        self.write_entry(entry, ts_ms, &entry.outcome)
    }

    fn count_input(&self, entry: &AuditEntry, ts_ms: u64) {
        let key = (
            entry.principal.clone(),
            entry.token_id.clone(),
            entry.host.clone(),
            entry.target.clone(),
        );
        let full = {
            let mut open = self.input.borrow_mut();
            let summary = open.entry(key).or_insert_with(|| InputSummary {
                first: AuditEntry {
                    ts_ms,
                    op: "terminal.input".into(),
                    ..entry.clone()
                },
                last_ms: ts_ms,
                messages: 0,
                bytes: 0,
            });
            summary.last_ms = ts_ms;
            summary.messages += 1;
            summary.bytes += entry.bytes;
            open.len() > MAX_OPEN_INPUT_SUMMARIES
        };
        if full {
            self.flush_input();
        }
    }

    fn write_summaries(&self, done: Vec<InputSummary>) {
        for summary in done {
            let outcome = format!(
                "ok messages={} bytes={} duration_ms={}",
                summary.messages,
                summary.bytes,
                summary.last_ms.saturating_sub(summary.first.ts_ms)
            );
            self.write_entry(&summary.first, summary.first.ts_ms, &outcome);
        }
    }

    /// Write the summaries of input that stopped at least
    /// `INPUT_IDLE_FLUSH_MS` ago. Returns when the next one falls due.
    pub fn flush_idle_input(&self, now_ms: u64) -> Option<u64> {
        let mut done = Vec::new();
        let next = {
            let mut open = self.input.borrow_mut();
            let idle: Vec<InputKey> = open
                .iter()
                .filter(|(_, s)| now_ms.saturating_sub(s.last_ms) >= INPUT_IDLE_FLUSH_MS)
                .map(|(k, _)| k.clone())
                .collect();
            for key in idle {
                done.extend(open.remove(&key));
            }
            open.values().map(|s| s.last_ms + INPUT_IDLE_FLUSH_MS).min()
        };
        self.write_summaries(done);
        next
    }

    /// Write the input summaries for one target, which is going away.
    pub fn flush_input_for_target(&self, target: &str) {
        let done = {
            let mut open = self.input.borrow_mut();
            let keys: Vec<InputKey> = open.keys().filter(|k| k.3 == target).cloned().collect();
            keys.iter().filter_map(|k| open.remove(k)).collect()
        };
        self.write_summaries(done);
    }

    /// Write every open input summary.
    pub fn flush_input(&self) {
        let done = std::mem::take(&mut *self.input.borrow_mut())
            .into_values()
            .collect();
        self.write_summaries(done);
    }

    fn write_entry(&self, entry: &AuditEntry, ts_ms: u64, outcome: &str) -> bool {
        let decision = if entry.decision.is_empty() {
            "deny"
        } else {
            entry.decision.as_str()
        };
        let doc = serde_json::json!({
            "ts_ms": ts_ms,
            "principal": Self::sanitize_field(&entry.principal, MAX_AUDIT_FIELD_LEN),
            "token_id": Self::sanitize_field(&entry.token_id, MAX_AUDIT_FIELD_LEN),
            "host": Self::sanitize_field(&entry.host, MAX_AUDIT_FIELD_LEN),
            "op": Self::sanitize_field(&entry.op, MAX_AUDIT_FIELD_LEN),
            "scope": Self::sanitize_field(&entry.scope, MAX_AUDIT_FIELD_LEN),
            "target": Self::sanitize_field(&entry.target, MAX_AUDIT_FIELD_LEN),
            "decision": decision,
            "outcome": Self::sanitize_field(outcome, MAX_AUDIT_FIELD_LEN),
        });
        let Ok(mut line) = serde_json::to_string(&doc) else {
            return false;
        };
        line.push('\n');
        let now_ms = now_utc_ms();
        let written = self
            .main
            .borrow_mut()
            .append(&self.state_dir, &line, now_ms);
        if is_security_event(decision, &entry.op) {
            self.security
                .borrow_mut()
                .append(&self.state_dir, &line, now_ms);
        }
        written
    }
}

impl Drop for AuditLog {
    fn drop(&mut self) {
        self.flush_input();
    }
}

#[cfg(test)]
mod tests {
    use super::*;
    use std::os::unix::fs::DirBuilderExt;

    struct Dir(PathBuf);

    impl Dir {
        fn new(name: &str) -> Self {
            let path = std::env::temp_dir().join(format!(
                "side2-audit-{}-{name}",
                side2_crypto::random_hex(6)
            ));
            fs::DirBuilder::new().mode(0o700).create(&path).unwrap();
            Self(path)
        }

        fn lines(&self, name: &str) -> Vec<serde_json::Value> {
            fs::read_to_string(self.0.join(name))
                .unwrap_or_default()
                .lines()
                .map(|l| serde_json::from_str(l).unwrap())
                .collect()
        }
    }

    impl Drop for Dir {
        fn drop(&mut self) {
            let _ = fs::remove_dir_all(&self.0);
        }
    }

    fn entry(op: &str, decision: &str, outcome: &str) -> AuditEntry {
        AuditEntry {
            ts_ms: 1_000,
            principal: "alice".into(),
            token_id: "t1".into(),
            host: "local".into(),
            op: op.into(),
            scope: "term:write".into(),
            target: "session:7".into(),
            decision: decision.into(),
            outcome: outcome.into(),
            bytes: 0,
        }
    }

    #[test]
    fn input_is_one_entry_with_counts() {
        let dir = Dir::new("input");
        let log = AuditLog::new(&dir.0, 0);
        for i in 0..500u64 {
            let mut e = entry("terminal.input", "allow", "ok");
            e.ts_ms = 1_000 + i;
            e.bytes = 3;
            assert!(log.record(&e));
        }
        assert!(dir.lines("audit.jsonl").is_empty());
        // Still typing: nothing is due.
        assert_eq!(log.flush_idle_input(2_000), Some(1_499 + INPUT_IDLE_FLUSH_MS));
        assert!(dir.lines("audit.jsonl").is_empty());
        assert_eq!(log.flush_idle_input(1_499 + INPUT_IDLE_FLUSH_MS), None);
        let lines = dir.lines("audit.jsonl");
        assert_eq!(lines.len(), 1, "{lines:?}");
        assert_eq!(lines[0]["op"], "terminal.input");
        assert_eq!(lines[0]["target"], "session:7");
        assert_eq!(lines[0]["ts_ms"], 1_000);
        assert_eq!(lines[0]["outcome"], "ok messages=500 bytes=1500 duration_ms=499");
        assert!(dir.lines("security.jsonl").is_empty());
    }

    #[test]
    fn failed_or_denied_input_is_recorded_at_once() {
        let dir = Dir::new("denied");
        let log = AuditLog::new(&dir.0, 0);
        log.record(&entry("terminal.input", "deny", "permission_denied"));
        log.record(&entry("terminal.key", "allow", "not_found"));
        assert_eq!(dir.lines("audit.jsonl").len(), 2);
        assert_eq!(dir.lines("security.jsonl").len(), 1);
    }

    #[test]
    fn input_is_written_when_its_terminal_goes_or_the_log_closes() {
        let dir = Dir::new("close");
        let log = AuditLog::new(&dir.0, 0);
        log.record(&entry("TerminalInputBytes", "allow", "ok"));
        let mut other = entry("terminal.paste", "allow", "ok");
        other.target = "session:8".into();
        log.record(&other);
        log.flush_input_for_target("session:7");
        assert_eq!(dir.lines("audit.jsonl").len(), 1);
        drop(log);
        let lines = dir.lines("audit.jsonl");
        assert_eq!(lines.len(), 2);
        assert_eq!(lines[1]["target"], "session:8");
    }

    #[test]
    fn security_events_have_their_own_file() {
        let dir = Dir::new("security");
        let log = AuditLog::new(&dir.0, 0);
        log.record(&entry("token.issue", "allow", "ok"));
        log.record(&entry("tab.create", "allow", "ok"));
        log.record(&entry("tab.create", "deny", "permission_denied"));
        log.record(&entry("AuthenticateToken", "allow", "ok"));
        let ops: Vec<String> = dir
            .lines("security.jsonl")
            .iter()
            .map(|l| format!("{}:{}", l["op"].as_str().unwrap(), l["decision"].as_str().unwrap()))
            .collect();
        assert_eq!(ops, ["token.issue:allow", "tab.create:deny", "AuthenticateToken:allow"]);
        assert_eq!(dir.lines("audit.jsonl").len(), 4);
    }

    #[test]
    fn rotates_and_follows_a_replaced_file() {
        let dir = Dir::new("rotate");
        let log = AuditLog::new(&dir.0, 600);
        for _ in 0..6 {
            log.record(&entry("tab.create", "allow", "ok"));
        }
        let live = fs::metadata(dir.0.join("audit.jsonl")).unwrap().len();
        assert!(live > 0 && live <= 600, "{live}");
        assert!(dir.0.join("audit.jsonl.1").exists());
        assert_eq!(dir.lines("audit.jsonl").len() + dir.lines("audit.jsonl.1").len() >= 4, true);

        // An operator removes the file. Records resume in a new one.
        fs::remove_file(dir.0.join("audit.jsonl")).unwrap();
        std::thread::sleep(std::time::Duration::from_millis(1_050));
        log.record(&entry("tab.close", "allow", "ok"));
        let lines = dir.lines("audit.jsonl");
        assert_eq!(lines.len(), 1);
        assert_eq!(lines[0]["op"], "tab.close");
        let mode = fs::metadata(dir.0.join("audit.jsonl")).unwrap().mode() & 0o777;
        assert_eq!(mode, 0o600);
    }
}
