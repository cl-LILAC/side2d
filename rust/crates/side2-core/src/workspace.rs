//! Workspace persistence (`workspace`, `workspace.json`, `workspace.json.bak`,
//! `layout`, `session_seq`), flat-shell canonicalization, and CRUD matching
//! C++ `daemon/workspace_store.cpp` and `shared/workspace_util.hpp`.

use std::collections::{BTreeMap, BTreeSet};
use std::fs;
use std::os::fd::OwnedFd;
use std::path::{Path, PathBuf};
use std::time::{Duration, Instant, SystemTime, UNIX_EPOCH};

use serde_json::{json, Value};
use side2_proto::{
    decode, encode, payload_size, KeepSpec, Label, LayoutSnapshot, Message, Packet, PaneKind,
    Problem, RequestId, SessionId, SpaceCreate, SpaceId, SpaceState, SpaceUpdate, SplitNode,
    TabCreate, TabId, TabReorder, TabSelect, TabState, TabUpdate, TerminalRename,
    TerminalSessionRegister, WorkspaceState,
};

use crate::fs_util::{atomic_file, lock_file, private_directory, replace_file_unsynced};

pub fn flatten_split_nodes(nodes: &mut Vec<SplitNode>, active_leaf: &mut u32) -> bool {
    if nodes.is_empty() {
        let changed = *active_leaf != 0;
        *active_leaf = 0;
        return changed;
    }

    let already_canonical = (*active_leaf as usize) < nodes.len()
        && nodes.iter().all(|n| {
            !n.is_split && !n.vertical && n.ratio_milli == 500 && n.first == 0 && n.second == 0
        });
    if already_canonical {
        return false;
    }

    let mut flat: Vec<SplitNode> = Vec::with_capacity(nodes.len());
    let mut visited = vec![false; nodes.len()];
    let mut new_active: Option<u32> = None;

    fn emit_leaf(
        nodes: &[SplitNode],
        old_idx: u32,
        active_leaf: u32,
        flat: &mut Vec<SplitNode>,
        new_active: &mut Option<u32>,
    ) {
        let mut leaf = nodes[old_idx as usize].clone();
        leaf.is_split = false;
        leaf.vertical = false;
        leaf.ratio_milli = 500;
        leaf.first = 0;
        leaf.second = 0;
        let new_idx = flat.len() as u32;
        if old_idx == active_leaf && new_active.is_none() {
            *new_active = Some(new_idx);
        }
        flat.push(leaf);
    }

    fn dfs(
        nodes: &[SplitNode],
        idx: u32,
        depth: usize,
        active_leaf: u32,
        visited: &mut [bool],
        flat: &mut Vec<SplitNode>,
        new_active: &mut Option<u32>,
    ) {
        if (idx as usize) >= nodes.len() || visited[idx as usize] || depth > 64 {
            return;
        }
        visited[idx as usize] = true;
        if nodes[idx as usize].is_split {
            let f = nodes[idx as usize].first;
            let s = nodes[idx as usize].second;
            dfs(nodes, f, depth + 1, active_leaf, visited, flat, new_active);
            dfs(nodes, s, depth + 1, active_leaf, visited, flat, new_active);
        } else {
            emit_leaf(nodes, idx, active_leaf, flat, new_active);
        }
    }

    if nodes[0].is_split {
        dfs(
            nodes,
            0,
            0,
            *active_leaf,
            &mut visited,
            &mut flat,
            &mut new_active,
        );
    }
    for i in 0..nodes.len() {
        if !visited[i] && !nodes[i].is_split {
            visited[i] = true;
            emit_leaf(nodes, i as u32, *active_leaf, &mut flat, &mut new_active);
        }
    }

    *nodes = flat;
    if nodes.is_empty() {
        *active_leaf = 0;
    } else {
        let a = new_active.unwrap_or(0);
        *active_leaf = a.min((nodes.len() - 1) as u32);
    }
    true
}

pub fn flatten_tab_nodes(tab: &mut TabState) -> bool {
    flatten_split_nodes(&mut tab.nodes, &mut tab.active_leaf)
}

pub fn flatten_workspace_tabs(ws: &mut WorkspaceState) -> bool {
    let mut changed = false;
    for tab in &mut ws.tabs {
        changed |= flatten_tab_nodes(tab);
    }
    changed
}

fn check_labels(labels: &[Label]) -> Result<(), Problem> {
    if labels.len() > 64 {
        return Err(Problem::limit("too many labels"));
    }
    for l in labels {
        if l.key.is_empty() || l.key.len() > 128 || l.value.len() > 1024 {
            return Err(Problem::invalid("invalid label"));
        }
    }
    Ok(())
}

/// Session IDs are small counters handed out by this daemon. A client names
/// one when it places a terminal in a tab, and the allocator then moves past
/// it, so an absurd value must not be allowed to exhaust or wrap the counter.
pub const MAX_SESSION_ID: u64 = 1 << 62;
/// How far beyond the next unallocated ID a request may name one.
pub const SESSION_ID_RESERVE_WINDOW: u64 = 1 << 20;

fn check_nodes(nodes: &[SplitNode]) -> Result<(), Problem> {
    if nodes.is_empty() || nodes.len() > 64 {
        return Err(Problem::invalid("tab must contain 1..64 layout nodes"));
    }
    for (i, n) in nodes.iter().enumerate() {
        if !n.is_split && n.session_id.0 > MAX_SESSION_ID {
            return Err(Problem::invalid("session id out of range"));
        }
        if n.is_split {
            let f = n.first as usize;
            let s = n.second as usize;
            if f >= nodes.len()
                || s >= nodes.len()
                || f == i
                || s == i
                || f == s
                || n.ratio_milli < 50
                || n.ratio_milli > 950
            {
                return Err(Problem::invalid("invalid split node"));
            }
        }
    }
    Ok(())
}

fn check_meta(meta: &str) -> Result<(), Problem> {
    if meta.len() > 65536 {
        return Err(Problem::invalid("invalid UTF-8 metadata"));
    }
    Ok(())
}

fn pane_kind_str(k: PaneKind) -> &'static str {
    match k {
        PaneKind::Terminal => "terminal",
        PaneKind::Editor => "editor",
        PaneKind::Custom => "custom",
    }
}

fn parse_pane_kind(s: &str) -> PaneKind {
    match s {
        "editor" => PaneKind::Editor,
        "custom" => PaneKind::Custom,
        _ => PaneKind::Terminal,
    }
}

