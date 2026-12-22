//! Pure read-only inert `--self-check` for staged candidate binaries
//! (`daemon/self_check.{hpp,cpp}`).
//!
//! P0 INVARIANTS:
//! - NEVER acquires `state.lock`
//! - NEVER opens any file for writing or modifies/trims/quarantines any file
//! - NEVER binds any socket or connects to any holder/peer

use std::fs::{self, File, OpenOptions};
use std::io::{self, Read};
use std::os::unix::fs::{MetadataExt, OpenOptionsExt};
use std::path::{Path, PathBuf};

use serde_json::{json, Value};
use side2_crypto::spki_fingerprint_from_pubkey_pem;
use side2_proto::{decode, payload_size, valid_utf8, Message, WorkspaceState};

use crate::release::{
    current_abi_floor, current_holder_protocol_rev, current_release_git_sha,
    current_release_version, current_state_schema_version, current_target_arch, current_target_os,
    RELEASE_TRUST_SCHEMA_VERSION,
};
use crate::strict_json::parse_json_strict;

const MAX_WORKSPACE_BYTES: usize = 8 * 1024 * 1024;
const MAX_LAYOUT_BYTES: usize = 2 * 1024 * 1024;
const MAX_DISK_BASELINES_BYTES: usize = 16 * 1024 * 1024;
const MAX_JOURNAL_SCAN_BYTES: usize = 128 * 1024 * 1024;
const MAX_DEAD_TERMINALS_BYTES: usize = 4 * 1024 * 1024;
const MAX_TOKENS_BYTES: usize = 4 * 1024 * 1024;
const MAX_PEERS_BYTES: usize = 2 * 1024 * 1024;
const MAX_TRUST_BYTES: usize = 2 * 1024 * 1024;
const MAX_SESSION_SEQ_BYTES: usize = 1024;

#[derive(Debug, Clone, Default)]
pub struct SelfCheckOptions {
    pub checkpoint_dir: PathBuf,
    pub require_checkpoint_dir: bool,
}

#[derive(Debug, Clone)]
pub struct SelfCheckFileStatus {
    pub name: String,
    pub present: bool,
    pub ok: bool,
    pub size_bytes: u64,
    pub records: u64,
    pub detail: String,
}

#[derive(Debug, Clone)]
pub struct SelfCheckResult {
    pub ok: bool,
    pub version: String,
    pub git_sha: String,
    pub target_os: String,
    pub target_arch: String,
    pub abi_floor: String,
    pub state_schema_version: u32,
    pub holder_protocol_rev: u32,
    pub checkpoint_dir: String,
    pub checkpoint_inspected: bool,
    pub files: Vec<SelfCheckFileStatus>,
    pub errors: Vec<String>,
}

struct ReadOnlyOpen {
    present: bool,
    ok: bool,
    file: Option<File>,
    size: u64,
    error: String,
}

fn open_readonly_regular(path: &Path, max_bytes: usize) -> ReadOnlyOpen {
    let file = match OpenOptions::new()
        .read(true)
        .custom_flags(libc::O_CLOEXEC | libc::O_NOFOLLOW)
        .open(path)
    {
        Ok(f) => f,
        Err(e) if e.kind() == io::ErrorKind::NotFound => {
            return ReadOnlyOpen {
                present: false,
                ok: true,
                file: None,
                size: 0,
                error: String::new(),
            };
        }
        Err(e) => {
            return ReadOnlyOpen {
                present: true,
                ok: false,
                file: None,
                size: 0,
                error: format!("cannot open read-only: {e}"),
            };
        }
    };
    let meta = match file.metadata() {
        Ok(m) => m,
        Err(e) => {
            return ReadOnlyOpen {
                present: true,
                ok: false,
                file: None,
                size: 0,
                error: format!("fstat failed: {e}"),
            };
        }
    };
    if !meta.file_type().is_file() {
        return ReadOnlyOpen {
            present: true,
            ok: false,
            file: None,
            size: 0,
            error: "expected regular file".into(),
        };
    }
    if meta.size() > max_bytes as u64 {
        return ReadOnlyOpen {
            present: true,
            ok: false,
            file: None,
            size: meta.size(),
            error: "file exceeds read-only check size limit".into(),
        };
    }
    ReadOnlyOpen {
        present: true,
        ok: true,
        file: Some(file),
        size: meta.size(),
        error: String::new(),
    }
}

fn read_all_bounded(file: &mut File, max_bytes: usize) -> Result<Vec<u8>, String> {
    let mut out = Vec::new();
    let mut buf = [0u8; 16384];
    loop {
        let n = file.read(&mut buf).map_err(|e| format!("read failed: {e}"))?;
        if n == 0 {
            break;
        }
        if out.len() + n > max_bytes {
            return Err("file grew past read-only size limit".into());
        }
        out.extend_from_slice(&buf[..n]);
    }
    Ok(out)
}

