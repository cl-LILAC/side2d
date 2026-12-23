//! Daemon-side crash / sudden-reboot auto-recovery planner.
//! Exact port of `daemon/reboot_recovery.{hpp,cpp}`.

use std::collections::{BTreeMap, BTreeSet};
use std::ffi::CString;
use std::fs;
use std::path::Path;

use side2_proto::{PaneKind, SessionId, SpaceId, TabId, TabState, WorkspaceState};

#[derive(Debug, Clone, Copy, PartialEq, Eq)]
pub enum RebootRecoveryMode {
    Off,
    Lazy,
    Eager,
}

#[derive(Debug, Clone)]
pub struct RebootRecoveryConfig {
    pub mode: RebootRecoveryMode,
    pub stagger_ms: u64,
    pub max_auto: usize,
}

impl Default for RebootRecoveryConfig {
    fn default() -> Self {
        Self {
            mode: RebootRecoveryMode::Eager,
            stagger_ms: 750,
            max_auto: 16,
        }
    }
}

#[derive(Debug, Clone)]
pub struct PendingSessionRecovery {
    pub session_id: SessionId,
    pub space_id: SpaceId,
    pub tab_id: TabId,
    pub pane_name: String,
    pub template_name: String,
    pub harness: String,
    pub external_session_id: String,
    pub cwd: String,
    pub cols: u16,
    pub rows: u16,
    pub holder_error: String,
}

#[derive(Debug, Clone)]
pub struct SessionRecoveryRecord {
    pub session_id: SessionId,
    pub space_id: SpaceId,
    pub tab_id: TabId,
    pub pane_name: String,
    pub template_name: String,
    pub harness: String,
    pub external_session_id: String,
    pub cwd: String,
    pub error: String,
}

#[derive(Debug, Clone)]
pub struct RebootRecoveryStatus {
    pub mode: RebootRecoveryMode,
    pub pending: Vec<PendingSessionRecovery>,
    pub recovered: Vec<SessionRecoveryRecord>,
    pub failed: Vec<SessionRecoveryRecord>,
}

impl Default for RebootRecoveryStatus {
    fn default() -> Self {
        Self {
            mode: RebootRecoveryMode::Eager,
            pending: Vec::new(),
            recovered: Vec::new(),
            failed: Vec::new(),
        }
    }
}

pub fn parse_reboot_recovery_mode(raw: &str, source: &str) -> Result<RebootRecoveryMode, String> {
    match raw.to_ascii_lowercase().as_str() {
        "off" => Ok(RebootRecoveryMode::Off),
        "lazy" => Ok(RebootRecoveryMode::Lazy),
        "eager" => Ok(RebootRecoveryMode::Eager),
        _ => Err(format!("expected off|lazy|eager for {source}")),
    }
}

pub fn reboot_recovery_mode_str(mode: RebootRecoveryMode) -> &'static str {
    match mode {
        RebootRecoveryMode::Off => "off",
        RebootRecoveryMode::Lazy => "lazy",
        RebootRecoveryMode::Eager => "eager",
    }
}

pub fn parse_reboot_recovery_uint(raw: &str, source: &str) -> Result<u64, String> {
    if raw.is_empty() {
        return Err(format!("empty value for {source}"));
    }
    if !raw.bytes().all(|b| b.is_ascii_digit()) {
        return Err(format!("expected non-negative integer for {source}"));
    }
    raw.parse::<u64>()
        .map_err(|_| format!("invalid integer for {source}"))
}

pub fn is_valid_external_session_id(id: &str) -> bool {
    if id.is_empty() || id.len() > 256 || id.starts_with('-') {
        return false;
    }
    id.bytes().all(|b| {
        b.is_ascii_alphanumeric() || matches!(b, b'.' | b'_' | b':' | b'@' | b'/' | b'-')
    })
}

fn env_or(name: &str, fallback: &str) -> String {
    match std::env::var(name) {
        Ok(v) if !v.is_empty() => v,
        _ => fallback.to_string(),
    }
}

pub fn build_resume_argv(harness: &str, external_session_id: &str) -> Option<Vec<String>> {
    if !is_valid_external_session_id(external_session_id) {
        return None;
    }
    match harness {
        "claude" => Some(vec![
            env_or("SIDE2_RESUME_BIN_CLAUDE", "claude"),
            "--resume".into(),
            external_session_id.into(),
        ]),
        "codex" => Some(vec![
            env_or("SIDE2_RESUME_BIN_CODEX", "codex"),
            "resume".into(),
            external_session_id.into(),
        ]),
        "agy" => Some(vec![
            env_or("SIDE2_RESUME_BIN_AGY", "agy"),
            "--resume".into(),
            external_session_id.into(),
        ]),
        _ => None,
    }
}