fn workspace_to_json(ws: &WorkspaceState) -> Value {
    let enc_labels = |labels: &[Label]| -> Value {
        Value::Array(
            labels
                .iter()
                .map(|l| json!({"key": l.key, "value": l.value}))
                .collect(),
        )
    };
    let spaces: Vec<Value> = ws
        .spaces
        .iter()
        .map(|s| {
            json!({
                "space_id": s.space_id.0,
                "name": s.name,
                "cwd": s.cwd,
                "active_tab_id": s.active_tab_id.0,
                "tab_order": s.tab_order.iter().map(|t| t.0).collect::<Vec<_>>(),
                "labels": enc_labels(&s.labels),
                "meta_json": s.meta_json,
            })
        })
        .collect();
    let tabs: Vec<Value> = ws
        .tabs
        .iter()
        .map(|t| {
            let nodes: Vec<Value> = t
                .nodes
                .iter()
                .map(|n| {
                    if n.is_split {
                        json!({
                            "is_split": true,
                            "vertical": n.vertical,
                            "ratio_milli": n.ratio_milli,
                            "first": n.first,
                            "second": n.second,
                        })
                    } else {
                        let mut obj = json!({
                            "is_split": false,
                            "kind": pane_kind_str(n.kind),
                            "session_id": n.session_id.0,
                            "buffer_id": n.buffer_id.0,
                            "pane_name": n.pane_name,
                        });
                        if n.kind == PaneKind::Terminal
                            || n.keep.enabled
                            || !n.keep.cwd.is_empty()
                            || !n.keep.harness.is_empty()
                            || !n.keep.external_session_id.is_empty()
                        {
                            obj["keep"] = json!({
                                "enabled": n.keep.enabled,
                                "template_name": n.keep.template_name,
                                "cwd": n.keep.cwd,
                                "argv": n.keep.argv,
                                "harness": n.keep.harness,
                                "external_session_id": n.keep.external_session_id,
                            });
                        }
                        obj
                    }
                })
                .collect();
            json!({
                "tab_id": t.tab_id.0,
                "space_id": t.space_id.0,
                "title": t.title,
                "pinned": t.pinned,
                "active_leaf": t.active_leaf,
                "nodes": nodes,
                "labels": enc_labels(&t.labels),
                "meta_json": t.meta_json,
            })
        })
        .collect();
    json!({
        "version": 1,
        "workspace_rev": ws.workspace_rev,
        "active_space_id": ws.active_space_id.0,
        "spaces": spaces,
        "tabs": tabs,
    })
}