fn is_lower_hex_64(s: &str) -> bool {
    s.len() == 64 && s.bytes().all(|b| matches!(b, b'0'..=b'9' | b'a'..=b'f'))
}

fn parse_strict_u64(s: &str) -> Option<u64> {
    if s.is_empty() || s.len() > 20 || !s.bytes().all(|b| b.is_ascii_digit()) {
        return None;
    }
    s.parse::<u64>().ok()
}

fn record_file(res: &mut SelfCheckResult, st: SelfCheckFileStatus) {
    if !st.ok {
        res.ok = false;
        res.errors.push(format!("{}: {}", st.name, st.detail));
    }
    res.files.push(st);
}

fn validate_workspace_state(ws: &WorkspaceState) -> Result<(), String> {
    if ws.spaces.len() > 64 {
        return Err("workspace exceeds 64 spaces".into());
    }
    if ws.tabs.len() > 512 {
        return Err("workspace exceeds 512 tabs".into());
    }
    for s in &ws.spaces {
        if s.space_id.0 == 0
            || s.name.is_empty()
            || s.name.len() > 256
            || s.cwd.len() > 4096
            || s.meta_json.len() > 65536
        {
            return Err("invalid space metadata in workspace".into());
        }
        if s.labels.len() > 64 {
            return Err("space exceeds 64 labels".into());
        }
        for l in &s.labels {
            if l.key.is_empty() || l.key.len() > 128 || l.value.len() > 1024 {
                return Err("invalid space label in workspace".into());
            }
        }
    }
    for t in &ws.tabs {
        if t.tab_id.0 == 0
            || t.space_id.0 == 0
            || t.title.is_empty()
            || t.title.len() > 256
            || t.meta_json.len() > 65536
        {
            return Err("invalid tab metadata in workspace".into());
        }
        if t.nodes.is_empty() || t.nodes.len() > 64 {
            return Err("tab must contain 1..64 layout nodes".into());
        }
        for (i, n) in t.nodes.iter().enumerate() {
            if n.is_split {
                let first = n.first as usize;
                let second = n.second as usize;
                if first >= t.nodes.len()
                    || second >= t.nodes.len()
                    || first == i
                    || second == i
                    || first == second
                    || n.ratio_milli < 50
                    || n.ratio_milli > 950
                {
                    return Err("invalid split node in workspace".into());
                }
            }
        }
    }
    Ok(())
}

fn check_binary_workspace(dir: &Path, res: &mut SelfCheckResult) {
    let mut opened = open_readonly_regular(&dir.join("workspace"), MAX_WORKSPACE_BYTES);
    let mut st = SelfCheckFileStatus {
        name: "workspace".into(),
        present: opened.present,
        ok: opened.ok,
        size_bytes: opened.size,
        records: 0,
        detail: if !opened.present {
            "not present".into()
        } else {
            opened.error
        },
    };
    if !opened.present || !opened.ok {
        record_file(res, st);
        return;
    }
    let raw = match read_all_bounded(opened.file.as_mut().unwrap(), MAX_WORKSPACE_BYTES) {
        Ok(r) => r,
        Err(e) => {
            st.ok = false;
            st.detail = e;
            record_file(res, st);
            return;
        }
    };
    if raw.len() < 4 {
        st.ok = false;
        st.detail = "truncated workspace header".into();
        record_file(res, st);
        return;
    }
    match payload_size(&raw[..4]) {
        Ok(expected) if raw.len() == expected as usize + 4 => match decode(&raw[4..]) {
            Ok(pkt) => match pkt.message {
                Message::WorkspaceState(ws) => match validate_workspace_state(&ws) {
                    Ok(()) => {
                        st.records = (ws.spaces.len() + ws.tabs.len()) as u64;
                        st.detail = format!(
                            "spaces={} tabs={} rev={}",
                            ws.spaces.len(),
                            ws.tabs.len(),
                            ws.workspace_rev
                        );
                    }
                    Err(e) => {
                        st.ok = false;
                        st.detail = e;
                    }
                },
                _ => {
                    st.ok = false;
                    st.detail = "unexpected message variant in workspace file".into();
                }
            },
            Err(e) => {
                st.ok = false;
                st.detail = format!("decode failed: {e}");
            }
        },
        Ok(_) => {
            st.ok = false;
            st.detail = "workspace frame length mismatch".into();
        }
        Err(e) => {
            st.ok = false;
            st.detail = format!("decode failed: {e}");
        }
    }
    record_file(res, st);
}

