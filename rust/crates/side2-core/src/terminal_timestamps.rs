//! Per-terminal `created_at_ms` / `last_activity_ms` persistence (`<state_dir>/terminal_timestamps`).
//! Exact port of `daemon/terminal_timestamps.hpp`.

use std::collections::{BTreeMap, BTreeSet};
use std::fs;
use std::path::{Path, PathBuf};

use side2_proto::SessionId;

use crate::fs_util::atomic_file;

#[derive(Debug, Clone, Copy, Default, PartialEq, Eq)]
pub struct TerminalTimestamps {
    pub created_at_ms: i64,
    pub last_activity_ms: i64,
}

impl TerminalTimestamps {
    pub fn touch(&mut self, now_ms: i64) {
        if now_ms <= 0 {
            return;
        }
        if self.created_at_ms <= 0 {
            self.created_at_ms = now_ms;
        }
        if now_ms > self.last_activity_ms {
            self.last_activity_ms = now_ms;
        }
    }
}

pub fn terminal_timestamps_path(state_dir: &Path) -> PathBuf {
    state_dir.join("terminal_timestamps")
}

pub fn load_terminal_timestamps(state_dir: &Path) -> BTreeMap<SessionId, TerminalTimestamps> {
    let mut out = BTreeMap::new();
    let Ok(raw) = fs::read_to_string(terminal_timestamps_path(state_dir)) else {
        return out;
    };
    for line in raw.lines() {
        let mut parts = line.split_whitespace();
        let (Some(a), Some(b), Some(c)) = (parts.next(), parts.next(), parts.next()) else {
            continue;
        };
        let (Ok(sid), Ok(created), Ok(mut last_act)) =
            (a.parse::<u64>(), b.parse::<i64>(), c.parse::<i64>())
        else {
            continue;
        };
        if sid == 0 || created <= 0 {
            continue;
        }
        if last_act < created {
            last_act = created;
        }
        out.insert(
            SessionId(sid),
            TerminalTimestamps {
                created_at_ms: created,
                last_activity_ms: last_act,
            },
        );
    }
    out
}

pub fn save_terminal_timestamps(
    state_dir: &Path,
    timestamps: &BTreeMap<SessionId, TerminalTimestamps>,
) {
    let target = terminal_timestamps_path(state_dir);
    if timestamps.is_empty() {
        let _ = fs::remove_file(&target);
        return;
    }
    let mut body = String::new();
    for (&sid, ts) in timestamps {
        if sid.0 == 0 || ts.created_at_ms <= 0 {
            continue;
        }
        let last_act = ts.last_activity_ms.max(ts.created_at_ms);
        body.push_str(&format!("{} {} {}\n", sid.0, ts.created_at_ms, last_act));
    }
    let _ = atomic_file(&target, body.as_bytes());
}

pub fn reconcile_terminal_timestamps(
    timestamps: &mut BTreeMap<SessionId, TerminalTimestamps>,
    keep_ids: &BTreeSet<SessionId>,
) -> bool {
    let before = timestamps.len();
    timestamps.retain(|sid, _| keep_ids.contains(sid));
    timestamps.len() != before
}