fn workspace_from_json(j: &Value) -> Result<WorkspaceState, Problem> {
    let obj = j
        .as_object()
        .ok_or_else(|| Problem::invalid("workspace JSON must be an object"))?;
    let dec_labels = |v: &Value| -> Result<Vec<Label>, Problem> {
        let mut out = Vec::new();
        if let Some(arr) = v.get("labels").and_then(|l| l.as_array()) {
            for el in arr {
                if let Some(o) = el.as_object() {
                    let key = o
                        .get("key")
                        .and_then(|x| x.as_str())
                        .unwrap_or("")
                        .to_string();
                    let value = o
                        .get("value")
                        .and_then(|x| x.as_str())
                        .unwrap_or("")
                        .to_string();
                    if !key.is_empty() {
                        out.push(Label { key, value });
                    }
                }
            }
        }
        check_labels(&out)?;
        Ok(out)
    };

    let mut ws = WorkspaceState {
        workspace_rev: obj
            .get("workspace_rev")
            .and_then(|v| v.as_u64())
            .unwrap_or(0),
        active_space_id: SpaceId(
            obj.get("active_space_id")
                .and_then(|v| v.as_u64())
                .unwrap_or(0),
        ),
        spaces: Vec::new(),
        tabs: Vec::new(),
    };

    let mut space_cwds: BTreeMap<SpaceId, String> = BTreeMap::new();
    if let Some(spaces_val) = obj.get("spaces") {
        let arr = spaces_val
            .as_array()
            .filter(|a| a.len() <= 64)
            .ok_or_else(|| Problem::invalid("invalid spaces array in workspace JSON"))?;
        for js in arr {
            let sid = SpaceId(
                js.get("space_id")
                    .and_then(|v| v.as_u64())
                    .ok_or_else(|| Problem::invalid("missing space_id"))?,
            );
            let name = js
                .get("name")
                .and_then(|v| v.as_str())
                .ok_or_else(|| Problem::invalid("missing space name"))?
                .to_string();
            let cwd = js
                .get("cwd")
                .and_then(|v| v.as_str())
                .unwrap_or("")
                .to_string();
            let active_tab_id = TabId(
                js.get("active_tab_id")
                    .and_then(|v| v.as_u64())
                    .unwrap_or(0),
            );
            if sid.0 == 0 || name.is_empty() || name.len() > 256 || cwd.len() > 4096 {
                return Err(Problem::invalid("invalid space metadata in workspace JSON"));
            }
            let mut tab_order = Vec::new();
            if let Some(ord) = js.get("tab_order").and_then(|v| v.as_array()) {
                for tid in ord {
                    tab_order.push(TabId(
                        tid.as_u64()
                            .ok_or_else(|| Problem::invalid("invalid tab_order id"))?,
                    ));
                }
            }
            let labels = dec_labels(js)?;
            let meta_json = js
                .get("meta_json")
                .and_then(|v| v.as_str())
                .unwrap_or("")
                .to_string();
            check_meta(&meta_json)?;
            space_cwds.insert(sid, cwd.clone());
            ws.spaces.push(SpaceState {
                space_id: sid,
                name,
                cwd,
                active_tab_id,
                tab_order,
                labels,
                meta_json,
            });
        }
    }

    if let Some(tabs_val) = obj.get("tabs") {
        let arr = tabs_val
            .as_array()
            .filter(|a| a.len() <= 512)
            .ok_or_else(|| Problem::invalid("invalid tabs array in workspace JSON"))?;
        for jt in arr {
            let tab_id = TabId(
                jt.get("tab_id")
                    .and_then(|v| v.as_u64())
                    .ok_or_else(|| Problem::invalid("missing tab_id"))?,
            );
            let space_id = SpaceId(
                jt.get("space_id")
                    .and_then(|v| v.as_u64())
                    .ok_or_else(|| Problem::invalid("missing space_id"))?,
            );
            let title = jt
                .get("title")
                .and_then(|v| v.as_str())
                .ok_or_else(|| Problem::invalid("missing tab title"))?
                .to_string();
            let pinned = jt.get("pinned").and_then(|v| v.as_bool()).unwrap_or(false);
            let active_leaf = jt
                .get("active_leaf")
                .and_then(|v| v.as_u64())
                .unwrap_or(0) as u32;
            if tab_id.0 == 0 || space_id.0 == 0 || title.is_empty() || title.len() > 256 {
                return Err(Problem::invalid("invalid tab metadata in workspace JSON"));
            }

            let mut nodes = Vec::new();
            if let Some(narr) = jt.get("nodes").and_then(|v| v.as_array()).filter(|a| !a.is_empty()) {
                for jn in narr {
                    let is_split = jn.get("is_split").and_then(|v| v.as_bool()).unwrap_or(false);
                    let mut n = SplitNode {
                        is_split,
                        vertical: false,
                        ratio_milli: 500,
                        first: 0,
                        second: 0,
                        kind: PaneKind::Terminal,
                        session_id: SessionId(0),
                        buffer_id: Default::default(),
                        pane_name: String::new(),
                        keep: KeepSpec::default(),
                    };
                    if is_split {
                        n.vertical = jn.get("vertical").and_then(|v| v.as_bool()).unwrap_or(true);
                        n.ratio_milli = jn
                            .get("ratio_milli")
                            .and_then(|v| v.as_u64())
                            .unwrap_or(500) as u32;
                        n.first = jn.get("first").and_then(|v| v.as_u64()).unwrap_or(0) as u32;
                        n.second = jn.get("second").and_then(|v| v.as_u64()).unwrap_or(0) as u32;
                    } else {
                        n.kind = parse_pane_kind(
                            jn.get("kind").and_then(|v| v.as_str()).unwrap_or("terminal"),
                        );
                        n.session_id = SessionId(
                            jn.get("session_id").and_then(|v| v.as_u64()).unwrap_or(0),
                        );
                        n.buffer_id = side2_proto::BufferId(
                            jn.get("buffer_id").and_then(|v| v.as_u64()).unwrap_or(0),
                        );
                        n.pane_name = jn
                            .get("pane_name")
                            .and_then(|v| v.as_str())
                            .unwrap_or("")
                            .to_string();
                        if let Some(jk) = jn.get("keep").and_then(|v| v.as_object()) {
                            n.keep.enabled =
                                jk.get("enabled").and_then(|v| v.as_bool()).unwrap_or(false);
                            n.keep.template_name = jk
                                .get("template_name")
                                .and_then(|v| v.as_str())
                                .unwrap_or("")
                                .to_string();
                            n.keep.cwd = jk
                                .get("cwd")
                                .and_then(|v| v.as_str())
                                .unwrap_or("")
                                .to_string();
                            if let Some(argv) = jk.get("argv").and_then(|v| v.as_array()) {
                                for a in argv {
                                    if let Some(s) = a.as_str() {
                                        n.keep.argv.push(s.to_string());
                                    }
                                }
                            }
                            n.keep.harness = jk
                                .get("harness")
                                .and_then(|v| v.as_str())
                                .unwrap_or("")
                                .to_string();
                            n.keep.external_session_id = jk
                                .get("external_session_id")
                                .and_then(|v| v.as_str())
                                .unwrap_or("")
                                .to_string();
                        }
                    }
                    nodes.push(n);
                }
            } else {
                nodes.push(SplitNode {
                    is_split: false,
                    vertical: false,
                    ratio_milli: 500,
                    first: 0,
                    second: 0,
                    kind: PaneKind::Terminal,
                    session_id: SessionId(0),
                    buffer_id: Default::default(),
                    pane_name: String::new(),
                    keep: KeepSpec {
                        enabled: true,
                        template_name: "shell".into(),
                        cwd: space_cwds.get(&space_id).cloned().unwrap_or_default(),
                        argv: Vec::new(),
                        harness: String::new(),
                        external_session_id: String::new(),
                    },
                });
            }

            check_nodes(&nodes)?;
            let mut tab = TabState {
                tab_id,
                space_id,
                title,
                pinned,
                active_leaf,
                nodes,
                labels: dec_labels(jt)?,
                meta_json: jt
                    .get("meta_json")
                    .and_then(|v| v.as_str())
                    .unwrap_or("")
                    .to_string(),
            };
            flatten_tab_nodes(&mut tab);
            if tab.nodes.is_empty() {
                return Err(Problem::invalid("tab has no leaf shells"));
            }
            check_meta(&tab.meta_json)?;
            ws.tabs.push(tab);
        }
    }

    Ok(ws)
}

pub struct WorkspaceStore {
    dir: PathBuf,
    _lock: OwnedFd,
    layout: LayoutSnapshot,
    workspace: WorkspaceState,
    next_space: u64,
    next_tab: u64,
    next_session: u64,
    /// When the oldest focus change that is only in memory was made.
    focus_dirty_since: Option<Instant>,
}

/// A change of the selected space or tab reaches the disk within this long.
/// It is not worth a synchronous write: losing it in a crash costs a click.
pub const FOCUS_FLUSH_AFTER: Duration = Duration::from_secs(2);

impl Drop for WorkspaceStore {
    fn drop(&mut self) {
        self.flush_focus(true);
    }
}

impl WorkspaceStore {
    pub fn open(state_dir: impl AsRef<Path>) -> Result<Self, Problem> {
        let dir = state_dir.as_ref().to_path_buf();
        private_directory(&dir)?;
        let lock = lock_file(&dir.join("lock"))?;
        let mut store = Self {
            dir,
            _lock: lock,
            layout: LayoutSnapshot::default(),
            workspace: WorkspaceState::default(),
            next_space: 1,
            next_tab: 1,
            next_session: 1,
            focus_dirty_since: None,
        };
        store.load_layout();
        store.load_workspace();
        store.load_session_seq();
        Ok(store)
    }

    pub fn dir(&self) -> &Path {
        &self.dir
    }

    pub fn workspace(&self) -> &WorkspaceState {
        &self.workspace
    }

    pub fn layout(&self) -> &LayoutSnapshot {
        &self.layout
    }

    fn quarantine(&self, path: &Path, label: &str) {
        if !path.exists() {
            return;
        }
        let ts = SystemTime::now()
            .duration_since(UNIX_EPOCH)
            .map(|d| d.as_secs())
            .unwrap_or(0);
        let qdir = self.dir.join("quarantine");
        let _ = fs::create_dir_all(&qdir);
        let dst = qdir.join(format!("{label}-{ts}.corrupt"));
        let _ = fs::rename(path, dst);
    }