fn check_json_workspace(dir: &Path, filename: &str, res: &mut SelfCheckResult) {
    let mut opened = open_readonly_regular(&dir.join(filename), MAX_WORKSPACE_BYTES);
    let mut st = SelfCheckFileStatus {
        name: filename.into(),
        present: opened.present,
        ok: opened.ok,
        size_bytes: opened.size,
        records: 0,
        detail: if !opened.present {
            "not present".into()
        } else {
            opened.error
        },
    };
    if !opened.present || !opened.ok {
        record_file(res, st);
        return;
    }
    let raw = match read_all_bounded(opened.file.as_mut().unwrap(), MAX_WORKSPACE_BYTES) {
        Ok(r) => r,
        Err(e) => {
            st.ok = false;
            st.detail = e;
            record_file(res, st);
            return;
        }
    };
    let Ok(sv) = std::str::from_utf8(&raw) else {
        st.ok = false;
        st.detail = "invalid UTF-8".into();
        record_file(res, st);
        return;
    };
    let parsed = parse_json_strict(sv, MAX_WORKSPACE_BYTES, 32);
    if !parsed.ok {
        st.ok = false;
        st.detail = format!("JSON validation failed: {}", parsed.error);
        record_file(res, st);
        return;
    }
    let Some(obj) = parsed.value.as_object() else {
        st.ok = false;
        st.detail = "root must be JSON object".into();
        record_file(res, st);
        return;
    };
    if let Some(v) = obj.get("version") {
        if v.as_u64() != Some(1) {
            st.ok = false;
            st.detail = "unsupported workspace JSON version".into();
            record_file(res, st);
            return;
        }
    }
    let mut spaces = 0u64;
    if let Some(sp) = obj.get("spaces") {
        let Some(arr) = sp.as_array().filter(|a| a.len() <= 64) else {
            st.ok = false;
            st.detail = "invalid spaces array".into();
            record_file(res, st);
            return;
        };
        for s in arr {
            let valid = s.as_object().map_or(false, |o| {
                o.get("space_id").and_then(|v| v.as_u64()).unwrap_or(0) > 0
                    && o.get("name")
                        .and_then(|v| v.as_str())
                        .map_or(false, |n| !n.is_empty())
            });
            if !valid {
                st.ok = false;
                st.detail = "invalid space entry".into();
                record_file(res, st);
                return;
            }
        }
        spaces = arr.len() as u64;
    }
    let mut tabs = 0u64;
    if let Some(tb) = obj.get("tabs") {
        let Some(arr) = tb.as_array().filter(|a| a.len() <= 512) else {
            st.ok = false;
            st.detail = "invalid tabs array".into();
            record_file(res, st);
            return;
        };
        for t in arr {
            let valid = t.as_object().map_or(false, |o| {
                o.get("tab_id").and_then(|v| v.as_u64()).unwrap_or(0) > 0
                    && o.get("space_id").and_then(|v| v.as_u64()).unwrap_or(0) > 0
                    && o.get("title")
                        .and_then(|v| v.as_str())
                        .map_or(false, |n| !n.is_empty())
            });
            if !valid {
                st.ok = false;
                st.detail = "invalid tab entry".into();
                record_file(res, st);
                return;
            }
        }
        tabs = arr.len() as u64;
    }
    st.records = spaces + tabs;
    st.detail = format!("spaces={spaces} tabs={tabs}");
    record_file(res, st);
}

fn check_binary_layout(dir: &Path, res: &mut SelfCheckResult) {
    let mut opened = open_readonly_regular(&dir.join("layout"), MAX_LAYOUT_BYTES);
    let mut st = SelfCheckFileStatus {
        name: "layout".into(),
        present: opened.present,
        ok: opened.ok,
        size_bytes: opened.size,
        records: 0,
        detail: if !opened.present {
            "not present".into()
        } else {
            opened.error
        },
    };
    if !opened.present || !opened.ok {
        record_file(res, st);
        return;
    }
    let raw = match read_all_bounded(opened.file.as_mut().unwrap(), MAX_LAYOUT_BYTES) {
        Ok(r) => r,
        Err(e) => {
            st.ok = false;
            st.detail = e;
            record_file(res, st);
            return;
        }
    };
    if raw.len() < 4 {
        st.ok = false;
        st.detail = "truncated layout header".into();
        record_file(res, st);
        return;
    }
    match payload_size(&raw[..4]) {
        Ok(expected) if raw.len() == expected as usize + 4 => match decode(&raw[4..]) {
            Ok(pkt) => match pkt.message {
                Message::LayoutSnapshot(snap) => {
                    if snap.blob.len() > 1024 * 1024 || !valid_utf8(snap.blob.as_bytes()) {
                        st.ok = false;
                        st.detail = "invalid UTF-8 or oversized layout blob".into();
                    } else {
                        st.records = 1;
                        st.detail = format!("layout_rev={}", snap.layout_rev);
                    }
                }
                _ => {
                    st.ok = false;
                    st.detail = "unexpected message variant in layout file".into();
                }
            },
            Err(e) => {
                st.ok = false;
                st.detail = format!("decode failed: {e}");
            }
        },
        Ok(_) => {
            st.ok = false;
            st.detail = "layout frame length mismatch".into();
        }
        Err(e) => {
            st.ok = false;
            st.detail = format!("decode failed: {e}");
        }
    }
    record_file(res, st);
}

