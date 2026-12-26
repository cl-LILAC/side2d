//! Dead terminal reaping policy & timestamp persistence matching C++ `daemon/reaper.{hpp,cpp}`.

use std::collections::{BTreeMap, BTreeSet};
use std::fs;
use std::path::{Path, PathBuf};

use side2_proto::{PaneKind, SessionId, WorkspaceState};

use crate::fs_util::atomic_file;

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum AutoCloseExited {
    Off,
    Clean,
    All,
}

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub struct ReapConfig {
    pub dead_orphan_ttl_s: u64,
    pub dead_kept_ttl_s: u64,
    pub auto_close_exited: AutoCloseExited,
    pub auto_close_grace_s: u64,
}

impl Default for ReapConfig {
    fn default() -> Self {
        Self {
            dead_orphan_ttl_s: 3600,
            dead_kept_ttl_s: 0,
            auto_close_exited: AutoCloseExited::Clean,
            auto_close_grace_s: 2,
        }
    }
}

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum ReapPaneAction {
    None,
    DetachKeep,
    ClosePane,
}

#[derive(Debug, Clone, Copy)]
pub struct ReapCandidate {
    pub session_id: SessionId,
    pub alive: bool,
    pub exit_status: i32,
    /// A client sent this terminal a signal, so a signal exit is a requested
    /// close and not an outside kill.
    pub signalled_by_client: bool,
}

#[derive(Debug, Clone, Copy)]
pub struct ReapDecision {
    pub session_id: SessionId,
    pub pane_action: ReapPaneAction,
}

pub fn parse_ttl_seconds(raw: &str, name: &str) -> Result<u64, String> {
    if raw.is_empty() || !raw.bytes().all(|b| b.is_ascii_digit()) {
        return Err(format!("expected non-negative integer seconds for {name}"));
    }
    raw.parse::<u64>()
        .map_err(|_| format!("invalid seconds for {name}"))
}

pub fn parse_auto_close_mode(raw: &str, name: &str) -> Result<AutoCloseExited, String> {
    match raw.to_ascii_lowercase().as_str() {
        "clean" => Ok(AutoCloseExited::Clean),
        "all" => Ok(AutoCloseExited::All),
        "off" | "none" | "false" | "0" => Ok(AutoCloseExited::Off),
        _ => Err(format!("expected clean|all|off for {name}")),
    }
}

pub fn is_clean_exit_status(exit_status: i32) -> bool {
    exit_status == 0 || exit_status == 128 + libc::SIGHUP || exit_status == 128 + libc::SIGTERM
}

fn dead_since_path(state_dir: &Path) -> PathBuf {
    state_dir.join("dead_terminals")
}

pub fn load_dead_timestamps(state_dir: &Path) -> BTreeMap<SessionId, u64> {
    let mut out = BTreeMap::new();
    let Ok(raw) = fs::read_to_string(dead_since_path(state_dir)) else {
        return out;
    };
    for line in raw.lines() {
        let mut it = line.split_whitespace();
        if let (Some(a), Some(b)) = (it.next(), it.next()) {
            if let (Ok(sid), Ok(ts)) = (a.parse::<u64>(), b.parse::<u64>()) {
                if sid != 0 && ts != 0 {
                    out.insert(SessionId(sid), ts);
                }
            }
        }
    }
    out
}

pub fn save_dead_timestamps(state_dir: &Path, dead: &BTreeMap<SessionId, u64>) {
    let path = dead_since_path(state_dir);
    if dead.is_empty() {
        let _ = fs::remove_file(&path);
        return;
    }
    let mut body = String::new();
    for (sid, ts) in dead {
        body.push_str(&format!("{} {}\n", sid.0, ts));
    }
    let _ = atomic_file(&path, body.as_bytes());
}

pub fn reconcile_dead_timestamps(
    dead: &mut BTreeMap<SessionId, u64>,
    terminals: &[ReapCandidate],
    now_ms: u64,
) -> bool {
    let mut dirty = false;
    let mut alive_by_sid = BTreeMap::new();
    for t in terminals {
        alive_by_sid.insert(t.session_id, t.alive);
        if !t.alive && !dead.contains_key(&t.session_id) {
            dead.insert(t.session_id, now_ms);
            dirty = true;
        }
    }
    let before = dead.len();
    dead.retain(|sid, _| alive_by_sid.get(sid) == Some(&false));
    dirty || dead.len() != before
}