    fn load_layout(&mut self) {
        let path = self.dir.join("layout");
        let Ok(bytes) = fs::read(&path) else {
            return;
        };
        if bytes.len() < 4 {
            self.quarantine(&path, "layout");
            return;
        }
        let ok = payload_size(&bytes[..4])
            .ok()
            .filter(|&sz| sz as usize == bytes.len() - 4)
            .and_then(|_| decode(&bytes[4..]).ok())
            .and_then(|p| match p.message {
                Message::LayoutSnapshot(l) => Some(l),
                _ => None,
            });
        if let Some(l) = ok {
            self.layout = l;
        } else {
            self.quarantine(&path, "layout");
        }
    }

    fn load_session_seq(&mut self) {
        let path = self.dir.join("session_seq");
        if let Ok(raw) = fs::read_to_string(&path) {
            let trimmed = raw.trim();
            if let Ok(val) = trimmed.parse::<u64>() {
                if val > 0 {
                    self.next_session = self.next_session.max(val);
                }
            }
        }
    }

    fn save_session_seq(&self) -> Result<(), Problem> {
        let body = format!("{}\n", self.next_session);
        atomic_file(&self.dir.join("session_seq"), body.as_bytes())
    }

    pub fn allocate_session_id(&mut self) -> Result<u64, Problem> {
        let allocated = self.next_session;
        if allocated == 0 || allocated > MAX_SESSION_ID {
            return Err(Problem::limit("session ids exhausted"));
        }
        let next = allocated + 1;
        let body = format!("{next}\n");
        atomic_file(&self.dir.join("session_seq"), body.as_bytes())?;
        self.next_session = next;
        Ok(allocated)
    }

    /// A request may only name session IDs near the ones already handed
    /// out. Without this, one tab naming a huge ID would move the allocator
    /// to it and use up the whole range.
    fn check_named_session_ids(&self, nodes: &[SplitNode]) -> Result<(), Problem> {
        let limit = self.next_session.saturating_add(SESSION_ID_RESERVE_WINDOW);
        for n in nodes {
            if !n.is_split && n.kind == PaneKind::Terminal && n.session_id.0 >= limit {
                return Err(Problem::invalid("session id out of range"));
            }
        }
        Ok(())
    }

    pub fn reserve_session_id(&mut self, used_id: u64) {
        if used_id >= self.next_session && used_id <= MAX_SESSION_ID {
            self.next_session = used_id + 1;
            let _ = self.save_session_seq();
        }
    }

    fn write_json_mirror(target: &Path, ws: &WorkspaceState) -> Result<(), Problem> {
        let mut text = serde_json::to_string_pretty(&workspace_to_json(ws))
            .map_err(|e| Problem::io(format!("json encode workspace: {e}")))?;
        text.push('\n');
        atomic_file(target, text.as_bytes())
    }

    fn load_workspace(&mut self) {
        let bin_path = self.dir.join("workspace");
        let mut ws_loaded = false;
        let mut from_json = false;

        if bin_path.exists() {
            let loaded = fs::read(&bin_path)
                .ok()
                .filter(|b| b.len() >= 4)
                .and_then(|b| {
                    let sz = payload_size(&b[..4]).ok()? as usize;
                    if sz != b.len() - 4 {
                        return None;
                    }
                    match decode(&b[4..]).ok()?.message {
                        Message::WorkspaceState(ws) => Some(ws),
                        _ => None,
                    }
                });
            if let Some(ws) = loaded {
                self.workspace = ws;
                ws_loaded = true;
            } else {
                self.quarantine(&bin_path, "workspace");
            }
        }

        if !ws_loaded {
            for cand in ["workspace.json", "workspace.json.bak"] {
                let p = self.dir.join(cand);
                if !p.exists() {
                    continue;
                }
                let Ok(raw) = fs::read_to_string(&p) else {
                    continue;
                };
                if raw.is_empty() || raw.len() > 8 * 1024 * 1024 {
                    continue;
                }
                if let Ok(val) = serde_json::from_str::<Value>(&raw) {
                    if let Ok(ws) = workspace_from_json(&val) {
                        if ws.spaces.is_empty()
                            && cand == "workspace.json"
                            && self.dir.join("workspace.json.bak").exists()
                        {
                            continue;
                        }
                        self.workspace = ws;
                        ws_loaded = true;
                        from_json = true;
                        break;
                    }
                }
            }
        }

        let flattened = flatten_workspace_tabs(&mut self.workspace);
        for s in &self.workspace.spaces {
            self.next_space = self.next_space.max(s.space_id.0 + 1);
        }
        for t in &self.workspace.tabs {
            self.next_tab = self.next_tab.max(t.tab_id.0 + 1);
            for n in &t.nodes {
                if !n.is_split && n.kind == PaneKind::Terminal && n.session_id.0 != 0 {
                    self.next_session = self.next_session.max(n.session_id.0.saturating_add(1));
                }
            }
        }

        if from_json || flattened {
            if let Ok(bytes) = encode(&Packet {
                request_id: RequestId(0),
                message: Message::WorkspaceState(self.workspace.clone()),
            }) {
                let _ = atomic_file(&bin_path, &bytes);
            }
            if flattened && !self.workspace.spaces.is_empty() {
                let _ = Self::write_json_mirror(&self.dir.join("workspace.json"), &self.workspace);
            }
        } else if ws_loaded
            && !self.workspace.spaces.is_empty()
            && !self.dir.join("workspace.json").exists()
        {
            let _ = Self::write_json_mirror(&self.dir.join("workspace.json"), &self.workspace);
        }
    }

    pub fn layout_set(&mut self, blob: String) -> Result<LayoutSnapshot, Problem> {
        if blob.len() > 1024 * 1024 {
            return Err(Problem::invalid("expected UTF-8 layout up to 1 MiB"));
        }
        let next = LayoutSnapshot {
            layout_rev: self.layout.layout_rev + 1,
            blob,
        };
        let bytes = encode(&Packet {
            request_id: RequestId(0),
            message: Message::LayoutSnapshot(next.clone()),
        })?;
        atomic_file(&self.dir.join("layout"), &bytes)?;
        self.layout = next.clone();
        Ok(next)
    }