fn is_valid_journal_record(msg: &Message) -> bool {
    matches!(
        msg,
        Message::BufferSnapshot(_)
            | Message::BufferEdit(_)
            | Message::BufferUndo(_)
            | Message::BufferRedo(_)
            | Message::HistoryCheckpoint(_)
            | Message::HistoryDelta(_)
            | Message::DiskReload(_)
            | Message::BufferClose(_)
    )
}

fn check_buffers_journal(dir: &Path, res: &mut SelfCheckResult) {
    let mut opened = open_readonly_regular(&dir.join("buffers.journal"), MAX_JOURNAL_SCAN_BYTES);
    let mut st = SelfCheckFileStatus {
        name: "buffers.journal".into(),
        present: opened.present,
        ok: opened.ok,
        size_bytes: opened.size,
        records: 0,
        detail: if !opened.present {
            "not present".into()
        } else {
            opened.error
        },
    };
    if !opened.present || !opened.ok {
        record_file(res, st);
        return;
    }
    let file = opened.file.as_mut().unwrap();
    let mut frames = 0u64;
    let mut scanned = 0usize;
    loop {
        let mut prefix = [0u8; 4];
        let mut got = 0usize;
        while got < 4 {
            match file.read(&mut prefix[got..]) {
                Ok(0) => break,
                Ok(n) => got += n,
                Err(e) if e.kind() == io::ErrorKind::Interrupted => continue,
                Err(e) => {
                    st.ok = false;
                    st.detail = format!("read failed: {e}");
                    break;
                }
            }
        }
        if !st.ok || got == 0 {
            break;
        }
        if got < 4 {
            st.ok = false;
            st.detail = format!("truncated frame header at offset {scanned}");
            break;
        }
        let body_len = match payload_size(&prefix) {
            Ok(n) => n as usize,
            Err(e) => {
                st.ok = false;
                st.detail = format!("invalid frame length at offset {scanned}: {e}");
                break;
            }
        };
        if scanned + 4 + body_len > MAX_JOURNAL_SCAN_BYTES {
            st.ok = false;
            st.detail = "buffers.journal exceeds read-only scan limit".into();
            break;
        }
        let mut body = vec![0u8; body_len];
        if let Err(e) = file.read_exact(&mut body) {
            st.ok = false;
            st.detail = if e.kind() == io::ErrorKind::UnexpectedEof {
                format!("truncated frame body at offset {scanned}")
            } else {
                format!("read failed: {e}")
            };
            break;
        }
        match decode(&body) {
            Ok(pkt) => {
                if !is_valid_journal_record(&pkt.message) {
                    st.ok = false;
                    st.detail = format!("unexpected journal message type at frame {frames}");
                    break;
                }
            }
            Err(e) => {
                st.ok = false;
                st.detail = format!("corrupt journal frame {frames}: {e}");
                break;
            }
        }
        frames += 1;
        scanned += 4 + body_len;
    }
    if st.ok {
        st.records = frames;
        st.detail = format!("frames={frames}");
    }
    record_file(res, st);
}

