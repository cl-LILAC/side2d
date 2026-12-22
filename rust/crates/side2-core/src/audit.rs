//! Append-only rotated redacted JSONL audit log (`<state_dir>/audit.jsonl`, mode 0600).
//! Exact port of `daemon/audit.{hpp,cpp}`.

use std::ffi::CString;
use std::fs;
use std::os::fd::{AsRawFd, FromRawFd, OwnedFd};
use std::path::{Path, PathBuf};
use std::time::{SystemTime, UNIX_EPOCH};

use crate::fs_util::private_directory;

pub const DEFAULT_AUDIT_MAX_BYTES: usize = 4 * 1024 * 1024;
pub const MAX_AUDIT_FIELD_LEN: usize = 160;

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

pub struct AuditLog {
    state_dir: PathBuf,
    path: PathBuf,
    rotated_path: PathBuf,
    max_bytes: usize,
}

impl AuditLog {
    pub fn new(state_dir: impl AsRef<Path>, max_bytes: usize) -> Self {
        let dir = state_dir.as_ref().to_path_buf();
        Self {
            path: dir.join("audit.jsonl"),
            rotated_path: dir.join("audit.jsonl.1"),
            state_dir: dir,
            max_bytes: if max_bytes > 0 {
                max_bytes
            } else {
                DEFAULT_AUDIT_MAX_BYTES
            },
        }
    }

    pub fn sanitize_field(raw: &str, max_len: usize) -> String {
        let redacted = redact_secrets(raw);
        truncate_utf8(&redacted, max_len)
    }

    pub fn path(&self) -> &Path {
        &self.path
    }

    pub fn record(&self, entry: &AuditEntry) -> bool {
        let ts_ms = if entry.ts_ms > 0 {
            entry.ts_ms
        } else {
            now_utc_ms()
        };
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
            "outcome": Self::sanitize_field(&entry.outcome, MAX_AUDIT_FIELD_LEN),
        });
        let Ok(mut line) = serde_json::to_string(&doc) else {
            return false;
        };
        line.push('\n');

        if private_directory(&self.state_dir).is_err() {
            return false;
        }

        if let Ok(meta) = fs::symlink_metadata(&self.path) {
            if meta.file_type().is_file() {
                let cur = meta.len() as usize;
                if cur > 0 && (cur >= self.max_bytes || cur + line.len() > self.max_bytes) {
                    let _ = fs::rename(&self.path, &self.rotated_path);
                }
            }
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
        unsafe {
            let _ = libc::fchmod(fd.as_raw_fd(), 0o600);
        }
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
                return false;
            }
            if n == 0 {
                return false;
            }
            pos += n as usize;
        }
        true
    }
}