    /// Write a state to disk. `workspace` is the durable copy. The JSON
    /// mirrors are for people and for recovery when it is unreadable, so
    /// they are replaced without waiting for the disk; the loader skips a
    /// mirror that a crash left incomplete.
    fn persist(&self, next: &WorkspaceState) -> Result<(), Problem> {
        let bytes = encode(&Packet {
            request_id: RequestId(0),
            message: Message::WorkspaceState(next.clone()),
        })?;
        atomic_file(&self.dir.join("workspace"), &bytes)?;
        let json = self.dir.join("workspace.json");
        if !self.workspace.spaces.is_empty() && json.exists() {
            // The mirror on disk is the previous state: keep it as the
            // backup without writing it again.
            let bak = self.dir.join("workspace.json.bak");
            let tmp = self.dir.join("workspace.json.bak.tmp");
            let _ = fs::remove_file(&tmp);
            if fs::hard_link(&json, &tmp).is_ok() && fs::rename(&tmp, &bak).is_err() {
                let _ = fs::remove_file(&tmp);
            }
        }
        if let Ok(mut text) = serde_json::to_string_pretty(&workspace_to_json(next)) {
            text.push('\n');
            let _ = replace_file_unsynced(&json, text.as_bytes());
        }
        Ok(())
    }

    /// Apply a change and acknowledge it only once it is on disk.
    fn commit_workspace(&mut self, mut next: WorkspaceState) -> Result<(), Problem> {
        next.workspace_rev += 1;
        self.persist(&next)?;
        self.workspace = next;
        self.focus_dirty_since = None;
        Ok(())
    }

    /// Apply a change of selection only. It is written with the next
    /// structural change, or by `flush_focus`.
    fn commit_focus(&mut self, mut next: WorkspaceState) {
        next.workspace_rev += 1;
        self.workspace = next;
        self.focus_dirty_since.get_or_insert_with(Instant::now);
    }

    /// Write a pending selection change once it is `FOCUS_FLUSH_AFTER` old,
    /// or now if `force`. A failed write is retried on the next call.
    pub fn flush_focus(&mut self, force: bool) {
        let Some(since) = self.focus_dirty_since else {
            return;
        };
        if !force && since.elapsed() < FOCUS_FLUSH_AFTER {
            return;
        }
        if self.persist(&self.workspace).is_ok() {
            self.focus_dirty_since = None;
        }
    }

    pub fn referenced_sessions(&self) -> BTreeSet<SessionId> {
        let mut out = BTreeSet::new();
        for tab in &self.workspace.tabs {
            for n in &tab.nodes {
                if !n.is_split && n.kind == PaneKind::Terminal && n.session_id.0 != 0 {
                    out.insert(n.session_id);
                }
            }
        }
        out
    }

    fn insert_space(
        &self,
        next: &mut WorkspaceState,
        req: &SpaceCreate,
        focus: bool,
    ) -> Result<SpaceState, Problem> {
        if req.name.is_empty() || req.name.len() > 256 || req.cwd.len() > 4096 {
            return Err(Problem::invalid("invalid space name or cwd"));
        }
        if next.spaces.len() >= 64 {
            return Err(Problem::limit("too many spaces"));
        }
        check_labels(&req.labels)?;
        check_meta(&req.meta_json)?;
        let s = SpaceState {
            space_id: SpaceId(self.next_space),
            name: req.name.clone(),
            cwd: req.cwd.clone(),
            active_tab_id: TabId(0),
            tab_order: Vec::new(),
            labels: req.labels.clone(),
            meta_json: req.meta_json.clone(),
        };
        next.spaces.push(s.clone());
        if focus || next.active_space_id.0 == 0 {
            next.active_space_id = s.space_id;
        }
        Ok(s)
    }

    pub fn space_create(&mut self, req: &SpaceCreate, focus: bool) -> Result<SpaceState, Problem> {
        let mut next = self.workspace.clone();
        let space = self.insert_space(&mut next, req, focus)?;
        self.commit_workspace(next)?;
        self.next_space += 1;
        Ok(space)
    }

    /// Persist an initial shell and its new space in one workspace revision.
    pub fn space_create_with_tab(
        &mut self,
        space: &SpaceCreate,
        mut tab: TabCreate,
        focus: bool,
    ) -> Result<TabState, Problem> {
        let mut next = self.workspace.clone();
        tab.space_id = self.insert_space(&mut next, space, focus)?.space_id;
        let created = self.insert_tab(next, &tab, focus)?;
        self.next_space += 1;
        Ok(created)
    }

    pub fn space_update(&mut self, req: &SpaceUpdate) -> Result<SpaceState, Problem> {
        if req.name.is_empty() || req.name.len() > 256 || req.cwd.len() > 4096 {
            return Err(Problem::invalid("invalid space update"));
        }
        check_labels(&req.labels)?;
        check_meta(&req.meta_json)?;
        let mut next = self.workspace.clone();
        let Some(s) = next.spaces.iter_mut().find(|s| s.space_id == req.space_id) else {
            return Err(Problem::missing("unknown space"));
        };
        s.name = req.name.clone();
        s.cwd = req.cwd.clone();
        if req.active_tab_id.0 != 0 {
            s.active_tab_id = req.active_tab_id;
        }
        s.labels = req.labels.clone();
        s.meta_json = req.meta_json.clone();
        let copy = s.clone();
        self.commit_workspace(next)?;
        Ok(copy)
    }

    pub fn space_delete(&mut self, id: SpaceId) -> Result<(), Problem> {
        let mut next = self.workspace.clone();
        let Some(pos) = next.spaces.iter().position(|s| s.space_id == id) else {
            return Err(Problem::missing("unknown space"));
        };
        next.spaces.remove(pos);
        next.tabs.retain(|t| t.space_id != id);
        if next.active_space_id == id {
            next.active_space_id = next
                .spaces
                .first()
                .map(|s| s.space_id)
                .unwrap_or(SpaceId(0));
        }
        self.commit_workspace(next)
    }

    pub fn space_select(&mut self, id: SpaceId) -> Result<WorkspaceState, Problem> {
        let mut next = self.workspace.clone();
        if !next.spaces.iter().any(|s| s.space_id == id) {
            return Err(Problem::missing("unknown space"));
        }
        next.active_space_id = id;
        self.commit_focus(next);
        Ok(self.workspace.clone())
    }

    pub fn tab_create(&mut self, req: &TabCreate, focus: bool) -> Result<TabState, Problem> {
        self.insert_tab(self.workspace.clone(), req, focus)
    }