fn check_buffers_disk(dir: &Path, res: &mut SelfCheckResult) {
    let mut opened = open_readonly_regular(&dir.join("buffers.disk"), MAX_DISK_BASELINES_BYTES);
    let mut st = SelfCheckFileStatus {
        name: "buffers.disk".into(),
        present: opened.present,
        ok: opened.ok,
        size_bytes: opened.size,
        records: 0,
        detail: if !opened.present {
            "not present".into()
        } else {
            opened.error
        },
    };
    if !opened.present || !opened.ok {
        record_file(res, st);
        return;
    }
    let raw = match read_all_bounded(opened.file.as_mut().unwrap(), MAX_DISK_BASELINES_BYTES) {
        Ok(r) => r,
        Err(e) => {
            st.ok = false;
            st.detail = e;
            record_file(res, st);
            return;
        }
    };
    if raw.len() < 12 || &raw[..4] != b"S2DF" {
        st.ok = false;
        st.detail = "invalid S2DF header".into();
        record_file(res, st);
        return;
    }
    let version = u32::from_le_bytes([raw[4], raw[5], raw[6], raw[7]]);
    let count = u32::from_le_bytes([raw[8], raw[9], raw[10], raw[11]]);
    if version != 2 {
        st.ok = false;
        st.detail = format!("unsupported buffers.disk version {version}");
        record_file(res, st);
        return;
    }
    const ENTRY_BYTES: u64 = 8 + 1 + 8 + 32;
    let expected = 12u64 + (count as u64) * ENTRY_BYTES;
    if raw.len() as u64 != expected {
        st.ok = false;
        st.detail = format!(
            "buffers.disk length mismatch (expected {expected}, got {})",
            raw.len()
        );
        record_file(res, st);
        return;
    }
    for i in 0..count {
        let off = 12 + (i as usize) * (ENTRY_BYTES as usize) + 8;
        if raw[off] > 1 {
            st.ok = false;
            st.detail = format!("invalid exists flag in buffers.disk entry {i}");
            record_file(res, st);
            return;
        }
    }
    st.records = count as u64;
    st.detail = format!("entries={count}");
    record_file(res, st);
}

fn check_session_seq(dir: &Path, res: &mut SelfCheckResult) {
    let mut opened = open_readonly_regular(&dir.join("session_seq"), MAX_SESSION_SEQ_BYTES);
    let mut st = SelfCheckFileStatus {
        name: "session_seq".into(),
        present: opened.present,
        ok: opened.ok,
        size_bytes: opened.size,
        records: 0,
        detail: if !opened.present {
            "not present".into()
        } else {
            opened.error
        },
    };
    if !opened.present || !opened.ok {
        record_file(res, st);
        return;
    }
    let raw = match read_all_bounded(opened.file.as_mut().unwrap(), MAX_SESSION_SEQ_BYTES) {
        Ok(r) => r,
        Err(e) => {
            st.ok = false;
            st.detail = e;
            record_file(res, st);
            return;
        }
    };
    let text = String::from_utf8_lossy(&raw);
    let trimmed = text.trim_end_matches(['\n', '\r', ' ']);
    if trimmed.is_empty() {
        st.detail = "empty".into();
        record_file(res, st);
        return;
    }
    match parse_strict_u64(trimmed) {
        Some(v) if v > 0 => {
            st.records = 1;
            st.detail = format!("next_session={v}");
        }
        _ => {
            st.ok = false;
            st.detail = "invalid session_seq value".into();
        }
    }
    record_file(res, st);
}

fn check_dead_terminals(dir: &Path, res: &mut SelfCheckResult) {
    let mut opened = open_readonly_regular(&dir.join("dead_terminals"), MAX_DEAD_TERMINALS_BYTES);
    let mut st = SelfCheckFileStatus {
        name: "dead_terminals".into(),
        present: opened.present,
        ok: opened.ok,
        size_bytes: opened.size,
        records: 0,
        detail: if !opened.present {
            "not present".into()
        } else {
            opened.error
        },
    };
    if !opened.present || !opened.ok {
        record_file(res, st);
        return;
    }
    let raw = match read_all_bounded(opened.file.as_mut().unwrap(), MAX_DEAD_TERMINALS_BYTES) {
        Ok(r) => r,
        Err(e) => {
            st.ok = false;
            st.detail = e;
            record_file(res, st);
            return;
        }
    };
    let text = String::from_utf8_lossy(&raw);
    let mut entries = 0u64;
    for (idx, line) in text.lines().enumerate() {
        let t = line.trim();
        if t.is_empty() {
            continue;
        }
        let parts: Vec<&str> = t.split_whitespace().collect();
        if parts.len() != 2 {
            st.ok = false;
            st.detail = format!(
                "malformed line {} (expected '<session_id> <timestamp_ms>')",
                idx + 1
            );
            record_file(res, st);
            return;
        }
        let (Some(sid), Some(ts)) = (parse_strict_u64(parts[0]), parse_strict_u64(parts[1])) else {
            st.ok = false;
            st.detail = format!("invalid numeric fields on line {}", idx + 1);
            record_file(res, st);
            return;
        };
        if sid == 0 || ts == 0 {
            st.ok = false;
            st.detail = format!("invalid numeric fields on line {}", idx + 1);
            record_file(res, st);
            return;
        }
        entries += 1;
    }
    st.records = entries;
    st.detail = format!("entries={entries}");
    record_file(res, st);
}