pub fn resolve_recovery_cwd(cwd: &str) -> Option<String> {
    if !cwd.is_empty() && Path::new(cwd).is_dir() {
        return Some(cwd.to_string());
    }
    if let Ok(home) = std::env::var("HOME") {
        if !home.is_empty() && Path::new(&home).is_dir() {
            return Some(home);
        }
    }
    None
}

fn is_exec_file(p: &Path) -> bool {
    let Ok(cpath) = CString::new(p.as_os_str().as_encoded_bytes()) else {
        return false;
    };
    let mut st: libc::stat = unsafe { std::mem::zeroed() };
    if unsafe { libc::stat(cpath.as_ptr(), &mut st) } != 0 {
        return false;
    }
    if (st.st_mode & libc::S_IFMT) != libc::S_IFREG {
        return false;
    }
    unsafe { libc::access(cpath.as_ptr(), libc::X_OK) == 0 }
}

pub fn is_executable_command(program: &str) -> bool {
    if program.is_empty() {
        return false;
    }
    if program.contains('/') {
        return is_exec_file(Path::new(program));
    }
    let paths = std::env::var("PATH").unwrap_or_else(|_| "/usr/bin:/bin".into());
    for seg in paths.split(':') {
        let dir = if seg.is_empty() {
            Path::new(".")
        } else {
            Path::new(seg)
        };
        if is_exec_file(&dir.join(program)) {
            return true;
        }
    }
    false
}

pub fn collect_reboot_recovery_candidates(
    workspace: &WorkspaceState,
    active_terminals: &BTreeSet<SessionId>,
    holders_dir: Option<&Path>,
) -> Vec<PendingSessionRecovery> {
    let mut space_cwds: BTreeMap<SpaceId, String> = BTreeMap::new();
    for sp in &workspace.spaces {
        space_cwds.insert(sp.space_id, sp.cwd.clone());
    }
    let mut tab_by_id: BTreeMap<TabId, &TabState> = BTreeMap::new();
    for t in &workspace.tabs {
        tab_by_id.insert(t.tab_id, t);
    }

    let mut ordered_tabs: Vec<&TabState> = Vec::with_capacity(workspace.tabs.len());
    let mut visited_tabs: BTreeSet<TabId> = BTreeSet::new();

    let mut append_space_tabs = |sp: &side2_proto::SpaceState| {
        if sp.active_tab_id.0 != 0 {
            if let Some(&t) = tab_by_id.get(&sp.active_tab_id) {
                if visited_tabs.insert(sp.active_tab_id) {
                    ordered_tabs.push(t);
                }
            }
        }
        for &tid in &sp.tab_order {
            if let Some(&t) = tab_by_id.get(&tid) {
                if visited_tabs.insert(tid) {
                    ordered_tabs.push(t);
                }
            }
        }
    };

    if workspace.active_space_id.0 != 0 {
        if let Some(sp) = workspace
            .spaces
            .iter()
            .find(|s| s.space_id == workspace.active_space_id)
        {
            append_space_tabs(sp);
        }
    }
    for sp in &workspace.spaces {
        if sp.space_id != workspace.active_space_id {
            append_space_tabs(sp);
        }
    }
    for t in &workspace.tabs {
        if visited_tabs.insert(t.tab_id) {
            ordered_tabs.push(t);
        }
    }

    let mut out = Vec::new();
    let mut seen_sessions = BTreeSet::new();

    for tab in ordered_tabs {
        let fallback_cwd = space_cwds.get(&tab.space_id).cloned().unwrap_or_default();
        for node in &tab.nodes {
            if node.is_split || node.kind != PaneKind::Terminal || node.session_id.0 == 0 {
                continue;
            }
            let has_resume =
                !node.keep.harness.is_empty() && !node.keep.external_session_id.is_empty();
            let recover_shell = node.keep.enabled && node.keep.external_session_id.is_empty();
            if !has_resume && !recover_shell {
                continue;
            }
            if active_terminals.contains(&node.session_id) {
                continue;
            }
            if let Some(hdir) = holders_dir {
                let sock_path = hdir.join(format!("term-{}.sock", node.session_id.0));
                if fs::symlink_metadata(&sock_path).is_ok() {
                    continue;
                }
            }
            if has_resume
                && build_resume_argv(&node.keep.harness, &node.keep.external_session_id).is_none()
            {
                continue;
            }
            if !seen_sessions.insert(node.session_id) {
                continue;
            }
            out.push(PendingSessionRecovery {
                session_id: node.session_id,
                space_id: tab.space_id,
                tab_id: tab.tab_id,
                pane_name: node.pane_name.clone(),
                template_name: node.keep.template_name.clone(),
                harness: if has_resume {
                    node.keep.harness.clone()
                } else {
                    String::new()
                },
                external_session_id: if has_resume {
                    node.keep.external_session_id.clone()
                } else {
                    String::new()
                },
                cwd: if !node.keep.cwd.is_empty() {
                    node.keep.cwd.clone()
                } else {
                    fallback_cwd.clone()
                },
                cols: 120,
                rows: 32,
                holder_error: String::new(),
            });
        }
    }

    out
}