    fn insert_tab(
        &mut self,
        mut next: WorkspaceState,
        req: &TabCreate,
        focus: bool,
    ) -> Result<TabState, Problem> {
        if req.title.is_empty() || req.title.len() > 256 {
            return Err(Problem::invalid("invalid tab title"));
        }
        if next.tabs.len() >= 512 {
            return Err(Problem::limit("too many tabs"));
        }
        check_nodes(&req.nodes)?;
        self.check_named_session_ids(&req.nodes)?;
        check_labels(&req.labels)?;
        check_meta(&req.meta_json)?;
        if !next.spaces.iter().any(|s| s.space_id == req.space_id) {
            return Err(Problem::missing("unknown space"));
        }
        let leaf = req
            .nodes
            .iter()
            .position(|n| !n.is_split)
            .unwrap_or(0) as u32;
        let mut t = TabState {
            tab_id: TabId(self.next_tab),
            space_id: req.space_id,
            title: req.title.clone(),
            pinned: req.pinned,
            active_leaf: leaf,
            nodes: req.nodes.clone(),
            labels: req.labels.clone(),
            meta_json: req.meta_json.clone(),
        };
        flatten_tab_nodes(&mut t);
        if t.nodes.is_empty() {
            return Err(Problem::invalid("tab must contain at least 1 leaf shell"));
        }
        next.tabs.push(t.clone());
        let space = next
            .spaces
            .iter_mut()
            .find(|s| s.space_id == req.space_id)
            .unwrap();
        space.tab_order.push(t.tab_id);
        if focus || space.active_tab_id.0 == 0 {
            space.active_tab_id = t.tab_id;
        }
        let spid = space.space_id;
        if focus || next.active_space_id.0 == 0 {
            next.active_space_id = spid;
        }
        self.commit_workspace(next)?;
        self.next_tab += 1;
        for n in &t.nodes {
            if !n.is_split && n.kind == PaneKind::Terminal && n.session_id.0 != 0 {
                self.reserve_session_id(n.session_id.0);
            }
        }
        Ok(t)
    }

    pub fn tab_update(&mut self, req: &TabUpdate) -> Result<TabState, Problem> {
        self.tab_update_with_focus(req, false)
    }

    /// Change a tab and optionally select it without a second commit.
    pub fn tab_update_with_focus(
        &mut self,
        req: &TabUpdate,
        focus: bool,
    ) -> Result<TabState, Problem> {
        if req.title.is_empty() || req.title.len() > 256 {
            return Err(Problem::invalid("invalid tab title"));
        }
        check_nodes(&req.nodes)?;
        self.check_named_session_ids(&req.nodes)?;
        check_labels(&req.labels)?;
        check_meta(&req.meta_json)?;
        let mut next = self.workspace.clone();
        let Some(t) = next.tabs.iter_mut().find(|t| t.tab_id == req.tab_id) else {
            return Err(Problem::missing("unknown tab"));
        };
        let mut existing_keep: BTreeMap<SessionId, KeepSpec> = BTreeMap::new();
        for old in &t.nodes {
            if !old.is_split && old.kind == PaneKind::Terminal && old.session_id.0 != 0 {
                existing_keep.insert(old.session_id, old.keep.clone());
            }
        }
        let mut merged_nodes = req.nodes.clone();
        let mut active_leaf = req.active_leaf;
        flatten_split_nodes(&mut merged_nodes, &mut active_leaf);
        if merged_nodes.is_empty() {
            return Err(Problem::invalid("tab must contain at least 1 leaf shell"));
        }
        for (i, n) in merged_nodes.iter_mut().enumerate() {
            if n.kind != PaneKind::Terminal {
                continue;
            }
            let prev = existing_keep.get(&n.session_id).or_else(|| {
                if n.session_id.0 == 0 {
                    t.nodes
                        .get(i)
                        .filter(|o| !o.is_split && o.kind == PaneKind::Terminal && o.session_id.0 == 0)
                        .map(|o| &o.keep)
                } else {
                    None
                }
            });
            let Some(prev) = prev else {
                continue;
            };
            if n.keep.harness.is_empty() {
                n.keep.harness = prev.harness.clone();
            }
            if n.keep.harness != prev.harness {
                continue;
            }
            if n.keep.external_session_id.is_empty() {
                n.keep.external_session_id = prev.external_session_id.clone();
            }
            if n.keep.cwd.is_empty() {
                n.keep.cwd = prev.cwd.clone();
            }
            n.keep.enabled |= prev.enabled
                || (!n.keep.harness.is_empty() && !n.keep.external_session_id.is_empty());
            if prev.enabled && n.keep.argv.is_empty() {
                n.keep.argv = prev.argv.clone();
            }
        }
        t.title = req.title.clone();
        t.pinned = req.pinned;
        t.active_leaf = if (active_leaf as usize) < merged_nodes.len() {
            active_leaf
        } else {
            0
        };
        t.nodes = merged_nodes;
        t.labels = req.labels.clone();
        t.meta_json = req.meta_json.clone();
        let copy = t.clone();
        if focus {
            let space = next
                .spaces
                .iter_mut()
                .find(|s| s.space_id == copy.space_id)
                .ok_or_else(|| Problem::missing("unknown space"))?;
            space.active_tab_id = copy.tab_id;
            next.active_space_id = copy.space_id;
        }
        self.commit_workspace(next)?;
        for n in &copy.nodes {
            if !n.is_split && n.kind == PaneKind::Terminal && n.session_id.0 != 0 {
                self.reserve_session_id(n.session_id.0);
            }
        }
        Ok(copy)
    }

    pub fn tab_reorder(&mut self, req: &TabReorder) -> Result<SpaceState, Problem> {
        let mut next = self.workspace.clone();
        let Some(s) = next.spaces.iter_mut().find(|s| s.space_id == req.space_id) else {
            return Err(Problem::missing("unknown space"));
        };
        if req.tab_order.len() != s.tab_order.len() {
            return Err(Problem::invalid("tab order size mismatch"));
        }
        let mut a = s.tab_order.clone();
        let mut b = req.tab_order.clone();
        a.sort();
        b.sort();
        if a != b {
            return Err(Problem::invalid("tab order must be a permutation"));
        }
        s.tab_order = req.tab_order.clone();
        let copy = s.clone();
        self.commit_workspace(next)?;
        Ok(copy)
    }

    pub fn tab_close(&mut self, id: TabId) -> Result<(), Problem> {
        let mut next = self.workspace.clone();
        let Some(pos) = next.tabs.iter().position(|t| t.tab_id == id) else {
            return Err(Problem::missing("unknown tab"));
        };
        let sid = next.tabs[pos].space_id;
        next.tabs.remove(pos);
        if let Some(s) = next.spaces.iter_mut().find(|s| s.space_id == sid) {
            let idx = s.tab_order.iter().position(|&t| t == id).unwrap_or(0);
            s.tab_order.retain(|&t| t != id);
            if s.active_tab_id == id {
                s.active_tab_id = if s.tab_order.is_empty() {
                    TabId(0)
                } else {
                    s.tab_order[idx.min(s.tab_order.len() - 1)]
                };
            }
        }
        self.commit_workspace(next)
    }