fn check_tokens_json(dir: &Path, res: &mut SelfCheckResult) {
    let mut opened = open_readonly_regular(&dir.join("tokens.json"), MAX_TOKENS_BYTES);
    let mut st = SelfCheckFileStatus {
        name: "tokens.json".into(),
        present: opened.present,
        ok: opened.ok,
        size_bytes: opened.size,
        records: 0,
        detail: if !opened.present {
            "not present".into()
        } else {
            opened.error
        },
    };
    if !opened.present || !opened.ok {
        record_file(res, st);
        return;
    }
    let raw = match read_all_bounded(opened.file.as_mut().unwrap(), MAX_TOKENS_BYTES) {
        Ok(r) => r,
        Err(e) => {
            st.ok = false;
            st.detail = e;
            record_file(res, st);
            return;
        }
    };
    let Ok(sv) = std::str::from_utf8(&raw) else {
        st.ok = false;
        st.detail = "invalid UTF-8".into();
        record_file(res, st);
        return;
    };
    let parsed = parse_json_strict(sv, MAX_TOKENS_BYTES, 32);
    if !parsed.ok {
        st.ok = false;
        st.detail = format!("JSON validation failed: {}", parsed.error);
        record_file(res, st);
        return;
    }
    let Some(doc) = parsed.value.as_object() else {
        st.ok = false;
        st.detail = "root must be JSON object".into();
        record_file(res, st);
        return;
    };
    if let Some(sv) = doc.get("schema_version") {
        if sv.as_u64() != Some(1) {
            st.ok = false;
            st.detail = "unsupported tokens.json schema_version".into();
            record_file(res, st);
            return;
        }
    }
    if let Some(lpi) = doc.get("legacy_phone_imported") {
        if !lpi.is_boolean() {
            st.ok = false;
            st.detail = "legacy_phone_imported must be boolean".into();
            record_file(res, st);
            return;
        }
    }
    let mut count = 0u64;
    if let Some(toks) = doc.get("tokens") {
        let Some(arr) = toks.as_array() else {
            st.ok = false;
            st.detail = "'tokens' must be array".into();
            record_file(res, st);
            return;
        };
        for item in arr {
            let Some(o) = item.as_object() else {
                st.ok = false;
                st.detail = "invalid token entry schema".into();
                record_file(res, st);
                return;
            };
            let tid_ok = o
                .get("token_id")
                .and_then(|v| v.as_str())
                .map_or(false, |s| !s.is_empty());
            let hash_ok = o
                .get("sha256_hash")
                .and_then(|v| v.as_str())
                .map_or(false, |s| !s.is_empty());
            if !tid_ok || !hash_ok {
                st.ok = false;
                st.detail = "invalid token entry schema".into();
                record_file(res, st);
                return;
            }
            if let Some(sc) = o.get("scopes") {
                if sc.as_u64().is_none() {
                    st.ok = false;
                    st.detail = "token scopes must be unsigned integer".into();
                    record_file(res, st);
                    return;
                }
            }
            if let Some(v1) = o.get("v1_only") {
                if !v1.is_boolean() {
                    st.ok = false;
                    st.detail = "token v1_only must be boolean".into();
                    record_file(res, st);
                    return;
                }
            }
        }
        count = arr.len() as u64;
    }
    st.records = count;
    st.detail = format!("tokens={count}");
    record_file(res, st);
}