/// `protect_signal_exit` marks a kept pane that died from a signal nobody
/// asked the daemon to send (a shutdown, an outside `kill`). Its keep spec is
/// what reboot recovery resumes from, so it is not treated as a clean exit.
pub fn evaluate_reap_policy(
    cfg: &ReapConfig,
    referenced: bool,
    exit_status: i32,
    age_ms: u64,
    protect_signal_exit: bool,
) -> Option<ReapPaneAction> {
    let secs_to_ms = |s: u64| s.saturating_mul(1000);
    if !referenced {
        if cfg.dead_orphan_ttl_s > 0 && age_ms >= secs_to_ms(cfg.dead_orphan_ttl_s) {
            return Some(ReapPaneAction::None);
        }
        return None;
    }
    let clean = if protect_signal_exit {
        exit_status == 0
    } else {
        is_clean_exit_status(exit_status)
    };
    let auto_close = cfg.auto_close_exited == AutoCloseExited::All
        || (cfg.auto_close_exited == AutoCloseExited::Clean && clean);
    if auto_close {
        if age_ms >= secs_to_ms(cfg.auto_close_grace_s) {
            return Some(ReapPaneAction::ClosePane);
        }
        return None;
    }
    if cfg.dead_kept_ttl_s > 0 && age_ms >= secs_to_ms(cfg.dead_kept_ttl_s) {
        return Some(ReapPaneAction::DetachKeep);
    }
    None
}

pub fn plan_reap_sweep(
    cfg: &ReapConfig,
    workspace: &WorkspaceState,
    terminals: &[ReapCandidate],
    dead: &mut BTreeMap<SessionId, u64>,
    now_ms: u64,
) -> (Vec<ReapDecision>, bool) {
    let mut to_reap = Vec::new();
    let mut dirty = false;
    if terminals.is_empty()
        || (cfg.dead_orphan_ttl_s == 0
            && cfg.dead_kept_ttl_s == 0
            && cfg.auto_close_exited == AutoCloseExited::Off)
    {
        return (to_reap, dirty);
    }

    let mut referenced = BTreeSet::new();
    let mut kept = BTreeSet::new();
    for tab in &workspace.tabs {
        for n in &tab.nodes {
            if !n.is_split && n.kind == PaneKind::Terminal && n.session_id.0 != 0 {
                referenced.insert(n.session_id);
                if n.keep.enabled {
                    kept.insert(n.session_id);
                }
            }
        }
    }

    for t in terminals {
        if t.alive {
            continue;
        }
        let ts = *dead.entry(t.session_id).or_insert_with(|| {
            dirty = true;
            now_ms
        });
        let ts = if ts > now_ms.saturating_add(60_000) {
            dead.insert(t.session_id, now_ms);
            dirty = true;
            now_ms
        } else {
            ts
        };
        let age_ms = now_ms.saturating_sub(ts);
        let protect_signal_exit = kept.contains(&t.session_id) && !t.signalled_by_client;
        if let Some(action) = evaluate_reap_policy(
            cfg,
            referenced.contains(&t.session_id),
            t.exit_status,
            age_ms,
            protect_signal_exit,
        ) {
            to_reap.push(ReapDecision {
                session_id: t.session_id,
                pane_action: action,
            });
        }
    }
    (to_reap, dirty)
}

#[cfg(test)]
mod tests {
    use super::*;
    use side2_proto::{KeepSpec, SplitNode, TabState};

    fn workspace(kept: bool) -> WorkspaceState {
        WorkspaceState {
            tabs: vec![TabState {
                nodes: vec![SplitNode {
                    kind: PaneKind::Terminal,
                    session_id: SessionId(7),
                    keep: KeepSpec {
                        enabled: kept,
                        ..Default::default()
                    },
                    ..Default::default()
                }],
                ..Default::default()
            }],
            ..Default::default()
        }
    }

    /// Decision for one dead terminal, well past the auto-close grace period.
    fn decide(kept: bool, exit_status: i32, signalled_by_client: bool) -> Option<ReapPaneAction> {
        let cand = ReapCandidate {
            session_id: SessionId(7),
            alive: false,
            exit_status,
            signalled_by_client,
        };
        let mut dead = BTreeMap::from([(SessionId(7), 1_000)]);
        let (decisions, _) = plan_reap_sweep(
            &ReapConfig::default(),
            &workspace(kept),
            &[cand],
            &mut dead,
            1_000 + 60_000,
        );
        decisions.first().map(|d| d.pane_action)
    }

    #[test]
    fn kept_pane_survives_a_signal_nobody_requested() {
        let sigterm = 128 + libc::SIGTERM;
        let sighup = 128 + libc::SIGHUP;
        // An outside kill or a shutdown: the keep spec must stay for recovery.
        assert_eq!(decide(true, sigterm, false), None);
        assert_eq!(decide(true, sighup, false), None);
        // A client closed it, or the program exited by itself: close the pane.
        assert_eq!(decide(true, sighup, true), Some(ReapPaneAction::ClosePane));
        assert_eq!(decide(true, 0, false), Some(ReapPaneAction::ClosePane));
    }

    #[test]
    fn panes_without_a_keep_spec_close_as_before() {
        let sigterm = 128 + libc::SIGTERM;
        assert_eq!(decide(false, sigterm, false), Some(ReapPaneAction::ClosePane));
        assert_eq!(decide(false, 0, false), Some(ReapPaneAction::ClosePane));
        // A crash is never a clean exit.
        assert_eq!(decide(false, 1, false), None);
        assert_eq!(decide(true, 1, true), None);
    }
}