    pub fn tab_select(&mut self, req: &TabSelect) -> Result<SpaceState, Problem> {
        let mut next = self.workspace.clone();
        let Some(s) = next.spaces.iter_mut().find(|s| s.space_id == req.space_id) else {
            return Err(Problem::missing("unknown space"));
        };
        if !s.tab_order.contains(&req.tab_id) {
            return Err(Problem::missing("tab not in space"));
        }
        s.active_tab_id = req.tab_id;
        let spid = s.space_id;
        let copy = s.clone();
        next.active_space_id = spid;
        self.commit_focus(next);
        Ok(copy)
    }

    pub fn register_terminal_session(
        &mut self,
        req: &TerminalSessionRegister,
    ) -> Result<bool, Problem> {
        if req.session_id.0 == 0
            || req.harness.len() > 64
            || req.external_session_id.len() > 256
            || req.cwd.len() > 4096
        {
            return Err(Problem::invalid("invalid session registration"));
        }
        let mut next: Option<WorkspaceState> = None;
        for (i, tab) in self.workspace.tabs.iter().enumerate() {
            for (j, node) in tab.nodes.iter().enumerate() {
                if node.is_split || node.kind != PaneKind::Terminal || node.session_id != req.session_id {
                    continue;
                }
                let mut cwd = if req.cwd.is_empty() {
                    node.keep.cwd.clone()
                } else {
                    req.cwd.clone()
                };
                if cwd.is_empty() {
                    if let Some(sp) = self.workspace.spaces.iter().find(|s| s.space_id == tab.space_id) {
                        cwd = sp.cwd.clone();
                    }
                }
                let enabled = node.keep.enabled
                    || (!req.harness.is_empty() && !req.external_session_id.is_empty());
                if node.keep.harness == req.harness
                    && node.keep.external_session_id == req.external_session_id
                    && node.keep.enabled == enabled
                    && node.keep.cwd == cwd
                {
                    continue;
                }
                let ws = next.get_or_insert_with(|| self.workspace.clone());
                let dest = &mut ws.tabs[i].nodes[j].keep;
                dest.harness = req.harness.clone();
                dest.external_session_id = req.external_session_id.clone();
                dest.enabled = enabled;
                dest.cwd = cwd;
            }
        }
        if let Some(ws) = next {
            self.commit_workspace(ws)?;
            return Ok(true);
        }
        Ok(false)
    }

    pub fn terminal_rename(&mut self, req: &TerminalRename) -> Result<bool, Problem> {
        if req.session_id.0 == 0 || req.name.len() > 256 {
            return Err(Problem::invalid("invalid terminal name"));
        }
        let mut next: Option<WorkspaceState> = None;
        for (i, tab) in self.workspace.tabs.iter().enumerate() {
            for (j, node) in tab.nodes.iter().enumerate() {
                if node.is_split || node.kind != PaneKind::Terminal || node.session_id != req.session_id {
                    continue;
                }
                if node.pane_name == req.name {
                    continue;
                }
                let ws = next.get_or_insert_with(|| self.workspace.clone());
                ws.tabs[i].nodes[j].pane_name = req.name.clone();
            }
        }
        if let Some(ws) = next {
            self.commit_workspace(ws)?;
            return Ok(true);
        }
        Ok(false)
    }

    pub fn detach_reaped_terminal(&mut self, sid: SessionId) -> Result<bool, Problem> {
        if sid.0 == 0 {
            return Ok(false);
        }
        let mut next: Option<WorkspaceState> = None;
        for (i, tab) in self.workspace.tabs.iter().enumerate() {
            for (j, node) in tab.nodes.iter().enumerate() {
                if node.is_split || node.kind != PaneKind::Terminal || node.session_id != sid {
                    continue;
                }
                if !node.keep.enabled && node.keep.external_session_id.is_empty() {
                    continue;
                }
                let ws = next.get_or_insert_with(|| self.workspace.clone());
                ws.tabs[i].nodes[j].session_id = SessionId(0);
            }
        }
        if let Some(ws) = next {
            self.commit_workspace(ws)?;
            return Ok(true);
        }
        Ok(false)
    }

    pub fn close_terminal_pane(&mut self, sid: SessionId) -> Result<bool, Problem> {
        if sid.0 == 0 {
            return Ok(false);
        }
        if !self.workspace.tabs.iter().any(|t| {
            t.nodes
                .iter()
                .any(|n| !n.is_split && n.kind == PaneKind::Terminal && n.session_id == sid)
        }) {
            return Ok(false);
        }
        let mut next = self.workspace.clone();
        Self::remove_session_panes(&mut next, sid);
        self.commit_workspace(next)?;
        Ok(true)
    }