fn check_known_peers_json(dir: &Path, res: &mut SelfCheckResult) {
    let mut opened = open_readonly_regular(&dir.join("known_peers.json"), MAX_PEERS_BYTES);
    let mut st = SelfCheckFileStatus {
        name: "known_peers.json".into(),
        present: opened.present,
        ok: opened.ok,
        size_bytes: opened.size,
        records: 0,
        detail: if !opened.present {
            "not present".into()
        } else {
            opened.error
        },
    };
    if !opened.present || !opened.ok {
        record_file(res, st);
        return;
    }
    let raw = match read_all_bounded(opened.file.as_mut().unwrap(), MAX_PEERS_BYTES) {
        Ok(r) => r,
        Err(e) => {
            st.ok = false;
            st.detail = e;
            record_file(res, st);
            return;
        }
    };
    let Ok(sv) = std::str::from_utf8(&raw) else {
        st.ok = false;
        st.detail = "invalid UTF-8".into();
        record_file(res, st);
        return;
    };
    let parsed = parse_json_strict(sv, MAX_PEERS_BYTES, 32);
    if !parsed.ok {
        st.ok = false;
        st.detail = format!("JSON validation failed: {}", parsed.error);
        record_file(res, st);
        return;
    }
    let Some(root) = parsed.value.as_object() else {
        st.ok = false;
        st.detail = "root must be JSON object".into();
        record_file(res, st);
        return;
    };
    if root.get("schema_version").and_then(|v| v.as_u64()) != Some(1) {
        st.ok = false;
        st.detail = "unsupported known_peers.json schema_version".into();
        record_file(res, st);
        return;
    }
    let mut peers = 0u64;
    if let Some(jpeers) = root.get("peers") {
        let Some(arr) = jpeers.as_array() else {
            st.ok = false;
            st.detail = "'peers' must be array".into();
            record_file(res, st);
            return;
        };
        for jp in arr {
            let Some(o) = jp.as_object() else {
                st.ok = false;
                st.detail = "invalid peer entry schema".into();
                record_file(res, st);
                return;
            };
            let (Some(pid), Some(pem), Some(fp)) = (
                o.get("peer_id").and_then(|v| v.as_str()),
                o.get("pubkey_pem").and_then(|v| v.as_str()),
                o.get("fingerprint").and_then(|v| v.as_str()),
            ) else {
                st.ok = false;
                st.detail = "invalid peer entry schema".into();
                record_file(res, st);
                return;
            };
            match spki_fingerprint_from_pubkey_pem(pem) {
                Ok(computed) if computed == fp => {}
                Ok(_) => {
                    st.ok = false;
                    st.detail = format!("peer fingerprint mismatch for {pid}");
                    record_file(res, st);
                    return;
                }
                Err(e) => {
                    st.ok = false;
                    st.detail = format!("parse failed: {e}");
                    record_file(res, st);
                    return;
                }
            }
        }
        peers = arr.len() as u64;
    }
    if let Some(jinv) = root.get("invites") {
        let Some(arr) = jinv.as_array() else {
            st.ok = false;
            st.detail = "'invites' must be array".into();
            record_file(res, st);
            return;
        };
        for ji in arr {
            let ok = ji.as_object().map_or(false, |o| {
                o.get("invite_id").and_then(|v| v.as_str()).is_some()
                    && o.get("secret_sha256").and_then(|v| v.as_str()).is_some()
            });
            if !ok {
                st.ok = false;
                st.detail = "invalid invite entry schema".into();
                record_file(res, st);
                return;
            }
        }
    }
    st.records = peers;
    st.detail = format!("peers={peers}");
    record_file(res, st);
}

fn check_update_trust_json(dir: &Path, res: &mut SelfCheckResult) {
    let mut opened = open_readonly_regular(&dir.join("update_trust.json"), MAX_TRUST_BYTES);
    let mut st = SelfCheckFileStatus {
        name: "update_trust.json".into(),
        present: opened.present,
        ok: opened.ok,
        size_bytes: opened.size,
        records: 0,
        detail: if !opened.present {
            "not present".into()
        } else {
            opened.error
        },
    };
    if !opened.present || !opened.ok {
        record_file(res, st);
        return;
    }
    let raw = match read_all_bounded(opened.file.as_mut().unwrap(), MAX_TRUST_BYTES) {
        Ok(r) => r,
        Err(e) => {
            st.ok = false;
            st.detail = e;
            record_file(res, st);
            return;
        }
    };
    let Ok(sv) = std::str::from_utf8(&raw) else {
        st.ok = false;
        st.detail = "invalid UTF-8".into();
        record_file(res, st);
        return;
    };
    let parsed = parse_json_strict(sv, MAX_TRUST_BYTES, 32);
    if !parsed.ok {
        st.ok = false;
        st.detail = format!("JSON validation failed: {}", parsed.error);
        record_file(res, st);
        return;
    }
    let Some(root) = parsed.value.as_object() else {
        st.ok = false;
        st.detail = "root must be JSON object".into();
        record_file(res, st);
        return;
    };
    if root.get("schema_version").and_then(|v| v.as_u64())
        != Some(RELEASE_TRUST_SCHEMA_VERSION as u64)
    {
        st.ok = false;
        st.detail = "unsupported update_trust.json schema_version".into();
        record_file(res, st);
        return;
    }
    if let Some(jseq) = root.get("highest_accepted_seq") {
        let Some(map) = jseq.as_object() else {
            st.ok = false;
            st.detail = "highest_accepted_seq must be object".into();
            record_file(res, st);
            return;
        };
        if map.values().any(|v| v.as_u64().is_none()) {
            st.ok = false;
            st.detail = "highest_accepted_seq values must be unsigned".into();
            record_file(res, st);
            return;
        }
    }
    let mut qcount = 0u64;
    if let Some(jq) = root.get("quarantined") {
        let Some(map) = jq.as_object() else {
            st.ok = false;
            st.detail = "quarantined must be object".into();
            record_file(res, st);
            return;
        };
        for (sha, v) in map {
            let ok = is_lower_hex_64(sha)
                && v.as_object().map_or(false, |o| {
                    o.get("reason").and_then(|x| x.as_str()).is_some()
                        && o.get("quarantined_at_ms").and_then(|x| x.as_u64()).is_some()
                });
            if !ok {
                st.ok = false;
                st.detail = "invalid quarantined entry".into();
                record_file(res, st);
                return;
            }
        }
        qcount = map.len() as u64;
    }
    if let Some(jh) = root.get("history") {
        let Some(arr) = jh.as_array() else {
            st.ok = false;
            st.detail = "history must be array".into();
            record_file(res, st);
            return;
        };
        for ev in arr {
            let ok = ev.as_object().map_or(false, |o| {
                o.get("ts_ms").and_then(|x| x.as_u64()).is_some()
                    && o.get("action").and_then(|x| x.as_str()).is_some()
                    && o.get("sha256").and_then(|x| x.as_str()).is_some()
                    && o.get("release_seq").and_then(|x| x.as_u64()).is_some()
                    && o.get("version").and_then(|x| x.as_str()).is_some()
                    && o.get("detail").and_then(|x| x.as_str()).is_some()
            });
            if !ok {
                st.ok = false;
                st.detail = "invalid history entry".into();
                record_file(res, st);
                return;
            }
        }
    }
    st.records = qcount;
    st.detail = format!("quarantined={qcount}");
    record_file(res, st);
}