#[cfg(test)]
mod tests {
    use super::*;
    use side2_proto::{KeepSpec, SpaceState, SplitNode};

    fn make_node(sid: u64, name: &str, keep: KeepSpec) -> SplitNode {
        SplitNode {
            is_split: false,
            vertical: false,
            ratio_milli: 500,
            first: 0,
            second: 0,
            kind: PaneKind::Terminal,
            session_id: SessionId(sid),
            buffer_id: Default::default(),
            pane_name: name.into(),
            keep,
        }
    }

    #[test]
    fn collects_kept_shells_and_valid_resumes_but_rejects_invalid_external_ids() {
        let ws = WorkspaceState {
            workspace_rev: 1,
            active_space_id: SpaceId(1),
            spaces: vec![SpaceState {
                space_id: SpaceId(1),
                name: "apps".into(),
                cwd: "/tmp".into(),
                tab_order: vec![TabId(1)],
                active_tab_id: TabId(1),
                labels: vec![],
                meta_json: String::new(),
            }],
            tabs: vec![TabState {
                tab_id: TabId(1),
                space_id: SpaceId(1),
                title: "apps".into(),
                pinned: false,
                active_leaf: 0,
                nodes: vec![
                    // Valid codex resume
                    make_node(
                        1,
                        "screensavers",
                        KeepSpec {
                            enabled: true,
                            template_name: "shell".into(),
                            cwd: "/tmp".into(),
                            argv: vec![],
                            harness: "codex".into(),
                            external_session_id: "01a29b7b-bc04".into(),
                        },
                    ),
                    // Kept shell whose codex ID was never discovered
                    make_node(
                        2,
                        "new-ideas",
                        KeepSpec {
                            enabled: true,
                            template_name: "shell".into(),
                            cwd: "/tmp".into(),
                            argv: vec![],
                            harness: "codex".into(),
                            external_session_id: String::new(),
                        },
                    ),
                    // Plain kept shell
                    make_node(
                        3,
                        "plain",
                        KeepSpec {
                            enabled: true,
                            template_name: "shell".into(),
                            cwd: "/tmp".into(),
                            argv: vec![],
                            harness: String::new(),
                            external_session_id: String::new(),
                        },
                    ),
                    // Non-kept transient command (e.g. agent.launch)
                    make_node(
                        4,
                        "transient",
                        KeepSpec {
                            enabled: false,
                            template_name: String::new(),
                            cwd: "/tmp".into(),
                            argv: vec![],
                            harness: "codex".into(),
                            external_session_id: String::new(),
                        },
                    ),
                    // Invalid external_session_id injection attempt
                    make_node(
                        5,
                        "evil-id",
                        KeepSpec {
                            enabled: true,
                            template_name: String::new(),
                            cwd: "/tmp".into(),
                            argv: vec![],
                            harness: "claude".into(),
                            external_session_id: "--evil;rm -rf /".into(),
                        },
                    ),
                    // Unknown harness with non-empty external_session_id
                    make_node(
                        6,
                        "evil-harness",
                        KeepSpec {
                            enabled: true,
                            template_name: String::new(),
                            cwd: "/tmp".into(),
                            argv: vec![],
                            harness: "evilsh".into(),
                            external_session_id: "safe-id".into(),
                        },
                    ),
                ],
                labels: vec![],
                meta_json: String::new(),
            }],
        };

        let cands = collect_reboot_recovery_candidates(&ws, &BTreeSet::new(), None);
        let ids: Vec<u64> = cands.iter().map(|c| c.session_id.0).collect();
        assert_eq!(ids, vec![1, 2, 3]);
        assert_eq!(cands[0].harness, "codex");
        assert_eq!(cands[0].external_session_id, "01a29b7b-bc04");
        // Shell recoveries clear stale harness metadata
        assert!(cands[1].harness.is_empty());
        assert!(cands[1].external_session_id.is_empty());
        assert!(cands[2].harness.is_empty());
        assert!(cands[2].external_session_id.is_empty());
    }
}