    /// Reboot recovery is ordered with the selected workspace first. Reserve
    /// a conversation for a surviving holder, then a pinned tab, then the first
    /// recovery. Only a missing terminal can be removed by this path. Plain
    /// kept shells, aliases, and multiple views of one PTY are left alone.
    pub fn consolidate_pending_resumes(
        &mut self,
        pending: &mut Vec<crate::PendingSessionRecovery>,
        live: &BTreeSet<SessionId>,
    ) -> Result<usize, Problem> {
        #[derive(Clone, Copy, PartialOrd, Ord, PartialEq, Eq)]
        enum Priority {
            Live,
            Pinned,
            Pending,
        }
        if pending.is_empty() {
            return Ok(0);
        }
        let order: BTreeMap<_, _> = pending
            .iter()
            .enumerate()
            .map(|(i, r)| (r.session_id, i))
            .collect();
        let mut groups: BTreeMap<_, Vec<_>> = BTreeMap::new();
        let mut refs = BTreeMap::<_, usize>::new();
        for tab in &self.workspace.tabs {
            for n in &tab.nodes {
                let sid = n.session_id;
                if n.is_split || n.kind != PaneKind::Terminal || sid.0 == 0 {
                    continue;
                }
                *refs.entry(sid).or_default() += 1;
                let k = &n.keep;
                if !matches!(k.harness.as_str(), "agy" | "claude" | "codex")
                    || !crate::proc_probe::conversation_uuid(&k.external_session_id)
                {
                    continue;
                }
                let rank = if live.contains(&sid) {
                    Priority::Live
                } else if tab.pinned {
                    Priority::Pinned
                } else {
                    Priority::Pending
                };
                groups
                    .entry((&k.harness, &k.external_session_id))
                    .or_default()
                    .push((
                        rank,
                        order.get(&sid).copied(),
                        sid,
                        tab.space_id,
                        tab.tab_id,
                    ));
            }
        }
        let mut duplicates = BTreeMap::new();
        for entries in groups.values_mut().filter(|g| g.len() > 1) {
            // A socket may still be recovering, or a session may have several
            // workspace references. Neither can be inferred to be disposable.
            if entries.iter().any(|&(rank, pos, sid, _, _)| {
                refs[&sid] != 1 || (pos.is_none() && rank != Priority::Live)
            }) {
                continue;
            }
            entries.sort_unstable();
            let (_, _, owner, space, tab) = entries[0];
            for &(rank, _, sid, _, _) in &entries[1..] {
                if rank == Priority::Pending {
                    duplicates.insert(sid, (space, tab, owner));
                }
            }
        }
        if duplicates.is_empty() {
            return Ok(0);
        }
        let mut next = self.workspace.clone();
        for (&old, &to) in &duplicates {
            Self::follow_and_remove(&mut next, old, to);
        }
        // Even if persistence fails, avoid starting two processes in this
        // recovery pass. The saved workspace can be retried at next boot.
        pending.retain(|r| !duplicates.contains_key(&r.session_id));
        self.commit_workspace(next)?;
        Ok(duplicates.len())
    }

    /// Commit a verified conversation takeover in one revision. A write
    /// failure must leave the old recovery entry and its holder untouched.
    /// The old holder may already have been detached from every tab.
    pub fn handoff_terminal(
        &mut self,
        old: SessionId,
        target: &TerminalSessionRegister,
    ) -> Result<bool, Problem> {
        let sid = target.session_id;
        let id = &target.external_session_id;
        if sid == old
            || sid.0 == 0
            || old.0 == 0
            || id.is_empty()
            || id.len() > 256
            || target.harness.is_empty()
            || target.harness.len() > 64
            || target.cwd.len() > 4096
        {
            return Err(Problem::invalid("invalid conversation handoff"));
        }
        let mut next = self.workspace.clone();
        let mut destination = None;
        for tab in &mut next.tabs {
            for node in &mut tab.nodes {
                if node.is_split || node.kind != PaneKind::Terminal {
                    continue;
                }
                let keep = &mut node.keep;
                if node.session_id != old && node.session_id != sid {
                    if keep.external_session_id == *id {
                        return Ok(false);
                    }
                    continue;
                }
                if (!keep.harness.is_empty() && keep.harness != target.harness)
                    || (!keep.external_session_id.is_empty() && keep.external_session_id != *id)
                    || (node.session_id == old && tab.pinned)
                {
                    return Ok(false);
                }
                if node.session_id == sid {
                    if destination.is_some() {
                        return Ok(false);
                    }
                    destination = Some((tab.space_id, tab.tab_id));
                    keep.enabled = true;
                    keep.harness.clone_from(&target.harness);
                    keep.external_session_id.clone_from(id);
                    if !target.cwd.is_empty() {
                        keep.cwd.clone_from(&target.cwd);
                    }
                }
            }
        }
        let Some((space_id, tab_id)) = destination else {
            return Ok(false);
        };
        Self::follow_and_remove(&mut next, old, (space_id, tab_id, sid));
        self.commit_workspace(next)?;
        Ok(true)
    }

    fn follow_and_remove(
        next: &mut WorkspaceState,
        old: SessionId,
        (space_id, tab_id, sid): (SpaceId, TabId, SessionId),
    ) {
        // Follow an active disappearing tab inside its own space. Never
        // change the selected space, or another tab the user was viewing.
        for space in &mut next.spaces {
            if space.space_id == space_id
                && next.tabs.iter().any(|t| {
                    t.tab_id == space.active_tab_id
                        && !t.nodes.is_empty()
                        && t.nodes.iter().all(|n| {
                            n.is_split || (n.kind == PaneKind::Terminal && n.session_id == old)
                        })
                })
            {
                space.active_tab_id = tab_id;
            }
        }
        if let Some(tab) = next.tabs.iter_mut().find(|t| t.tab_id == tab_id) {
            let shell = |n: &SplitNode| !n.is_split && n.kind == PaneKind::Terminal;
            if tab
                .nodes
                .get(tab.active_leaf as usize)
                .is_some_and(|n| shell(n) && n.session_id == old)
            {
                if let Some(index) = tab
                    .nodes
                    .iter()
                    .position(|n| shell(n) && n.session_id == sid)
                {
                    tab.active_leaf = index as u32;
                }
            }
        }
        Self::remove_session_panes(next, old);
    }

    fn remove_session_panes(ws: &mut WorkspaceState, sid: SessionId) {
        loop {
            let found_tab = ws.tabs.iter().position(|tab| {
                tab.nodes
                    .iter()
                    .any(|n| !n.is_split && n.kind == PaneKind::Terminal && n.session_id == sid)
            });
            let Some(ti) = found_tab else {
                break;
            };
            flatten_tab_nodes(&mut ws.tabs[ti]);
            let Some(ni) = ws.tabs[ti]
                .nodes
                .iter()
                .position(|n| n.kind == PaneKind::Terminal && n.session_id == sid)
            else {
                continue;
            };
            ws.tabs[ti].nodes.remove(ni);
            if ws.tabs[ti].nodes.is_empty() {
                let spid = ws.tabs[ti].space_id;
                let tid = ws.tabs[ti].tab_id;
                ws.tabs.remove(ti);
                if let Some(s) = ws.spaces.iter_mut().find(|s| s.space_id == spid) {
                    let idx = s.tab_order.iter().position(|&t| t == tid).unwrap_or(0);
                    s.tab_order.retain(|&t| t != tid);
                    if s.active_tab_id == tid {
                        s.active_tab_id = if s.tab_order.is_empty() {
                            TabId(0)
                        } else {
                            s.tab_order[idx.min(s.tab_order.len() - 1)]
                        };
                    }
                }
            } else {
                let al = ws.tabs[ti].active_leaf as usize;
                if al > ni {
                    ws.tabs[ti].active_leaf -= 1;
                } else if al >= ws.tabs[ti].nodes.len() {
                    ws.tabs[ti].active_leaf = (ws.tabs[ti].nodes.len() - 1) as u32;
                }
            }
        }
    }
}