pub fn run_self_check(opts: &SelfCheckOptions) -> SelfCheckResult {
    let mut res = SelfCheckResult {
        ok: true,
        version: current_release_version().to_string(),
        git_sha: current_release_git_sha().to_string(),
        target_os: current_target_os().to_string(),
        target_arch: current_target_arch().to_string(),
        abi_floor: current_abi_floor().to_string(),
        state_schema_version: current_state_schema_version(),
        holder_protocol_rev: current_holder_protocol_rev(),
        checkpoint_dir: opts.checkpoint_dir.to_string_lossy().into_owned(),
        checkpoint_inspected: false,
        files: Vec::new(),
        errors: Vec::new(),
    };

    if res.version.is_empty() || res.target_os == "unknown" || res.target_arch == "unknown" {
        res.ok = false;
        res.errors.push("invalid binary runtime metadata".into());
    }

    if opts.checkpoint_dir.as_os_str().is_empty() {
        return res;
    }

    match fs::metadata(&opts.checkpoint_dir) {
        Ok(meta) => {
            if !meta.is_dir() {
                res.ok = false;
                res.errors
                    .push("checkpoint_dir is not a directory".into());
                return res;
            }
        }
        Err(e) => {
            if e.kind() == io::ErrorKind::NotFound && !opts.require_checkpoint_dir {
                return res;
            }
            res.ok = false;
            res.errors.push(format!("checkpoint_dir unavailable: {e}"));
            return res;
        }
    }

    res.checkpoint_inspected = true;
    let dir = &opts.checkpoint_dir;

    check_binary_workspace(dir, &mut res);
    check_json_workspace(dir, "workspace.json", &mut res);
    check_json_workspace(dir, "workspace.json.bak", &mut res);
    check_binary_layout(dir, &mut res);
    check_buffers_journal(dir, &mut res);
    check_buffers_disk(dir, &mut res);
    check_session_seq(dir, &mut res);
    check_dead_terminals(dir, &mut res);
    check_tokens_json(dir, &mut res);
    check_known_peers_json(dir, &mut res);
    check_update_trust_json(dir, &mut res);

    res
}

pub fn self_check_to_json(result: &SelfCheckResult) -> String {
    let jfiles: Vec<Value> = result
        .files
        .iter()
        .map(|f| {
            json!({
                "name": f.name,
                "present": f.present,
                "ok": f.ok,
                "size_bytes": f.size_bytes,
                "records": f.records,
                "detail": f.detail,
            })
        })
        .collect();
    json!({
        "ok": result.ok,
        "version": result.version,
        "git_sha": result.git_sha,
        "target_os": result.target_os,
        "target_arch": result.target_arch,
        "abi_floor": result.abi_floor,
        "state_schema_version": result.state_schema_version,
        "holder_protocol_rev": result.holder_protocol_rev,
        "checkpoint_dir": result.checkpoint_dir,
        "checkpoint_inspected": result.checkpoint_inspected,
        "files": jfiles,
        "errors": result.errors,
    })
    .to_string()
}
